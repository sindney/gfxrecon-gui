#pragma once
// A D3D12 capture session: stage the capture libraries beside the target
// executable, launch it with a GFXRECON_* environment confined to the child,
// record either a scheduled frame range or on-demand bursts, and publish a capture
// only after the capture library's log reports that recording finished.
#include "capture/d3d12_capture.h"
#include "platform/process.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gfx {
enum class D3D12SessionMode { Scheduled, OnDemand };
enum class D3D12Phase { Starting, Armed, Triggering, Recording, Ended, Failed };

// The launched application. The session drives it only through this interface so
// tests can substitute a fake process.
class D3D12Target {
public:
    virtual ~D3D12Target() = default;
    virtual uint64_t Pid() const = 0;
    virtual bool Running() const = 0;
    virtual void Stop() = 0;
    // The named capture event: set starts a burst, reset ends a manual recording.
    virtual void SetCaptureEnabled(bool enabled) = 0;
};
// Default launcher: a job-owned process with the session's named capture event.
// Throws on a host that cannot capture D3D12.
std::unique_ptr<D3D12Target> LaunchD3D12Target(const ProcessRequest& request);

struct D3D12SessionOptions {
    std::filesystem::path directory;        // session directory: journal, layer.log, game.log, captures/
    std::filesystem::path libraryDirectory; // the three capture libraries
    std::filesystem::path sessionsRoot;     // scanned for other sessions' journals
    ProcessRequest process;                 // executable, literal arguments, working directory
    D3D12SessionMode mode = D3D12SessionMode::OnDemand;
    std::string frames = "1-3";             // scheduled: frame range(s)
    uint32_t burstFrames = 3;               // on-demand frames per capture; 0: until stopped
    std::chrono::milliseconds readyTimeout{120000};   // launch until the layer is ready
    std::chrono::milliseconds captureTimeout{120000}; // per recording
    std::chrono::milliseconds stopTimeout{30000};     // stop request until the file is closed
    std::chrono::milliseconds closeGrace{5000};       // scheduled: finished until the app closes
    std::chrono::milliseconds restoreTimeout{5000};   // retry while a library is still held
    std::function<void(const std::string&)> progress;
    // Launches the application; tests substitute a fake process.
    std::function<std::unique_ptr<D3D12Target>(const ProcessRequest&)> launch;
};

struct D3D12RecordedCapture {
    std::filesystem::path path;
    uint64_t firstFrame = 0, lastFrame = 0;
    std::string sha256;
};

struct D3D12SessionState {
    D3D12Phase phase = D3D12Phase::Starting;
    std::string detail;
    bool running = false;
    uint64_t pid = 0;
    bool recording = false;
    // Recordings the capture library reported starting. A burst can start and finish
    // between two polls, so this count, not the transient flag, tells an owner that
    // a recording happened.
    uint64_t recordings = 0;
    std::vector<D3D12RecordedCapture> captures;
    bool directoryRestored = false;
    std::string pendingRestoration; // non-empty while the application directory still holds staged files
    std::filesystem::path layerLog;
    // %APPDATA%\GFXReconstruct\dx-runtimes: the capture libraries copy the real
    // runtime there on first use. It is outside the application directory and is
    // never cleaned up; the session only records whether this run created it.
    std::filesystem::path runtimeCache;
    bool runtimeCacheExistedBefore = false, runtimeCacheCreated = false;
};

// The controller surface of a session: what a JSONL controller loop needs. The
// session itself is behind it so that controller loops can be exercised with a
// fake process and a fake capture-library log.
class D3D12Session {
public:
    virtual ~D3D12Session() = default;
    virtual D3D12SessionState State() const = 0;
    virtual void Poll() = 0;
    virtual bool Capture() = 0;
    virtual void StopCapture() = 0;
    virtual D3D12RestoreResult End(bool closeApp) = 0;
};

// Poll-based and single-threaded: the owner calls Poll() from its own loop.
class D3D12CaptureSession final : public D3D12Session {
public:
    // Stages the libraries and launches the application. Throws D3D12StageError
    // (nothing placed) or std::runtime_error (launch failed; what was placed is removed).
    // A session that fails at runtime closes the application it launched, so that the
    // application directory can be restored.
    explicit D3D12CaptureSession(D3D12SessionOptions options);
    ~D3D12CaptureSession();
    D3D12CaptureSession(const D3D12CaptureSession&) = delete;
    D3D12CaptureSession& operator=(const D3D12CaptureSession&) = delete;
    D3D12SessionState State() const override { return state_; }
    // Advances the session. Runtime failures become Failed; Poll never throws.
    void Poll() override;
    // On-demand: requests one burst. False when the request cannot be accepted now.
    bool Capture() override;
    // On-demand manual recording: ends the current recording at a frame boundary.
    void StopCapture() override;
    // Ends the session, optionally closing the application, and restores the
    // application directory. A recording still in progress is given its stop timeout
    // to finish at a frame boundary and is published only if the capture library
    // reports it finished. Safe to call more than once.
    D3D12RestoreResult End(bool closeApp) override;
    const D3D12Stage& Stage() const { return stage_; }
private:
    struct Range { uint64_t first = 0, last = 0; };
    D3D12StageOptions StageOptions() const;
    void Set(D3D12Phase phase, const std::string& detail);
    void Fail(std::string reason);
    void Restore();
    void ReadLog();
    void HandleLine(const std::string& line);
    void Publish();

    D3D12SessionOptions options_;
    D3D12Stage stage_;
    std::unique_ptr<D3D12Target> target_;
    D3D12SessionState state_;
    std::vector<Range> ranges_;
    std::filesystem::path layerLog_;
    std::chrono::steady_clock::time_point deadline_{};
    uint64_t logOffset_ = 0;
    std::string partial_;
    std::string activeFile_;
    uint64_t firstFrame_ = 0, lastFrame_ = 0;
    bool firstReported_ = false, endReported_ = false;
    bool layerStarted_ = false, controlReady_ = false, recording_ = false, pendingCapture_ = false, stopRequested_ = false;
    bool closing_ = false, ended_ = false;
    bool runtimeCacheExisted_ = false;
    D3D12RestoreResult lastRestore_;
};

struct D3D12ScheduledResult {
    std::vector<D3D12RecordedCapture> captures;
    D3D12RestoreResult restore;
    std::string failure; // empty on success
};
// Blocking scheduled capture for callers that run on a worker: records the range,
// closes the application and restores the application directory.
D3D12ScheduledResult CaptureD3D12Scheduled(const D3D12SessionOptions& options, const std::atomic_bool* cancel = nullptr);
} // namespace gfx
