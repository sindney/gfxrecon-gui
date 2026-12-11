#include "cli/cli.h"

#include "capture/live_capture.h"
#include "core/artifacts.h"
#include "platform/process.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace gfx::cli {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
constexpr char kSessionSchema[] = "gfxrecon-desktop-session/1";
constexpr uintmax_t kHistoryLimit = 4ull * 1024 * 1024 * 1024;

struct DesktopTools {
    fs::path wrapper, injector, layer;
    Json capabilities;
};

DesktopTools InspectDesktop(const Context& context) {
    DesktopTools result;
    auto capability = [](bool supported) {
        return Json{{"supported", supported}, {"available", false},
                    {"code", supported ? "missing_tool" : "unsupported_platform"}};
    };
#ifdef _WIN32
    constexpr auto host = "windows";
    constexpr bool vk = true, gl = true;
    constexpr auto wrapper = "opengl32.dll";
#elif defined(__APPLE__)
    constexpr auto host = "macos";
    constexpr bool vk = false, gl = true;
    constexpr auto wrapper = "gfxrecon-cgltrace.dylib";
#else
    constexpr auto host = "other";
    constexpr bool vk = false, gl = false;
    constexpr auto wrapper = "";
#endif
    result.capabilities = {{"schema", kSessionSchema}, {"host", host}, {"apis", {
        {"opengl", capability(gl)}, {"vulkan", capability(vk)}}}};
    auto& opengl = result.capabilities["apis"]["opengl"];
    auto& vulkan = result.capabilities["apis"]["vulkan"];
    if (gl) {
        opengl["backend"] = "apitrace";
        try {
            const auto tool = FindExecutablePath(ToolPath(context, "apitrace"));
            if (tool.empty()) throw std::runtime_error("Configure the desktop apitrace executable.");
            const auto directory = fs::u8path(tool).parent_path();
            const auto override = ToolPath(context, "desktop_gl_wrapper");
            result.wrapper = override.empty() ? directory / "wrappers" / wrapper : fs::absolute(fs::u8path(override));
#ifdef _WIN32
            if (override.empty() && !fs::is_regular_file(result.wrapper))
                result.wrapper = directory.parent_path() / "lib/wrappers" / wrapper;
            result.injector = directory / "inject.exe";
            if (!fs::is_regular_file(result.injector) || !fs::is_regular_file(directory / "injectee_iat.dll"))
                throw std::runtime_error("Desktop OpenGL requires apitrace's Windows injector and injectee_iat.dll.");
#endif
            std::ifstream descriptor(fs::u8path(result.wrapper.u8string() + ".capabilities.json"));
            if (!descriptor || !fs::is_regular_file(result.wrapper))
                throw std::runtime_error("Build the Inspector desktop OpenGL wrapper and its capability descriptor.");
            const auto metadata = Json::parse(descriptor);
            if (metadata.value("desktop_gl_protocol", 0) != 1 ||
                metadata.value("binary_sha256", std::string{}) != CachedSha256File(result.wrapper, context.cancel))
                throw std::runtime_error("Desktop OpenGL wrapper protocol or SHA-256 mismatch.");
            opengl.update({{"available", true}, {"code", "available"}, {"wrapper", result.wrapper.u8string()},
                           {"startup_state", "apitrace_history"}, {"frame_replay", true}, {"draw_replay", true}});
        } catch (const std::exception& error) { opengl["reason"] = error.what(); }
    } else opengl["reason"] = "Desktop OpenGL sessions require Windows or macOS.";

    if (vk) {
        vulkan["backend"] = "gfxreconstruct";
        try {
            const auto path = ToolPath(context, "layer");
            if (path.empty()) throw std::runtime_error("Configure the Inspector Windows Vulkan capture layer.");
            result.layer = fs::absolute(fs::u8path(path));
            VerifyWindowsCaptureLayer(result.layer, true);
            vulkan.update({{"available", true}, {"code", "available"}, {"layer", result.layer.u8string()},
                           {"startup_state", "gfxreconstruct_snapshot"}, {"frame_replay", true}, {"draw_replay", true}});
        } catch (const std::exception& error) { vulkan["reason"] = error.what(); }
    } else vulkan["reason"] = "Desktop Vulkan sessions require Windows and the Inspector capture layer.";
    return result;
}

struct FrameRange {
    uint64_t first = 0, last = 0;
    Json ToJson() const { return {{"first", first}, {"last", last}, {"count", last - first + 1}}; }
};

struct RecordedCapture {
    fs::path path;
    FrameRange range;
};

class OpenGlSession {
public:
    OpenGlSession(ProcessRequest process, const DesktopTools& tools, const fs::path& directory)
        : directory_(directory), control_(directory / ".opengl") {
        fs::create_directory(control_);
        AtomicJson(control_ / "heartbeat", 1);
        process.environment["GFXRECON_DESKTOP_CAPTURE_DIR"] = control_.u8string();
#ifdef _WIN32
        process.arguments.insert(process.arguments.begin(), {"-D", tools.wrapper.u8string(), "--", process.executable});
        process.executable = tools.injector.u8string();
#elif defined(__APPLE__)
        process.environment["DYLD_INSERT_LIBRARIES"] = tools.wrapper.u8string();
#endif
        game_ = std::make_unique<GameProcess>(process);
    }

    void Poll() {
        if (fs::is_regular_file(control_ / "error")) {
            std::ifstream error(control_ / "error");
            std::string message;
            std::getline(error, message);
            throw std::runtime_error(message.empty() ? "OpenGL wrapper failed" : message);
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < nextHeartbeat_) return;
        nextHeartbeat_ = now + 1s;
        fs::last_write_time(control_ / "heartbeat", fs::file_time_type::clock::now());
        std::error_code error;
        const auto history = fs::file_size(control_ / "history.trace", error);
        if (!error && history > kHistoryLimit)
            throw std::runtime_error("OpenGL capture history exceeded 4 GiB.");
    }
    bool Ready() const { return fs::is_regular_file(control_ / "ready"); }
    bool Running() const { return game_->Running(); }
    uint64_t LauncherPid() const { return game_->Pid(); }
    void Trigger(uint64_t sequence, uint64_t frames) { AtomicJson(StatusFile(sequence, "request"), frames); }
    bool Recording(uint64_t sequence) const { return fs::is_regular_file(StatusFile(sequence, "recording")); }
    std::optional<RecordedCapture> Complete(uint64_t sequence, const std::string& id, uint64_t frames,
                                            const std::atomic_bool* cancel) {
        if (!fs::is_regular_file(StatusFile(sequence, "complete"))) return {};
        uint64_t firstCall = 0, lastCall = 0, bytes = 0;
        FrameRange range;
        std::ifstream started(StatusFile(sequence, "recording")), finished(StatusFile(sequence, "complete"));
        if (!(started >> range.first >> firstCall) || !(finished >> range.last >> lastCall >> bytes) ||
            !range.first || range.last < range.first || range.last - range.first + 1 != frames ||
            lastCall < firstCall || !bytes || bytes > kHistoryLimit)
            throw std::runtime_error("OpenGL wrapper reported an invalid frame range.");
        const auto captures = directory_ / "captures";
        fs::create_directories(captures);
        const auto staged = captures / (id + ".partial");
        if (!fs::create_directory(staged)) throw std::runtime_error("OpenGL capture destination already exists.");
        const auto trace = staged / "capture.trace";
        try {
            std::ifstream history(control_ / "history.trace", std::ios::binary);
            std::ofstream output(trace, std::ios::binary);
            std::vector<char> buffer(1024 * 1024);
            for (auto remaining = bytes; remaining;) {
                if (cancel && *cancel) throw std::runtime_error("OpenGL capture publication cancelled.");
                Poll();
                const auto size = static_cast<std::streamsize>(std::min<uint64_t>(remaining, buffer.size()));
                if (!history.read(buffer.data(), size) || !output.write(buffer.data(), size))
                    throw std::runtime_error("Cannot copy finalized OpenGL history.");
                remaining -= size;
            }
            output.close();
            if (!output) throw std::runtime_error("Cannot finalize OpenGL capture file.");
            const auto hash = Sha256File(trace, cancel);
            const auto assets = staged / "capture.trace.assets" / hash;
            fs::create_directories(assets);
            AtomicJson(assets / "manifest.json", {{"schema", kSessionSchema}, {"api", "opengl"},
                {"request_id", id}, {"frame_range", range.ToJson()},
                {"trace", {{"bytes", bytes}, {"sha256", hash}}},
                {"replay", {{"warmup_frames", range.first - 1}, {"window_frames", frames},
                            {"first_call", firstCall}, {"last_call", lastCall}}}});
        const auto destination = captures / ("capture-" + id);
            fs::rename(staged, destination);
            return RecordedCapture{destination / trace.filename(), range};
        } catch (...) {
            std::error_code ignored;
            fs::remove_all(staged, ignored);
            throw;
        }
    }

    void End(bool closeApp) {
        AtomicJson(control_ / "end", 1);
        if (closeApp) game_->Stop();
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (Running() && (closeApp || (Ready() && !fs::exists(control_ / "closed"))) &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(30ms);
#ifdef _WIN32
        if (!Running()) {
            const auto history = control_ / "history.trace";
            // Job termination can report zero active processes before Windows releases their file handles.
            const auto removeDeadline = std::chrono::steady_clock::now() + 2s;
            for (;;) {
                std::error_code error;
                fs::remove(history, error);
                if (!error) break;
                if (error.value() != ERROR_SHARING_VIOLATION || std::chrono::steady_clock::now() >= removeDeadline)
                    throw fs::filesystem_error("remove", history, error);
                std::this_thread::sleep_for(30ms);
            }
        }
#else
        if (!Running()) fs::remove(control_ / "history.trace");
#endif
    }

private:
    fs::path StatusFile(uint64_t sequence, const char* type) const {
        return control_ / (std::to_string(sequence) + "." + type);
    }
    fs::path directory_, control_;
    std::unique_ptr<GameProcess> game_;
    std::chrono::steady_clock::time_point nextHeartbeat_{};
};

bool ValidRequestId(const std::string& id) {
    // The prefix also avoids Windows filenames reserved for devices.
    return !id.empty() && id.size() <= 64 && id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") == std::string::npos;
}

int DesktopSession(Context& context, const Args& args, const EventSink& sink) {
    const auto api = args.Get("api");
    fs::path directory;
    const bool closeApp = args.Has("close-app");
    std::unique_ptr<OpenGlSession> gl;
    std::unique_ptr<LiveCaptureSession> vk;
    std::string requestId, reason = "stopped";
    uint64_t sequence = 0;
    int status = kOk;
    auto emit = [&](const char* event, Json fields) {
        fields.update({{"schema", kSessionSchema}, {"event", event}, {"api", api}});
        if (!directory.empty()) fields["session"] = directory.u8string();
        sink(fields);
    };
    const auto running = [&] {
        return gl ? gl->Running() : vk && vk->State().gameRunning;
    };
    const auto cancelled = [&] { return context.cancel && *context.cancel; };
    const auto failed = [&](const std::string& id, const std::string& code, const std::string& detail) {
        emit("capture_failed", {{"status", "failed"}, {"request_id", id.empty() ? Json(nullptr) : Json(id)},
                                {"error", {{"code", code}, {"message", detail}}}});
    };
    try {
        if (api != "opengl" && api != "vulkan") throw Usage("--api must be opengl or vulkan");
        const auto frames = args.Number("frames", 3);
        if (!frames || frames > 1000000) throw Usage("--frames must be between 1 and 1000000");
        const auto tools = InspectDesktop(context);
        const auto& capability = tools.capabilities.at("apis").at(api);
        if (!capability.at("available").get<bool>())
            throw CliError(kMissingTool, capability.at("code"), capability.at("reason"));
        ProcessRequest process;
        const auto executable = api == "opengl" ? ResolveOpenGlApplication(fs::u8path(args.Get("exe"))) :
            fs::absolute(fs::u8path(args.Get("exe")));
        if (!fs::is_regular_file(executable)) throw std::runtime_error("Application executable does not exist: " + executable.u8string());
        const auto cwd = args.Has("cwd") ? fs::absolute(fs::u8path(args.Get("cwd"))) : executable.parent_path();
        if (!fs::is_directory(cwd)) throw std::runtime_error("Working directory does not exist: " + cwd.u8string());
        process.executable = executable.u8string();
        process.workingDirectory = cwd.u8string();
        process.arguments = args.Has("arg") ? args.All("arg") : SplitProcessArguments(args.Get("args"));
        if (args.Has("arg") && args.Has("args")) throw Usage("Choose --arg or --args");

        if (args.Has("out")) {
            const auto path = fs::absolute(fs::u8path(args.Get("out"))).lexically_normal();
            if (!fs::create_directories(path)) throw Usage("--out must name a new session directory");
            directory = path;
        } else directory = context.NewSession("desktop");
        const auto inbox = directory / "requests";
        const auto received = directory / ".received";
        const auto stop = directory / "stop";
        fs::create_directory(inbox);
        fs::create_directory(received);
        process.stdoutFile = directory / "game.log";
        const auto timeout = context.timeout.count() ? context.timeout : 120s;
        if (api == "opengl") {
            gl = std::make_unique<OpenGlSession>(process, tools, directory);
        } else {
            LiveCaptureOptions options;
            options.desktopController = true;
            options.frames = static_cast<uint32_t>(frames);
            options.layerDirectory = tools.layer.u8string();
            options.process = process;
            options.capture.output = directory;
            options.capture.timeout = timeout;
            vk = std::make_unique<LiveCaptureSession>(std::move(options));
        }

        auto checkBackend = [&] {
            if (gl) gl->Poll();
            if (vk && vk->State().phase == LivePhase::Failed) throw std::runtime_error(vk->State().detail);
        };
        auto tick = [] { std::this_thread::sleep_for(40ms); };
        auto deadline = std::chrono::steady_clock::now() + timeout;
        bool ready = false;
        while (!cancelled() && !fs::exists(stop)) {
            checkBackend();
            const auto state = vk ? vk->State() : LiveCaptureState{};
            ready = gl ? gl->Ready() : state.phase == LivePhase::Armed;
            if (ready) break;
            if ((gl && !gl->Running()) || state.phase == LivePhase::Ended)
                throw std::runtime_error("Application exited before the capture backend became ready. See game.log.");
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("Timed out waiting for frame presentation. See game.log and any layer.log.");
            tick();
        }
        if (ready && running() && !cancelled() && !fs::exists(stop))
            emit("armed", {{"status", "ready"}, {"requests", inbox.u8string()}, {"stop_file", stop.u8string()},
                           {"frames_per_capture", frames}, {"launcher_pid", gl ? gl->LauncherPid() : vk->State().launcherPid}});
        size_t captureCount = 0;
        size_t receiptCount = 0;
        bool recording = false;
        std::set<std::string> used;
        while (ready && !cancelled()) {
            checkBackend();
            auto state = vk ? vk->State() : LiveCaptureState{};
            if (!requestId.empty()) {
                const bool completed = vk && state.captures.size() > captureCount;
                if (!recording && ((gl && gl->Recording(sequence)) || completed ||
                                   state.phase == LivePhase::Recording || state.phase == LivePhase::Retrieving)) {
                    recording = true;
                    emit("recording", {{"status", "recording"}, {"request_id", requestId}, {"frames", frames}});
                }
                std::optional<RecordedCapture> artifact;
                if (gl) artifact = gl->Complete(sequence, requestId, frames, context.cancel);
                if (completed) {
                    ++captureCount;
                    artifact = RecordedCapture{state.captures.back(), {state.firstFrame, state.lastFrame}};
                }
                if (artifact) {
                    const auto range = artifact->range;
                    if (!range.first || range.last < range.first || range.last - range.first + 1 != frames)
                        throw std::runtime_error("Capture finished with an unexpected number of frames.");
                    emit("capture_complete", {{"status", "complete"}, {"request_id", requestId},
                         {"capture_path", artifact->path.u8string()}, {"frame_range", range.ToJson()}});
                    requestId.clear();
                } else if (std::chrono::steady_clock::now() >= deadline) {
                    throw std::runtime_error("Timed out waiting for the requested frames.");
                }
            }
            if (!running()) {
                reason = "application_exited";
                if (!requestId.empty()) throw std::runtime_error("Application exited during capture.");
                break;
            }
            if (requestId.empty()) {
                if (fs::exists(stop)) break;
                if (vk && (state.phase != LivePhase::Armed || state.commandPending)) {
                    tick();
                    continue;
                }
                std::vector<fs::path> queued;
                for (const auto& entry : fs::directory_iterator(inbox))
                    if (entry.path().extension() == ".json") queued.push_back(entry.path());
                if (!queued.empty()) {
                    std::sort(queued.begin(), queued.end());
                    const auto& file = queued.front();
                    const auto id = file.stem().u8string();
                    const auto claimed = received / ("request-" + std::to_string(++receiptCount) + ".json");
                    fs::rename(file, claimed);
                    try {
                        if (!ValidRequestId(id)) throw Usage("Request IDs must use 1 to 64 lowercase ASCII letters, digits, hyphens or underscores.");
                        if (!used.insert(id).second) throw CliError(kUsage, "duplicate_request_id", "Request ID was already used.");
                        if (fs::symlink_status(claimed).type() != fs::file_type::regular || fs::file_size(claimed) > 4096)
                            throw Usage("Request must be a regular JSON file up to 4096 bytes.");
                        std::ifstream input(claimed);
                        const auto body = Json::parse(input);
                        if (!body.is_object() || !body.empty()) throw Usage("Request body must be an empty JSON object.");
                        requestId = id;
                    } catch (...) {
                        const auto error = ErrorJson(std::current_exception()).second;
                        failed(id, error.at("code"), error.at("message"));
                    }
                    if (!requestId.empty()) {
                        ++sequence;
                        recording = false;
                        deadline = std::chrono::steady_clock::now() + timeout;
                        if (gl) gl->Trigger(sequence, frames); else vk->Capture();
                    }
                }
            }
            tick();
        }
        if (cancelled()) throw CliError(kCancelled, "cancelled", "Desktop capture controller cancelled.");
    } catch (...) {
        auto error = ErrorJson(std::current_exception());
        status = error.first;
        if (reason != "application_exited") reason = cancelled() ? "cancelled" : "failed";
        failed(requestId, error.second.at("code"), error.second.at("message"));
    }
    try {
        if (gl) gl->End(closeApp);
        if (vk) {
            vk->End(closeApp);
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (vk->State().endingSession && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(40ms);
        }
    } catch (const std::exception& error) {
        failed({}, "session_cleanup_failed", error.what());
        if (status == kOk) status = kFailed;
    }
    emit("session_ended", {{"status", status == kOk ? "complete" : "failed"}, {"reason", reason},
                           {"game_running", running()}, {"close_app", closeApp}});
    return status;
}
} // namespace

Json DesktopCapabilities(const Context& context) { return InspectDesktop(context).capabilities; }

void RegisterDesktopCommands() {
    Register({"doctor", "desktop", "Check whether this host and its tools support desktop capture sessions", {}, {},
        [](Context& context, const Args&) { return DesktopCapabilities(context); }});
    Register({"capture", "desktop", "Launch a desktop capture session and stream JSON lines until stopped", {},
        {{"api", "API", "opengl or vulkan", false, true},
         {"exe", "FILE", "Application executable or macOS .app bundle", false, true},
         {"cwd", "DIR", "Working directory (defaults to the executable directory)"},
         {"arg", "ARG", "Pass one literal application argument", true},
         {"args", "TEXT", "Application arguments, split using command-line quoting"},
         {"out", "DIR", "New directory for the session, requests and captures"},
         {"frames", "N", "Frames per request", false, false, "3"},
         {"close-app", "", "Close the launched application when the controller ends"}}, {}, DesktopSession});
}
} // namespace gfx::cli
