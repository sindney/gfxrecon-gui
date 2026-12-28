#pragma once

#include <atomic>
#include <cstdint>
#include <chrono>
#include <map>
#include <string>
#include <vector>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>

namespace gfx {
struct ProcessRequest {
    std::string executable;
    std::vector<std::string> arguments;
    std::string workingDirectory;
    std::map<std::string, std::string> environment;
    std::chrono::milliseconds timeout{120000};
    size_t outputLimit = 8 * 1024 * 1024;
    std::filesystem::path stdinFile;
    std::filesystem::path stdoutFile;
    // Explicit Windows daemon policy: the requested client remains owned and
    // cancellable, but its child services may outlive the client/job. Ordinary
    // compiler/replay/test requests retain whole-tree cleanup by default.
    bool allowChildServices = false;
    bool capturePulse = false; // Windows GameProcess: use an auto-reset event for bounded triggers.
    // Optional progress callback for bounded lines from the captured output pipe.
    // It may run on the pipe reader thread and completes before RunProcess returns.
    std::function<void(std::string_view)> onOutputLine;
    // Stop a worker if any staged artifact crosses its byte budget.
    std::map<std::filesystem::path, uintmax_t> stagedFileLimits;
    // For an owned binary stream: stdout is not retained and stderr is not merged into it.
    // The callback runs during pipe draining; it must not throw or block.
    std::function<void(std::string_view)> onStdoutBytes;
    // A streaming helper can watch stdin for EOF and clean up its own resources before kill.
    // When enabled, stdinFile must be empty. Cancellation first closes the owned writer.
    std::chrono::milliseconds stdinCloseGrace{0};
};
struct ProcessResult {
    int exitCode = -1;
    std::string output;
    bool cancelled = false;
    bool timedOut = false;
    bool outputTruncated = false;
    bool fileLimitExceeded = false;
    bool Success() const { return exitCode == 0 && !cancelled && !timedOut && !fileLimitExceeded; }
};
// Throws on launch/setup failure. Never invokes a command shell.
ProcessResult RunProcess(const ProcessRequest& request, const std::atomic_bool* cancel = nullptr);
std::string FindExecutablePath(const std::string& name);
std::vector<std::string> NativeArguments();
std::vector<std::string> SplitProcessArguments(const std::string& arguments);
// A launched game outlives its capture session. Stop is always explicit.
class GameProcess {
public:
    explicit GameProcess(const ProcessRequest& request);
    ~GameProcess();
    uint64_t Pid() const;
    bool Running() const;
    void Stop();
    void SetCaptureEnabled(bool enabled);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace gfx
