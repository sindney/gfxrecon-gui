#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace gfx {
enum class GlesLiveLane { User, Status, Inventory, Selection, Preview, Count };
// GUI-thread scheduler for the agent's single request channel. A separate
// instance can sample the device display without holding that channel.
template<class Result> class GlesLiveWorker {
public:
    using Lane = GlesLiveLane;
    struct Reply {
        uint64_t session, selection, request;
        Lane lane;
        std::optional<Result> value;
        std::string error;
    };
    using Work = std::function<Result(const std::atomic_bool&)>;

    ~GlesLiveWorker() { Reset(); }
    void Reset() {
        ++session_;
        for (auto& pending : pending_) pending.reset();
        if (cancel_) *cancel_ = true;
    }
    void Select() {
        ++selection_;
        Cancel(Lane::Selection);
        Cancel(Lane::Preview);
    }
    void Cancel(Lane lane) {
        ++latest_[size_t(lane)];
        pending_[size_t(lane)].reset();
        if (cancel_ && runningLane_ == lane) *cancel_ = true;
    }
    bool Pending(Lane lane) const {
        return pending_[size_t(lane)].has_value() ||
            (cancel_ && !cancel_->load() && runningLane_ == lane);
    }
    void Submit(Lane lane, Work work) {
        const auto index = size_t(lane);
        pending_[index] = Task{session_, selection_, ++latest_[index], std::move(work)};
    }
    std::optional<Reply> Poll(bool paused = false) {
        std::optional<Reply> reply;
        if (running_.valid() && running_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            auto done = running_.get();
            const bool selectionScoped = done.lane == Lane::Selection || done.lane == Lane::Preview;
            if (!cancel_->load() && done.session == session_ && (!selectionScoped || done.selection == selection_) &&
                done.request == latest_[size_t(done.lane)]) reply = std::move(done);
            cancel_.reset();
        }
        // Allow the caller to consume the reply and enqueue its next high-priority
        // action (or pause) before starting another request.
        if (!reply && !paused && !running_.valid()) {
            for (size_t index = 0; index < pending_.size(); ++index) {
                if (!pending_[index]) continue;
                auto task = std::move(*pending_[index]);
                pending_[index].reset();
                runningLane_ = static_cast<Lane>(index);
                cancel_ = std::make_shared<std::atomic_bool>(false);
                running_ = std::async(std::launch::async, [task = std::move(task), lane = runningLane_, cancel = cancel_]() mutable {
                    Reply result{task.session, task.selection, task.request, lane, {}, {}};
                    try { result.value.emplace(task.work(*cancel)); }
                    catch (const std::exception& error) { result.error = error.what(); }
                    catch (...) { result.error = "Unknown live inspection error"; }
                    return result;
                });
                break;
            }
        }
        return reply;
    }
private:
    struct Task { uint64_t session, selection, request; Work work; };
    uint64_t session_ = 0, selection_ = 0;
    std::array<uint64_t, size_t(Lane::Count)> latest_{};
    std::array<std::optional<Task>, size_t(Lane::Count)> pending_{};
    Lane runningLane_ = Lane::Count;
    std::shared_ptr<std::atomic_bool> cancel_;
    std::future<Reply> running_;
};
} // namespace gfx
