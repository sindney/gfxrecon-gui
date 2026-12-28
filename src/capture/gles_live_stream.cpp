#include "capture/gles_live_stream.h"
#include "platform/process.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <stdexcept>

namespace gfx {
namespace {
using namespace std::chrono_literals;
constexpr uint32_t kMaxEdge = 1920;
constexpr uint64_t kMaxPixels = 1920ull * 1080;
uint32_t Read32(const char* p) {
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    return uint32_t(u[0]) | (uint32_t(u[1]) << 8) | (uint32_t(u[2]) << 16) | (uint32_t(u[3]) << 24);
}
}

bool GlesStreamFrameReader::Push(std::string_view bytes) {
    while (!bytes.empty()) {
        if (headerBytes_ < header_.size()) {
            const auto take = std::min(bytes.size(), header_.size() - headerBytes_);
            std::memcpy(header_.data() + headerBytes_, bytes.data(), take);
            headerBytes_ += take;
            bytes.remove_prefix(take);
            if (headerBytes_ < header_.size()) return true;
            const uint32_t w = Read32(header_.data() + 4), h = Read32(header_.data() + 8);
            if (std::memcmp(header_.data(), "GFX1", 4) != 0 || !w || !h || w > kMaxEdge || h > kMaxEdge || uint64_t(w) * h > kMaxPixels)
                return false;
            frame_ = {w, h, std::vector<uint8_t>(size_t(w) * h * 4)};
        }
        const auto take = std::min(bytes.size(), frame_.rgba.size() - received_);
        if (take) std::memcpy(frame_.rgba.data() + received_, bytes.data(), take);
        received_ += take;
        bytes.remove_prefix(take);
        if (received_ == frame_.rgba.size()) {
            output_({GlesStreamClock::now(), std::move(frame_)});
            headerBytes_ = received_ = 0;
        }
    }
    return true;
}

struct GlesLiveStream::Shared {
    std::atomic_bool stop{false};
    std::mutex mutex;
    std::optional<GlesStreamFrame> latest;
    GlesStreamClock::time_point started{}, received{};
};

GlesLiveStream::~GlesLiveStream() { Stop(); }
void GlesLiveStream::Start(Source source) {
    Stop();
    next_ = std::move(source);
    error_.clear();
    state_ = State::Starting;
    Poll();
}
void GlesLiveStream::Stop() {
    next_.reset();
    if (shared_) shared_->stop = true;
    state_ = State::Idle;
    error_.clear();
}
void GlesLiveStream::Poll() {
    if (worker_.valid() && worker_.wait_for(0ms) == std::future_status::ready) {
        auto message = worker_.get();
        shared_.reset();
        if (state_ != State::Idle && !next_) {
            state_ = State::Lost;
            if (error_.empty()) error_ = std::move(message);
        }
    }
    if (!worker_.valid() && next_) {
        shared_ = std::make_shared<Shared>();
        shared_->started = GlesStreamClock::now();
        auto source = std::move(*next_);
        next_.reset();
        worker_ = std::async(std::launch::async, [source = std::move(source), shared = shared_]() -> std::string {
            try {
                const auto exe = source.directory /
#ifdef _WIN32
                    "gfxrecon-scrcpy-frame-sink.exe";
#else
                    "gfxrecon-scrcpy-frame-sink";
#endif
                const auto server = source.directory / "scrcpy-server";
                if (!std::filesystem::is_regular_file(exe) || !std::filesystem::is_regular_file(server))
                    return "Bundled scrcpy preview is missing. Install a build with the video tool included.";
                if (source.adb.empty() || source.serial.empty()) return "Configure ADB and attach a session with a device serial.";
                ProcessRequest probe{exe.u8string(), {"--version"}};
                probe.workingDirectory = source.directory.u8string();
                probe.timeout = 3s;
                probe.outputLimit = 4096;
                auto result = RunProcess(probe, &shared->stop);
                if (!result.Success() || result.output.find("gfxrecon-frame-sink/1") == std::string::npos)
                    return "The bundled scrcpy preview is incompatible or could not load its decoder dependencies.";
                // Start the configured shared daemon outside the streaming helper's owned process tree.
                ProcessRequest startAdb{source.adb, {"start-server"}};
                startAdb.allowChildServices = true;
                startAdb.timeout = 4s;
                if (!RunProcess(startAdb, &shared->stop).Success()) return "The configured ADB server could not be started.";
                ProcessRequest request{exe.u8string(), {"--serial", source.serial, "--adb", source.adb, "--server", server.u8string(),
                    "--video-codec", "h264", "--max-size", "1280", "--max-fps", "30"}};
                request.workingDirectory = source.directory.u8string();
                request.timeout = 0ms;
                request.stdinCloseGrace = 2500ms;
                bool invalid = false;
                GlesStreamFrameReader reader([shared](GlesStreamFrame frame) {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->received = frame.acquiredAt;
                    shared->latest = std::move(frame);
                });
                request.onStdoutBytes = [&](std::string_view bytes) {
                    if (shared->stop || invalid) return;
                    try { invalid = !reader.Push(bytes); } catch (...) { invalid = true; }
                    if (invalid) shared->stop = true;
                };
                result = RunProcess(request, &shared->stop);
                if (invalid || (!result.cancelled && !reader.AtFrameBoundary())) return "The scrcpy preview returned an invalid or incomplete video frame.";
                switch (result.exitCode) {
                    case 3: return "The scrcpy preview timed out waiting for the first video frame.";
                    case 5: return "scrcpy could not start its Android server or open the video tunnel. Check ADB and retry.";
                    case 6: return "The scrcpy video decoder refused the stream or exceeded its frame limits.";
                    case 7: return "The configured ADB or bundled scrcpy server is unavailable.";
                    default: return "The scrcpy video stream ended. Check the device connection and retry.";
                }
            } catch (const std::exception& e) { return e.what(); }
        });
    }
    if (!shared_ || shared_->stop || state_ == State::Idle) return;
    std::lock_guard<std::mutex> lock(shared_->mutex);
    const auto now = GlesStreamClock::now();
    if (shared_->received == GlesStreamClock::time_point{}) {
        if (now - shared_->started > 12s) {
            error_ = "The scrcpy preview did not deliver a frame within 12 seconds.";
            state_ = State::Lost;
            shared_->stop = true;
        }
    } else if (now - shared_->received > 8s) {
        error_ = "The scrcpy preview stopped delivering frames.";
        state_ = State::Lost;
        shared_->stop = true;
    } else state_ = now - shared_->received > 2500ms ? State::Stale : State::Ready;
}
GlesLiveStream::State GlesLiveStream::Status() const { return state_; }
std::optional<GlesStreamFrame> GlesLiveStream::TakeLatest() {
    if (!shared_ || shared_->stop || state_ == State::Idle) return {};
    std::lock_guard<std::mutex> lock(shared_->mutex);
    auto frame = std::move(shared_->latest);
    shared_->latest.reset();
    return frame;
}
} // namespace gfx
