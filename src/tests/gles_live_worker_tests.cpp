// Standalone unit tests for the GUI live-inspection request scheduler
// (src/capture/gles_live_worker.h).
//
// No device, ADB, agent or fixture is involved: every request is a local
// callable whose completion is released by an explicit gate, so the ordering
// under test is deterministic. Every wait is bounded; a hung scheduler fails
// the test instead of hanging the suite.
#include "capture/gles_live_worker.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using gfx::GlesLiveWorker;
using Worker = GlesLiveWorker<int>;
using Lane = Worker::Lane;
using Reply = Worker::Reply;

constexpr auto kBound = 5s; // ceiling for any single gate wait or poll loop
constexpr auto kTick = 500us;
constexpr auto kSettle = 200ms; // window used to prove no late reply arrives

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("live worker check failed: " + message);
}

// Released explicitly by the test. A waiter also leaves when the worker's
// cancellation flag is raised, so a reset or close never blocks on a gate.
class Gate {
public:
    void Open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        condition_.notify_all();
    }
    // True when the gate was opened; false when cancelled or timed out.
    bool Wait(const std::atomic_bool& cancel, std::chrono::milliseconds bound, std::atomic_bool& timedOut) {
        const auto deadline = std::chrono::steady_clock::now() + bound;
        std::unique_lock<std::mutex> lock(mutex_);
        while (!open_) {
            if (cancel.load()) return false;
            if (std::chrono::steady_clock::now() >= deadline) {
                timedOut = true;
                return false;
            }
            condition_.wait_for(lock, 1ms);
        }
        return true;
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool open_ = false;
};

// Records which requests ran, in order, and how many were ever in flight.
class Trace {
public:
    void Started(int id) {
        std::lock_guard<std::mutex> lock(mutex_);
        started_.push_back(id);
        ++active_;
        if (active_ > maxActive_) maxActive_ = active_;
    }
    void Finished(int id) {
        std::lock_guard<std::mutex> lock(mutex_);
        finished_.push_back(id);
        --active_;
    }
    std::vector<int> Started() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return started_;
    }
    std::vector<int> Finished() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return finished_;
    }
    bool HasStarted(int id) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const int value : started_)
            if (value == id) return true;
        return false;
    }
    bool HasFinished(int id) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const int value : finished_)
            if (value == id) return true;
        return false;
    }
    // Bounded wait for a worker thread to reach a point in its work; this
    // observes the trace without polling the worker itself.
    void WaitStarted(int id) const { WaitFor([&] { return HasStarted(id); }, "request " + std::to_string(id) + " to start"); }
    void WaitFinished(int id) const { WaitFor([&] { return HasFinished(id); }, "request " + std::to_string(id) + " to finish"); }
    int MaxActive() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return maxActive_;
    }

private:
    template<class Predicate> static void WaitFor(Predicate done, const std::string& what) {
        const auto deadline = std::chrono::steady_clock::now() + kBound;
        while (!done()) {
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("live worker check failed: timed out waiting for " + what);
            std::this_thread::sleep_for(kTick);
        }
    }

private:
    mutable std::mutex mutex_;
    std::vector<int> started_, finished_;
    int active_ = 0, maxActive_ = 0;
};

struct Sync {
    std::atomic_bool entered{false};
    std::atomic_bool sawCancel{false};
    std::atomic_bool exitedOnCancel{false};
    std::atomic_bool timedOut{false};
};

struct Job {
    int id = 0;
    int value = 0;
    std::shared_ptr<Gate> gate;
    std::shared_ptr<Sync> sync = std::make_shared<Sync>();

    Worker::Work Make(Trace& trace) const {
        const auto shared = sync;
        const auto held = gate;
        const int jobId = id, jobValue = value;
        return [&trace, shared, held, jobId, jobValue](const std::atomic_bool& cancel) {
            trace.Started(jobId);
            shared->entered = true;
            if (held) shared->exitedOnCancel = !held->Wait(cancel, kBound, shared->timedOut);
            shared->sawCancel = cancel.load();
            trace.Finished(jobId);
            return jobValue;
        };
    }
};

Job Gated(int id, int value) {
    Job job;
    job.id = id;
    job.value = value;
    job.gate = std::make_shared<Gate>();
    return job;
}

Job Immediate(int id, int value) {
    Job job;
    job.id = id;
    job.value = value;
    return job;
}

// Polls the worker and remembers every reply it ever handed back, so a test
// can prove that a superseded or late reply was dropped rather than delivered.
class Driver {
public:
    explicit Driver(Worker& worker) : worker_(worker) {}
    std::optional<Reply> Poll(bool paused = false) {
        auto reply = worker_.Poll(paused);
        if (reply) delivered_.push_back(*reply);
        return reply;
    }
    void PollUntil(const std::function<bool()>& done, const std::string& what, bool paused = false) {
        const auto deadline = std::chrono::steady_clock::now() + kBound;
        while (!done()) {
            Poll(paused);
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("live worker check failed: timed out waiting for " + what);
            std::this_thread::sleep_for(kTick);
        }
    }
    Reply WaitReply(const std::string& what, bool paused = false) {
        const auto deadline = std::chrono::steady_clock::now() + kBound;
        while (true) {
            if (auto reply = Poll(paused)) return *reply;
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("live worker check failed: timed out waiting for reply of " + what);
            std::this_thread::sleep_for(kTick);
        }
    }
    // Keep polling for a bounded window so a late reply would be observed.
    void Settle(bool paused = false) {
        const auto deadline = std::chrono::steady_clock::now() + kSettle;
        while (std::chrono::steady_clock::now() < deadline) {
            Poll(paused);
            std::this_thread::sleep_for(kTick);
        }
    }
    const std::vector<Reply>& Delivered() const { return delivered_; }

private:
    Worker& worker_;
    std::vector<Reply> delivered_;
};

std::string Lanes(const std::vector<int>& ids) {
    std::string text = "[";
    for (size_t index = 0; index < ids.size(); ++index) text += (index ? "," : "") + std::to_string(ids[index]);
    return text + "]";
}

// --- Serialization -----------------------------------------------------------

void SerializesOneRequestAtATime() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job user = Gated(1, 10), status = Gated(2, 20);
    worker.Submit(Lane::User, user.Make(trace));
    worker.Submit(Lane::Status, status.Make(trace));

    Require(!driver.Poll(), "starting the first request must not report a reply");
    trace.WaitStarted(1);
    Require(Lanes(trace.Started()) == "[1]", "only the queued request may start");
    Require(!driver.Poll() && !driver.Poll(), "a running request must not produce a reply");
    Require(Lanes(trace.Started()) == "[1]", "no second request may start while one is in flight");
    Require(trace.MaxActive() == 1, "requests must never overlap");

    user.gate->Open();
    const Reply first = driver.WaitReply("user");
    Require(first.lane == Lane::User && first.value && *first.value == 10, "user reply mismatch");
    Require(first.error.empty(), "a successful reply must not carry an error");
    // Consuming a reply must leave the caller's turn free to enqueue the next
    // high-priority action instead of silently starting queued work.
    Require(Lanes(trace.Started()) == "[1]", "consuming a reply must not start the next request");
    Require(trace.MaxActive() == 1, "requests must never overlap");

    Require(!driver.Poll(), "the queued status request should start on the next poll");
    trace.WaitStarted(2);
    Require(Lanes(trace.Started()) == "[1,2]", "status request must start after the user reply");
    status.gate->Open();
    const Reply second = driver.WaitReply("status");
    Require(second.lane == Lane::Status && second.value && *second.value == 20, "status reply mismatch");
    Require(trace.MaxActive() == 1, "requests must never overlap");
    Require(driver.Delivered().size() == 2, "exactly two replies expected");
}

void PrioritizesQueuedLanes() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    // Queued in reverse priority order: the lane order must decide, not the
    // submission order.
    const Job jobs[] = {Gated(1, 100), Gated(2, 200), Gated(3, 300), Gated(4, 400), Gated(5, 500)};
    worker.Submit(Lane::Preview, jobs[4].Make(trace));
    worker.Submit(Lane::Selection, jobs[3].Make(trace));
    worker.Submit(Lane::Inventory, jobs[2].Make(trace));
    worker.Submit(Lane::Status, jobs[1].Make(trace));
    worker.Submit(Lane::User, jobs[0].Make(trace));

    const Lane expected[] = {Lane::User, Lane::Status, Lane::Inventory, Lane::Selection, Lane::Preview};
    for (size_t index = 0; index < 5; ++index) {
        Require(!driver.Poll(), "starting a queued request must not report a reply");
        trace.WaitStarted(jobs[index].id);
        const auto started = trace.Started();
        Require(started.size() == index + 1, "exactly one more request must start per poll");
        Require(started.back() == jobs[index].id, "unexpected lane priority at step " + std::to_string(index));
        jobs[index].gate->Open();
        const Reply reply = driver.WaitReply("priority step " + std::to_string(index));
        Require(reply.lane == expected[index], "reply lane out of priority order at step " + std::to_string(index));
        Require(reply.value && *reply.value == jobs[index].value, "reply payload mismatch at step " + std::to_string(index));
    }
    Require(trace.MaxActive() == 1, "requests must never overlap");
    Require(!worker.Pending(Lane::User) && !worker.Pending(Lane::Preview), "no lane may stay pending");
    driver.Settle();
    Require(driver.Delivered().size() == 5, "all five queued requests must be answered exactly once");
}

// --- Late and superseded replies --------------------------------------------

void SupersededRequestInSameLaneIsDropped() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job first = Gated(1, 10), second = Gated(2, 20);
    worker.Submit(Lane::User, first.Make(trace));
    Require(!driver.Poll(), "first request should start");
    worker.Submit(Lane::User, second.Make(trace)); // supersedes the in-flight one
    Require(worker.Pending(Lane::User), "the newer request must be queued");

    first.gate->Open();
    driver.PollUntil([&] { return trace.HasStarted(2); }, "the superseding request to start");
    Require(!first.sync->timedOut, "gate wait must stay within bounds");
    Require(driver.Delivered().empty(), "a superseded reply must not be delivered");

    second.gate->Open();
    const Reply reply = driver.WaitReply("superseding user request");
    Require(reply.value && *reply.value == 20, "only the newest request may answer");
    Require(reply.request == 2, "the reply must carry the newest request token");
    Require(driver.Delivered().size() == 1, "the superseded reply must never appear");
}

void QueuedRequestIsReplacedBeforeStarting() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job first = Gated(1, 10), second = Gated(2, 20);
    worker.Submit(Lane::Inventory, first.Make(trace));
    worker.Submit(Lane::Inventory, second.Make(trace));

    Require(!driver.Poll(), "the newest queued request should start");
    trace.WaitStarted(2);
    Require(Lanes(trace.Started()) == "[2]", "a replaced queued request must never run");
    second.gate->Open();
    const Reply reply = driver.WaitReply("replacement inventory request");
    Require(reply.value && *reply.value == 20 && reply.request == 2, "replacement reply mismatch");
    Require(!trace.HasStarted(1), "the replaced request must not run at all");
}

void SupersedingOneLaneKeepsAnotherLaneReply() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job status = Gated(1, 10), selection = Gated(2, 20);
    worker.Submit(Lane::Status, status.Make(trace));
    Require(!driver.Poll(), "status request should start");
    worker.Submit(Lane::Selection, selection.Make(trace)); // different lane

    status.gate->Open();
    const Reply reply = driver.WaitReply("status reply");
    Require(reply.lane == Lane::Status && reply.value && *reply.value == 10, "an unrelated lane must still answer");
    Require(reply.request == 1, "request tokens must be per lane");

    Require(!driver.Poll(), "selection request should start");
    selection.gate->Open();
    const Reply next = driver.WaitReply("selection reply");
    Require(next.lane == Lane::Selection && next.value && *next.value == 20, "selection reply mismatch");
    Require(next.request == 1, "request tokens must be per lane");
}

void LateReplyAfterSelectionChangeIsDropped() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job first = Gated(1, 10), second = Gated(2, 20);
    worker.Submit(Lane::Selection, first.Make(trace));
    Require(!driver.Poll(), "selection request should start");
    Require(worker.Pending(Lane::Selection), "the running selection request must report pending");

    worker.Select();
    Require(!worker.Pending(Lane::Selection), "changing selection must cancel the running selection request");

    // The cancelled request leaves on its own; the test never opens its gate.
    trace.WaitFinished(1);
    driver.Settle();
    Require(driver.Delivered().empty(), "a reply for a previous selection must not be delivered");
    Require(first.sync->sawCancel, "the running selection request must observe cancellation");
    Require(first.sync->exitedOnCancel, "cancellation must release a waiting request");

    worker.Submit(Lane::Selection, second.Make(trace));
    Require(!driver.Poll(), "the new selection request should start");
    trace.WaitStarted(2);
    second.gate->Open();
    const Reply reply = driver.WaitReply("new selection request");
    Require(reply.value && *reply.value == 20, "the new selection must be answered");
    Require(reply.selection == 1, "the reply must carry the new selection token");
    Require(driver.Delivered().size() == 1, "only the current selection may be answered");
}

void SelectionChangeKeepsNonSelectionLanes() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job status = Gated(1, 10), inventory = Gated(2, 20), preview = Gated(3, 30);
    worker.Submit(Lane::Status, status.Make(trace));
    Require(!driver.Poll(), "status request should start");
    worker.Submit(Lane::Inventory, inventory.Make(trace));
    worker.Submit(Lane::Preview, preview.Make(trace));

    worker.Select();
    Require(!worker.Pending(Lane::Preview), "a queued preview request must be dropped on selection change");
    Require(worker.Pending(Lane::Inventory), "a queued inventory request must survive a selection change");

    status.gate->Open();
    const Reply first = driver.WaitReply("status reply");
    Require(first.lane == Lane::Status && first.value && *first.value == 10, "status must answer across a selection change");

    Require(!driver.Poll(), "inventory request should start");
    trace.WaitStarted(2);
    Require(!trace.HasStarted(3), "the dropped preview request must never run");
    inventory.gate->Open();
    const Reply second = driver.WaitReply("inventory reply");
    Require(second.lane == Lane::Inventory && second.value && *second.value == 20, "inventory must answer");
    driver.Settle();
    Require(driver.Delivered().size() == 2, "only the surviving lanes may answer");
}

void RapidSelectionDeliversOnlyTheLatest() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    std::vector<Job> churn;
    for (int index = 0; index < 40; ++index) churn.push_back(Gated(index, index));
    int selections = 0;
    for (int index = 0; index < 40; ++index) {
        worker.Submit(Lane::Selection, churn[size_t(index)].Make(trace));
        if (index % 3 == 0) {
            worker.Select();
            ++selections;
        }
        if (index % 2 == 0) driver.Poll(); // lets some superseded requests reach the channel
    }
    const Job last = Gated(1000, 777);
    worker.Submit(Lane::Selection, last.Make(trace));

    for (auto& job : churn) job.gate->Open(); // release anything still in flight
    driver.PollUntil([&] { return trace.HasStarted(1000); }, "the final selection request to start");
    Require(driver.Delivered().empty(), "no churn reply may be delivered once it is superseded");
    last.gate->Open();
    const Reply reply = driver.WaitReply("final selection request");
    Require(reply.value && *reply.value == 777, "only the latest selection may answer");
    Require(reply.selection == uint64_t(selections), "the reply must carry the current selection token");
    Require(trace.MaxActive() == 1, "rapid selection must still serialize requests");
    driver.Settle();
    Require(driver.Delivered().size() == 1, "exactly one reply may survive rapid selection");
}

// --- Cancellation, close and session reset -----------------------------------

void CancellationReachesRunningWorkAndDropsReply() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job job = Gated(1, 10);
    worker.Submit(Lane::User, job.Make(trace));
    Require(!driver.Poll(), "user request should start");
    Require(worker.Pending(Lane::User), "a running request must report pending");

    worker.Cancel(Lane::User);
    Require(!worker.Pending(Lane::User), "a cancelled running request must stop reporting pending");
    driver.PollUntil([&] { return trace.HasFinished(1); }, "the cancelled request to finish");
    Require(job.sync->sawCancel && job.sync->exitedOnCancel, "cancellation must reach the running request");
    Require(!job.sync->timedOut, "cancellation must not wait for the gate");
    driver.Settle();
    Require(driver.Delivered().empty(), "a cancelled reply must not be delivered");
}

void CancellingAnotherLaneKeepsTheRunningReply() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job job = Gated(1, 10);
    worker.Submit(Lane::User, job.Make(trace));
    Require(!driver.Poll(), "user request should start");
    worker.Cancel(Lane::Preview); // nothing queued or running on that lane
    job.gate->Open();
    const Reply reply = driver.WaitReply("user reply after an unrelated cancel");
    Require(reply.value && *reply.value == 10, "an unrelated cancel must not drop the running reply");
    Require(!job.sync->sawCancel, "an unrelated cancel must not flag the running request");
}

void CancelDropsQueuedWorkWithoutStartingIt() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job status = Gated(1, 10), inventory = Gated(2, 20);
    worker.Submit(Lane::Status, status.Make(trace));
    worker.Submit(Lane::Inventory, inventory.Make(trace));
    worker.Cancel(Lane::Status);

    Require(!driver.Poll(), "the inventory request should start");
    trace.WaitStarted(2);
    Require(Lanes(trace.Started()) == "[2]", "a cancelled queued request must never start");
    inventory.gate->Open();
    const Reply reply = driver.WaitReply("inventory reply");
    Require(reply.lane == Lane::Inventory && reply.value && *reply.value == 20, "inventory reply mismatch");
    driver.Settle();
    Require(driver.Delivered().size() == 1, "the cancelled lane must never answer");
}

void SessionResetDropsLateReplyAndQueuedWork() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job running = Gated(1, 10), queued = Gated(2, 20), fresh = Gated(3, 30);
    worker.Submit(Lane::User, running.Make(trace));
    Require(!driver.Poll(), "user request should start");
    worker.Submit(Lane::Status, queued.Make(trace));

    worker.Reset(); // close or reopen of the live session
    Require(!worker.Pending(Lane::User) && !worker.Pending(Lane::Status), "reset must clear queued and running work");
    driver.PollUntil([&] { return trace.HasFinished(1); }, "the reset request to finish");
    Require(running.sync->sawCancel && running.sync->exitedOnCancel, "reset must cancel the running request");
    driver.Settle();
    Require(driver.Delivered().empty(), "a reply from a closed session must not be delivered");
    Require(!trace.HasStarted(2), "work queued before the reset must never run");

    worker.Submit(Lane::User, fresh.Make(trace));
    Require(!driver.Poll(), "the new session request should start");
    fresh.gate->Open();
    const Reply reply = driver.WaitReply("new session reply");
    Require(reply.value && *reply.value == 30, "the new session must answer");
    Require(reply.session == 1, "the reply must carry the new session token");
    driver.Settle();
    Require(driver.Delivered().size() == 1, "the old session must never answer after a reset");
}

void CloseJoinsRunningWorkThroughCancellation() {
    Trace trace;
    const Job job = Gated(1, 10);
    const auto begin = std::chrono::steady_clock::now();
    {
        Worker worker;
        worker.Submit(Lane::User, job.Make(trace));
        Require(!worker.Poll(), "user request should start");
        // Destroying the worker closes the session and must not block on a
        // request that only finishes when it is cancelled.
    }
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    Require(trace.HasFinished(1), "closing must join the running request");
    Require(job.sync->sawCancel && job.sync->exitedOnCancel, "closing must cancel the running request");
    Require(!job.sync->timedOut, "closing must not wait for the gate");
    Require(elapsed < kBound, "closing must not block for the whole gate budget");
}

void ResetWithoutWorkIsSafe() {
    Worker worker;
    Driver driver(worker);
    worker.Reset();
    worker.Reset();
    worker.Select();
    worker.Cancel(Lane::User);
    Require(!driver.Poll(), "an idle worker must not invent replies");
    Require(!worker.Pending(Lane::User), "an idle worker must not report pending work");
    const Job job = Immediate(1, 10);
    Trace trace;
    worker.Submit(Lane::User, job.Make(trace));
    const Reply reply = driver.WaitReply("post-reset request");
    Require(reply.value && *reply.value == 10 && reply.session == 2, "the worker must stay usable after idle resets");
}

// --- Pause and resume ---------------------------------------------------------

void PausedPollHoldsQueuedWork() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job job = Gated(1, 10);
    worker.Submit(Lane::User, job.Make(trace));
    Require(!driver.Poll(true), "a paused poll must not report a reply");
    Require(!driver.Poll(true), "a paused poll must not report a reply");
    Require(trace.Started().empty(), "a paused worker must not start queued work");
    Require(worker.Pending(Lane::User), "queued work must stay pending while paused");

    Require(!driver.Poll(false), "resuming must start the queued request");
    trace.WaitStarted(1);
    Require(Lanes(trace.Started()) == "[1]", "resume must start exactly the queued request");
    job.gate->Open();
    const Reply reply = driver.WaitReply("resumed request", true);
    Require(reply.value && *reply.value == 10, "a paused poll must still deliver a finished reply");
    Require(Lanes(trace.Started()) == "[1]", "delivering a reply must not start more work");
}

void PauseHoldsTheNextRequestAfterADroppedReply() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job first = Gated(1, 10), second = Gated(2, 20);
    worker.Submit(Lane::User, first.Make(trace));
    Require(!driver.Poll(), "first request should start");
    worker.Submit(Lane::User, second.Make(trace));
    first.gate->Open();
    driver.PollUntil([&] { return trace.HasFinished(1); }, "the superseded request to finish", true);
    Require(!driver.Poll(true), "a dropped reply must not surface while paused");
    Require(Lanes(trace.Started()) == "[1]", "a paused worker must not start the superseding request");
    Require(!driver.Poll(true), "a paused worker must stay idle");
    Require(Lanes(trace.Started()) == "[1]", "a paused worker must stay idle");

    Require(!driver.Poll(false), "resume must start the superseding request");
    trace.WaitStarted(2);
    Require(Lanes(trace.Started()) == "[1,2]", "resume must start the superseding request");
    second.gate->Open();
    const Reply reply = driver.WaitReply("superseding request after resume");
    Require(reply.value && *reply.value == 20, "only the superseding request may answer");
    Require(driver.Delivered().size() == 1, "the dropped reply must never appear");
}

// --- Pending state and errors -------------------------------------------------

void PendingReflectsQueuedAndRunningWork() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job user = Gated(1, 10), status = Gated(2, 20);
    Require(!worker.Pending(Lane::User) && !worker.Pending(Lane::Status), "an idle worker reports nothing pending");
    worker.Submit(Lane::User, user.Make(trace));
    Require(worker.Pending(Lane::User), "queued work must report pending");
    Require(!driver.Poll(), "user request should start");
    Require(worker.Pending(Lane::User), "running work must report pending");
    worker.Submit(Lane::Status, status.Make(trace));
    Require(worker.Pending(Lane::Status) && worker.Pending(Lane::User), "both lanes must report pending");

    user.gate->Open();
    driver.WaitReply("user reply");
    Require(!worker.Pending(Lane::User), "a delivered lane must stop reporting pending");
    Require(worker.Pending(Lane::Status), "the queued lane must stay pending");
    Require(!driver.Poll(), "status request should start");
    status.gate->Open();
    driver.WaitReply("status reply");
    Require(!worker.Pending(Lane::Status), "a delivered lane must stop reporting pending");
}

void WorkErrorsBecomeReplyErrors() {
    Worker worker;
    Driver driver(worker);
    worker.Submit(Lane::User, [](const std::atomic_bool&) -> int { throw std::runtime_error("agent channel busy"); });
    Require(!driver.Poll(), "the failing request should start");
    const Reply failed = driver.WaitReply("failing request");
    Require(failed.lane == Lane::User, "the error reply must keep its lane");
    Require(!failed.value.has_value(), "a failed request must not carry a value");
    Require(failed.error == "agent channel busy", "the exception text must be reported");

    worker.Submit(Lane::Status, [](const std::atomic_bool&) -> int { throw 7; });
    Require(!driver.Poll(), "the second failing request should start");
    const Reply unknown = driver.WaitReply("unknown failure");
    Require(unknown.lane == Lane::Status && !unknown.value.has_value(), "an unknown failure must not carry a value");
    Require(unknown.error == "Unknown live inspection error", "an unknown failure must be described");
}

void SupersededErrorReplyIsDropped() {
    Trace trace;
    Worker worker;
    Driver driver(worker);
    const Job replacement = Gated(2, 20);
    worker.Submit(Lane::User, [](const std::atomic_bool&) -> int { throw std::runtime_error("stale failure"); });
    Require(!driver.Poll(), "the failing request should start");
    worker.Submit(Lane::User, replacement.Make(trace));
    driver.PollUntil([&] { return trace.HasStarted(2); }, "the superseding request to start");
    Require(driver.Delivered().empty(), "a superseded error must not be delivered");
    replacement.gate->Open();
    const Reply reply = driver.WaitReply("replacement after a stale error");
    Require(reply.error.empty() && reply.value && *reply.value == 20, "the replacement must answer cleanly");
}

struct Case {
    const char* name;
    void (*run)();
};
} // namespace

int main() {
    const Case cases[] = {
        {"serializes one request at a time", &SerializesOneRequestAtATime},
        {"prioritizes queued lanes", &PrioritizesQueuedLanes},
        {"superseded request in the same lane is dropped", &SupersededRequestInSameLaneIsDropped},
        {"queued request is replaced before starting", &QueuedRequestIsReplacedBeforeStarting},
        {"superseding one lane keeps another lane reply", &SupersedingOneLaneKeepsAnotherLaneReply},
        {"late reply after a selection change is dropped", &LateReplyAfterSelectionChangeIsDropped},
        {"selection change keeps non-selection lanes", &SelectionChangeKeepsNonSelectionLanes},
        {"rapid selection delivers only the latest", &RapidSelectionDeliversOnlyTheLatest},
        {"cancellation reaches running work and drops the reply", &CancellationReachesRunningWorkAndDropsReply},
        {"cancelling another lane keeps the running reply", &CancellingAnotherLaneKeepsTheRunningReply},
        {"cancel drops queued work without starting it", &CancelDropsQueuedWorkWithoutStartingIt},
        {"session reset drops a late reply and queued work", &SessionResetDropsLateReplyAndQueuedWork},
        {"close joins running work through cancellation", &CloseJoinsRunningWorkThroughCancellation},
        {"reset without work stays usable", &ResetWithoutWorkIsSafe},
        {"paused poll holds queued work", &PausedPollHoldsQueuedWork},
        {"pause holds the next request after a dropped reply", &PauseHoldsTheNextRequestAfterADroppedReply},
        {"pending reflects queued and running work", &PendingReflectsQueuedAndRunningWork},
        {"work errors become reply errors", &WorkErrorsBecomeReplyErrors},
        {"superseded error reply is dropped", &SupersededErrorReplyIsDropped},
    };
    int failures = 0;
    for (const Case& test : cases) {
        try {
            test.run();
            std::cout << "[ ok ] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": " << error.what() << '\n';
        }
    }
    std::cout << (failures ? "FAILED " : "PASSED ") << (sizeof(cases) / sizeof(cases[0]) - failures) << '/'
              << (sizeof(cases) / sizeof(cases[0])) << " live worker checks\n";
    return failures ? 1 : 0;
}
