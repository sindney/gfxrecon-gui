// Shared fake application and fixture for the D3D12 capture tests. The fake plays
// the part of an application running with the capture libraries loaded: it writes
// the layer-log lines the pinned capture manager writes, driven only by the
// environment a session hands it. No device, capture library or real executable.
#pragma once

#include "capture/d3d12_session.h"
#include "core/artifacts.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef CHECK
#define CHECK(x) do { if (!(x)) throw std::runtime_error("Check failed: " #x); } while (false)
#endif

namespace gfx::tests::d3d12fake {
namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("Check failed: " #x); } while (false)

const char* const kLibraries[] = {"d3d12.dll", "dxgi.dll", "d3d12_capture.dll"};
const std::vector<std::string> kClean = {"data.bin", "game.exe"};

inline void Write(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!(out << text)) throw std::runtime_error("Cannot write " + file.u8string());
}
inline void Append(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::app);
    if (!(out << text)) throw std::runtime_error("Cannot append to " + file.u8string());
}
// A minimal PE header whose machine type is x64 (0x8664) or x86 (0x014c).
inline void WritePe(const fs::path& file, uint16_t machine) {
    std::string bytes(0x86, '\0');
    bytes[0] = 'M'; bytes[1] = 'Z'; bytes[0x3c] = 0x80;
    bytes.replace(0x80, 4, std::string("PE\0\0", 4));
    bytes[0x84] = static_cast<char>(machine & 0xff); bytes[0x85] = static_cast<char>(machine >> 8);
    Write(file, bytes);
}
inline std::vector<std::string> Names(const fs::path& directory) {
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(directory)) names.push_back(entry.path().filename().u8string());
    std::sort(names.begin(), names.end());
    return names;
}
inline std::string Read(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Plays the part of an application running with the capture libraries loaded. It
// behaves like the pinned capture manager, driven only by the environment the
// session hands it: GFXRECON_CAPTURE_FRAMES selects scheduled ranges, otherwise a
// trigger starts an on-demand burst. One step per Advance().
class FakeApplication final : public D3D12Target {
public:
    struct Script {
        bool controlReady = true;        // opens the named capture event (on-demand only)
        bool recordOnTrigger = true;     // starts a recording when triggered
        bool finish = true;              // closes the recording at its frame boundary
        bool finishOnStop = true;        // closes the recording when the trigger is reset
        bool startOnLaunch = false;      // conflicting settings: records at launch
        bool exitAfterRecording = false; // quits once the requested recordings are done
        bool exitWhileRecording = false; // quits in the middle of a recording
        bool neverReady = false;         // never writes a layer log line
        bool exitBeforeReady = false;    // quits before the layer is ready
        bool emptyCapture = false;       // writes a finished recording with no content
        bool escapeSession = false;      // reports a file outside the session directory
        bool wrongRangeEnd = false;      // a range ends on a frame other than the one requested
        bool noFrameReport = false;      // finishes without reporting the frames it recorded
        int burstFramesOverride = -1;    // -1: the burst length comes from GFXRECON_CAPTURE_TRIGGER_FRAMES
    };

    FakeApplication(ProcessRequest request, Script script) : request_(std::move(request)), script_(script) {}
    ~FakeApplication() override {
        halt_ = true;
        if (worker_.joinable()) worker_.join();
    }

    // One step of the fake capture library. Tests call this between session polls.
    void Advance() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_) return;
        if (!readyLogged_) {
            if (script_.exitBeforeReady) { stopped_ = true; return; }
            if (script_.neverReady) return;
            readyLogged_ = true;
            Append(Log(), "Initializing GFXReconstruct capture layer\n");
            // Conflicting settings create the capture file at launch, before the
            // named capture event is opened at the first frame boundary.
            if (Scheduled()) BeginRange(0);
            else if (script_.startOnLaunch) { BeginTrigger(); Step(); }
            if (!Scheduled() && script_.controlReady) Append(Log(), "GfxReconGui capture control ready (protocol 1)\n");
            return;
        }
        if (recording_) Step();
        else if (Scheduled() && range_ < static_cast<int>(Ranges().size())) BeginRange(range_);
    }
    // Drives the fake from its own thread, for callers that block (the scheduled wrapper).
    void StartAutonomous() {
        worker_ = std::thread([this] {
            while (!halt_) {
                try { Advance(); } catch (const std::exception&) { return; }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    }
    void HoldLibraries() {
        for (const auto* library : kLibraries) held_.emplace_back((Application() / library).u8string(), std::ios::binary);
    }
    void ReleaseLibraries() { held_.clear(); }
    // Starts a recording the session did not ask for, after it is armed.
    void StartUnrequested() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!recording_ && !Scheduled() && readyLogged_) BeginTrigger();
    }

    uint64_t Pid() const override { return 4242; }
    bool Running() const override { return !stopped_; }
    void Stop() override { stopped_ = true; }
    void SetCaptureEnabled(bool enabled) override {
        std::lock_guard<std::mutex> lock(mutex_);
        trigger_ = enabled;
        if (enabled && !recording_ && !Scheduled() && script_.recordOnTrigger && readyLogged_) BeginTrigger();
        // Resetting the event ends a manual recording at its next frame boundary.
        if (!enabled && recording_ && phase_ == 3 && script_.finishOnStop) phase_ = 2;
    }
    bool Triggered() const { return trigger_; }
    bool Recording() const { return recording_; }
    const ProcessRequest& Request() const { return request_; }

private:
    bool Scheduled() const { return !request_.environment.at("GFXRECON_CAPTURE_FRAMES").empty(); }
    std::vector<std::pair<uint64_t, uint64_t>> Ranges() const {
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        std::istringstream parts(request_.environment.at("GFXRECON_CAPTURE_FRAMES"));
        for (std::string range; std::getline(parts, range, ',');) {
            const auto dash = range.find('-');
            const auto first = std::stoull(range.substr(0, dash));
            ranges.push_back({first, dash == std::string::npos ? first : std::stoull(range.substr(dash + 1))});
        }
        return ranges;
    }
    fs::path Session() const { return fs::u8path(request_.environment.at("GFXRECON_LOG_FILE")).parent_path(); }
    fs::path Application() const { return fs::u8path(request_.executable).parent_path(); }
    fs::path Log() const { return fs::u8path(request_.environment.at("GFXRECON_LOG_FILE")); }
    fs::path EscapedFile() const { return Application() / "escaped.gfxr"; }
    fs::path CaptureFile() const {
        const auto base = fs::u8path(request_.environment.at("GFXRECON_CAPTURE_FILE"));
        const auto stem = base.stem().u8string(), extension = base.extension().u8string();
        // An escape reports and writes a path outside the session directory.
        if (script_.escapeSession) return EscapedFile();
        if (triggered_) return Session() / (stem + "_trim_trigger_" + std::to_string(first_) + extension);
        const auto [first, last] = Ranges()[static_cast<size_t>(range_ - 1)];
        return Session() / (first == last ? stem + "_frame_" + std::to_string(first) + extension :
            stem + "_frames_" + std::to_string(first) + "_through_" + std::to_string(last) + extension);
    }
    void BeginRange(int index) {
        const auto [first, last] = Ranges()[static_cast<size_t>(index)];
        range_ = index + 1;
        triggered_ = false;
        first_ = first;
        last_ = script_.wrongRangeEnd ? last + 1 : last;
        Start();
    }
    uint64_t BurstFrames() const {
        if (script_.burstFramesOverride >= 0) return static_cast<uint64_t>(script_.burstFramesOverride);
        const auto& value = request_.environment.at("GFXRECON_CAPTURE_TRIGGER_FRAMES");
        return value.empty() ? 0 : std::stoull(value);
    }
    void BeginTrigger() {
        triggered_ = true;
        first_ = 41 + 10 * static_cast<uint64_t>(bursts_++);
        const auto frames = BurstFrames();
        last_ = frames ? first_ + frames - 1 : first_;
        Start();
    }
    void Start() { recording_ = true; phase_ = 1; }
    void Step() {
        const auto file = CaptureFile();
        if (phase_ == 1) {
            Append(Log(), "Recording graphics API capture to " + file.u8string() + "\n");
            if (triggered_) Append(Log(), "GfxReconGui recording first frame " + std::to_string(first_) + "\n");
            if (script_.exitWhileRecording) { recording_ = false; stopped_ = true; return; }
            phase_ = script_.finish ? 2 : 3;
            return;
        }
        if (phase_ == 2) {
            if (!script_.noFrameReport) Append(Log(), "GfxReconGui recording ended before frame " + std::to_string(last_ + 1) + "\n");
            Write(file, script_.emptyCapture ? std::string{} : std::string(4096, 'g') + file.filename().u8string());
            Append(Log(), "Finished recording graphics API capture\n");
            recording_ = false;
            phase_ = 0;
            // The layer closes the application once the last range is captured.
            if (script_.exitAfterRecording && (!Scheduled() || range_ >= static_cast<int>(Ranges().size()))) stopped_ = true;
            return;
        }
        // phase 3: the recording stays open until the trigger is reset.
    }

    ProcessRequest request_;
    Script script_;
    std::mutex mutex_;
    std::vector<std::ifstream> held_;
    std::thread worker_;
    std::atomic_bool halt_{false}, stopped_{false}, recording_{false}, trigger_{false};
    bool readyLogged_ = false, triggered_ = false;
    int phase_ = 0, range_ = 0;
    uint64_t bursts_ = 0, first_ = 0, last_ = 0;
};

struct Forwarder final : D3D12Target {
    explicit Forwarder(std::shared_ptr<FakeApplication> fake) : fake_(std::move(fake)) {}
    uint64_t Pid() const override { return fake_->Pid(); }
    bool Running() const override { return fake_->Running(); }
    void Stop() override { fake_->Stop(); }
    void SetCaptureEnabled(bool enabled) override { fake_->SetCaptureEnabled(enabled); }
    std::shared_ptr<FakeApplication> fake_;
};

struct Fixture {
    fs::path root, sessions, session, libraries, application;
    std::shared_ptr<FakeApplication> fake;

    Fixture(const fs::path& base, const std::string& name)
        : root(base / name), sessions(root / "sessions"), session(sessions / "session-a"),
          libraries(root / "libraries"), application(root / "app") {
        fs::remove_all(root);
        fs::create_directories(session);
        fs::create_directories(libraries);
        fs::create_directories(application);
        for (const auto* library : kLibraries) Write(libraries / library, std::string("library-") + library);
        Write(application / "game.exe", "game");
        Write(application / "data.bin", "data");
    }
    ~Fixture() { std::error_code ignored; fs::remove_all(root, ignored); }

    D3D12SessionOptions Options(const FakeApplication::Script& script, bool autonomous = false) {
        D3D12SessionOptions options;
        options.directory = session;
        options.libraryDirectory = libraries;
        options.sessionsRoot = sessions;
        options.process.executable = (application / "game.exe").u8string();
        options.process.arguments = {"--rhi=d3d12", "a b"};
        options.process.workingDirectory = application.u8string();
        options.readyTimeout = std::chrono::milliseconds(400);
        options.captureTimeout = std::chrono::milliseconds(400);
        options.stopTimeout = std::chrono::milliseconds(300);
        options.closeGrace = std::chrono::milliseconds(300);
        options.restoreTimeout = std::chrono::milliseconds(200);
        options.launch = [this, script, autonomous](const ProcessRequest& request) -> std::unique_ptr<D3D12Target> {
            fake = std::make_shared<FakeApplication>(request, script);
            if (autonomous) fake->StartAutonomous();
            return std::make_unique<Forwarder>(fake);
        };
        return options;
    }
    std::vector<std::string> ApplicationNames() const { return Names(application); }
    std::vector<std::string> SessionNames() const { return Names(session); }
    // Polls the session and the fake application together until `done` holds.
    bool Run(D3D12CaptureSession& session, const std::function<bool(const D3D12SessionState&)>& done,
             std::chrono::milliseconds budget = std::chrono::milliseconds(3000)) {
        const auto until = std::chrono::steady_clock::now() + budget;
        for (;;) {
            if (fake) fake->Advance();
            session.Poll();
            const auto state = session.State();
            if (done(state)) return true;
            if (state.phase == D3D12Phase::Failed || state.phase == D3D12Phase::Ended) return false;
            if (std::chrono::steady_clock::now() >= until) return false;
        }
    }
};
} // namespace gfx::tests::d3d12fake
