#include "cli/cli.h"
#include "capture/gles_capture.h"
#include "shaders/gles_source_cache.h"
#include "capture/live_capture.h"
#include "replay/gles_replay.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "platform/device_lock.h"
#include <climits>
#include <fstream>
#include <map>

namespace gfx::cli {
namespace {
CliError GlesError(int exitCode, const std::string& code, const std::string& message, Json detail = {}) {
    return CliError(exitCode, code, message, std::move(detail));
}
[[noreturn]] void MapGlesFailure(const std::exception& error, const std::filesystem::path& diagnostics, bool cancelled) {
    std::string text = error.what();
    const auto colon = text.find(':');
    const auto code = colon == std::string::npos ? "failed" : text.substr(0, colon);
    if (colon != std::string::npos && text.size() >= colon + 2) text = text.substr(colon + 2);
    static const std::map<std::string, std::pair<int, std::string>> codes{
        {"usage", {kUsage, "usage"}}, {"human_action", {kHumanAction, "authorize_device"}},
        {"missing_capability", {kMissingTool, "missing_capability"}},
        {"unsupported_capability", {kMissingTool, "unsupported_capability"}},
        {"jdwp_unavailable", {kFailed, "jdwp_unavailable"}},
        {"native_initialization_failed", {kFailed, "native_initialization_failed"}},
        {"trace_incomplete", {kFailed, "trace_incomplete"}},
        {"invalid_manifest", {kFailed, "invalid_manifest"}},
        {"validator_failed", {kFailed, "validator_failed"}},
        {"transfer_interrupted", {kFailed, "transfer_interrupted"}},
        {"device_busy", {kFailed, "device_busy"}},
        {"device_disconnected", {kFailed, "device_disconnected"}},
        {"cancelled", {kCancelled, "cancelled"}}, {"timeout", {kCancelled, "timeout"}},
        {"restore_conflict", {kHumanAction, "restore_conflict"}},
        {"no_session", {kFailed, "no_session"}}, {"wrong_device", {kFailed, "wrong_device"}},
        {"app_not_running", {kFailed, "app_not_running"}}, {"agent_unresponsive", {kFailed, "agent_unresponsive"}},
        {"capture_busy", {kFailed, "capture_busy"}}, {"invalid_request", {kUsage, "invalid_request"}},
    };
    const auto found = codes.find(code);
    Json detail{{"diagnostics", diagnostics.u8string()}, {"reason", error.what()}};
    if (cancelled) throw GlesError(kCancelled, "cancelled", "Android GLES capture cancelled", detail);
    if (found != codes.end()) throw GlesError(found->second.first, found->second.second, text, detail);
    throw GlesError(kFailed, "failed", error.what(), detail);
}
AdbConnection SelectGlesDevice(Context& context) {
    const auto adb = ToolPath(context, "adb");
    if (adb.empty()) throw GlesError(kMissingTool, "missing_tool", "Configure ADB for Android GLES capture");
    const auto devices = QueryAndroidDevices(adb, context.cancel);
    for (const auto& device : devices)
        if ((context.serial.empty() || device.serial == context.serial) && device.state == "unauthorized")
            throw GlesError(kHumanAction, "authorize_device", "Authorize USB debugging on " + device.serial, {{"serial", device.serial}});
    try { return {adb, SelectReplayTarget(ReplayMode::Android, true, context.serial, devices).serial, context.cancel}; }
    catch (const std::exception& error) { throw GlesError(kFailed, "no_device", error.what()); }
}
// Capture is enabled only for a released build with a checksum-verified agent and the pinned validator.
bool GlesReady(const GlesValidatorInfo& validator, const Json& agent) {
    return kGlesReleased && validator.available && agent.is_object() && !agent.contains("error") && agent.contains("binary_sha256");
}
Json DoctorGles(Context& context, const Args& args) {
    const auto operation = args.Get("operation");
    const bool stateOperation=operation=="pipeline_inspection"||operation=="shader_inspection"||operation=="shader_edit"||operation=="mesh_inspection"||operation=="texture_subresource_selection"||operation=="subdraw_selection"||operation=="draw_diagnostics"||operation=="checkpoint_audit"||operation=="application_shader_sources";
    const bool replayOperation = operation == "frame_replay" || operation == "draw_replay" || operation == "image_readback"||operation=="program_preparation"||operation=="resident_state_replay"||stateOperation;
    if (!operation.empty() && !replayOperation && operation != "capture" && operation != "trace_validation" && operation != "offline_inspection" && operation != "gui_integration")
        throw GlesError(kMissingTool, "unsupported_capability", "Android GLES " + operation + " is unsupported",
            {{"operation", operation}, {"supported_operations", Json::array({"capture", "trace_validation", "offline_inspection"})}});
    const auto validator = InspectGlesValidator(context.tools, context.cancel);
    Json agent = Json::object();
    const auto path = ToolPath(context, "gles_agent");
    if (!path.empty()) {
        try { agent = ReadGlesAgentCapability(std::filesystem::u8path(path), context.cancel); }
        catch (const std::exception& error) { agent = {{"error", error.what()}}; }
    }
    const bool captureReady = GlesReady(validator, agent);
    if (operation == "capture" && !captureReady)
        throw GlesError(kMissingTool, "missing_capability", "Configure the verified Android GLES agent and pinned apitrace validator",
                        {{"agent", agent}, {"validator_available", validator.available}});
    if ((operation == "trace_validation" || operation == "offline_inspection" || operation == "gui_integration") &&
        !validator.available)
        throw GlesError(kMissingTool, "missing_capability", "Configure the pinned apitrace validator for GLES trace inspection");
    Json runner{{"path", ToolPath(context, "gles_retrace")}, {"available", false}, {"requires_initial_state", true}};
    try {
        const auto binary = std::filesystem::u8path(ToolPath(context, "gles_retrace"));
        std::ifstream in(std::filesystem::u8path(binary.u8string() + ".capabilities.json")); const auto metadata = Json::parse(in);
        runner["inspection_protocol"]=metadata.value("inspection_protocol",0);
        for(const auto* name:{"state_protocol","source_edit_protocol","program_sources_protocol","program_cache_protocol","state_cache_protocol","postvs_protocol","image_view_protocol","subdraw_protocol","stage_probe_protocol","diagnostic_protocol","checkpoint_audit_protocol"})runner[name]=metadata.value(name,0);
        runner["available"] = metadata.value("schema", 0) == 1 && metadata.value("platform", "") == "owned-android-egl-pbuffer" &&
            metadata.value("abi", "") == "arm64-v8a" && metadata.value("binary_sha256", "") == Sha256File(binary, context.cancel);
    } catch (const std::exception& error) { runner["detail"] = error.what(); }
    if (replayOperation && !runner.at("available").get<bool>())
        throw GlesError(kMissingTool, "missing_tool", "Configure the checksum-verified owned Android gles_retrace runner", {{"runner", runner}});
    if(operation=="image_readback"&&runner.value("inspection_protocol",0)!=1)
        throw GlesError(kMissingTool,"missing_capability","Build the current owned GLES runner for image attachment readback",{{"runner",runner}});
    if(stateOperation&&runner.value("state_protocol",0)!=1)
        throw GlesError(kMissingTool,"missing_capability","Build the current owned GLES runner for selected-call state inspection",{{"runner",runner}});
    if(operation=="application_shader_sources"&&runner.value("program_sources_protocol",0)!=1)throw GlesError(kMissingTool,"missing_capability","Configure the current owned GLES backend for application source associations",{{"runner",runner}});
    if(operation=="program_preparation"&&runner.value("program_cache_protocol",0)!=1)throw GlesError(kMissingTool,"missing_capability","Build the program-cache-capable owned GLES runner",{{"runner",runner}});
    if(operation=="resident_state_replay"&&(runner.value("state_cache_protocol",0)!=1||runner.value("program_cache_protocol",0)!=1))
        throw GlesError(kMissingTool,"missing_capability","Build the owned GLES runner with resident state and program cache support",{{"runner",runner}});
    if(operation=="shader_edit"&&runner.value("source_edit_protocol",0)!=1)
        throw GlesError(kMissingTool,"missing_capability","Build the current owned GLES runner for native source editing",{{"runner",runner}});
    if(operation=="texture_subresource_selection"&&runner.value("image_view_protocol",0)!=1)
        throw GlesError(kMissingTool,"missing_capability","Build the current owned GLES runner for real texture subresources",{{"runner",runner}});
    if(operation=="subdraw_selection"&&runner.value("subdraw_protocol",0)!=1)
        throw GlesError(kMissingTool,"missing_capability","Build the current owned GLES runner for actual subdraw selection",{{"runner",runner}});
    if(operation=="draw_diagnostics"&&runner.value("diagnostic_protocol",0)!=1)
        throw GlesError(kMissingTool,"missing_capability","Build the current owned GLES runner for source-backed draw diagnostics",{{"runner",runner}});
    if(operation=="checkpoint_audit"&&runner.value("checkpoint_audit_protocol",0)!=1)
        throw GlesError(kMissingTool,"missing_capability","Build the current owned GLES runner for a non-restorable boundary inventory",{{"runner",runner}});
    return {{"backend", kGlesBackend}, {"api", kGlesApi}, {"capabilities", GlesCapabilities(validator, agent, captureReady)}, {"android_replay", runner},
            {"agent", agent}, {"validator", {{"path", validator.path}, {"version", validator.version}, {"available", validator.available}}}};
}
struct GlesSetup {
    GlesCaptureOptions options;
    GlesValidatorInfo validator;
    Json capability;
    AdbConnection device;
};
GlesSetup SetupGles(Context& context, const Args& args) {
    GlesCaptureOptions options;
    options.output = args.Has("out") ? std::filesystem::absolute(std::filesystem::u8path(args.Get("out"))) : context.NewSession("gles");
    options.package = args.Get("package"); options.activity = args.Get("activity"); options.launchHook = args.Get("launch-hook");
    options.arguments = args.Get("args"); options.frames = args.Number("frames", 30); options.durationMs = args.Number("duration-ms", 0);
    options.byteLimit = args.Number("max-bytes", 0); options.flushMs = static_cast<uint32_t>(args.Number("flush-ms", 250));
    options.fullHistory = args.Has("full-history");
    options.retainShaderSources = !args.Has("allow-program-binaries");
    options.historyMaxBytes = args.Number("history-max-bytes", 536870912);
    options.historyDurationMs = args.Number("history-duration-ms", 180000);
    options.timeout = context.timeout.count() ? context.timeout : std::chrono::seconds(180);
    options.progress = [&](const std::string& text) { context.Progress(text); };
    if (options.package.empty()) throw Usage("--package is required");
    const auto validator = InspectGlesValidator(context.tools, context.cancel);
    const auto agentPath = ToolPath(context, "gles_agent");
    Json capability = Json::object();
    if (!agentPath.empty()) {
        try { capability = ReadGlesAgentCapability(std::filesystem::u8path(agentPath), context.cancel); }
        catch (const std::exception& error) { capability = {{"error", error.what()}}; }
    }
    const bool ready = GlesReady(validator, capability);
    if (!ready)
        throw GlesError(kMissingTool, "missing_capability", "Android GLES capture needs a verified ARM64 agent (tools.gles_agent) and the pinned apitrace 14.0 validator (tools.apitrace); run 'doctor gles' for details",
            {{"backend", kGlesBackend}, {"capabilities", GlesCapabilities(validator, capability, false)}});
    options.enabled = true;
    // Diagnostic escape hatch for agent bring-up on new games/devices; not part of the supported interface.
    if (const char* extra = std::getenv("GFXRECON_GLES_AGENT_OPTIONS"); extra && *extra) {
        try { options.agentOptions = Json::parse(extra); }
        catch (const std::exception&) { throw Usage("GFXRECON_GLES_AGENT_OPTIONS must be a JSON object"); }
    }
    // The job ID is chosen here so failures can name the retained diagnostics even when the backend throws.
    options.jobId = Sha256Text(options.output.u8string() + options.package + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())).substr(0, 16);
    auto device = SelectGlesDevice(context);
    options.serial = device.serial;
    options.agent = std::filesystem::u8path(agentPath);
    options.validator = std::filesystem::u8path(validator.path);
    return {std::move(options), validator, std::move(capability), std::move(device)};
}
Json CaptureAndroidGles(Context& context, const Args& args) {
    auto setup = SetupGles(context, args);
    if (setup.options.fullHistory) throw Usage("--full-history is only valid with 'capture android-gles start'");
    GlesCaptureResult captured;
    const auto diagnostics = setup.options.output / ("job-" + setup.options.jobId) / "diagnostics.log";
    try { captured = CaptureAndroidGles(setup.device, setup.options); }
    catch (const DeviceBusy& error) { throw GlesError(kFailed, "device_busy", error.what(), {{"serial", setup.device.serial}}); }
    catch (const std::exception& error) { MapGlesFailure(error, diagnostics, context.cancel && context.cancel->load()); }
    return {{"backend", kGlesBackend}, {"api", kGlesApi}, {"job_id", captured.jobId}, {"serial", setup.options.serial},
        {"package", setup.options.package}, {"trace", captured.trace.u8string()}, {"manifest", captured.manifest.u8string()},
        {"complete", captured.complete.u8string()}, {"diagnostics", captured.diagnostics.u8string()},
        {"sha256", captured.sha256}, {"bytes", captured.bytes}, {"call_count", captured.calls}, {"frame_count", captured.frames},
        {"window_frames", captured.manifestJson.at("replay").value("window_frames", captured.frames)},
        {"warmup_frames", captured.manifestJson.at("replay").value("warmup_frames", uint64_t{0})},
        {"complete_record", captured.completeRecord}, {"device_state_restored", captured.restored},
        {"capabilities", GlesCapabilities(setup.validator, setup.capability, true)}};
}
// ---- On-demand session: start (launch + idle agent), trigger (bounded recording), stop (release) ----
Json StartGles(Context& context, const Args& args) {
    if (args.Has("frames") || args.Has("duration-ms") || args.Has("max-bytes"))
        throw Usage("Capture bounds belong to 'capture android-gles trigger'; 'start' only launches the game with an idle agent");
    auto setup = SetupGles(context, args);
    const auto diagnostics = setup.options.output / ("job-" + setup.options.jobId) / "diagnostics.log";
    GlesSessionResult session;
    try { session = StartAndroidGles(setup.device, setup.options); }
    catch (const DeviceBusy& error) { throw GlesError(kFailed, "device_busy", error.what(), {{"serial", setup.device.serial}}); }
    catch (const std::exception& error) { MapGlesFailure(error, diagnostics, context.cancel && context.cancel->load()); }
    return {{"backend", kGlesBackend}, {"api", kGlesApi}, {"state", "idle"}, {"job_id", session.jobId}, {"serial", session.serial},
        {"package", session.package}, {"pid", session.pid}, {"session", session.directory.u8string()},
        {"journal", session.journal.u8string()}, {"diagnostics", session.diagnostics.u8string()},
        {"next", "capture android-gles trigger --session " + session.directory.u8string() + " --frames N"}};
}
// Opens the session's journal for trigger/stop; the device is the one the session was started on.
struct OpenSession { std::filesystem::path journal; AdbConnection device; };
OpenSession OpenGlesSession(Context& context, const Args& args) {
    if (!args.Has("session")) throw Usage("--session is required (the 'session' directory printed by 'capture android-gles start')");
    auto path = std::filesystem::absolute(std::filesystem::u8path(args.Get("session")));
    if (std::filesystem::is_directory(path)) path /= "device-journal.json";
    if (!std::filesystem::is_regular_file(path))
        throw GlesError(kFailed, "no_session", "No GLES session journal at " + path.u8string(), {{"session", args.Get("session")}});
    Json journal;
    try { std::ifstream input(path); journal = Json::parse(input); }
    catch (const std::exception& error) { throw GlesError(kFailed, "invalid_json", std::string("Unreadable GLES journal: ") + error.what()); }
    if (journal.value("schema", 0) != kGlesJournalSchema || !journal.contains("package") || journal.value("serial", std::string{}).empty())
        throw GlesError(kFailed, "invalid_json", "Not a GLES session journal", {{"journal", path.u8string()}});
    const auto adb = ToolPath(context, "adb");
    if (adb.empty()) throw GlesError(kMissingTool, "missing_tool", "Configure ADB for Android GLES capture");
    return {path, AdbConnection{adb, journal.at("serial").get<std::string>(), context.cancel}};
}
Json TriggerGles(Context& context, const Args& args) {
    const auto open = OpenGlesSession(context, args);
    const auto validator = InspectGlesValidator(context.tools, context.cancel);
    if (!validator.available) throw GlesError(kMissingTool, "missing_capability", "The pinned apitrace 14.0 validator is required; run 'doctor gles'");
    GlesTriggerOptions options;
    options.session = open.journal; options.validator = std::filesystem::u8path(validator.path);
    options.frames = args.Number("frames", 10); options.durationMs = args.Number("duration-ms", 0);
    options.byteLimit = args.Number("max-bytes", 0);
    options.retainDeviceFiles = args.Has("retain-device-files");
    if (context.timeout.count()) options.timeout = context.timeout;
    options.progress = [&](const std::string& text) { context.Progress(text); };
    GlesCaptureResult captured;
    try { captured = TriggerAndroidGles(open.device, options); }
    catch (const DeviceBusy& error) { throw GlesError(kFailed, "device_busy", error.what(), {{"serial", open.device.serial}}); }
    catch (const std::exception& error) { MapGlesFailure(error, open.journal.parent_path() / "diagnostics.log", context.cancel && context.cancel->load()); }
    Json journal;
    { std::ifstream input(open.journal); journal = Json::parse(input); }
    return {{"backend", kGlesBackend}, {"api", kGlesApi}, {"job_id", captured.jobId}, {"serial", open.device.serial},
        {"package", journal.value("package", "")}, {"trace", captured.trace.u8string()}, {"manifest", captured.manifest.u8string()},
        {"complete", captured.complete.u8string()}, {"diagnostics", captured.diagnostics.u8string()},
        {"sha256", captured.sha256}, {"bytes", captured.bytes}, {"call_count", captured.calls}, {"frame_count", captured.frames},
        {"complete_record", captured.completeRecord}, {"session", open.journal.parent_path().u8string()},
        {"window_frames", captured.manifestJson.at("replay").value("window_frames", captured.frames)},
        {"warmup_frames", captured.manifestJson.at("replay").value("warmup_frames", uint64_t{0})},
        {"captures_in_session", journal.value("captures", Json::array()).size()}};
}
Json StopGles(Context& context, const Args& args) {
    const auto open = OpenGlesSession(context, args);
    try {
        const auto restored = StopAndroidGles(open.device, open.journal, [&](const std::string& text) { context.Progress(text); });
        return {{"journal", open.journal.u8string()}, {"serial", open.device.serial}, {"restored", restored.value("restored", false)}, {"detail", restored}};
    }
    catch (const DeviceBusy& error) { throw GlesError(kFailed, "device_busy", error.what(), {{"serial", open.device.serial}}); }
    catch (const AndroidRestoreConflict& conflict) {
        throw GlesError(kHumanAction, "restore_conflict", conflict.what(),
            {{"human_action", "resolve_restore_conflict"}, {"serial", open.device.serial}, {"journal", open.journal.u8string()}, {"conflicts", conflict.conflicts}});
    }
    catch (const std::exception& error) { MapGlesFailure(error, open.journal.parent_path() / "diagnostics.log", context.cancel && context.cancel->load()); }
}
Json AndroidGlesCommand(Context& context, const Args& args) {
    const auto action = args.positional.empty() ? std::string{} : args.positional.front();
    if (action.empty()) return CaptureAndroidGles(context, args);
    if(action=="sources"){
        auto setup=SetupGles(context,args);if(!args.Has("program-cache"))throw Usage("--program-cache is required for source collection");
        return CollectAndroidGlesProgramCache(setup.device,setup.options,args.Get("program-cache"),args.Get("shader-database"));
    }
    if (action == "start") return StartGles(context, args);
    if (action == "trigger") return TriggerGles(context, args);
    if (action == "stop") return StopGles(context, args);
    throw Usage("Unknown action '" + action + "'; expected start, trigger, stop or sources (omit for a launch-time capture)");
}
// Restores owned state from a GLES job journal, e.g. after the CLI was killed or the device was unplugged.
// Unlike capture, this is safe to expose while the capture capability is still gated: it only releases
// state this backend itself created and refuses to overwrite anything it does not own.
Json RestoreGles(Context& context, const Args& args) {
    auto path = std::filesystem::absolute(std::filesystem::u8path(args.Get("session")));
    if (std::filesystem::is_directory(path)) path /= "device-journal.json";
    if (!std::filesystem::is_regular_file(path))
        throw GlesError(kFailed, "session_not_found", "No device-journal.json at " + path.u8string(), {{"session", args.Get("session")}});
    Json journal;
    try { std::ifstream input(path); journal = Json::parse(input); }
    catch (const std::exception& error) { throw GlesError(kFailed, "invalid_json", std::string("Unreadable GLES journal: ") + error.what()); }
    if (journal.value("schema", 0) != kGlesJournalSchema || !journal.contains("package"))
        throw GlesError(kFailed, "invalid_json", "Not a GLES capture journal (wrong schema); use 'capture restore' for Vulkan sessions", {{"journal", path.u8string()}});
    const auto serial = journal.value("serial", std::string{});
    if (serial.empty()) throw GlesError(kFailed, "invalid_json", "Journal has no device serial", {{"journal", path.u8string()}});
    const auto adb = ToolPath(context, "adb");
    if (adb.empty()) throw GlesError(kMissingTool, "missing_tool", "Configure ADB to restore Android GLES state");
    const AdbConnection device{adb, serial, context.cancel};
    try {
        const auto restored = RestoreGlesJournal(device, path, [&](const std::string& text) { context.Progress(text); });
        return {{"journal", path.u8string()}, {"serial", serial}, {"restored", restored.value("restored", false)}, {"detail", restored}};
    }
    catch (const AndroidRestoreConflict& conflict) {
        throw GlesError(kHumanAction, "restore_conflict", conflict.what(),
            {{"human_action", "resolve_restore_conflict"}, {"serial", serial}, {"journal", path.u8string()}, {"conflicts", conflict.conflicts}});
    }
    catch (const std::exception& error) { MapGlesFailure(error, path, context.cancel && context.cancel->load()); }
}
} // namespace
void RegisterGlesCommands() {
    Register({"replay", "gles-cleanup", "Remove the owned Android GLES replay input cache and interrupted runs; preserve host captures and outputs", {},
        {{"package", "PKG", "Debuggable app used for replay", false, true},
         {"state-only", "", "Stop resident GPU state while preserving uploaded input and prepared program binaries"}},
        [](Context& context, const Args& args) -> Json {
            const auto device = SelectGlesDevice(context);
            CleanupGlesReplayAndroid(device, args.Get("package"),args.Has("state-only"));
            return {{"serial", device.serial}, {"package", args.Get("package")}, {"state_removed", true}, {"input_cache_removed", !args.Has("state-only")}, {"host_outputs_preserved", true}};
        }});
    Register({"replay", "opengl", "Replay a desktop apitrace frame or draw locally and return its PNG", {},
        {{"capture", "FILE", "Desktop OpenGL .trace", false, true}, {"frame", "N", "One-based frame (default 1)"},
         {"execution", "N", "Zero-based draw/dispatch execution, instead of --frame"},
         {"diagnostic", "MODE", "Selected draw visualization: original|solid|wire|depth|uv|outline"},
         {"shader-override", "FILE", "Selected-draw gfx-gl-shader-override/1 JSON with edited GLSL"}},
        [](Context& context, const Args& args) -> Json {
            if (args.Has("frame") && args.Has("execution")) throw Usage("Choose --frame or --execution");
            const auto opened = OpenCapture(context, std::filesystem::u8path(args.Get("capture")));
            const auto& capture = *opened.capture;
            if (!capture.IsDesktopGl() || capture.source.extension() != ".trace")
                throw Usage("Desktop OpenGL replay requires a native desktop .trace file");
            const auto frame = args.Number("frame", 1);
            if (!frame || frame > capture.frames) throw Usage("Frame is outside the capture");
            int execution = -1;
            if (args.Has("execution")) {
                const auto index = args.Number("execution", 0);
                if (index >= capture.executions.size() || index > INT_MAX) throw Usage("Execution is outside the capture");
                execution = static_cast<int>(index);
            }
            const auto retrace = FindGlRetrace(ToolPath(context, "apitrace"));
            if (retrace.empty()) throw MissingTool("glretrace", "Install glretrace alongside the configured apitrace executable.");
            const std::vector<std::string> modes{"original","solid","wire","depth","uv","outline"};
            const auto option = args.Has("diagnostic") ? args.Get("diagnostic") : std::string("original");
            const auto mode = std::find(modes.begin(), modes.end(), option);
            if (mode == modes.end() || (args.Has("diagnostic") && execution < 0))
                throw Usage("Choose a diagnostic mode with --execution");
            const auto selected = SelectGlesReplay(capture, static_cast<uint32_t>(frame), execution);
            const auto result = [&]() {
                if (!args.Has("shader-override"))
                    return ReplayGlesTrace(capture, selected, retrace, context.ReplayCache(), context.cancel,
                                          static_cast<int>(mode - modes.begin()));
                if (!selected.draw || mode != modes.begin())
                    throw Usage("Choose --execution and Original mode for an OpenGL shader override");
                const auto file = std::filesystem::u8path(args.Get("shader-override"));
                std::error_code error;
                const auto bytes = std::filesystem::file_size(file,error);
                if (error || bytes > 4*1024*1024)
                    throw Usage("OpenGL shader override requires a readable JSON file of up to 4 MiB");
                std::ifstream input(file,std::ios::binary);
                const auto request = Json::parse(input,nullptr,false);
                try {
                    auto replay = ReplayOpenGlShaderOverride(capture, selected, retrace, context.ReplayCache(), request, context.cancel);
                    const auto report = replay.pipeline.value("shader_override",Json::object());
                    if (!report.value("success",false)) {
                        const bool available = !report.empty();
                        throw GlesError(available ? kFailed : kMissingTool,
                            report.value("code",std::string("shader_override_unavailable")),
                            report.value("error",std::string("Shader override requires the Inspector glretrace and a supported OpenGL draw context")),
                            {{"diagnostics",replay.diagnostics.u8string()},{"shader_override",report}});
                    }
                    return replay;
                } catch (const std::invalid_argument& validation) {
                    throw Usage(validation.what());
                }
            }();
            return {{"image", result.image.u8string()}, {"diagnostics", result.diagnostics.u8string()}, {"frame", selected.frame},
                    {"call", selected.call}, {"draw", selected.draw}, {"cache_hit", result.cacheHit},
                    {"image_aspect", result.image.empty() ? "none" : result.depthPreview ? "depth" : "color"},
                    {"resource_count", result.resources.size()}, {"unavailable", result.unavailable},
                    {"diagnostic", result.pipeline.value("diagnostic", Json::object())},
                    {"shader_override", result.pipeline.value("shader_override", Json::object())},
                    {"pipeline_state", result.pipeline.empty() ? std::string{} : (result.diagnostics.parent_path() / "pipeline.json").u8string()}};
        }});
    Register({"replay", "gles", "Replay a frame or draw with complete GLES initial state, locally or on Android", {},
        {{"capture", "FILE", "OpenGL ES .trace", false, true},
         {"frame", "N", "Capture-relative frame (default 1)"},
         {"execution", "N", "Zero-based draw execution; replay through exactly this draw"},
         {"device", "", "Replay using our Android EGL pbuffer runner"},
         {"profile", "", "Measure host phases and aggregate native callback/parser timings (requires instrumented Android runner)"},
         {"benchmark", "", "Disable per-call validation for a measured replay comparison"},
         {"fresh", "", "Execute replay even when the selected image is cached"},
         {"compiler-workers", "N", "Isolated native GLES compiler processes (1..8, default 8)"},
         {"no-program-cache", "", "Replay source calls without the owned prepared program-binary cache"},
         {"no-state-cache", "", "Use full-history replay instead of a resident GPU checkpoint"},
         {"prepare-programs", "", "Finite device program preparation only; store binaries without rendering a selected output"},
         {"value-pool", "", "Enable bounded trace-node recycling (default)"},
         {"packed-arrays", "", "Enable contiguous float-array parsing (default)"},
         {"reference-parser", "", "Disable parser optimizations for a controlled reference comparison"},
         {"shader-override", "FILE", "Selected-draw gfx-gles-shader-override/1 JSON; compile/link with the native GLES driver"},
         {"mesh-instance", "N", "Zero-based instance for actual device post-VS readback (default 0)"},
         {"post-vs", "", "Request bounded source-backed device transform feedback for Mesh"},
         {"image-view", "FILE", "gfx-gles-image-view/1 request for a real bound input mip/layer/face/slice"},
         {"subdraw", "N", "Zero-based actual multi-draw command; preserve preceding subdraw effects (omit for All draws)"},
         {"call", "N", "Exact indexed native draw/dispatch call ID (alternative to --execution)"},
         {"stage-probe", "", "Measure driver compatibility for vertex-stage binary reuse; preserve the original output"},
         {"diagnostic", "MODE", "Source-backed original|solid|wire|depth|uv|outline display; preserve original resource data"},
         {"uv-varying", "NAME", "Actual retained fragment UV input for the UV diagnostic (default: named UV/texcoord input)"},
         {"checkpoint-audit", "", "Audit the exact pre-window boundary; inventory only, never restorable GPU state"},
         {"package", "PKG", "Debuggable app used for owned device replay files"}},
        [](Context& context, const Args& args) -> Json {
            if(!args.Has("device")&&(args.Has("profile")||args.Has("benchmark")||args.Has("fresh")||args.Has("reference-parser")||args.Has("value-pool")||args.Has("packed-arrays")||args.Has("shader-override")||args.Has("post-vs")||args.Has("mesh-instance")||args.Has("image-view")||args.Has("subdraw")||args.Has("stage-probe")||args.Has("diagnostic")||args.Has("uv-varying")||args.Has("checkpoint-audit")))
                throw Usage("GLES profiling/parser/fresh controls require --device and the owned Android runner");
            const auto imported = OpenCapture(context, std::filesystem::u8path(args.Get("capture")));
            if(!args.Has("device")&&(args.Has("compiler-workers")||args.Has("no-program-cache")||args.Has("prepare-programs")||args.Has("no-state-cache")))throw Usage("Program preparation and compiler controls require --device");
            const auto& capture = *imported.capture;
            if (!capture.IsGles()) throw Usage("GLES replay requires an OpenGL ES trace");
            int execution=args.Has("execution")?static_cast<int>(args.Number("execution",0)):-1;
            if(args.Has("call")){
                if(args.Has("execution"))throw Usage("Choose --call or --execution");const auto native=args.Number("call",0);execution=-1;
                for(size_t i=0;i<capture.executions.size();++i)if(capture.ReadEvent(capture.executions[i].event).at("function").value("call_no",UINT64_MAX)==native){execution=int(i);break;}
                if(execution<0)throw Usage("No indexed GLES draw/dispatch has that native call ID");
            }
            const auto selection = SelectGlesReplay(capture, static_cast<uint32_t>(args.Number("frame", 1)),execution);
            const auto api = std::filesystem::u8path(ToolPath(context, "apitrace"));
#ifdef _WIN32
            const auto retrace = api.parent_path() / "glretrace.exe";
#else
            const auto retrace = api.parent_path() / "glretrace";
#endif
            try {
                const auto result = [&] {
                    if (args.Has("device")) {
                        const auto device = SelectGlesDevice(context);
                        GlesReplayOptions options{args.Has("profile"),args.Has("benchmark"),false,args.Has("fresh"),
                             args.Has("value-pool")||!args.Has("reference-parser"),args.Has("packed-arrays")||!args.Has("reference-parser")};
                        const auto instance=args.Number("mesh-instance",0);if(instance>UINT32_MAX)throw Usage("GLES mesh instance exceeds uint32 range");options.meshInstance=uint32_t(instance);
                        options.postVs=args.Has("post-vs");
                        options.checkpointAudit=args.Has("checkpoint-audit");
                        options.stageProbe=args.Has("stage-probe");
                        const auto workers=args.Number("compiler-workers",8);if(workers<1||workers>8)throw Usage("Compiler workers must be 1..8");options.compilerWorkers=unsigned(workers);
                        options.programCache=!args.Has("no-program-cache");options.preparePrograms=args.Has("prepare-programs");options.stateCache=!args.Has("no-state-cache");
                        options.timeout=context.timeout.count()?context.timeout:std::chrono::seconds(600);
                        if(const auto tool=context.tools.find("artifact_transport");tool!=context.tools.end())options.artifactTransport=std::filesystem::u8path(tool->second);
                        if(args.Has("diagnostic")){const std::vector<std::string> modes{"original","solid","wire","depth","uv","outline"};const auto requested=args.Get("diagnostic");const auto mode=std::find(modes.begin(),modes.end(),requested);if(mode==modes.end())throw Usage("Unknown GLES diagnostic mode");options.diagnostic=int(mode-modes.begin());}
                        options.uvVarying=args.Get("uv-varying");
                        if(args.Has("subdraw")){const auto index=args.Number("subdraw",0);if(index>65535)throw Usage("GLES subdraw ordinal exceeds 65535");options.subdraw=int(index);}
                        if(args.Has("image-view")){
                            const auto file=std::filesystem::u8path(args.Get("image-view"));if(std::filesystem::file_size(file)>8192)throw Usage("GLES texture view request exceeds 8 KiB");
                            std::ifstream input(file);options.imageView=Json::parse(input);
                        }
                        if(args.Has("shader-override")){
                            const auto file=std::filesystem::u8path(args.Get("shader-override"));if(std::filesystem::file_size(file)>4*1024*1024)throw Usage("GLES shader override exceeds 4 MiB");
                            std::ifstream input(file);options.shaderOverride=Json::parse(input);
                        }
                        const auto packageOverride = args.Has("package") ? std::optional<std::string>{args.Get("package")} : std::nullopt;
                        return ReplayGlesTraceAndroid(capture, selection, device, packageOverride,
                            std::filesystem::u8path(ToolPath(context, "gles_retrace")), context.ReplayCache(),
                            options);
                    }
                    return ReplayGlesTrace(capture, selection, retrace, context.ReplayCache(), context.cancel);
                }();
                return {{"image", result.image.u8string()}, {"diagnostics", result.diagnostics.u8string()},
                        {"call", selection.call}, {"frame", selection.frame}, {"draw", selection.draw},
                        {"cache_hit", result.cacheHit}, {"source", args.Has("prepare-programs")?"prepared_programs":"replayed"}, {"timings",result.timings},
                        {"resource_count",result.resources.size()},{"unavailable",result.unavailable},
                        {"image_view",result.imageView},
                        {"subdraws",result.subdraws},
                        {"checkpoint_audit",result.checkpointAudit},
                        {"program_cache",result.programCache},
                        {"pipeline_state",result.pipeline.empty()?std::string{}:(result.diagnostics.parent_path()/"pipeline.json").u8string()}};
            } catch (const std::exception& error) {
                const std::string text = error.what(); const auto colon = text.find(':');
                throw GlesError(kFailed, colon == std::string::npos ? "replay_failed" : text.substr(0, colon), text);
            }
        }});
    Register({"capture", "restore-gles", "Android: release state owned by an interrupted GLES capture job (debug-app, forward, staged files) from its device-journal.json", {},
        {{"session", "DIR", "GLES job directory or its device-journal.json", false, true}}, RestoreGles});
    Register({"capture", "android-gles", "Android: apitrace/GLES capture with JDWP-only injection, bounded recording, validation and recovery. No action: finite launch-time capture. 'start': launch the game with the agent idle; 'trigger': record N frames on demand; 'stop': release the session", {"[ACTION]"},
        {{"package", "PKG", "Debuggable ARM64 Android package (launch-time capture, start)"},
         {"session", "DIR", "Session directory printed by 'start' (trigger, stop)"},
         {"full-history", "", "Experimental start-only complete-history baseline; higher overhead, one trigger per session"},
         {"allow-program-binaries", "", "Compatibility opt-out of the default source-retention capability profile"},
         {"program-cache", "PATH", "sources: read an application-owned GLSL ProgramBinaryCache through its early debugger context"},
         {"shader-database", "PATH", "sources: also read the application-owned Saved/preloadshader.sqlite at the same early breakpoint"},
         {"history-max-bytes", "N", "Full-history total compressed byte cap (default 512 MiB)"},
         {"history-duration-ms", "MS", "Full-history total session time cap (default 180000)"},
         {"retain-device-files", "", "Diagnostic trigger: retain device trace/status for inspected explicit cleanup"},
         {"frames", "N", "Completed frame swaps to record (default 30 launch-time, 10 for trigger)"},
         {"duration-ms", "MS", "Optional duration bound in milliseconds"},
         {"max-bytes", "N", "Optional trace byte bound"},
         {"flush-ms", "MS", "Agent flush interval (default 250)", false, false, "250"},
         {"activity", "COMPONENT", "Explicit activity component (default: resolve the package launcher)"},
         {"launch-hook", "COMMAND", "Generic launch-hook words/preset, e.g. --graphics-api gles"},
         {"args", "TEXT", "Launch arguments passed to the activity"},
         {"out", "DIR", "Output root; each job creates a unique job-<id> directory"}}, AndroidGlesCommand});
    Register({"shader","gles-sources","Associate genuine application GLSL through an exact program-binary/cache match",{},
        {{"capture","FILE","Original GLES trace",true},{"program-cache","FILE","Host copy of UE program cache",true},{"shader-database","FILE","Host copy of preloadshader.sqlite",true},{"binary-sha","SHA256","Exact captured driver program binary",true},{"binary-format","N","Captured GL binary format",true},{"binary-bytes","N","Captured binary byte length",true}},
        [](Context& context,const Args& args)->Json{
            const auto imported=OpenCapture(context,std::filesystem::u8path(args.Get("capture")));if(!imported.capture->IsGles())throw Usage("Source association requires a GLES capture");
            const Json binary{{"sha256",args.Get("binary-sha")},{"format",std::stoull(args.Get("binary-format"),nullptr,0)},{"bytes",args.Number("binary-bytes",0)}};
            const auto program=ResolveGlesApplicationSources(std::filesystem::u8path(args.Get("program-cache")),std::filesystem::u8path(args.Get("shader-database")),binary,context.cancel);AttachGlesProgramSources(*imported.capture,program,context.cancel);
            return {{"source_companion",GlesProgramSourcesPath(imported.capture->source).u8string()},{"program",program}};
        }});
    Register({"doctor", "gles", "Report bounded Android GLES backend capabilities, unsupported operations, agent identity and pinned validator", {},
        {{"operation", "NAME", "Probe capture, browsing, replay, resident state or selected-call inspection"}}, DoctorGles});
}
} // namespace gfx::cli
