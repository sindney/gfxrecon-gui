#include "capture/d3d12_session.h"
#include "capture/capture.h"
#include "core/artifacts.h"
#include "core/log.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <optional>
#include <sstream>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace gfx {
namespace {
namespace fs = std::filesystem;
constexpr char kRecordingStart[] = "Recording graphics API capture to ";
constexpr char kRecordingDone[] = "Finished recording graphics API capture";
constexpr char kControlReady[] = "GfxReconGui capture control ready";
constexpr char kFirstFrame[] = "GfxReconGui recording first frame ";
constexpr char kEndFrame[] = "GfxReconGui recording ended before frame ";
constexpr size_t kMaxLogLine = 1024 * 1024;

std::string Trim(std::string value) {
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) value.pop_back();
    const auto first = value.find_first_not_of(" \t");
    return first == std::string::npos ? std::string{} : value.substr(first);
}
std::optional<uint64_t> TrailingNumber(const std::string& line, size_t start) {
    const auto text = Trim(line.substr(start));
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) return {};
    try { return std::stoull(text); } catch (const std::exception&) { return {}; }
}
// Every frame range the caller asked for, in order. ValidateCaptureFrames has
// already rejected malformed text.
std::vector<std::pair<uint64_t, uint64_t>> ParseRanges(const std::string& frames) {
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    std::istringstream parts(frames);
    for (std::string range; std::getline(parts, range, ',');) {
        const auto dash = range.find('-');
        const auto first = std::stoull(range.substr(0, dash));
        ranges.push_back({first, dash == std::string::npos ? first : std::stoull(range.substr(dash + 1))});
    }
    return ranges;
}
} // namespace

std::unique_ptr<D3D12Target> LaunchD3D12Target(const ProcessRequest& request) {
#ifndef _WIN32
    (void)request;
    throw std::runtime_error("D3D12 capture requires Windows.");
#else
    class GameTarget final : public D3D12Target {
    public:
        explicit GameTarget(const ProcessRequest& r) : game_(r) {}
        uint64_t Pid() const override { return game_.Pid(); }
        bool Running() const override { return game_.Running(); }
        void Stop() override { game_.Stop(); }
        void SetCaptureEnabled(bool enabled) override { game_.SetCaptureEnabled(enabled); }
    private:
        GameProcess game_;
    };
    auto process = request;
    return std::make_unique<GameTarget>(process);
#endif
}

D3D12StageOptions D3D12CaptureSession::StageOptions() const {
    D3D12StageOptions options;
    std::error_code error;
    options.sessionDirectory = fs::absolute(options_.directory, error);
    if (error) options.sessionDirectory = options_.directory;
    options.libraryDirectory = options_.libraryDirectory;
    options.targetDirectory = fs::u8path(options_.process.executable).parent_path();
    options.sessionsRoot = options_.sessionsRoot;
    return options;
}

D3D12CaptureSession::D3D12CaptureSession(D3D12SessionOptions options) : options_(std::move(options)), stage_(StageOptions()) {
    if (options_.directory.empty()) throw std::runtime_error("A D3D12 capture session needs a session directory.");
    const auto executable = fs::u8path(options_.process.executable);
    if (!fs::is_regular_file(executable)) throw std::runtime_error("Application executable does not exist: " + executable.u8string());
    if (!options_.process.workingDirectory.empty() && !fs::is_directory(fs::u8path(options_.process.workingDirectory)))
        throw std::runtime_error("Working directory does not exist: " + options_.process.workingDirectory);
    const bool scheduled = options_.mode == D3D12SessionMode::Scheduled;
    if (scheduled) {
        ValidateCaptureFrames(options_.frames);
        for (const auto& [first, last] : ParseRanges(options_.frames)) ranges_.push_back({first, last});
    } else if (options_.burstFrames > 1000000) throw std::runtime_error("Choose a capture length of 1 to 1,000,000 frames.");
    fs::create_directories(options_.directory);
    // Published paths and the log path are reported to callers as absolute paths.
    std::error_code absoluteError;
    options_.directory = fs::absolute(options_.directory, absoluteError);
    if (absoluteError) options_.directory = options_.directory.lexically_normal();
    layerLog_ = options_.directory / "layer.log";
    state_.layerLog = layerLog_;
    state_.runtimeCache = D3D12RuntimeCacheDirectory();
    state_.runtimeCacheExistedBefore = !state_.runtimeCache.empty() && fs::is_directory(state_.runtimeCache);

    // The libraries are staged first: a refusal leaves the session directory empty.
    stage_.Begin();

    auto process = options_.process;
    if (process.workingDirectory.empty()) process.workingDirectory = executable.parent_path().u8string();
    if (process.stdoutFile.empty()) process.stdoutFile = options_.directory / "game.log";
    // The capture file's directory is fixed; the capture library adds the frame or
    // trigger postfix to the name.
    process.environment["GFXRECON_CAPTURE_FILE"] = (options_.directory / "capture.gfxr").u8string();
    process.environment["GFXRECON_CAPTURE_FILE_TIMESTAMP"] = "false"; // deterministic file names
    process.environment["GFXRECON_LOG_FILE"] = layerLog_.u8string();
    process.environment["GFXRECON_LOG_FILE_FLUSH_AFTER_WRITE"] = "true";
    process.environment["GFXRECON_LOG_LEVEL"] = "info";
    process.environment["GFXRECON_CAPTURE_USE_ASSET_FILE"] = "false";
    process.environment["GFXRECON_CAPTURE_TRIGGER_BOUNDARY"] = "frames";
    if (scheduled) {
        process.environment["GFXRECON_CAPTURE_FRAMES"] = options_.frames;
        process.environment["GFXRECON_QUIT_AFTER_CAPTURE_FRAMES"] = "true";
        process.environment["GFXRECON_CAPTURE_TRIGGER"] = "";
        process.environment["GFXRECON_CAPTURE_TRIGGER_FRAMES"] = "";
    } else {
        process.environment["GFXRECON_CAPTURE_FRAMES"] = "";
        process.environment["GFXRECON_QUIT_AFTER_CAPTURE_FRAMES"] = "false";
        process.environment["GFXRECON_CAPTURE_TRIGGER"] = "GFXRECON_GUI";
        process.environment["GFXRECON_CAPTURE_TRIGGER_FRAMES"] = options_.burstFrames ? std::to_string(options_.burstFrames) : "";
        // A bounded burst uses the capture-event bridge's desktop-controller mode: an
        // auto-reset event is consumed by the first frame boundary after the request
        // and the burst ends at its frame count, so a request that follows another
        // without a frame in between still starts a new burst. A manual recording
        // (no frame count) uses the edge-triggered event, which StopCapture resets.
        const bool bounded = options_.burstFrames > 0;
        process.environment["GFXRECON_GUI_DESKTOP_CONTROLLER"] = bounded ? "1" : "";
        process.capturePulse = bounded;
    }
    if (options_.progress) options_.progress("Launching the application with the capture libraries");
    try {
        target_ = options_.launch ? options_.launch(process) : LaunchD3D12Target(process);
    } catch (const std::exception& error) {
        lastRestore_ = stage_.End();
        std::string message = std::string("Could not launch the application: ") + error.what();
        if (!lastRestore_.restored) message += "\n" + lastRestore_.reason;
        throw std::runtime_error(message);
    }
    state_.pid = target_->Pid();
    state_.running = true;
    deadline_ = std::chrono::steady_clock::now() + options_.readyTimeout;
    Set(D3D12Phase::Starting, "Launching with capture armed; no frames are recorded yet");
}

D3D12CaptureSession::~D3D12CaptureSession() {
    if (ended_) return;
    try { End(true); } catch (const std::exception& error) { LOGW("d3d12-capture") << error.what(); }
}

void D3D12CaptureSession::Set(D3D12Phase phase, const std::string& detail) {
    state_.phase = phase;
    state_.detail = detail;
    if (phase == D3D12Phase::Failed) LOGE("d3d12-capture") << detail; else LOGI("d3d12-capture") << detail;
    if (options_.progress) options_.progress(detail);
}

void D3D12CaptureSession::Fail(std::string reason) {
    // The session cannot continue: close the application it launched so that the
    // application directory can be restored. An unfinished recording is never published.
    activeFile_.clear();
    recording_ = false;
    state_.recording = false;
    closing_ = false;
    if (target_) {
        try { if (target_->Running()) target_->Stop(); } catch (const std::exception&) {}
        state_.running = target_->Running();
    }
    Restore();
    if (!lastRestore_.restored) reason += "\n" + lastRestore_.reason;
    Set(D3D12Phase::Failed, std::move(reason));
    ended_ = true;
}

void D3D12CaptureSession::Restore() {
    D3D12RestoreOptions restore;
    restore.timeout = options_.restoreTimeout;
    lastRestore_ = stage_.End(restore);
    state_.directoryRestored = lastRestore_.restored;
    state_.pendingRestoration = lastRestore_.restored ? std::string{} : lastRestore_.reason;
    if (!state_.runtimeCache.empty() && !state_.runtimeCacheExistedBefore && fs::is_directory(state_.runtimeCache))
        state_.runtimeCacheCreated = true;
}

void D3D12CaptureSession::ReadLog() {
    std::ifstream log(layerLog_, std::ios::binary | std::ios::ate);
    if (!log) return;
    const auto end = log.tellg();
    if (end < 0) return;
    const auto size = static_cast<uint64_t>(end);
    if (size < logOffset_) throw std::runtime_error("The capture library log was replaced unexpectedly: " + layerLog_.u8string());
    log.seekg(static_cast<std::streamoff>(logOffset_));
    std::string chunk(static_cast<size_t>(std::min<uint64_t>(size - logOffset_, 1024 * 1024)), '\0');
    log.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const auto read = static_cast<size_t>(log.gcount());
    if (!read) return;
    logOffset_ += read;
    layerStarted_ = true;
    partial_.append(chunk.data(), read);
    size_t newline;
    while ((newline = partial_.find('\n')) != std::string::npos) {
        HandleLine(Trim(partial_.substr(0, newline)));
        partial_.erase(0, newline + 1);
    }
    if (partial_.size() > kMaxLogLine) throw std::runtime_error("A capture library log line exceeds 1 MiB: " + layerLog_.u8string());
}

void D3D12CaptureSession::HandleLine(const std::string& line) {
    if (line.find(kControlReady) != std::string::npos) controlReady_ = true;
    if (const auto at = line.find(kFirstFrame); at != std::string::npos) {
        if (const auto value = TrailingNumber(line, at + sizeof(kFirstFrame) - 1)) { firstFrame_ = *value; firstReported_ = true; }
    }
    if (const auto at = line.find(kEndFrame); at != std::string::npos) {
        if (const auto value = TrailingNumber(line, at + sizeof(kEndFrame) - 1); value && *value > 0) { lastFrame_ = *value - 1; endReported_ = true; }
    }
    if (const auto at = line.find(kRecordingStart); at != std::string::npos) {
        const auto file = Trim(line.substr(at + sizeof(kRecordingStart) - 1));
        if (file.empty()) return;
        // An on-demand session records only in response to a request. A recording that
        // starts without one comes from conflicting capture settings, whatever the
        // order of the log lines, and is never published.
        if (options_.mode == D3D12SessionMode::OnDemand && !pendingCapture_)
            return Fail(state_.phase == D3D12Phase::Starting ?
                "Conflicting capture settings started recording at launch. An on-demand session records only when triggered; see " + layerLog_.u8string() :
                "The capture library started recording without a capture request. An on-demand session records only when triggered; see " + layerLog_.u8string());
        activeFile_ = file;
        recording_ = true;
        state_.recording = true;
        ++state_.recordings;
        closing_ = false; // a further frame range started; keep the application open
        firstFrame_ = lastFrame_ = 0;
        firstReported_ = endReported_ = false;
        stopRequested_ = false;
        deadline_ = std::chrono::steady_clock::now() + options_.captureTimeout;
        Set(D3D12Phase::Recording, options_.mode == D3D12SessionMode::Scheduled ? "Recording the requested frame range" :
            options_.burstFrames ? "Recording " + std::to_string(options_.burstFrames) + " frames" : "Recording until stopped");
        return;
    }
    if (line.find(kRecordingDone) != std::string::npos && recording_) Publish();
}

void D3D12CaptureSession::Publish() {
    recording_ = false;
    state_.recording = false;
    const auto source = fs::u8path(activeFile_);
    activeFile_.clear();
    if (source.empty() || !fs::is_regular_file(source))
        return Fail("The capture library reported a finished recording but no capture file was found. See " + layerLog_.u8string());
    // The capture library writes only inside the session directory.
    std::error_code error;
    const auto parent = fs::weakly_canonical(source.parent_path(), error);
    if (error || parent != fs::weakly_canonical(options_.directory, error) || fs::is_symlink(source))
        return Fail("The capture output escaped its session directory: " + source.u8string());
    // The published frame range is the capture library's own report, never a guess:
    // a triggered recording reports both ends, a scheduled range reports its end,
    // which must be the end that was requested. This is checked before anything is
    // copied, so a refused recording leaves nothing in the captures directory.
    const size_t index = state_.captures.size();
    uint64_t firstFrame = 0, lastFrame = 0;
    if (options_.mode == D3D12SessionMode::Scheduled) {
        if (index >= ranges_.size() || !endReported_)
            return Fail("The capture library did not report which frames it recorded. The capture was not published; see " + layerLog_.u8string());
        if (lastFrame_ != ranges_[index].last)
            return Fail("The capture library ended frame range " + std::to_string(index + 1) + " at frame " + std::to_string(lastFrame_) +
                " instead of the requested " + std::to_string(ranges_[index].last) + ". The capture was not published; see " + layerLog_.u8string());
        firstFrame = ranges_[index].first;
        lastFrame = lastFrame_;
    } else {
        if (!firstReported_ || !endReported_ || lastFrame_ < firstFrame_)
            return Fail("The capture library did not report the frame range it recorded. The capture was not published; see " + layerLog_.u8string());
        if (options_.burstFrames && lastFrame_ - firstFrame_ + 1 != options_.burstFrames)
            return Fail("The capture library reported " + std::to_string(lastFrame_ - firstFrame_ + 1) + " frames instead of the requested " +
                std::to_string(options_.burstFrames) + ". The capture was not published; see " + layerLog_.u8string());
        firstFrame = firstFrame_;
        lastFrame = lastFrame_;
    }
    const auto directory = options_.directory / "captures";
    fs::create_directories(directory);
    auto pending = directory / ("capture-" + std::to_string(index + 1) + ".gfxr");
    pending += ".partial";
    fs::copy_file(source, pending, fs::copy_options::overwrite_existing);
    if (Sha256File(source) != Sha256File(pending)) {
        std::error_code ignored;
        fs::remove(pending, ignored);
        return Fail("The capture changed while it was being retrieved; no capture was published.");
    }
    if (fs::file_size(pending) <= 16) {
        std::error_code ignored;
        fs::remove(pending, ignored);
        return Fail("The capture output is empty. See " + layerLog_.u8string());
    }
    auto target = pending;
    target.replace_extension("");
    fs::rename(pending, target);

    D3D12RecordedCapture published;
    published.path = target;
    published.sha256 = Sha256File(target);
    published.firstFrame = firstFrame;
    published.lastFrame = lastFrame;
    AtomicJson(directory / ("capture-" + std::to_string(index + 1) + ".json"),
               {{"owner", "gfxrecon_gui"}, {"api", "d3d12"}, {"complete", true}, {"file", target.filename().u8string()},
                {"sha256", published.sha256}, {"first_frame", published.firstFrame}, {"last_frame", published.lastFrame}});
    state_.captures.push_back(published);
    pendingCapture_ = false;
    target_->SetCaptureEnabled(false);
    if (options_.mode == D3D12SessionMode::Scheduled) {
        if (state_.captures.size() >= ranges_.size()) {
            // The capture library closes the application itself; closeGrace bounds the wait.
            closing_ = true;
            deadline_ = std::chrono::steady_clock::now() + options_.closeGrace;
            Set(D3D12Phase::Armed, "Recorded the requested frame range; closing the application");
        } else Set(D3D12Phase::Armed, "Recorded frame range " + std::to_string(state_.captures.size()) + " of " +
            std::to_string(ranges_.size()) + "; waiting for the next range");
        return;
    }
    Set(D3D12Phase::Armed, "Capture complete. The application is still running; capture again when ready.");
}

void D3D12CaptureSession::Poll() {
    if (ended_) return;
    try {
        ReadLog();
        // Reading the log can finish a recording or fail the session; either way the
        // rest of this pass no longer applies.
        if (ended_) return;
        state_.running = target_->Running();
        const auto now = std::chrono::steady_clock::now();
        if (state_.phase == D3D12Phase::Starting) {
            // An on-demand session is ready when the capture library has opened the
            // named capture event. A scheduled session never opens it, so its layer log
            // is the readiness signal.
            const bool ready = options_.mode == D3D12SessionMode::Scheduled ? layerStarted_ : controlReady_;
            if (ready) {
                Set(D3D12Phase::Armed, options_.mode == D3D12SessionMode::Scheduled ? "Waiting for the requested frame range" :
                    "Armed. Play the application, then trigger capture.");
                return;
            }
            if (!state_.running) return Fail("The application exited before the capture library became ready. See " +
                (options_.directory / "game.log").u8string() + " and " + layerLog_.u8string());
            if (now >= deadline_) return Fail("The capture library did not report ready within " +
                std::to_string(options_.readyTimeout.count() / 1000) + " seconds. See " + layerLog_.u8string());
            return;
        }
        if (state_.phase == D3D12Phase::Triggering && !recording_ && now >= deadline_)
            return Fail("The capture library did not report a recording start within " +
                std::to_string(options_.captureTimeout.count() / 1000) + " seconds. See " + layerLog_.u8string());
        if (recording_ && now >= deadline_)
            return Fail("The recording did not finish in time. The unfinished file was not published. See " + layerLog_.u8string());
        if (!state_.running) {
            if (recording_) return Fail("The application exited while recording. The unfinished file was not published; see " + layerLog_.u8string());
            if (pendingCapture_) return Fail("The application exited before the requested capture started. Nothing was recorded; see " + layerLog_.u8string());
            Restore();
            ended_ = true;
            Set(D3D12Phase::Ended, options_.mode == D3D12SessionMode::Scheduled && !state_.captures.empty() ?
                "Recorded the requested frame range; the application directory was restored" :
                "The application exited; the application directory was restored");
            return;
        }
        if (closing_ && now >= deadline_) {
            closing_ = false;
            target_->Stop();
            state_.running = target_->Running();
            Restore();
            ended_ = true;
            Set(D3D12Phase::Ended, "Recorded the requested frame range; the application was closed and its directory restored");
        }
    } catch (const std::exception& error) {
        Fail(std::string("D3D12 capture failed: ") + error.what());
    }
}

bool D3D12CaptureSession::Capture() {
    if (ended_ || options_.mode != D3D12SessionMode::OnDemand) return false;
    if (state_.phase != D3D12Phase::Armed || pendingCapture_ || recording_) return false;
    pendingCapture_ = true;
    firstFrame_ = lastFrame_ = 0;
    firstReported_ = endReported_ = false;
    deadline_ = std::chrono::steady_clock::now() + options_.captureTimeout;
    target_->SetCaptureEnabled(true);
    Set(D3D12Phase::Triggering, "Capture requested; waiting for the application's next frame");
    return true;
}

void D3D12CaptureSession::StopCapture() {
    if (ended_ || options_.mode != D3D12SessionMode::OnDemand || !recording_ || stopRequested_) return;
    stopRequested_ = true;
    target_->SetCaptureEnabled(false);
    deadline_ = std::chrono::steady_clock::now() + options_.stopTimeout;
    Set(D3D12Phase::Recording, "Stopping at a frame boundary; the application keeps running");
}

D3D12RestoreResult D3D12CaptureSession::End(bool closeApp) {
    if (ended_ && state_.phase != D3D12Phase::Failed) { lastRestore_ = stage_.End(); return lastRestore_; }
    if (target_) {
        if (closeApp) target_->Stop();
        else if (recording_ && !stopRequested_) { stopRequested_ = true; target_->SetCaptureEnabled(false); }
        if (!closeApp && recording_) {
            // Give the capture library its stop timeout to close the file at a frame
            // boundary. Only a recording it reports as finished is published.
            const auto until = std::chrono::steady_clock::now() + options_.stopTimeout;
            while (recording_ && state_.phase != D3D12Phase::Failed && std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                try { ReadLog(); } catch (const std::exception&) { break; }
            }
        }
        // A recording that did not finish is never published.
        if (recording_) { recording_ = false; state_.recording = false; activeFile_.clear(); }
        state_.running = target_->Running();
    }
    // A stopped application may still hold a library for a moment.
    Restore();
    if (state_.phase != D3D12Phase::Failed) {
        ended_ = true;
        Set(D3D12Phase::Ended, lastRestore_.restored ? "Capture session ended; the application directory was restored" :
            "Capture session ended; the application directory still holds staged libraries");
    }
    return lastRestore_;
}

D3D12ScheduledResult CaptureD3D12Scheduled(const D3D12SessionOptions& options, const std::atomic_bool* cancel) {
    D3D12ScheduledResult result;
    D3D12SessionOptions scheduled = options;
    scheduled.mode = D3D12SessionMode::Scheduled;
    try {
        D3D12CaptureSession session(scheduled);
        while (session.State().phase != D3D12Phase::Ended && session.State().phase != D3D12Phase::Failed) {
            if (cancel && cancel->load()) break;
            session.Poll();
            if (session.State().phase != D3D12Phase::Ended && session.State().phase != D3D12Phase::Failed)
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
        const auto state = session.State();
        result.captures = state.captures;
        if (state.phase == D3D12Phase::Failed) {
            result.failure = state.detail;
            result.restore = session.End(true);
            return result;
        }
        if (cancel && cancel->load()) {
            result.failure = "Capture cancelled; the unfinished file was not published.";
            result.restore = session.End(true);
            return result;
        }
        result.restore = session.End(true);
        if (state.captures.empty()) result.failure = "The capture library reported no finished recording. See " + state.layerLog.u8string();
    } catch (const D3D12StageError& error) {
        result.failure = error.what();
    } catch (const std::exception& error) {
        result.failure = error.what();
    }
    return result;
}
} // namespace gfx
