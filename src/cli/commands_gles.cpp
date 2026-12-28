#include "cli/cli.h"
#include "../../thirdparty/apitrace-android/tools/gles_live_rules.hpp"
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
        {"screenshot_failed", {kFailed, "screenshot_failed"}}, {"rule_ack_mismatch", {kFailed, "rule_ack_mismatch"}},
        {"density_unavailable", {kFailed, "density_unavailable"}},
        {"inspection_unavailable", {kFailed, "inspection_unavailable"}},
        {"texture_unavailable", {kFailed, "texture_unavailable"}},
        {"texture_conflict", {kFailed, "texture_conflict"}},
        {"inventory_unavailable", {kFailed, "inventory_unavailable"}},
        {"inventory_cursor_expired", {kFailed, "inventory_cursor_expired"}},
        {"rule_conflict", {kFailed, "rule_conflict"}}, {"highlight_busy", {kFailed, "highlight_busy"}},
        {"highlight_unavailable", {kFailed, "highlight_unavailable"}},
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
    if (!operation.empty() && !replayOperation && operation != "capture" && operation != "trace_validation" && operation != "offline_inspection" && operation != "gui_integration" && operation != "live_shader_diagnostics" && operation != "live_triangle_density" && operation != "live_program_inspection")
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
    const auto liveProtocol = GlesLiveAgentProtocol(agent);
    Json live{{"supported", liveProtocol == kGlesLiveProtocol}, {"protocol_version", liveProtocol},
        {"hook_profile", "full"}, {"views", liveProtocol == kGlesLiveProtocol ? agent.value("live_views", Json::array()) : Json::array()},
        {"draw_counts_available", true},
        {"rule_limit", agent.value("live_rule_limit", 0)}, {"program_id_slots", agent.value("live_program_id_slots", 0)},
        {"color_views", agent.value("live_color_views", Json::array())},
        {"tint_strength", agent.value("live_tint_strength", false)},
        {"custom_shader_stages", agent.value("live_custom_shader_stages", Json::array())},
        {"inherit_fragment_inputs", agent.value("live_inherit_fragment_inputs", false)},
        {"uv_density_auto_scale", agent.value("live_uv_density_auto_scale", false)},
        {"uv_density_pattern", agent.value("live_uv_density_pattern", "")},
        {"program_inspection_protocol", agent.value("live_program_inspection_protocol", 0)},
        {"texture_inspection_protocol", agent.value("live_texture_inspection_protocol", 0)},
        {"texture_replacement_protocol", agent.value("live_texture_replacement_protocol", 0)},
        {"texture_full_size", agent.value("live_texture_full_size", false)},
        {"inventory_coverage_protocol", agent.value("live_inventory_coverage_protocol", 0)},
        {"draw_fbo", agent.value("live_draw_fbo", false)},
        {"conditional_rules", agent.value("live_conditional_rules", false)}, {"highlight", agent.value("live_highlight", false)},
        {"program_id_overlay", agent.value("live_program_id_overlay", false)},
        {"program_id_scope_protocol", agent.value("live_program_id_scope_protocol", 0)},
        {"draw_target_evidence_protocol", agent.value("live_draw_target_evidence_protocol", 0)},
        {"flashing_locate", agent.value("live_program_id_flash", false)},
        {"replacement_evidence_protocol", agent.value("live_replacement_evidence_protocol", 0)},
        {"draw_counts_with", "start --live-diagnostics (full coverage); --hook-profile live reports them as unavailable"},
        {"launch_cost", "Source retention can increase launch time while the application compiles GLSL"}};
    const int densityProtocol = agent.value("live_triangle_density_protocol", 0);
    Json density{{"supported", liveProtocol == kGlesLiveProtocol && densityProtocol == 1}, {"protocol_version", densityProtocol},
        {"requires", "Draw interception, a full program identity and OpenGL ES 3.1 or newer (3.2 for indexed draws)"}};
    if (operation == "live_shader_diagnostics" && liveProtocol != kGlesLiveProtocol)
        throw GlesError(kMissingTool, "missing_capability", "The configured GLES agent reports live diagnostics protocol " +
            std::to_string(liveProtocol) + "; this host requires " + std::to_string(kGlesLiveProtocol),
            {{"live_shader_diagnostics", live}, {"agent", agent}});
    if (operation == "live_triangle_density" && !density.at("supported").get<bool>())
        throw GlesError(kMissingTool, "missing_capability", "The configured GLES agent does not implement live triangle density", {{"agent", agent}});
    if (operation == "live_program_inspection" && (liveProtocol != kGlesLiveProtocol || live.at("program_inspection_protocol") != 1))
        throw GlesError(kMissingTool, "missing_capability", "The configured GLES agent does not implement live program inspection", {{"agent", agent}});
    return {{"backend", kGlesBackend}, {"api", kGlesApi}, {"capabilities", GlesCapabilities(validator, agent, captureReady)}, {"android_replay", runner},
            {"live_shader_diagnostics", live}, {"live_triangle_density", density},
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
    setup.options.liveDiagnostics = args.Has("live-diagnostics");
    // A live session launches with source retention, which compiles every program from GLSL.
    // The shared capture timeout must not be mistaken for a hang while that happens.
    if (setup.options.liveDiagnostics && !context.timeout.count()) setup.options.timeout = std::chrono::seconds(900);
    if (args.Has("hook-profile")) {
        const auto profile = args.Get("hook-profile");
        if (profile != "full" && profile != "live") throw Usage("--hook-profile must be full or live");
        setup.options.hookProfile = profile;
    }
    if (args.Has("draw-counts")) {
        if (!args.Has("live-diagnostics")) throw Usage("--draw-counts requires --live-diagnostics");
        setup.options.hookDraws = true;
    }
    const auto diagnostics = setup.options.output / ("job-" + setup.options.jobId) / "diagnostics.log";
    GlesSessionResult session;
    try { session = StartAndroidGles(setup.device, setup.options); }
    catch (const DeviceBusy& error) { throw GlesError(kFailed, "device_busy", error.what(), {{"serial", setup.device.serial}}); }
    catch (const std::exception& error) { MapGlesFailure(error, diagnostics, context.cancel && context.cancel->load()); }
    return {{"backend", kGlesBackend}, {"api", kGlesApi}, {"state", "idle"}, {"job_id", session.jobId}, {"serial", session.serial},
        {"package", session.package}, {"pid", session.pid}, {"session", session.directory.u8string()},
        {"journal", session.journal.u8string()}, {"diagnostics", session.diagnostics.u8string()},
        {"hook_profile", session.hookProfile}, {"live_diagnostics", session.liveDiagnostics},
        {"live_diagnostics_protocol", session.liveProtocol}, {"draw_counts_available", session.drawCounts},
        {"next", session.liveDiagnostics ?
            "capture android-gles live-list --session \"" + session.directory.u8string() + "\" --inventory-file" :
            "capture android-gles trigger --session \"" + session.directory.u8string() + "\" --frames N"}};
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
    const auto serial = journal.at("serial").get<std::string>();
    if (!context.serial.empty() && context.serial != serial)
        throw GlesError(kFailed, "wrong_device", "GLES session belongs to " + serial, {{"serial", context.serial}, {"session_serial", serial}});
    const auto adb = ToolPath(context, "adb");
    if (adb.empty()) throw GlesError(kMissingTool, "missing_tool", "Configure ADB for Android GLES capture");
    return {path, AdbConnection{adb, serial, context.cancel}};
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
// ---- Live shader diagnostics: list, apply, clear, status, screenshot on an open session ----
// The rule-set file is validated on the host before anything contacts the device.
std::vector<GlesLiveRule> ValidateGlesLiveRuleSet(const std::string& text) {
    try { return ParseGlesLiveRules(text); }
    catch (const std::runtime_error& error) {
        const std::string message = error.what();
        if (message.rfind("usage: ", 0) == 0) throw Usage(message.substr(7));
        throw;
    }
}
std::vector<GlesLiveRule> ReadGlesLiveRules(const std::string& path) {
    const auto file = std::filesystem::absolute(std::filesystem::u8path(path));
    std::error_code error;
    const auto bytes = std::filesystem::file_size(file, error);
    if (error || !std::filesystem::is_regular_file(file, error)) throw Usage("Rule-set file is unreadable: " + path);
    if (bytes > kGlesLiveRuleFileBytes) throw Usage("Rule-set file exceeds the " + std::to_string(kGlesLiveRuleFileBytes) + " byte bound");
    std::ifstream input(file, std::ios::binary);
    if (!input) throw Usage("Rule-set file is unreadable: " + path);
    const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    return ValidateGlesLiveRuleSet(text);
}
std::string ReadGlesLiveShader(const std::string& path) {
    const auto file = std::filesystem::u8path(path);
    std::error_code error;
    const auto bytes = std::filesystem::file_size(file, error);
    if (error || !std::filesystem::is_regular_file(file, error)) throw Usage("GLSL file is unreadable: " + path);
    if (!bytes || bytes > gles_live::rules::kMaxShaderBytes) throw Usage("GLSL file must be nonempty and at most 128 KiB");
    std::ifstream input(file, std::ios::binary);
    std::string source(size_t(bytes), '\0');
    if (!input.read(source.data(), std::streamsize(bytes)) || input.peek() != std::ifstream::traits_type::eof())
        throw Usage("Could not read the complete GLSL file: " + path);
    return source;
}

double LiveNumber(const Args& args, const std::string& name) {
    const auto value = args.Get(name);
    size_t consumed = 0;
    try {
        const double parsed = std::stod(value, &consumed);
        if (consumed == value.size()) return parsed;
    } catch (const std::exception&) {}
    throw Usage("--" + name + " must be a number");
}
Json LiveGles(Context& context, const Args& args, const std::string& action) {
    using namespace gles_live::rules;
    const bool saveInventory = args.Has("inventory-file");
    const bool vertexShader = args.Has("vertex-shader"), fragmentShader = args.Has("fragment-shader");
    const bool hasShader = vertexShader || fragmentShader;
    if (saveInventory && action != "list") throw Usage("--inventory-file is only supported by live-list");
    for (const char* option : {"drawn", "last-frames", "unlisted", "limit", "cursor"}) {
        if (args.Has(option) && action != "list") throw Usage(std::string("--") + option + " is only supported by live-list");
        if (std::string_view(option) != "cursor" && args.Has(option) && args.Has("cursor"))
            throw Usage("--cursor continues the original inventory query and takes no filters or page size");
    }
    if (args.Has("label") && action != "screenshot") throw Usage("--label is only supported by live-screenshot");
    if (args.Has("tile-size") && action != "density") throw Usage("--tile-size is only supported by live-density");
    if (args.Has("texture") && action != "inspect" && action != "texture-apply")
        throw Usage("--texture is only supported by live-inspect and live-texture-apply");
    for (const char* option : {"texture-object", "texture-file", "texture-batch"}) {
        if (args.Has(option) && action != "texture-apply")
            throw Usage(std::string("--") + option + " is only supported by live-texture-apply");
    }
    if (args.Has("override") && action != "texture-clear")
        throw Usage("--override is only supported by live-texture-clear");
    for (const char* option : {"texture-mip", "texture-layer", "texture-face", "texture-full-size"}) {
        if (!args.Has(option)) continue;
        if (action != "inspect") throw Usage(std::string("--") + option + " is only supported by live-inspect");
        if (!args.Has("texture")) throw Usage(std::string("--") + option + " requires --texture NAME");
    }
    if (args.Has("expected-generation") && action != "apply" && action != "clear")
        throw Usage("--expected-generation requires live-apply or live-clear");
    if (args.Has("rule-edit") && (action != "apply" || !args.Has("expected-generation")))
        throw Usage("--rule-edit requires live-apply with --expected-generation");
    for (const char* option : {"rules", "view", "match", "identity", "varying", "draw-fbo", "scale", "all", "color-slot", "color", "strength", "vertex-shader", "fragment-shader", "inherit-inputs"}) {
        if (!args.Has(option)) continue;
        if ((action == "density" || action == "inspect" || action == "texture-apply" || action == "highlight") && std::string(option) == "identity") continue;
        if (action == "highlight" && std::string(option) == "draw-fbo") continue;
        if (action != "apply") throw Usage(std::string("--") + option + " is only supported by live-apply");
        if (std::string(option) != "rules" && std::string(option) != "view" && !args.Has("view") && !hasShader)
            throw Usage(std::string("--") + option + " requires --view");
    }
    GlesLiveDiagnosticsOptions options;
    options.requestId = args.Get("request-id");
    options.label = args.Get("label");
    if (action == "list") {
        const auto frames = args.Number("last-frames", 0);
        const auto limit = args.Number("limit", 0);
        if ((args.Has("last-frames") && !frames) || frames > 1000000 || (args.Has("limit") && !limit) || limit > 512)
            throw Usage("--last-frames must be in [1, 1000000] and --limit must be in [1, 512]");
        options.inventoryDrawn = args.Has("drawn");
        options.inventoryUnlisted = args.Has("unlisted");
        options.inventoryFrames = unsigned(frames);
        options.inventoryLimit = unsigned(limit);
        options.inventoryCursor = args.Get("cursor");
        if (args.Has("cursor") && (options.inventoryCursor.empty() || options.inventoryCursor.size() > 96))
            throw Usage("--cursor expects the token from the previous inventory page");
    }
    if (args.Has("texture")) {
        options.textureSampler = args.Get("texture");
        if (options.textureSampler.empty() || options.textureSampler.size() > 1023)
            throw Usage("--texture requires a sampler name of at most 1023 bytes");
        const auto mip = args.Number("texture-mip", 0);
        const auto layer = args.Number("texture-layer", 0);
        const auto face = args.Number("texture-face", 0);
        if (mip > 31 || layer > 65535 || face > 5)
            throw Usage("Texture mip, layer or face is out of range");
        if (args.Has("texture-mip")) options.textureMip = unsigned(mip);
        options.textureLayer = unsigned(layer);
        options.textureFace = unsigned(face);
        options.textureFullSize = args.Has("texture-full-size");
    }
    if (context.timeout.count()) options.timeout = context.timeout;
    if (args.Has("override")) {
        options.textureOverrideId = args.Get("override");
        if (!gles_live::rules::TextureDigest(options.textureOverrideId)) throw Usage("--override expects the ID from live-texture-list");
    }
    const bool textureBatch = action == "texture-apply" && args.Has("texture-batch");
    if (textureBatch) {
        if (args.Get("texture-batch").empty() || args.Has("identity") || args.Has("texture") ||
            args.Has("texture-object") || args.Has("texture-file"))
            throw Usage("--texture-batch FILE supplies all texture selectors and files");
        options.textureBatch = std::filesystem::u8path(args.Get("texture-batch"));
    } else if (action == "texture-apply") {
        const auto object = args.Number("texture-object", 0);
        const auto file = args.Get("texture-file");
        if (!object || object > UINT_MAX || file.empty() || options.textureSampler.empty())
            throw Usage("live-texture-apply requires --texture NAME, --texture-object ID and --texture-file FILE");
        options.textureObject = unsigned(object);
        options.textureFile = std::filesystem::u8path(file);
    }
    if (action == "density" || action == "inspect" || action == "highlight" || (action == "texture-apply" && !textureBatch)) {
        options.identity = args.Get("identity");
        if (options.identity.empty()) throw Usage("live-" + action + " requires --identity CONTEXT:PROGRAM:DIGEST");
    }
    if (action == "highlight" && args.Has("draw-fbo")) {
        const auto framebuffer = args.Number("draw-fbo", UINT64_MAX);
        if (framebuffer > UINT32_MAX) throw Usage("--draw-fbo expects an unsigned 32-bit framebuffer name");
        options.highlightFbo = uint32_t(framebuffer);
    }
    if (args.Has("expected-generation")) options.expectedGeneration = args.Number("expected-generation", 0);
    options.ruleEdit = args.Get("rule-edit");
    if (action == "density") {
        const auto tile = args.Number("tile-size", 16);
        if (tile < 1 || tile > 256) throw Usage("--tile-size must be in [1, 256]");
        options.tileSize = unsigned(tile);
    }
    // Validate rule parameters and any custom source before opening the session.
    for (const auto& file : args.All("rules")) {
        auto parsed = ReadGlesLiveRules(file);
        options.rules.insert(options.rules.end(), parsed.begin(), parsed.end());
    }
    if (action == "apply" && options.ruleEdit != "revert" && !args.Has("view") && !args.Has("rules") && !hasShader)
        throw Usage("live-apply needs --rules FILE, --view NAME with a selector, or a shader file with --identity ID");
    if (args.Has("view") || hasShader) {
        GlesLiveRule rule;
        rule.view = hasShader && !args.Has("view") ? "custom" : args.Get("view");
        if (hasShader && (rule.view != "custom" || vertexShader == fragmentShader))
            throw Usage("A custom rule needs exactly one of --vertex-shader or --fragment-shader");
        if (rule.view == "custom" && !hasShader) throw Usage("--view custom needs --vertex-shader FILE or --fragment-shader FILE");
        if (args.Has("inherit-inputs") && !fragmentShader)
            throw Usage("--inherit-inputs requires --fragment-shader");
        rule.inheritInputs = args.Has("inherit-inputs");
        rule.match = args.Get("match");
        rule.identity = args.Get("identity");
        rule.varying = args.Get("varying");
        if (args.Has("draw-fbo")) {
            const auto framebuffer = args.Number("draw-fbo", UINT64_MAX);
            if (framebuffer > UINT32_MAX) throw Usage("--draw-fbo expects an unsigned 32-bit framebuffer name");
            rule.drawFbo = uint32_t(framebuffer);
        }
        if (rule.view == "custom" && rule.identity.empty()) throw Usage("A custom stage needs --identity CONTEXT:PROGRAM:DIGEST");
        if (args.Has("scale")) {
            rule.scale = LiveNumber(args, "scale");
            if (!(rule.scale > 0.0 && rule.scale <= 4096.0)) throw Usage("--scale must be in (0, 4096]");
        }
        if (rule.view == "triangle_density") throw Usage("Use live-density to sample projected triangle density");
        if (rule.view == "screen_size") throw Usage("Live screen_size is unavailable; it requires measuring projected primitives");
        if (!GlesLiveViewKnown(rule.view)) throw Usage("Unknown live view: " + rule.view);
        if (args.Has("color-slot")) {
            const auto slot = args.Number("color-slot", 0);
            if (slot < 1 || slot > kProgramIdColors) throw Usage("--color-slot must be in [1, " + std::to_string(kProgramIdColors) + "]");
            rule.colorSlot = int(slot);
        }
        if (args.Has("color")) {
            uint32_t rgb = 0;
            if (!ParseColor(args.Get("color"), rgb)) throw Usage("--color must be #RRGGBB");
            rule.color = FormatColor(rgb);
        }
        if (args.Has("strength")) {
            const double strength = LiveNumber(args, "strength");
            if (!(strength >= 0.0 && strength <= 1.0)) throw Usage("--strength must be in [0, 1]");
            rule.strength = strength;
        }
        if (vertexShader) rule.vertexSource = ReadGlesLiveShader(args.Get("vertex-shader"));
        if (fragmentShader) rule.fragmentSource = ReadGlesLiveShader(args.Get("fragment-shader"));
        rule.all = args.Has("all");
        if (!rule.all && rule.match.empty() && rule.identity.empty()) throw Usage("--view needs --match TEXT, --identity ID or --all");
        options.rules.push_back(rule);
    }
    if (action == "apply") {
        try { options.rules = ValidateGlesLiveRuleSet(GlesLiveRulesJson(options.rules).dump()); }
        catch (const Json::type_error&) { throw Usage("GLSL and rule text must be valid UTF-8"); }
    }
    const auto open = OpenGlesSession(context, args);
    options.session = open.journal;
    options.progress = [&](const std::string& text) { context.Progress(text); };
    GlesLiveDiagnosticsResult result;
    try { result = GlesLiveDiagnostics(open.device, options, action); }
    catch (const DeviceBusy& error) { throw GlesError(kFailed, "device_busy", error.what(), {{"serial", open.device.serial}}); }
    catch (const std::exception& error) {
        const std::string text = error.what();
        if (text.rfind("usage:", 0) == 0) throw Usage(text.substr(6));
        MapGlesFailure(error, open.journal.parent_path() / "diagnostics.log", context.cancel && context.cancel->load());
    }
    Json output{{"backend", kGlesBackend}, {"api", kGlesApi}, {"action", action}, {"request_id", result.requestId},
        {"session", open.journal.parent_path().u8string()}};
    if (action == "inspect") {
        output["program"] = std::move(result.program);
        return output;
    }
    if (action == "density") {
        output["density"] = std::move(result.density);
        return output;
    }
    if (action == "list" && result.status.contains("inventory_page"))
        output["next_cursor"] = result.status.at("inventory_page").at("next_cursor");
    if (!saveInventory) output["status"] = std::move(result.status);
    else {
        // Always write under the session in a request-specific file. Keep contract metadata on stdout.
        const auto directory = open.journal.parent_path() / "live";
        std::filesystem::create_directories(directory);
        const auto path = directory / ("inventory-" + result.requestId + ".json");
        if (std::filesystem::exists(path)) throw Usage("Inventory file already exists; use a fresh request ID");
        AtomicJson(path, result.status);
        output["inventory_file"] = path.u8string();
        output["program_count"] = result.status.value("programs", Json::array()).size();
        result.status.erase("programs");
        output["status"] = std::move(result.status);
    }
    if (!result.screenshot.empty()) {
        output["image"] = result.screenshot.u8string();
        output["record"] = result.record.u8string();
        output["note"] = "A screenshot of the device taken while the game was running; this is not a replayed frame.";
    }
    return output;
}
Json AndroidGlesCommand(Context& context, const Args& args) {
    const auto action = args.positional.empty() ? std::string{} : args.positional.front();
    if (action.empty()) return CaptureAndroidGles(context, args);
    if (action == "start") return StartGles(context, args);
    if (action == "trigger") return TriggerGles(context, args);
    if (action == "stop") return StopGles(context, args);
    if (action == "live-list" || action == "live-apply" || action == "live-clear" || action == "live-status" ||
        action == "live-screenshot" || action == "live-density" || action == "live-inspect" || action == "live-highlight" ||
        action == "live-texture-apply" || action == "live-texture-list" || action == "live-texture-clear")
        return LiveGles(context, args, action.substr(5));
    throw Usage("Unknown action '" + action + "'; expected start, trigger, stop or a live diagnostics action (run --help)");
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
    Register({"capture", "android-gles", "Android GLES capture and diagnostics. 'start': open a session; 'trigger': capture N frames; 'stop': release the session; 'live-list|live-apply|live-clear|live-status|live-screenshot|live-density|live-inspect|live-highlight|live-texture-apply|live-texture-list|live-texture-clear': live diagnostics", {"[ACTION]"},
        {{"package", "PKG", "Debuggable ARM64 Android package (launch-time capture, start)"},
         {"session", "DIR", "Session directory printed by 'start' (trigger, stop, live actions)"},
         {"full-history", "", "Experimental start-only complete-history baseline; higher overhead, one trigger per session"},
         {"live-diagnostics", "", "start: enable live shader diagnostics (full hook coverage by default)"},
         {"hook-profile", "NAME", "start: full or live (default: full; live registers only glGet*, glUseProgram, glUniform*)"},
         {"draw-counts", "", "start: add the draw entry points to the live profile so per-program draw counts are available"},
         {"rules", "FILE", "live-apply: rule-set file (gles-live-rules/1 JSON); repeatable"},
         {"view", "NAME", "live-apply: solid, tint, uv, uv_density, program_id, or custom"},
         {"all", "", "live-apply: select every program bound while the rule is enabled"},
         {"match", "TEXT", "live-apply: select programs whose fragment source contains this text"},
         {"identity", "ID", "Select a program by full '<context>:<program>:<digest>' identity for a live action"},
         {"tile-size", "PX", "live-density: tile edge in pixels (1 through 256, default 16)"},
         {"texture", "NAME", "live-inspect or live-texture-apply: select an original sampler by name"},
         {"texture-object", "ID", "live-texture-apply: original texture object from live-inspect"},
         {"texture-file", "FILE", "live-texture-apply: PNG or LDR ASTC matching the original 2D base image dimensions"},
         {"texture-batch", "FILE", "live-texture-apply: apply a JSON batch of texture replacements atomically"},
         {"override", "ID", "live-texture-clear: clear the selected override ID (omit to clear all texture overrides)"},
         {"texture-mip", "N", "live-inspect: absolute texture mip level (default: texture's base level)"},
         {"texture-layer", "N", "live-inspect: texture array layer or 3D slice (default 0)"},
         {"texture-face", "N", "live-inspect: cube face index, +X, -X, +Y, -Y, +Z, -Z (default 0)"},
         {"texture-full-size", "", "live-inspect: export the selected mip without resizing (up to 4096 pixels per edge)"},
         {"varying", "NAME", "live-apply: fragment input carrying UVs (uv, uv_density)"},
         {"draw-fbo", "ID", "Scope a rule or highlight to this draw framebuffer (0 selects the default framebuffer)"},
         {"expected-generation", "N", "Update shader rules only if this generation is still current"},
         {"rule-edit", "OP", "Generation-checked prepend or revert of a single exact-identity edit"},
         {"scale", "N", "live-apply: UV gradient repeats (default 8) or fixed uv_density cells per UV unit (default adaptive on GLSL ES 3.x)"},
         {"inherit-inputs", "", "live-apply: with --fragment-shader, inherit the original fragment input declarations"},
         {"color-slot", "N", "live-apply: program_id color slot (1-" + std::to_string(gles_live::rules::kProgramIdColors) + "); requires a full --identity"},
         {"color", "#RRGGBB", "live-apply: solid or tint RGB color; default #ff00ff"},
         {"strength", "N", "live-apply: tint blend fraction from 0 through 1; default 0.6"},
         {"fragment-shader", "FILE", "live-apply: complete GLSL fragment stage (GLES 3.1+, full --identity). Preserve fragment outputs and types/bindings of retained resources; unused uniforms and samplers may be removed"},
         {"vertex-shader", "FILE", "live-apply: complete GLSL vertex stage (GLES 3.1+, full --identity). Preserve active input bindings and the companion fragment interface; do not add resources"},
         {"label", "NAME", "live-screenshot: label for the image and its record"},
         {"request-id", "ID", "Live action: explicit request ID"},
         {"inventory-file", "", "live-list: save this inventory page under the session and return a compact summary"},
         {"drawn", "", "live-list: include every program observed drawing in this session"},
         {"last-frames", "N", "live-list: include programs that drew in the last N observed presentation intervals"},
         {"unlisted", "", "live-list: show drawn programs missing from the ordinary first page of this sample"},
         {"limit", "N", "live-list: programs per page, 1 to 512 (default 256)"},
         {"cursor", "TOKEN", "live-list: continue the immutable result from the previous page"},
         {"allow-program-binaries", "", "Compatibility opt-out of the default source-retention capability profile"},
         {"history-max-bytes", "N", "Full-history total compressed byte cap (default 512 MiB)"},
         {"history-duration-ms", "MS", "Full-history total session time cap (default 180000)"},
         {"retain-device-files", "", "Diagnostic trigger: retain device trace/status for inspected explicit cleanup"},
         {"frames", "N", "Completed frame swaps to record (default 30 launch-time, 10 for trigger)"},
         {"duration-ms", "MS", "Optional duration bound in milliseconds"},
         {"max-bytes", "N", "Optional trace byte bound"},
         {"flush-ms", "MS", "Agent flush interval (default 250)", false, false, "250"},
         {"activity", "COMPONENT", "Explicit activity component (default: resolve the package launcher)"},
         {"launch-hook", "COMMAND", "Additional Android activity launch arguments"},
         {"args", "TEXT", "Launch arguments passed to the activity"},
         {"out", "DIR", "Output root; each job creates a unique job-<id> directory"}}, AndroidGlesCommand});
    Register({"shader", "gles-sources", "Import a trace-bound GLES program source companion", {},
        {{"capture", "FILE", "Original GLES trace", true}, {"source-pack", "FILE", "GLSL program source companion JSON", true}},
        [](Context& context, const Args& args) -> Json {
            const auto imported = OpenCapture(context, std::filesystem::u8path(args.Get("capture")));
            if (!imported.capture->IsGles()) throw Usage("Source association requires a GLES capture");
            const auto count = ImportGlesProgramSources(*imported.capture, std::filesystem::u8path(args.Get("source-pack")), context.cancel);
            return {{"source_companion", GlesProgramSourcesPath(imported.capture->source).u8string()}, {"programs", count}};
        }});
    Register({"doctor", "gles", "Report bounded Android GLES backend capabilities, unsupported operations, agent identity and pinned validator", {},
        {{"operation", "NAME", "Probe capture, replay, live_shader_diagnostics, live_triangle_density or live_program_inspection"}}, DoctorGles});
}
} // namespace gfx::cli
