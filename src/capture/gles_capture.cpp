#include "capture/gles_capture.h"
#include "capture/gles_device_screen.h"
#include "capture/gles_program_inspection.h"
#include "capture/gles_triangle_density.h"
#include "core/artifacts.h"
#include "core/image_io.h"
#include "core/log.h"
#include "platform/device_lock.h"
#include "capture/live_capture.h"
#include "platform/jdwp.h"
#include "../../thirdparty/apitrace-android/tools/gles_live_rules.hpp"
#include "../../thirdparty/apitrace-android/tools/gles_live_diagnostics.hpp"
#include <algorithm>
#include <charconv>
#include <cctype>
#include <fstream>
#include <sstream>
#include <thread>

namespace gfx {
namespace {
using Clock = std::chrono::steady_clock;
std::string Trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    const auto last = value.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? "" : value.substr(first, last - first + 1);
}
std::string U8(const std::filesystem::path& path) { return path.u8string(); }
void Progress(const GlesCaptureOptions& options, const std::string& text) { if (options.progress) options.progress(text); }
void Require(bool condition, const std::string& code, const std::string& message, const Json& detail = {}) {
    if (condition) return;
    if (detail.is_null() || detail.empty()) throw std::runtime_error(code + ": " + message);
    throw std::runtime_error(code + ": " + message + "\n" + detail.dump(2));
}
void Cancelled(const AdbConnection& adb) {
    if (adb.cancel && adb.cancel->load()) throw std::runtime_error("cancelled: Android GLES capture cancelled");
}
void AtomicRename(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    std::error_code error;
    for (int i = 0; i < 10; ++i) {
        error.clear();
        std::filesystem::rename(from, to, error);
        if (!error) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    throw std::filesystem::filesystem_error("rename", from, to, error);
#else
    std::filesystem::rename(from, to);
#endif
}
void AtomicWrite(const std::filesystem::path& path, const std::string& text) {
    auto pending = path; pending += ".partial";
    { std::ofstream out(pending, std::ios::binary | std::ios::trunc); out << text; out.flush(); Require(bool(out), "write_failed", "Cannot write " + U8(pending)); }
    AtomicRename(pending, path);
}
Json LoadJson(const std::filesystem::path& path) { std::ifstream input(path); Require(bool(input), "invalid_json", "Cannot read " + U8(path)); return Json::parse(input); }
// `cleanup` makes the query immune to job cancellation: recovery after a cancel must still observe the device.
std::string DebugAppState(const AdbConnection& adb, bool cleanup = false) {
    const auto result = adb.TryShell({"dumpsys", "activity", "processes"}, cleanup);
    if (!result.Success()) return "unknown";
    std::istringstream lines(result.output); std::string line;
    while (std::getline(lines, line)) {
        const auto at = line.find("mDebugApp=");
        if (at != std::string::npos) {
            const auto slash = line.find('/', at);
            return Trim(slash == std::string::npos ? line.substr(at + 10) : line.substr(at + 10, slash - at - 10));
        }
    }
    return "null";
}
void SetDebugApp(const AdbConnection& adb, const std::string& package, bool wait, bool cleanup = false) {
    std::vector<std::string> words{"am", "set-debug-app"};
    if (wait) words.push_back("-w");
    words.push_back(package); adb.Shell(words, cleanup);
}
void ClearDebugApp(const AdbConnection& adb, bool cleanup = false) { adb.Shell({"am", "clear-debug-app"}, cleanup); }
std::string RemoteJobDirectory(const GlesCaptureOptions& o) { return "files/gles-" + o.jobId; }
std::string RemoteAbsolute(const GlesCaptureOptions& o) { return "/data/data/" + o.package + "/" + RemoteJobDirectory(o); }
std::filesystem::path JobDirectory(const GlesCaptureOptions& o) { return o.output / ("job-" + o.jobId); }
std::filesystem::path Staging(const GlesCaptureOptions& o) { return JobDirectory(o) / (".staging-" + o.jobId); }
std::vector<std::string> SplitLaunch(const std::string& text) {
    std::vector<std::string> result; std::string word; char quote = 0;
    for (char c : text) {
        if (quote) { if (c == quote) quote = 0; else word += c; }
        else if (c == '\'' || c == '"') quote = c;
        else if (std::isspace(static_cast<unsigned char>(c))) { if (!word.empty()) { result.push_back(word); word.clear(); } }
        else word += c;
    }
    if (!word.empty()) result.push_back(word); return result;
}
Json DefaultInjector(const std::string& host, uint16_t port, const Json& request) {
    std::atomic_bool localCancel{false};
    JdwpClient client(MakeTcpJdwpChannel(), &localCancel, std::chrono::seconds(20));
    try { client.Connect(host, port); }
    catch (const JdwpError& error) { throw std::runtime_error(error.code + ": " + error.what()); }
    JdwpInjectOptions options;
    options.libraryPath = request.at("library_path").get<std::string>();
    options.breakpoints = DefaultGlesBreakpoints(true);
    options.breakpointTimeout = std::chrono::milliseconds(request.value("breakpoint_timeout_ms", 15000));
    if (request.value("progress", false)) options.progress = [](const std::string& text) { LOGI("gles") << text; };
    const auto result = [&] {
        try { return InjectJdwpLibrary(client, options); }
        catch (const JdwpError& error) {
            // Preserve the stable error code (cancelled, timeout, jdwp_unavailable, native_initialization_failed)
            // so the CLI can map it; JdwpError itself carries only the message.
            throw std::runtime_error(error.code + ": " + error.what()+"\n"+client.Diagnostics());
        }
    }();
    return {{"loaded", result.loaded}, {"resumed", result.resumed}, {"breakpoint", result.breakpoint},
            {"thread", result.thread}, {"diagnostics", result.diagnostics}};
}
} // namespace

Json GlesAgentConfig(const GlesCaptureOptions& o, const std::string& remote, const std::string& agentSha256) {
    Json config = {{"schema", "gles-agent-config/1"}, {"serial", o.serial}, {"package", o.package}, {"job_id", o.jobId},
        {"trace_path", remote + "/capture.trace"}, {"status_path", remote + "/complete.json"},
        {"diagnostic_path", remote + "/agent.log"}, {"library_path", remote + "/libgles-agent.so"},
        {"sha256", agentSha256}, {"frame_limit", o.frames}, {"call_limit", 0}, {"byte_limit", o.byteLimit},
        {"duration_ms", o.durationMs}, {"flush_ms", o.flushMs}, {"mode", o.mode},
        {"full_history", o.fullHistory}, {"retain_shader_sources",o.retainShaderSources},{"history_max_bytes", o.historyMaxBytes}, {"history_duration_ms", o.historyDurationMs},
        {"hook_profile", o.hookProfile}, {"hook_draws", o.hookDraws}, {"live_diagnostics", o.liveDiagnostics}};
    if (o.agentOptions.is_object()) for (auto it = o.agentOptions.begin(); it != o.agentOptions.end(); ++it) config[it.key()] = it.value();
    return config;
}
Json ValidateGlesComplete(const Json& complete, const std::string& sha256, uint64_t bytes, const Json& validatorInfo) {
    const std::vector<const char*> strings{"backend", "api", "serial", "package", "job_id", "agent_version",
        "serializer_version", "sha256", "status_path", "trace_path", "limiting_reason"};
    for (const auto* key : strings) Require(complete.contains(key) && complete[key].is_string() && !complete[key].get<std::string>().empty(),
        "invalid_manifest", std::string("Completion evidence is missing identity field ") + key);
    Require(complete.value("complete", false), "trace_incomplete", "Agent did not mark the trace complete");
    Require(complete.at("backend") == kGlesBackend && complete.at("api") == kGlesApi, "invalid_manifest", "Unexpected completion backend/API");
    Require(complete.at("serializer_version") == kGlesSerializerVersion, "invalid_manifest", "Unsupported serializer version");
    Require(complete.value("call_count", uint64_t{0}) > 0 && complete.value("frame_count", uint64_t{0}) > 0,
        "trace_incomplete", "Completion evidence has zero calls or frames");
    Require(complete.value("bytes", uint64_t{0}) > 8 && complete.value("bytes", uint64_t{0}) == bytes,
        "trace_incomplete", "Completion evidence has a header-only trace or wrong byte count");
    Require(complete.at("sha256") == sha256, "invalid_manifest", "Trace SHA-256 does not match completion evidence");
    Require(validatorInfo.value("ContainerVersion", uint64_t{0}) <= uint64_t(kGlesTraceVersion), "validator_failed", "Unsupported apitrace schema version");
    Require(validatorInfo.value("FramesCount", uint64_t{0}) > 0, "trace_incomplete", "Pinned apitrace validator found zero frames");
    Require(validatorInfo.value("ActualDataSize", uint64_t{0}) > 8, "trace_incomplete", "Pinned apitrace validator found a header-only trace");
    return {{"calls", complete.value("call_count", uint64_t{0})}, {"frames", complete.value("frame_count", uint64_t{0})},
            {"validator_frames", validatorInfo.value("FramesCount", 0)}};
}
GlesValidatorResult ParseGlesValidatorInfo(const std::string& text) {
    GlesValidatorResult result; result.output = text;
    // apitrace info prints a raw Windows path in FileName; backslashes can be
    // invalid JSON escapes. Parse the numeric fields rather than trusting the
    // unescaped display path.
    auto field = [&](const char* key, uint64_t fallback) -> uint64_t {
        const auto at = text.find('"' + std::string(key) + '"');
        if (at == std::string::npos) return fallback;
        const auto colon = text.find(':', at); if (colon == std::string::npos) return fallback;
        const auto first = text.find_first_not_of(" \t\r\n", colon + 1);
        if (first == std::string::npos) return fallback;
        return strtoull(text.c_str() + first, nullptr, 10);
    };
    result.frames = field("FramesCount", 0);
    result.calls = field("TotalCalls", 0);
    result.info = {{"ContainerVersion", field("ContainerVersion", 0)}, {"FramesCount", result.frames},
                   {"ActualDataSize", field("ActualDataSize", 0)}};
    if (!text.empty() && text.find('{') == std::string::npos)
        throw std::runtime_error("validator_failed: pinned apitrace info produced invalid JSON\n" + text);
    return result;
}
Json PlanGlesRestoreDecision(const std::string& previous, const std::string& requested, const std::string& current) {
    if (current == previous) return {{"decision", "already_restored"}};
    if (current == requested) return {{"decision", "restore"}};
    return {{"decision", "conflict"}, {"previous", previous}, {"requested", requested}, {"current", current}};
}
Json GlesManifest(const GlesCaptureOptions& o, const Json& complete, const GlesValidatorResult& validator,
                  const Json& capability, const std::string& sha256, const std::filesystem::path& trace,
                  const std::filesystem::path& diagnostics, const std::filesystem::path& journal, bool restored) {
    Json capabilities = GlesCapabilities(GlesValidatorInfo{U8(o.validator), kGlesValidatorVersion, true}, capability, true);
    return {{"schema", kGlesManifestSchema}, {"backend", kGlesBackend}, {"api", kGlesApi},
        {"job_id", o.jobId}, {"serial", o.serial}, {"package", o.package}, {"abi", "arm64-v8a"},
        {"android_version", complete.value("android_version", "unknown")},
        {"launch", {{"activity", o.activity}, {"hook", o.launchHook}, {"hook_replaces_start", o.launchHookReplacesStart}, {"arguments", o.arguments}}},
        {"bounds", {{"requested_frames", o.frames}, {"requested_duration_ms", o.durationMs}, {"requested_bytes", o.byteLimit},
                    {"achieved_frames", complete.value("frame_count", 0)}, {"achieved_calls", complete.value("call_count", 0)},
                    {"limiting_reason", complete.value("limiting_reason", "")}}},
        {"trace", {{"path", U8(trace)}, {"bytes", complete.value("bytes", 0)}, {"sha256", sha256},
                   {"validator", validator.info}, {"call_count", complete.value("call_count", 0)},
                   {"frame_count", complete.value("frame_count", 0)}}},
        {"agent", {{"version", capability.value("agent_version", "1")}, {"serializer_version", kGlesSerializerVersion},
                   {"sha256", capability.value("binary_sha256", "")}}},
        {"validator_version", kGlesValidatorVersion}, {"created_utc", std::chrono::system_clock::now().time_since_epoch().count()},
        {"diagnostics", U8(diagnostics)}, {"recovery_journal", U8(journal)}, {"device_state_restored", restored},
        {"capabilities", capabilities}};
}
Json RestoreGlesJournal(const AdbConnection& adb, const std::filesystem::path& path,
                        const std::function<void(const std::string&)>& progress) {
    auto journal = LoadJson(path);
    Require(journal.value("schema", 0) == kGlesJournalSchema, "invalid_json", "Unsupported GLES recovery journal schema");
    Require(journal.value("serial", "") == adb.serial, "wrong_device", "GLES recovery journal belongs to another device");
    if (journal.value("restored", false)) return {{"journal", U8(path)}, {"restored", true}, {"already_restored", true}};
    const auto package = journal.at("package").get<std::string>();
    const auto previous = journal.value("previous_debug_app", std::string{});
    const auto current = DebugAppState(adb, true);
    // "unknown" means the device could not be queried (disconnected/offline). Deciding anything now would
    // misreport a conflict and, worse, forget the owned paths; keep the journal intact for a later retry.
    if (current == "unknown") {
        journal["restored"] = false; journal["recovery_pending"] = "device_unreachable"; AtomicJson(path, journal);
        throw std::runtime_error("device_disconnected: Cannot restore GLES capture state on " + adb.serial +
            " until the device is reachable; the recovery journal " + U8(path) + " keeps the owned paths for retry");
    }
    const auto decision = PlanGlesRestoreDecision(previous, package, current);
    Json conflicts = Json::array();
    if (decision.at("decision") == "conflict") conflicts.push_back({{"name", "debug_app"}, {"previous", previous},
        {"session_value", package}, {"current", current}});
    else if (decision.at("decision") == "restore") {
        if (previous == "null" || previous.empty()) ClearDebugApp(adb, true);
        else SetDebugApp(adb, previous, false, true);
        journal["debug_app_restored"] = true;
    }
    // The job's app may still be running (e.g. the device returned after a disconnect); it is owned by this job.
    adb.Stop(package);
    // Keep any path whose removal could not be confirmed so a later restore can retry it.
    Json remaining = Json::array();
    for (const auto& entry : journal.value("owned_paths", Json::array())) {
        const auto remote = entry.get<std::string>();
        if (remote.rfind("/data/data/" + package + "/files/gles-", 0) != 0 || remote.find("..") != std::string::npos)
            throw std::runtime_error("invalid_json: recovery journal contains an unsafe remote path");
        const auto removed = adb.TryShell({"run-as", package, "rm", "-rf", remote}, true);
        if (!removed.Success()) remaining.push_back(entry);
    }
    auto port = journal.value("forward_port", 0);
    if (port) {
        adb.Run({"forward", "--remove", "tcp:" + std::to_string(port)}, {}, {}, true);
        // Removal of an already-absent forward is an adb error, so verify the outcome instead of the status:
        // the port stays owned only while adb still lists it (or cannot be queried).
        const auto listed = adb.Run({"forward", "--list"}, {}, {}, true);
        const bool stillForwarded = !listed.Success() || listed.output.find("tcp:" + std::to_string(port) + " ") != std::string::npos;
        if (!stillForwarded) port = 0;
    }
    journal["owned_paths"] = remaining; journal["forward_port"] = port;
    journal["restored"] = conflicts.empty() && remaining.empty() && port == 0;
    AtomicJson(path, journal);
    if (!conflicts.empty()) throw AndroidRestoreConflict("Debug-app state changed outside this GLES job; recovery conflict recorded in " + U8(path), conflicts, path);
    if (progress) progress("Restored owned GLES capture state");
    return {{"journal", U8(path)}, {"restored", true}, {"debug_app_decision", decision.at("decision")}, {"conflicts", conflicts}};
}

namespace {
// ---- Shared pieces of the one-shot and on-demand (session) flows -------------------------------------------
struct Prepared {
    Json capability;
    std::string sdk, remote, remoteAgent;
    std::filesystem::path job, staging, journalPath, diagnostics;
};
struct LaunchState { bool launched = false, paused = false; uint16_t port = 0; std::string pid; };

std::filesystem::path ResolveJournal(const std::filesystem::path& session) {
    return std::filesystem::is_directory(session) ? session / "device-journal.json" : session;
}
// Preflight, then write the durable recovery journal before any device mutation.
Prepared Prepare(const AdbConnection& adb, const GlesCaptureOptions& o, Json& journal) {
    Progress(o, "Checking GLES capture capabilities");
    Prepared p;
    p.capability = ReadGlesAgentCapability(o.agent, adb.cancel);
    const auto validator = InspectGlesValidator({{"apitrace", U8(o.validator)}}, adb.cancel);
    Require(validator.available, "missing_capability", "Pinned apitrace 14.0 validator is unavailable");
    p.sdk = Trim(adb.Shell({"getprop", "ro.build.version.sdk"}));
    const auto abi = Trim(adb.Shell({"getprop", "ro.product.cpu.abi"}));
    const auto flags = adb.Shell({"dumpsys", "package", o.package});
    Require(!p.sdk.empty() && std::stoi(p.sdk) >= 29, "unsupported_capability", "Android 10 or newer is required");
    Require(abi.find("arm64-v8a") != std::string::npos, "missing_capability", "Target app ABI is not arm64-v8a");
    Require(flags.find("DEBUGGABLE") != std::string::npos, "human_action", "Package " + o.package + " is not debuggable");
    adb.Shell({"run-as", o.package, "id"});
    p.job = JobDirectory(o); p.staging = Staging(o); p.remote = RemoteAbsolute(o);
    std::filesystem::create_directories(p.staging);
    p.journalPath = p.job / "device-journal.json";
    p.diagnostics = p.job / "diagnostics.log";
    std::ofstream(p.diagnostics) << "job " << o.jobId << " agent " << U8(o.agent) << " validator " << U8(o.validator) << "\n";
    const auto previous = DebugAppState(adb);
    // The agent reads a package-stable config path at JNI_OnLoad; it is owned by this job too.
    const auto stableConfig = "/data/data/" + o.package + "/files/gles-agent-config.json";
    journal = {{"schema", kGlesJournalSchema}, {"serial", o.serial}, {"package", o.package}, {"job_id", o.jobId},
        {"mode", o.mode == "idle" ? "session" : "oneshot"}, {"full_history", o.fullHistory}, {"retain_shader_sources",o.retainShaderSources},
        {"previous_debug_app", previous}, {"owned_paths", Json::array({p.remote, stableConfig})}, {"forward_port", 0},
        {"agent_identity", p.capability}, {"cleanup_state", "created"}, {"restored", false}};
    AtomicJson(p.journalPath, journal); // durable before any device mutation
    return p;
}
// am start can return before the app process is visible. Wait only for pidof's
// empty "not running yet" response, without repeating the launch or any writes.
std::string WaitForLaunchPid(const AdbConnection& adb, const std::string& package, const std::filesystem::path& diagnostics) {
    const auto command = AndroidCommand({"pidof", "-s", package});
    const auto start = Clock::now();
    constexpr auto budget = std::chrono::seconds(3);
    const auto deadline = start + budget;
    std::ofstream log(diagnostics, std::ios::app);
    for (unsigned attempt = 1; ; ++attempt) {
        Cancelled(adb);
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        Require(remaining.count() > 0, "jdwp_unavailable",
                "pidof found no process for " + package + " within " + std::to_string(budget.count()) + "s of launch");
        const auto result = adb.Run({"shell", command}, {}, {}, false, remaining);
        const auto pid = Trim(result.output);
        log << "launch pidof attempt=" << attempt << " elapsed_ms="
            << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count()
            << " exit=" << result.exitCode << " empty=" << pid.empty()
            << " timeout=" << result.timedOut << " cancelled=" << result.cancelled << "\n";
        Cancelled(adb);
        Require(!result.cancelled, "cancelled", "Launch pidof cancelled");
        Require(!result.timedOut, "timeout", "ADB pidof timed out after launching " + package);
        if (pid.empty() && (result.exitCode == 0 || result.exitCode == 1) &&
            !result.outputTruncated && !result.fileLimitExceeded) {
            std::this_thread::sleep_until(std::min(deadline, Clock::now() + std::chrono::milliseconds(100)));
            continue;
        }
        if (!result.Success()) {
            const bool offline = pid.find("device offline") != std::string::npos || pid.find("no devices") != std::string::npos;
            throw std::runtime_error(std::string(offline ? "device_disconnected" : "jdwp_unavailable") +
                ": ADB pidof failed after launch (exit " + std::to_string(result.exitCode) + "): " + pid);
        }
        int value = 0;
        const auto parsed = std::from_chars(pid.data(), pid.data() + pid.size(), value);
        Require(!result.outputTruncated && parsed.ec == std::errc{} && parsed.ptr == pid.data() + pid.size() && value > 0,
                "jdwp_unavailable", "Unexpected pidof output after launching " + package);
        return pid;
    }
}
// Stage the agent and its config, launch the app waiting for a debugger, inject over JDWP and release the forward.
// On return the app is running with the agent loaded (recording at once for "oneshot", idle for "idle").
void LaunchAndInject(const AdbConnection& adb, const GlesCaptureOptions& o, Prepared& p, Json& journal, LaunchState& st) {
    // Agent staging uses AdbConnection::Put's checksum/ack publication. All
    // state is under one unique app-private job directory.
    adb.Shell({"run-as", o.package, "mkdir", "-p", RemoteJobDirectory(o)});
    p.remoteAgent = p.remote + "/libgles-agent.so";
    adb.Put(o.package, o.agent, RemoteJobDirectory(o) + "/libgles-agent.so");
    const auto agentSha = p.capability.at("binary_sha256").get<std::string>();
    const auto config = GlesAgentConfig(o, p.remote, agentSha);
    AtomicWrite(p.staging / "agent-config.json", config.dump(2));
    adb.Put(o.package, p.staging / "agent-config.json", RemoteJobDirectory(o) + "/agent-config.json");
    // JNI_OnLoad reads this stable app-private path; its contents carry the
    // unique job ID and the private trace/status/diagnostic paths.
    adb.Shell({"run-as", o.package, "sh", "-c",
        "cp " + QuoteAndroidArgument(RemoteJobDirectory(o) + "/agent-config.json") +
        " " + QuoteAndroidArgument("files/gles-agent-config.json")});
    journal["cleanup_state"] = "staged"; Cancelled(adb); AtomicJson(p.journalPath, journal);
    // Journal before global debug-app state and port ownership.
    SetDebugApp(adb, o.package, true);
    journal["cleanup_state"] = "debug_app_set"; AtomicJson(p.journalPath, journal);
    auto activity = o.activity;
    if (activity.empty()) {
        auto resolved = Trim(adb.Shell({"cmd", "package", "resolve-activity", "--brief", o.package}));
        const auto newline = resolved.find_last_of('\n'); if (newline != std::string::npos) resolved = resolved.substr(newline + 1);
        activity = resolved;
    }
    std::vector<std::string> launch = o.launchHookReplacesStart ? SplitLaunch(o.launchHook) :
        std::vector<std::string>{"am", "start", "-n", activity};
    if (!o.arguments.empty()) launch.insert(launch.end(), {"--es", "args", o.arguments});
    if (!o.launchHookReplacesStart && !o.launchHook.empty())
        for (const auto& word : SplitLaunch(o.launchHook)) launch.push_back(word);
    adb.Shell(launch); st.launched = true; st.paused = true;
    Cancelled(adb);
    journal["launch"] = AndroidCommand(launch); journal["cleanup_state"] = "launched"; AtomicJson(p.journalPath, journal);
    st.pid = WaitForLaunchPid(adb, o.package, p.diagnostics);
    // Bounded port ownership: the journal is updated before each forward.
    for (uint16_t candidate = 39000; candidate < 39100; ++candidate) {
        const auto result = adb.TryShell({"true"}); // selected-device/authorization check before allocating
        Require(result.Success(), "jdwp_unavailable", "Device disconnected before JDWP setup");
        journal["forward_port"] = candidate; AtomicJson(p.journalPath, journal);
        const auto forward = adb.Run({"forward", "tcp:" + std::to_string(candidate), "jdwp:" + st.pid});
        if (forward.Success()) { st.port = candidate; break; }
    }
    Require(st.port != 0, "jdwp_unavailable", "No free bounded JDWP port was available");
    journal["cleanup_state"] = "forwarded"; AtomicJson(p.journalPath, journal);
    // JDWP is only the loader; the agent records without a host connection.
    const auto injection = o.injector ? o.injector("127.0.0.1", st.port, {{"library_path", p.remoteAgent},
        {"breakpoint_timeout_ms", 15000}, {"progress", true}}) : DefaultInjector("127.0.0.1", st.port, {{"library_path", p.remoteAgent}});
    std::ofstream(p.diagnostics, std::ios::app) << "JDWP " << injection.dump(2) << "\n";
    Require(injection.value("loaded", false) && injection.value("resumed", false), "native_initialization_failed",
        "Runtime.load() did not complete native initialization", injection);
    st.paused = false;
    adb.Run({"forward", "--remove", "tcp:" + std::to_string(st.port)}, {}, {}, true);
    st.port = 0;
    journal["forward_port"] = 0; AtomicJson(p.journalPath, journal);
}

struct AwaitOptions {
    std::string package, remoteStatus, jobId;
    std::string requestId;   // non-empty: only a record carrying this request ID counts (on-demand flow)
    std::string expectedPid; // non-empty: the app dying or restarting is `app_not_running`
    std::chrono::seconds timeout{180}, ackTimeout{15};
    std::chrono::milliseconds deviceLossGrace{10000};
    std::filesystem::path diagnostics;
};
// Bounded completion polling: a status record for another job or request ID is rejected.
Json AwaitStatus(const AdbConnection& adb, const AwaitOptions& w) {
    const auto begin = Clock::now();
    const auto deadline = begin + w.timeout;
    Json complete, latest;
    bool deadlineReached = false, acknowledged = false;
    // A lost device must fail fast and distinctly. A transient ADB error is tolerated for a short,
    // bounded window (the host adb server can restart); beyond it the job fails as device_disconnected
    // instead of waiting out the whole recording timeout.
    auto lastDeviceContact = Clock::now();
    while (Clock::now() < deadline) {
        Cancelled(adb);
        const auto status = adb.TryShell({"run-as", w.package, "sh", "-c", "cat " + QuoteAndroidArgument(w.remoteStatus) + " 2>/dev/null"});
        if (status.cancelled) break;
        // run-as/cat failing with an empty output while the shell itself works is a missing file;
        // a transport failure (device offline / not found / timeout) never reaches the device shell.
        const bool transportFailure = !status.Success() && (status.timedOut ||
            status.output.find("device offline") != std::string::npos ||
            status.output.find("no devices") != std::string::npos ||
            status.output.find("not found") != std::string::npos ||
            status.output.find("closed") != std::string::npos ||
            status.output.find("error: ") != std::string::npos);
        if (!transportFailure) lastDeviceContact = Clock::now();
        else if (Clock::now() - lastDeviceContact > w.deviceLossGrace) {
            std::ofstream(w.diagnostics, std::ios::app) << "device lost; last poll output: " << status.output << "\n";
            throw std::runtime_error("device_disconnected: Lost contact with " + adb.serial + " for more than " +
                std::to_string(std::chrono::duration_cast<std::chrono::seconds>(w.deviceLossGrace).count()) +
                " s while the trace was recording; no trace was published");
        }
        if (status.Success() && !status.output.empty()) {
            try {
                const auto candidate = Json::parse(status.output);
                // The agent writes an initial complete:false record; only a finalized record
                // (complete, or an explicit error) ends polling.
                if (candidate.value("job_id", "") == w.jobId && (w.requestId.empty() || candidate.value("request_id", "") == w.requestId)) {
                    latest = candidate; acknowledged = true;
                    if (candidate.value("complete", false) || !candidate.value("error_code", std::string{}).empty()) { complete = candidate; break; }
                }
            } catch (...) { std::ofstream(w.diagnostics, std::ios::app) << "stale/partial completion record: " << status.output << "\n"; }
        }
        if (!w.requestId.empty() && !acknowledged && Clock::now() - begin > w.ackTimeout)
            throw std::runtime_error("agent_unresponsive: The GLES agent did not acknowledge the capture request within " +
                std::to_string(w.ackTimeout.count()) + " s; the game may have been restarted without the agent");
        if (w.expectedPid.empty()) {
            const auto running = adb.TryShell({"pidof", w.package});
            if (running.cancelled) break; // reported as cancellation below, not as a missing process
            if (!running.Success() && Trim(running.output).empty()) break;
        } else {
            const auto running = adb.TryShell({"pidof", "-s", w.package});
            if (running.cancelled) break;
            const auto now = Trim(running.output);
            if (running.Success() ? now != w.expectedPid : now.empty())
                throw std::runtime_error("app_not_running: " + w.package + " exited or was restarted during the capture; the GLES session is no longer valid");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (Clock::now() >= deadline) deadlineReached = true;
    }
    Cancelled(adb); // a cancelled poll must never be reported as an incomplete trace
    if (complete.empty() || !complete.value("complete", false)) {
        const auto jobDir = w.remoteStatus.substr(0, w.remoteStatus.rfind('/'));
        const auto log = adb.TryShell({"run-as", w.package, "cat", jobDir + "/agent.log"}, true);
        if (log.Success()) std::ofstream(w.diagnostics, std::ios::app) << "agent.log:\n" << log.output << "\n";
    }
    if (!w.requestId.empty() && !complete.empty() && !complete.value("error_code", std::string{}).empty())
        throw std::runtime_error(complete.value("error_code", std::string{}) + ": The agent refused or failed the capture request (" +
            complete.value("limiting_reason", std::string{}) + ")");
    if (complete.empty() && deadlineReached)
        throw std::runtime_error("timeout: Agent did not finalize the trace within " + std::to_string(w.timeout.count()) +
            " s (frames recorded so far: " + std::to_string(latest.value("frame_count", 0)) + ")");
    if (complete.empty()) complete = latest;
    Require(!complete.empty(), "trace_incomplete", "Agent did not publish completion evidence before the bounded deadline", {{"diagnostics", U8(w.diagnostics)}});
    Require(complete.value("complete", false) && complete.value("job_id", "") == w.jobId,
        "trace_incomplete", "Agent reported an incomplete or stale GLES capture", complete);
    return complete;
}

struct PublishInput {
    std::string remoteTrace, remoteStatus, remoteLog; // relative to the app's data directory
    std::string baseName;                             // published trace is <baseName>.trace
    std::filesystem::path staging, outDir;
};
// Retrieve, hash, validate and atomically publish. Nothing is published unless every check passes.
GlesCaptureResult RetrieveAndPublish(const AdbConnection& adb, const GlesCaptureOptions& o, const Prepared& p,
                                     const Json& complete, const PublishInput& in) {
    Progress(o, "Retrieving and validating the bounded trace");
    std::filesystem::create_directories(in.staging);
    try {
        adb.Get(o.package, in.remoteTrace, in.staging / "capture.trace", complete.value("bytes", uint64_t{0}));
        adb.Get(o.package, in.remoteStatus, in.staging / "complete.json");
    } catch (const std::exception& error) {
        throw std::runtime_error(std::string("transfer_interrupted: ADB retrieval failed: ") + error.what());
    }
    const auto log = adb.TryShell({"run-as", o.package, "cat", in.remoteLog});
    if (log.Success()) std::ofstream(p.diagnostics, std::ios::app) << log.output << "\n";
    const auto sha = Sha256File(in.staging / "capture.trace", adb.cancel);
    const auto bytes = std::filesystem::file_size(in.staging / "capture.trace");
    ProcessRequest request{U8(o.validator), {"info", "--dump-frames", U8(in.staging / "capture.trace")}};
    request.timeout = std::chrono::seconds(60); request.outputLimit = 8 * 1024 * 1024;
    const auto parsed = RunProcess(request, adb.cancel);
    std::ofstream(p.diagnostics, std::ios::app) << "validator:\n" << parsed.output << "\nstderr/errors:\n";
    Require(parsed.Success(), "validator_failed", "Pinned apitrace validator could not parse the trace", {{"output", parsed.output}});
    const auto validatorResult = ParseGlesValidatorInfo(parsed.output);
    const auto verified = ValidateGlesComplete(complete, sha, bytes, validatorResult.info);
    // Atomically publish only after hash, completion, validator and counts pass.
    std::filesystem::create_directories(in.outDir);
    const auto trace = in.outDir / (in.baseName + ".trace");
    AtomicRename(in.staging / "capture.trace", trace);
    AtomicWrite(in.outDir / "complete.json", complete.dump(2));
    auto manifest = GlesManifest(o, complete, validatorResult, p.capability, sha, trace, p.diagnostics, p.journalPath, false);
    // The agent cannot read the Android version; the host measured it during preflight.
    manifest["android_version"] = "API " + p.sdk;
    manifest["shader_sources"]={{"requested",o.retainShaderSources},{"policy_supported",p.capability.value("source_retention_protocol",0)==1},{"policy_applied",complete.value("retain_shader_sources",false)}};
    manifest["replay"] = {{"initial_state", complete.value("full_history", false) ? "complete_history_baseline" : "window_only"},
                         {"warmup_frames", complete.value("warmup_frames", uint64_t{0})},
                         {"window_frames", complete.value("window_frames", complete.value("frame_count", uint64_t{0}))}};
    if (!adb.transport) {
        try {
            std::filesystem::create_directories(in.outDir / "frames");
            const auto shot = in.outDir / "frames/capture.png";
            const auto cap = adb.Run({"exec-out", "screencap", "-p"}, {}, shot, true);
            if (cap.Success() && std::filesystem::is_regular_file(shot) && std::filesystem::file_size(shot) > 64)
                manifest["trace"]["frame_preview"] = U8(shot);
            else { std::error_code ec; std::filesystem::remove(shot, ec); }
        } catch (...) {}
    }
    AtomicJson(in.outDir / "manifest.json", manifest);
    GlesCaptureResult result;
    result.trace = trace; result.manifest = in.outDir / "manifest.json"; result.complete = in.outDir / "complete.json";
    result.diagnostics = p.diagnostics; result.journal = p.journalPath; result.jobId = o.jobId; result.sha256 = sha;
    result.bytes = bytes; result.calls = verified.value("calls", 0); result.frames = verified.value("frames", 0);
    result.completeRecord = true; result.manifestJson = manifest;
    return result;
}
// Hand a request to the idle agent: written to a temporary name, then renamed so the agent never reads a partial file.
void SendControl(const AdbConnection& adb, const std::string& package, const std::string& remoteDir, const Json& request, bool cleanup) {
    const auto target = remoteDir + "/control.json";
    const auto script = "printf '%s' " + QuoteAndroidArgument(request.dump()) + " > " + QuoteAndroidArgument(target + ".tmp") +
        " && mv " + QuoteAndroidArgument(target + ".tmp") + " " + QuoteAndroidArgument(target);
    adb.Shell({"run-as", package, "sh", "-c", script}, cleanup);
}
void SendDiagnostics(const AdbConnection& adb, const std::string& package, const std::string& remoteDir,
                     const std::filesystem::path& job, const Json& request) {
    const auto target = remoteDir + "/diag-control.json";
    const auto text = request.dump();
    const auto& rules = request.at("rules");
    if (text.size() > 4096 || std::any_of(rules.begin(), rules.end(), [](const auto& rule) { return rule.value("view", "") == "custom"; })) {
        const auto staging = job / (".live-request-" + request.at("request_id").get<std::string>() + ".json");
        struct RequestCleanup {
            std::filesystem::path file;
            ~RequestCleanup() { std::error_code error; std::filesystem::remove(file, error); }
        } cleanup{staging};
        std::ofstream output(staging, std::ios::binary | std::ios::trunc);
        output << text;
        output.close();
        Require(bool(output), "invalid_request", "Could not stage the live diagnostics request");
        adb.Put(package, staging, target);
        return;
    }
    const auto script = "printf '%s' " + QuoteAndroidArgument(text) + " > " + QuoteAndroidArgument(target + ".tmp") +
        " && mv " + QuoteAndroidArgument(target + ".tmp") + " " + QuoteAndroidArgument(target);
    adb.Shell({"run-as", package, "sh", "-c", script});
}
std::string RandomId(const std::string& seed) {
    return Sha256Text(seed + std::to_string(Clock::now().time_since_epoch().count())).substr(0, 16);
}

} // namespace
// ---- Live shader diagnostics ---------------------------------------------------------------------------
std::vector<std::string> GlesLiveViews() { return {gles_live::rules::kViews, gles_live::rules::kViews + gles_live::rules::ViewCount()}; }
bool GlesLiveViewKnown(const std::string& view) { return gles_live::rules::KnownView(view); }
static_assert(kGlesLiveProtocol == gles_live::kProtocolVersion);
namespace {
bool CarriesShaderSource(const Json& value, bool custom = false) {
    for (const std::string key : {"source", "glsl", "shader", "shader_source", "fragment_source", "vertex_source", "fragment", "vertex", "code", "text"}) {
        if (custom && (key == "vertex_source" || key == "fragment_source")) continue;
        if (value.contains(key)) return true;
    }
    return false;
}
bool IdentityShaped(const std::string& value) {
    uint64_t context = 0, program = 0;
    std::string digest;
    return gles_live::rules::ParseIdentity(value, context, program, digest);
}

struct LiveTextureFile {
    gles_live::texture_payload::Layout layout;
    std::string pixels;
};

LiveTextureFile ReadLiveTexture(const std::filesystem::path& path) {
    using namespace gles_live::texture_payload;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto length = file.tellg();
    Require(length >= 24 && length <= std::streamoff(kMaxBytes + 1024 * 1024),
            "usage", "Texture file is unreadable or exceeds the replacement size limit");
    file.seekg(0);
    auto extension = path.extension().u8string();
    for (auto& c : extension) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (extension == ".astc") {
        std::string data(size_t(length), '\0');
        file.read(data.data(), std::streamsize(data.size()));
        const auto layout = ReadAstc(data);
        Require(bool(file) && layout.Bytes(), "usage", "Invalid 2D ASTC header, extent, block footprint or payload length");
        data.erase(0, kAstcHeaderBytes);
        return {layout, std::move(data)};
    }
    Require(extension == ".png", "usage", "Texture replacement accepts PNG or a 2D ASTC file");
    unsigned char header[24]{};
    file.read(reinterpret_cast<char*>(header), sizeof header);
    const auto dimension = [&](size_t index) {
        return (unsigned(header[index]) << 24) | (unsigned(header[index + 1]) << 16) |
               (unsigned(header[index + 2]) << 8) | unsigned(header[index + 3]);
    };
    const Layout layout{dimension(16), dimension(20), 0};
    Require(bool(file) && std::string_view(reinterpret_cast<const char*>(header), 8) == "\x89PNG\r\n\x1a\n" &&
            std::string_view(reinterpret_cast<const char*>(header + 12), 4) == "IHDR" && layout.Bytes(),
            "usage", "Invalid PNG header or texture dimensions greater than 4096");
    file.close();
    Image image;
    try { image = LoadImage(path); }
    catch (const std::exception& error) { throw std::runtime_error("usage: Could not decode the replacement PNG (" + std::string(error.what()) + ")"); }
    Require(image.width == layout.width && image.height == layout.height && image.rgba.size() == layout.Bytes(),
            "usage", "Decoded PNG dimensions or RGBA byte length do not match its header");
    const auto stride = size_t(image.width) * 4;
    std::string pixels(layout.Bytes(), '\0');
    for (unsigned y = 0; y < image.height; ++y) {
        const auto* row = image.rgba.data() + size_t(image.height - 1 - y) * stride;
        std::copy_n(row, stride, pixels.data() + size_t(y) * stride);
    }
    return {layout, std::move(pixels)};
}

Json TextureBatch(const GlesLiveDiagnosticsOptions& options) {
    if (options.textureBatch.empty()) {
        return Json::array({{{"identity", options.identity}, {"sampler", options.textureSampler},
                            {"texture_object", options.textureObject}, {"file", U8(options.textureFile)}}});
    }
    std::ifstream file(options.textureBatch, std::ios::binary | std::ios::ate);
    const auto bytes = file.tellg();
    Require(bytes > 0 && bytes <= 64 * 1024, "usage", "Texture batch is unreadable or exceeds 64 KiB");
    file.seekg(0);
    try { return Json::parse(file); }
    catch (const Json::exception&) { throw std::runtime_error("usage: Texture batch is not valid JSON"); }
}
} // namespace
std::vector<GlesLiveRule> ParseGlesLiveRules(const std::string& text) {
    Json document;
    try { document = Json::parse(text); }
    catch (const std::exception& error) { throw std::runtime_error(std::string("usage: rule-set file is not valid JSON: ") + error.what()); }
    Json array;
    if (document.is_array()) array = document;
    else if (document.is_object() && document.contains("rules") && document["rules"].is_array()) array = document["rules"];
    else throw std::runtime_error("usage: rule-set file must be a JSON array of rules or an object with a \"rules\" array");
    if (document.is_object()) {
        if (document.contains("schema") && document["schema"] != "gles-live-rules/1")
            throw std::runtime_error("usage: unsupported rule-set schema; expected gles-live-rules/1");
        if (CarriesShaderSource(document))
            throw std::runtime_error("usage: shader source requires an explicit custom rule");
    }
    using namespace gles_live::rules;
    if (array.size() > kMaxRules) throw std::runtime_error("usage: a rule set is limited to " + std::to_string(kMaxRules) + " rules");
    std::vector<GlesLiveRule> rules;
    std::bitset<kProgramIdColors> usedSlots;
    for (const auto& item : array) {
        if (!item.is_object()) throw std::runtime_error("usage: every rule must be a JSON object");
        GlesLiveRule rule;
        if (!item.contains("view") || !item["view"].is_string() || item["view"].get<std::string>().empty())
            throw std::runtime_error("usage: every rule needs a \"view\"");
        rule.view = item["view"].get<std::string>();
        const bool custom = rule.view == "custom";
        if (CarriesShaderSource(item, custom)) throw std::runtime_error("usage: shader source requires an explicit custom rule");
        if (!GlesLiveViewKnown(rule.view)) {
            if (rule.view == "triangle_density") throw std::runtime_error("usage: Use live-density to sample projected triangle density");
            if (rule.view == "screen_size") throw std::runtime_error("usage: live screen_size is unavailable; it requires measuring projected primitives");
            throw std::runtime_error("usage: unknown built-in view \"" + rule.view + "\"");
        }
        if (item.contains("enabled")) {
            if (!item["enabled"].is_boolean()) throw std::runtime_error("usage: rule \"enabled\" must be true or false");
            rule.enabled = item["enabled"].get<bool>();
        }
        const auto text = [&](const char* key, std::string& out, size_t limit) {
            if (!item.contains(key) || item[key].is_null()) return;
            if (!item[key].is_string()) throw std::runtime_error(std::string("usage: rule \"") + key + "\" must be a string");
            out = item[key].get<std::string>();
            if (out.size() > limit) throw std::runtime_error(std::string("usage: rule \"") + key + "\" is too long");
            if (!gles_live::rules::SafeText(out, limit)) throw std::runtime_error(std::string("usage: rule \"") + key + "\" has unsupported control characters");
            if (out.find_first_of("\r\n") != std::string::npos && key != std::string("match"))
                throw std::runtime_error(std::string("usage: rule \"") + key + "\" must be a single line");
        };
        if (item.contains("all") && !item["all"].is_null()) {
            if (!item["all"].is_boolean()) throw std::runtime_error("usage: rule \"all\" must be true or false");
            rule.all = item["all"].get<bool>();
        }
        text("match", rule.match, 256);
        text("identity", rule.identity, 96);
        text("varying", rule.varying, 64);
        if (rule.enabled && !rule.all && rule.match.empty() && rule.identity.empty())
            throw std::runtime_error("usage: an enabled rule must select programs by \"match\" text, by \"identity\", or with \"all\": true");
        if (!rule.identity.empty() && !IdentityShaped(rule.identity))
            throw std::runtime_error("usage: rule identity must be \"<context>:<program>:<digest>\" or \"<program>:<digest>\" with a decimal program name and hexadecimal context/digest");
        if (!rule.varying.empty())
            for (unsigned char c : rule.varying)
                if (!std::isalnum(c) && c != '_') throw std::runtime_error("usage: rule \"varying\" must be a GLSL identifier");
        if (item.contains("scale") && !item["scale"].is_null()) {
            if (!item["scale"].is_number()) throw std::runtime_error("usage: rule \"scale\" must be a number");
            rule.scale = item["scale"].get<double>();
            if (!(rule.scale > 0.0 && rule.scale <= 4096.0)) throw std::runtime_error("usage: rule \"scale\" must be in (0, 4096]");
        }
        if (item.contains("draw_fbo")) {
            const auto& fbo = item.at("draw_fbo");
            if (!fbo.is_number_integer() || (!fbo.is_number_unsigned() && fbo.get<int64_t>() < 0) ||
                fbo.get<uint64_t>() > UINT32_MAX)
                throw std::runtime_error("usage: draw_fbo must be an unsigned 32-bit framebuffer name");
            rule.drawFbo = fbo.get<uint32_t>();
        }
        if (item.contains("auto_scale") && (item["auto_scale"] != true || rule.view != "uv_density" || rule.scale != 0))
            throw std::runtime_error("usage: auto_scale requires uv_density without a fixed scale");
        if (item.contains("inherit_inputs")) {
            if (!custom || !item.contains("fragment_source") || !item["inherit_inputs"].is_boolean())
                throw std::runtime_error("usage: inherit_inputs must be a boolean and requires a custom fragment stage");
            rule.inheritInputs = item["inherit_inputs"].get<bool>();
        }
        if (item.contains("color")) {
            uint32_t color = 0;
            if (!ColorView(rule.view) || !item["color"].is_string() || !ParseColor(item["color"].get_ref<const std::string&>(), color))
                throw std::runtime_error("usage: color must be #RRGGBB and is only used by solid or tint");
            rule.color = FormatColor(color);
        }
        if (item.contains("strength")) {
            if (rule.view != "tint" || !item["strength"].is_number() || !(item["strength"] >= 0 && item["strength"] <= 1))
                throw std::runtime_error("usage: strength must be a number in [0, 1] and is only used by tint");
            rule.strength = item["strength"].get<double>();
        }
        if (rule.view == "program_id") {
            uint64_t context = 0, program = 0;
            std::string digest;
            if (!gles_live::rules::ParseIdentity(rule.identity, context, program, digest) || !context ||
                rule.all || !rule.match.empty() || !rule.varying.empty() || rule.scale != 0 ||
                !item.contains("color_slot") || !item["color_slot"].is_number_integer() ||
                item["color_slot"] < 1 || item["color_slot"] > kProgramIdColors)
                throw std::runtime_error("usage: program_id requires one full context:program:digest identity and color_slot in [1, " + std::to_string(kProgramIdColors) + "]");
            rule.colorSlot = item["color_slot"].get<int>();
            if (rule.enabled && usedSlots.test(rule.colorSlot - 1)) throw std::runtime_error("usage: each enabled program_id rule needs a unique color_slot");
            if (rule.enabled) usedSlots.set(rule.colorSlot - 1);
        } else if (item.contains("color_slot")) {
            throw std::runtime_error("usage: color_slot is only used by program_id");
        }
        if (custom) {
            const bool vertex = item.contains("vertex_source"), fragment = item.contains("fragment_source");
            uint64_t context = 0, program = 0;
            std::string digest;
            if (vertex == fragment || !ParseIdentity(rule.identity, context, program, digest) || !context || digest == "0000000000000000" ||
                rule.all || !rule.match.empty() || !rule.varying.empty() || rule.scale != 0)
                throw std::runtime_error("usage: custom requires a full program identity and a single vertex or fragment stage");
            const auto& source = item.at(vertex ? "vertex_source" : "fragment_source");
            if (!source.is_string() || !ValidShaderSource(source.get_ref<const std::string&>()))
                throw std::runtime_error("usage: custom GLSL must be nonempty text of at most 128 KiB without embedded control bytes");
            (vertex ? rule.vertexSource : rule.fragmentSource) = source.get<std::string>();
        }
        rules.push_back(rule);
    }
    return rules;
}
Json GlesLiveRulesJson(const std::vector<GlesLiveRule>& rules) {
    Json array = Json::array();
    for (const auto& rule : rules) {
        Json item{{"enabled", rule.enabled}, {"view", rule.view}};
        if (rule.all) item["all"] = true;
        if (!rule.match.empty()) item["match"] = rule.match;
        if (!rule.identity.empty()) item["identity"] = rule.identity;
        if (!rule.varying.empty()) item["varying"] = rule.varying;
        if (rule.drawFbo) item["draw_fbo"] = *rule.drawFbo;
        if (rule.scale > 0) item["scale"] = rule.scale;
        else if (rule.view == "uv_density") item["auto_scale"] = true;
        if (rule.inheritInputs) item["inherit_inputs"] = true;
        if (rule.colorSlot) item["color_slot"] = rule.colorSlot;
        if (!rule.color.empty()) item["color"] = rule.color;
        if (rule.strength) item["strength"] = *rule.strength;
        if (!rule.vertexSource.empty()) item["vertex_source"] = rule.vertexSource;
        if (!rule.fragmentSource.empty()) item["fragment_source"] = rule.fragmentSource;
        array.push_back(item);
    }
    return array;
}
Json GlesLiveRequestJson(const std::string& requestId, const std::string& action, const std::vector<GlesLiveRule>& rules) {
    return {{"schema", kGlesLiveControlSchema}, {"protocol_version", kGlesLiveProtocol}, {"request_id", requestId},
            {"action", action}, {"rules", GlesLiveRulesJson(rules)}};
}
int GlesLiveAgentProtocol(const Json& capability) {
    if (!capability.is_object()) return 0;
    return capability.value("live_shader_diagnostics_protocol", 0);
}
GlesLiveSessionInfo ReadGlesLiveSession(const std::filesystem::path& session) {
    GlesLiveSessionInfo info;
    info.journal = ResolveJournal(session);
    Require(std::filesystem::is_regular_file(info.journal), "no_session", "No GLES session journal at " + U8(info.journal));
    const auto journal = LoadJson(info.journal);
    Require(journal.value("schema", 0) == kGlesJournalSchema, "invalid_json", "Unsupported GLES recovery journal schema");
    const auto state = journal.value("cleanup_state", "");
    Require(journal.value("mode", "") == "session" && !journal.value("restored", false) &&
            (state == "session_ready" || state == "history_consumed"),
            "no_session", "No open on-demand GLES session in " + U8(info.journal) + "; run capture android-gles start first");
    info.serial = journal.value("serial", "");
    info.package = journal.value("package", "");
    info.jobId = journal.value("job_id", "");
    info.pid = journal.value("pid", "");
    const auto safeName = [](const std::string& name) {
        return !name.empty() && name != "." && name != ".." && std::all_of(name.begin(), name.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '_' || c == '-' || c == '.';
        });
    };
    Require(!info.serial.empty() && safeName(info.package) && safeName(info.jobId) && !info.pid.empty() &&
            std::all_of(info.pid.begin(), info.pid.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }),
            "invalid_json", "Invalid GLES session serial, package, job ID or PID");
    info.agent = journal.value("agent_identity", Json::object());
    const auto protocol = GlesLiveAgentProtocol(info.agent);
    Require(journal.value("live_diagnostics", false) && protocol == kGlesLiveProtocol,
            "missing_capability", "The session reports live diagnostics protocol " + std::to_string(protocol) +
            "; this host requires " + std::to_string(kGlesLiveProtocol) + ". Start with a matching GLES agent and --live-diagnostics.");
    info.observedDraws = journal.value("hook_profile", "full") == "full" &&
        info.agent.value("live_inventory_coverage_protocol", 0) == gles_live::kInventoryCoverageProtocolVersion;
    info.programInspection = info.agent.value("live_program_inspection_protocol", 0) == gles_live::kProgramInspectionProtocolVersion;
    info.textureInspection = info.agent.value("live_texture_inspection_protocol", 0) == gles_live::kTextureInspectionProtocolVersion;
    info.drawFbo = info.agent.value("live_draw_fbo", false);
    info.uvChecker = info.agent.value("live_uv_density_pattern", "") == "checkerboard";
    info.conditionalRules = info.agent.value("live_conditional_rules", false);
    info.highlight = info.agent.value("live_highlight", false) && info.observedDraws;
    info.flashHighlight = info.highlight && info.agent.value("live_program_id_flash", false);
    info.programIdOverlay = info.flashHighlight && info.agent.value("live_program_id_overlay", false);
    info.replacementEvidence = info.observedDraws && info.agent.value("live_replacement_evidence_protocol", 0) == 1;
    // Both need the observed-draw inventory: the target evidence rides its pages and the scope is
    // only meaningful when draw targets are actually observed.
    info.drawTargetEvidence = info.observedDraws &&
        info.agent.value("live_draw_target_evidence_protocol", 0) == gles_live::kDrawTargetEvidenceProtocolVersion;
    info.programIdScope = info.programIdOverlay &&
        info.agent.value("live_program_id_scope_protocol", 0) == gles_live::kProgramIdScopeProtocolVersion;
    return info;
}

namespace {
void CheckLiveProcess(const AdbConnection& adb, const GlesLiveSessionInfo& session) {
    Require(!adb.serial.empty() && session.serial == adb.serial, "wrong_device", "GLES session belongs to another device");
    Cancelled(adb);
    const auto alive = adb.TryShell({"pidof", "-s", session.package});
    if (!alive.Success()) {
        Cancelled(adb);
        const auto connected = adb.TryShell({"true"});
        Cancelled(adb);
        Require(connected.Success(), "device_disconnected", "The GLES session device is unreachable. Reconnect before retrying.");
    }
    const auto running = alive.Success() ? Trim(alive.output) : std::string{};
    Require(running == session.pid, "app_not_running", session.package +
            " is not running with the session's agent (expected pid " + session.pid + "); run capture android-gles stop, then start again");
}
}

GlesLiveSessionInfo ValidateGlesLiveSession(const AdbConnection& adb, const std::filesystem::path& path) {
    const auto session = ReadGlesLiveSession(path);
    CheckLiveProcess(adb, session);
    return session;
}

GlesLiveDiagnosticsResult GlesLiveDiagnostics(const AdbConnection& adb, const GlesLiveDiagnosticsOptions& options,
                                              const std::string& action) {
    Require(action == "list" || action == "apply" || action == "clear" || action == "status" || action == "screenshot" ||
            action == "highlight" || action == "density" || action == "inspect" || action == "texture-apply" ||
            action == "texture-clear" || action == "texture-list" || action == "program-id-overlay" || action == "program-id-flash",
            "usage", "Unknown live diagnostics action '" + action + "'");
    const auto session = ReadGlesLiveSession(options.session);
    Require(!adb.serial.empty() && session.serial == adb.serial, "wrong_device", "GLES session belongs to another device");
    Require((options.expectedJobId.empty() || options.expectedJobId == session.jobId) &&
            (options.expectedPid.empty() || options.expectedPid == session.pid),
            "no_session", "The attached GLES session journal has changed; open the new session explicitly");
    const auto& package = session.package;
    const auto& expectedPid = session.pid;
    const auto& jobId = session.jobId;
    const auto& agent = session.agent;
    const auto remoteDir = "files/gles-" + jobId;
    const auto job = session.journal.parent_path();
    const auto diagnostics = job / "diagnostics.log";
    if (options.expectedGeneration)
        Require((action == "apply" || action == "clear") && session.conditionalRules,
                "missing_capability", "Generation-checked shader rules require an updated GLES agent");
    if (!options.ruleEdit.empty())
        Require(action == "apply" && options.expectedGeneration &&
                (options.ruleEdit == "prepend" || options.ruleEdit == "revert"), "usage", "Invalid generation-owned shader edit");
    const bool flashing = action == "program-id-flash";
    if (action == "highlight" || flashing) {
        Require(session.highlight, "missing_capability", "Temporary highlights require an updated GLES agent and full draw hooks");
        if (flashing) Require(session.flashHighlight, "missing_capability", "Flashing Locate requires an updated GLES agent");
        Require(!options.highlightFbo || session.drawFbo, "missing_capability", "The agent cannot scope a highlight by framebuffer");
    }
    if (action == "program-id-overlay") Require(session.programIdOverlay, "missing_capability", "Program ID requires an updated GLES agent");
    if (action == "density" || action == "inspect" || action == "highlight" || flashing) {
        uint64_t context = 0, program = 0;
        std::string digest;
        Require(gles_live::rules::ParseIdentity(options.identity, context, program, digest) && context && digest != "0000000000000000",
                "usage", "live-" + action + " requires a full identity with a resolved fragment digest");
    }
    if (action == "density") {
        Require(options.tileSize >= 1 && options.tileSize <= 256, "usage", "--tile-size must be in [1, 256]");
        Require(agent.value("live_triangle_density_protocol", 0) == gles_live::kDensityProtocolVersion,
                "missing_capability", "The session's agent does not support live triangle density");
    }
    if (action == "inspect")
        Require(agent.value("live_program_inspection_protocol", 0) == gles_live::kProgramInspectionProtocolVersion,
                "missing_capability", "The session's agent cannot inspect live programs. Start with an updated agent.");
    if (options.thumbnailOnly)
        Require(action == "inspect" && !options.textureSampler.empty() && !options.textureFullSize,
                "usage", "Thumbnail-only inspection requires a bounded sampler preview");
    if (action == "inspect" && !options.textureSampler.empty()) {
        Require(options.textureSampler.size() <= 1023 && options.textureMip.value_or(0) <= 31 &&
                options.textureLayer <= 65535 && options.textureFace <= 5, "usage", "Invalid texture preview selection");
        Require(agent.value("live_texture_inspection_protocol", 0) == gles_live::kTextureInspectionProtocolVersion,
                "missing_capability", "The session's agent cannot inspect live textures. Start with an updated agent.");
        if (options.textureFullSize)
            Require(agent.value("live_texture_full_size", false), "missing_capability",
                    "The session's agent cannot export full-size live textures. Start with an updated agent.");
    }
    if (action == "texture-apply" || action == "texture-clear" || action == "texture-list")
        Require(agent.value("live_texture_replacement_protocol", 0) == gles_live::kTextureReplacementProtocolVersion,
                "missing_capability", "The session's agent cannot replace live textures. Start with an updated agent.");
    if (action == "list" && (options.inventoryDrawn || options.inventoryUnlisted || options.inventoryFrames ||
                             options.inventoryLimit || !options.inventoryCursor.empty()))
        Require(agent.value("live_inventory_coverage_protocol", 0) == gles_live::kInventoryCoverageProtocolVersion,
                "missing_capability", "The session's agent does not support paged draw inventories. Start with an updated agent.");
    const auto id = options.requestId.empty() ? RandomId(jobId + action) : options.requestId;
    Require(id.size() <= 64 && std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; }),
            "usage", "A request ID may only contain letters, digits, '-' and '_'");
    const auto rules = action == "apply" ? ParseGlesLiveRules(GlesLiveRulesJson(options.rules).dump()) : std::vector<GlesLiveRule>{};
    if (std::any_of(rules.begin(), rules.end(), [](const GlesLiveRule& rule) { return rule.drawFbo.has_value(); }))
        Require(agent.value("live_draw_fbo", false), "missing_capability",
                "The session's GLES agent cannot scope shader rules by draw framebuffer. Start with an updated agent.");
    if (std::any_of(rules.begin(), rules.end(), [](const GlesLiveRule& rule) { return rule.enabled && rule.view == "uv_density"; }))
        Require(agent.value("live_uv_density_pattern", "") == "checkerboard",
                "missing_capability", "The session's GLES agent does not provide the live UV checkerboard. Start with the updated agent.");
    if (std::any_of(rules.begin(), rules.end(), [](const GlesLiveRule& rule) { return rule.view == "uv_density" && rule.scale == 0; }))
        Require(agent.value("live_uv_density_auto_scale", false),
                "missing_capability", "The session's agent cannot adapt the UV checker scale. Specify a numeric scale or start with an updated agent.");
    if (std::any_of(rules.begin(), rules.end(), [](const GlesLiveRule& rule) { return rule.inheritInputs; }))
        Require(agent.value("live_inherit_fragment_inputs", false),
                "missing_capability", "The session's agent cannot inherit fragment inputs. Start with an updated agent.");
    auto request = GlesLiveRequestJson(id, action, rules);
    if (options.expectedGeneration) request["expected_generation"] = *options.expectedGeneration;
    if (!options.ruleEdit.empty()) request["rule_edit"] = options.ruleEdit;
    if (action == "highlight" || flashing) {
        request["identity"] = options.identity;
        if (options.highlightFbo) request["draw_fbo"] = *options.highlightFbo;
        if (flashing) {
            if (!options.overlayLeaseId.empty()) request["lease_id"] = options.overlayLeaseId;
        }
    }
    if (action == "program-id-overlay") {
        request["lease_id"] = options.overlayLeaseId;
        if (options.overlayLeaseMs) request["lease_ms"] = options.overlayLeaseMs;
        if (options.expectedOverlayEpoch) request["expected_lease_epoch"] = *options.expectedOverlayEpoch;
        request["assignments"] = Json::array();
        for (size_t i = 0; i < options.overlayAssignments.size(); ++i) {
            const auto& [identity, slot] = options.overlayAssignments[i];
            Json item{{"identity", identity}, {"color_slot", slot}};
            // A render-side scope is only sent to an agent that advertises it. An older agent
            // would ignore or reject the field, and silently coloring every draw of the identity
            // would attribute a HUD-only program to the scene.
            if (i < options.overlayAssignmentFbos.size() && options.overlayAssignmentFbos[i]) {
                Require(session.programIdScope, "missing_capability",
                        "This agent cannot scope a Program ID assignment by draw framebuffer");
                item["draw_fbo"] = *options.overlayAssignmentFbos[i];
            }
            request["assignments"].push_back(std::move(item));
        }
    }
    std::vector<LiveTextureFile> textureFiles;
    if (action == "texture-apply") {
        using namespace gles_live::rules;
        const auto batch = TextureBatch(options);
        Require(batch.is_array() && !batch.empty() && batch.size() <= kMaxTextureOverrides, "usage",
                "Texture batch must be an array with between one and eight entries");
        request["textures"] = Json::array();
        size_t total = 0;
        const auto parent = std::filesystem::absolute(options.textureBatch.empty() ? std::filesystem::current_path()
                                                                                : options.textureBatch).parent_path();
        for (const auto& item : batch) {
            Require(item.is_object() && item.size() == 4 && item.contains("identity") && item["identity"].is_string() &&
                    item.contains("sampler") && item["sampler"].is_string() && item.contains("texture_object") &&
                    item["texture_object"].is_number_integer() && item.contains("file") && item["file"].is_string() &&
                    !item["file"].get_ref<const std::string&>().empty(), "usage",
                    "Each texture entry needs identity, sampler, texture_object and file");
            auto path = std::filesystem::u8path(item["file"].get<std::string>());
            if (!options.textureBatch.empty() && path.is_relative()) path = parent / path;
            auto file = ReadLiveTexture(path);
            total += file.pixels.size();
            Require(total <= kMaxTextureOverrideBytes, "usage", "Texture batch exceeds 128 MiB of upload data");
            request["textures"].push_back({{"identity", item["identity"]}, {"texture_sampler", item["sampler"]},
                {"texture_object", item["texture_object"]}, {"texture_width", file.layout.width},
                {"texture_height", file.layout.height}, {"texture_astc", file.layout.astc}, {"texture_sha256", Sha256Text(file.pixels)}});
            textureFiles.push_back(std::move(file));
        }
        const auto checked = Parse(request.dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(checked.valid, "usage", checked.error);
    }
    if (action == "texture-clear" && !options.textureOverrideId.empty()) {
        Require(gles_live::rules::TextureDigest(options.textureOverrideId), "usage", "Invalid texture override ID");
        request["texture_override_id"] = options.textureOverrideId;
    }
    if (action == "list") {
        if (options.inventoryDrawn) request["inventory_drawn"] = true;
        if (options.inventoryUnlisted) request["inventory_unlisted"] = true;
        if (options.inventoryFrames) request["inventory_frames"] = options.inventoryFrames;
        if (options.inventoryLimit) request["inventory_limit"] = options.inventoryLimit;
        if (!options.inventoryCursor.empty()) request["inventory_cursor"] = options.inventoryCursor;
    }
    const auto encodedRequest = request.dump();
    Require(encodedRequest.size() <= gles_live::rules::kMaxRequestBytes, "usage", "Live diagnostics request exceeds 1 MiB");
    if (action == "program-id-overlay" || flashing) {
        const auto checked = gles_live::rules::Parse(encodedRequest, kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(checked.valid, "usage", checked.error);
    }
    const auto label = options.label.empty() ? "shot" : options.label;
    if (action == "screenshot")
        Require(label.size() <= 64 && std::all_of(label.begin(), label.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; }),
                "usage", "A screenshot label may only contain letters, digits, '-' and '_'");

    DeviceLock lock(adb.serial, adb.cancel); // per command: other tools may use the device between actions
    CheckLiveProcess(adb, session);

    if (!options.thumbnailOnly && action != "status" && !(action == "program-id-overlay" && options.expectedOverlayEpoch))
        std::ofstream(diagnostics, std::ios::app) << "live " << action << " " << id << "\n";
    // The answer to a request, read from the agent's status file until it names this request.
    const auto await = [&](const std::string& requestId, const Json& request) {
        SendDiagnostics(adb, package, remoteDir, job, request);
        const auto begin = Clock::now();
        const auto deadline = begin + options.timeout;
        Json status;
        while (Clock::now() < deadline) {
            Cancelled(adb);
            const auto read = adb.TryShell({"run-as", package, "sh", "-c", "cat " + QuoteAndroidArgument("/data/data/" + package + "/" + remoteDir + "/diag-status.json") + " 2>/dev/null"});
            if (read.cancelled) break;
            if (read.Success() && !read.output.empty()) {
                try {
                    const auto candidate = Json::parse(read.output);
                    if (candidate.value("request_id", "") == requestId) { status = candidate; break; }
                } catch (...) {}
            }
            if (Clock::now() - begin > options.ackTimeout) {
                const auto now = Trim(adb.TryShell({"pidof", "-s", package}).output);
                if (now != expectedPid) throw std::runtime_error("app_not_running: " + package + " exited or was restarted; the GLES session is no longer valid");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        Cancelled(adb); // a cancelled wait must never be reported as an agent refusal
        if (status.empty())
            throw std::runtime_error("agent_unresponsive: The GLES agent did not answer the live diagnostics request within " +
                                     std::to_string(options.timeout.count()) + " s; the game may have been restarted without the agent");
        if (!status.value("ok", false)) {
            const auto code = status.value("error_code", std::string{"agent_rejected"});
            const auto message = status.value("error", std::string{"The agent rejected the live diagnostics request"});
            if (code == "unsupported_schema" || code == "unsupported_protocol_version" || code == "draw_scope_unavailable")
                throw std::runtime_error("missing_capability: " + message);
            if (code == "density_unavailable" || code == "inspection_unavailable" || code == "texture_unavailable" ||
                code == "inventory_unavailable" || code == "inventory_cursor_expired" || code == "texture_conflict" ||
                code == "rule_conflict" || code == "highlight_unavailable" || code == "highlight_busy" ||
                code == "program_id_unavailable" || code == "program_id_conflict" || code == "program_id_invalid")
                throw std::runtime_error(code + ": " + message);
            throw std::runtime_error("invalid_request: " + message);
        }
        Require(status.value("schema", "") == kGlesLiveStatusSchema && status.value("protocol_version", 0) == kGlesLiveProtocol,
                "missing_capability", "The session's agent returned an unsupported live diagnostics status version");
        Require(status.value("action", "") == request.value("action", ""), "invalid_request",
                "The agent answered a different action for this request ID; use a fresh request ID");
        if (request.value("action", "") == "apply") {
            const auto& sent = request.at("rules");
            const auto accepted = status.value("rules", Json::array());
            const auto edit = request.value("rule_edit", "");
            const bool countMatches = accepted.is_array() &&
                (edit == "prepend" ? !accepted.empty() : edit == "revert" || accepted.size() == sent.size());
            Require(countMatches, "rule_ack_mismatch", "The agent acknowledged a different number of rules than requested");
            if (request.contains("expected_generation")) {
                const auto expected = request.at("expected_generation").get<uint64_t>();
                Require(status.value("generation", uint64_t{0}) == expected + 1, "rule_conflict",
                        "Another client changed the shader rules before this update could be confirmed");
            }
            for (size_t i = 0; i < sent.size(); ++i) {
                for (auto it = sent[i].begin(); it != sent[i].end(); ++it) {
                    const bool source = it.key() == "vertex_source" || it.key() == "fragment_source";
                    const auto key = source ? it.key() + "_sha256" : it.key();
                    const Json expected = source ? Json(Sha256Text(it.value().get_ref<const std::string&>())) : it.value();
                    Require(accepted[i].contains(key) && accepted[i][key] == expected,
                            "rule_ack_mismatch", "The agent acknowledged different rule parameters; run live-clear before retrying");
                }
            }
        }
        return status;
    };

    if (!textureFiles.empty()) {
        std::vector<std::filesystem::path> locals;
        std::vector<std::string> remoteCleanup{"run-as", package, "rm", "-f"};
        const auto clean = [&] {
            std::error_code ignored;
            for (const auto& path : locals) std::filesystem::remove(path, ignored);
            if (remoteCleanup.size() > 4) adb.TryShell(remoteCleanup, true);
        };
        GlesLiveDiagnosticsResult result;
        result.requestId = id;
        result.action = action;
        try {
            for (size_t i = 0; i < textureFiles.size(); ++i) {
                const auto name = gles_live::rules::TextureUploadFile(id, i);
                const auto& local = locals.emplace_back(job / ("." + name));
                const auto& remote = remoteCleanup.emplace_back(remoteDir + "/" + name);
                std::ofstream file(local, std::ios::binary | std::ios::trunc);
                file.write(textureFiles[i].pixels.data(), textureFiles[i].pixels.size());
                file.close();
                Require(bool(file), "transfer_interrupted", "Could not stage the replacement texture");
                adb.Put(package, local, remote);
            }
            result.status = await(id, request);
            const auto applied = result.status.value("texture_overrides", Json::array());
            for (const auto& sent : request.at("textures")) {
                Require(std::any_of(applied.begin(), applied.end(), [&](const Json& row) {
                    return row.value("identity", "") == sent["identity"] && row.value("uniform", "") == sent["texture_sampler"] &&
                           row.value("original_texture", 0u) == sent["texture_object"] && row.value("sha256", "") == sent["texture_sha256"];
                }), "rule_ack_mismatch", "The agent did not acknowledge the entire texture batch");
            }
        } catch (...) {
            try { clean(); } catch (...) {}
            throw;
        }
        clean();
        return result;
    }

    if (action == "inspect") {
        auto request = GlesLiveRequestJson(id, action, {});
        request["identity"] = options.identity;
        if (!options.textureSampler.empty()) {
            request["texture_sampler"] = options.textureSampler;
            if (options.textureMip) request["texture_mip"] = *options.textureMip;
            if (options.textureFullSize) request["texture_full_size"] = true;
            request["texture_layer"] = options.textureLayer;
            request["texture_face"] = options.textureFace;
        }
        const auto status = await(id, request);
        GlesLiveDiagnosticsResult result;
        result.requestId = id;
        result.action = action;
        if (options.thumbnailOnly)
            result.thumbnail = ReadGlesLiveThumbnail(adb, package, remoteDir, options.identity,
                status.at("program_inspection"), options.textureSampler, result.program);
        else
            result.program = SaveGlesProgramInspection(adb, package, remoteDir,
                options.inspectionArtifacts.empty() ? job : options.inspectionArtifacts, id, options.identity,
                status.at("program_inspection"), options.textureSampler);
        return result;
    }

    if (action == "density") {
        const auto directory = job / "live";
        const auto stem = directory / ("density-" + id);
        const auto positions = std::filesystem::u8path(stem.u8string() + "-positions.bin");
        const auto record = std::filesystem::u8path(stem.u8string() + ".json");
        const auto image = std::filesystem::u8path(stem.u8string() + ".png");
        const auto stagedImage = std::filesystem::u8path(image.u8string() + ".partial");
        Require(!std::filesystem::exists(record) && !std::filesystem::exists(image) && !std::filesystem::exists(positions),
                "usage", "Density output already exists; use a fresh request ID");
        auto request = GlesLiveRequestJson(id, action, {});
        request["identity"] = options.identity;
        const auto status = await(id, request);
        const auto& sample = status.at("density_sample");
        const auto function = sample.value("function", "");
        Require(sample.value("schema", "") == "gles-live-density-sample/1" && sample.value("identity", "") == options.identity &&
                (function == "glDrawArrays" || function == "glDrawElements"), "density_unavailable", "Invalid live density sample metadata");
        const auto vertices = sample.at("vertices").get<size_t>();
        Require(vertices >= 3 && vertices % 3 == 0 && vertices <= gles_live::kMaxDensityVertices && sample.at("viewport").size() == 4,
                "density_unavailable", "Invalid live density sample size");
        const auto viewport = sample.at("viewport").get<std::array<int, 4>>();
        const auto remote = remoteDir + "/diag-density.bin";
        std::filesystem::create_directories(directory);
        Json receipt;
        try {
            adb.Get(package, remote, positions, vertices * 4 * sizeof(float));
            adb.TryShell({"run-as", package, "rm", "-f", remote});
            auto measured = MeasureGlesTriangleDensity(positions, vertices, viewport, options.tileSize, adb.cancel);
            measured.summary["identity"] = options.identity;
            measured.summary["function"] = function;
            measured.summary["sample"] = {{"format", "float32x4-le"}, {"vertices", vertices}, {"file", positions.filename().u8string()}};
            WritePng(stagedImage, measured.heatmap);
            Cancelled(adb);
            AtomicRename(stagedImage, image);
            auto report = measured.summary;
            report["tile_counts"] = std::move(measured.tiles);
            AtomicJson(record, report);
            receipt = std::move(measured.summary);
            receipt["positions"] = U8(positions);
            receipt["image"] = U8(image);
            receipt["record"] = U8(record);
        } catch (...) {
            std::error_code ignored;
            for (const auto& path : {positions, stagedImage, image, record}) std::filesystem::remove(path, ignored);
            throw;
        }
        GlesLiveDiagnosticsResult result;
        result.requestId = id; result.action = action; result.density = std::move(receipt);
        return result;
    }

    if (action == "screenshot") {
        // The result is the device screen, taken with the existing ADB path, with the rule set in
        // effect and the counters at that moment recorded beside it.
        const auto directory = job / "live";
        const auto stem = directory / (label + "-" + id);
        const auto image = std::filesystem::path(stem.u8string() + ".png");
        const auto recordPath = std::filesystem::path(stem.u8string() + ".json");
        Require(!std::filesystem::exists(image) && !std::filesystem::exists(recordPath), "usage",
                "Screenshot already exists; use a fresh request ID");
        const auto status = await(id, GlesLiveRequestJson(id, "status", {}));
        std::filesystem::create_directories(directory);
        try {
            auto screen = ReadGlesDeviceScreen(adb);
            Cancelled(adb);
            AtomicWrite(image, screen.png);
        } catch (const std::exception& error) {
            auto pending = image; pending += ".partial";
            std::error_code ignored;
            std::filesystem::remove(pending, ignored);
            Cancelled(adb);
            throw std::runtime_error(std::string("screenshot_failed: ") + error.what() + "; the session is still running");
        }
        Json record{{"schema", "gles-live-screenshot/1"}, {"request_id", id}, {"label", label},
            {"image", U8(image)}, {"captured_utc", std::chrono::system_clock::now().time_since_epoch().count()},
            {"note", "A screenshot of the device taken while the game was running; this is not a replayed frame."},
            {"rule_set", status.value("rules", Json::array())}, {"generation", status.value("generation", 0)},
            {"counters", status.value("counters", Json::object())}, {"texture_override", status.value("texture_override", Json())},
            {"texture_overrides", status.value("texture_overrides", Json::array())}};
        try { AtomicJson(recordPath, record); }
        catch (...) {
            std::error_code ignored;
            std::filesystem::remove(image, ignored);
            throw;
        }
        GlesLiveDiagnosticsResult result;
        result.requestId = id; result.action = action; result.status = status; result.screenshot = image; result.record = recordPath;
        return result;
    }

    GlesLiveDiagnosticsResult result;
    result.requestId = id; result.action = action;
    result.status = await(id, request);
    return result;
}

namespace {
GlesCaptureOptions Normalize(const AdbConnection& adb, GlesCaptureOptions o) {
    Require(o.enabled, "missing_capability", "Android GLES capture is disabled pending real-device acceptance");
    if (o.serial.empty()) o.serial = adb.serial;
    if (o.jobId.empty()) o.jobId = RandomId(o.serial + o.package);
    Require(std::filesystem::is_regular_file(o.agent) && std::filesystem::is_regular_file(o.validator), "missing_capability", "A compatible GLES agent and pinned apitrace validator are required");
    return o;
}


} // namespace

GlesCaptureResult CaptureAndroidGles(const AdbConnection& adb, const GlesCaptureOptions& input) {
    auto o = Normalize(adb, input);
    o.mode = "oneshot";
    Require(o.frames > 0 && o.frames <= 1000000, "usage", "Frame count must be 1 to 1,000,000");
    Require(!(o.durationMs && o.byteLimit && o.frames > 1000), "usage", "Conflicting capture bounds");
    DeviceLock lock(adb.serial);
    Json journal;
    auto p = Prepare(adb, o, journal);
    LaunchState st;
    try {
        LaunchAndInject(adb, o, p, journal, st);
        journal["cleanup_state"] = "recording"; AtomicJson(p.journalPath, journal);
        AwaitOptions wait;
        wait.package = o.package; wait.remoteStatus = p.remote + "/complete.json"; wait.jobId = o.jobId;
        wait.timeout = o.timeout; wait.deviceLossGrace = o.deviceLossGrace; wait.diagnostics = p.diagnostics;
        const auto complete = AwaitStatus(adb, wait);
        auto result = RetrieveAndPublish(adb, o, p, complete, {RemoteJobDirectory(o) + "/capture.trace", RemoteJobDirectory(o) + "/complete.json",
            RemoteJobDirectory(o) + "/agent.log", o.jobId, p.staging, p.job});
        if (st.launched) adb.Stop(o.package);
        st.launched = false;
        auto recovery = RestoreGlesJournal(adb, p.journalPath, o.progress);
        std::ofstream(p.diagnostics, std::ios::app) << "recovery: " << recovery.dump(2) << "\n";
        result.restored = recovery.value("restored", false);
        result.manifestJson["device_state_restored"] = result.restored;
        AtomicJson(result.manifest, result.manifestJson);
        return result;
    } catch (...) {
        std::string cleanupWarning;
        try {
            if (st.port) adb.Run({"forward", "--remove", "tcp:" + std::to_string(st.port)}, {}, {}, true);
            if (st.launched || st.paused) adb.Stop(o.package);
            auto recovery = RestoreGlesJournal(adb, p.journalPath, o.progress);
            std::ofstream(p.diagnostics, std::ios::app) << "recovery: " << recovery.dump(2) << "\n";
        } catch (const std::exception& error) { cleanupWarning = error.what(); }
        std::ofstream(p.diagnostics, std::ios::app) << "cleanup warning: " << cleanupWarning << "\n";
        throw;
    }
}

GlesSessionResult StartAndroidGles(const AdbConnection& adb, const GlesCaptureOptions& input) {
    auto o = Normalize(adb, input);
    o.mode = "idle"; // hooks only; nothing is serialized until a trigger arms a bounded recording
    const auto liveProtocol = GlesLiveAgentProtocol(ReadGlesAgentCapability(o.agent, adb.cancel));
    if (o.liveDiagnostics) {
        // A host never drives an agent that does not implement the protocol.
        Require(liveProtocol == kGlesLiveProtocol, "missing_capability",
                "The configured GLES agent does not implement live shader diagnostics protocol " + std::to_string(kGlesLiveProtocol));
        // A live session keeps the capture path's full hook coverage, so per-program draw counts are
        // available. The narrower "live" profile is opt-in (--hook-profile live).
    }
    DeviceLock lock(adb.serial); // held for this command only; the session itself is owned by the journal
    Json journal;
    auto p = Prepare(adb, o, journal);
    LaunchState st;
    try {
        LaunchAndInject(adb, o, p, journal, st);
        // The debug-app wait flag is device-global; once the agent is loaded it only gets in the way (a relaunch of
        // the game would block on a debugger that never attaches). Restore the previous value right away.
        const auto previous = journal.value("previous_debug_app", std::string{"null"});
        if (previous == "null" || previous.empty()) ClearDebugApp(adb); else SetDebugApp(adb, previous, false);
        journal["debug_app_restored"] = true;
        journal["pid"] = st.pid; journal["captures"] = Json::array(); journal["cleanup_state"] = "session_ready";
        journal["hook_profile"] = o.hookProfile; journal["hook_draws"] = o.hookDraws;
        journal["live_diagnostics"] = o.liveDiagnostics && liveProtocol == kGlesLiveProtocol;
        AtomicJson(p.journalPath, journal);
        std::ofstream(p.diagnostics, std::ios::app) << "session ready pid " << st.pid << " hook_profile " << o.hookProfile
            << " live_diagnostics " << (journal["live_diagnostics"].get<bool>() ? "true" : "false") << "\n";
        GlesSessionResult result;
        result.jobId = o.jobId; result.directory = p.job; result.journal = p.journalPath; result.diagnostics = p.diagnostics;
        result.pid = st.pid; result.serial = o.serial; result.package = o.package;
        result.liveDiagnostics = journal["live_diagnostics"].get<bool>();
        result.liveProtocol = liveProtocol;
        result.hookProfile = o.hookProfile;
        result.drawCounts = o.hookProfile == "full" || o.hookDraws;
        result.hookProfile = journal.value("hook_profile", o.hookProfile);
        return result;
    } catch (...) {
        std::string cleanupWarning;
        try {
            if (st.port) adb.Run({"forward", "--remove", "tcp:" + std::to_string(st.port)}, {}, {}, true);
            if (st.launched || st.paused) adb.Stop(o.package);
            auto recovery = RestoreGlesJournal(adb, p.journalPath, o.progress);
            std::ofstream(p.diagnostics, std::ios::app) << "recovery: " << recovery.dump(2) << "\n";
        } catch (const std::exception& error) { cleanupWarning = error.what(); }
        std::ofstream(p.diagnostics, std::ios::app) << "cleanup warning: " << cleanupWarning << "\n";
        throw;
    }
}

GlesCaptureResult TriggerAndroidGles(const AdbConnection& adb, const GlesTriggerOptions& t) {
    const auto journalPath = ResolveJournal(t.session);
    Require(std::filesystem::is_regular_file(journalPath), "no_session", "No GLES session journal at " + U8(journalPath));
    auto journal = LoadJson(journalPath);
    Require(journal.value("schema", 0) == kGlesJournalSchema, "invalid_json", "Unsupported GLES recovery journal schema");
    Require(journal.value("serial", "") == adb.serial, "wrong_device", "GLES session belongs to another device");
    Require(journal.value("mode", "") == "session" && !journal.value("restored", false) && journal.value("cleanup_state", "") == "session_ready",
        "no_session", "No open on-demand GLES session in " + U8(journalPath) + "; run capture android-gles start first");
    Require(t.frames > 0 && t.frames <= 1000000, "usage", "Frame count must be 1 to 1,000,000");
    Require(std::filesystem::is_regular_file(t.validator), "missing_capability", "The pinned apitrace validator is required");
    GlesCaptureOptions o;
    o.package = journal.at("package").get<std::string>(); o.serial = adb.serial; o.jobId = journal.at("job_id").get<std::string>();
    o.validator = t.validator; o.frames = t.frames; o.durationMs = t.durationMs; o.byteLimit = t.byteLimit;
    o.progress = t.progress; o.enabled = true; o.retainShaderSources=journal.value("retain_shader_sources",true);
    const auto validator = InspectGlesValidator({{"apitrace", U8(t.validator)}}, adb.cancel);
    Require(validator.available, "missing_capability", "Pinned apitrace 14.0 validator is unavailable");
    DeviceLock lock(adb.serial, adb.cancel); // per command: other tools may use the device between triggers
    const auto expectedPid = journal.value("pid", std::string{});
    const auto alive = adb.TryShell({"pidof", "-s", o.package});
    if (!alive.Success()) {
        Cancelled(adb);
        const auto connected = adb.TryShell({"true"});
        Cancelled(adb);
        if (!connected.Success()) {
            journal["recovery_pending"] = "device_unreachable";
            AtomicJson(journalPath, journal);
            throw std::runtime_error("device_disconnected: The GLES session device is unreachable. Reconnect before retrying the trigger or restoring the session.");
        }
    }
    const auto running = alive.Success() ? Trim(alive.output) : std::string{};
    Require(!running.empty() && running == expectedPid, "app_not_running",
        o.package + " is not running with the session's agent (expected pid " + expectedPid + "); run capture android-gles stop, then start again");
    Prepared p;
    p.capability = journal.value("agent_identity", Json::object());
    p.sdk = Trim(adb.Shell({"getprop", "ro.build.version.sdk"}));
    p.job = journalPath.parent_path(); p.journalPath = journalPath; p.diagnostics = p.job / "diagnostics.log";
    p.remote = RemoteAbsolute(o);
    const auto id = t.requestId.empty() ? RandomId(o.jobId) : t.requestId;
    const auto remoteDir = RemoteJobDirectory(o);
    const auto statusName = "status-" + id + ".json", traceName = "capture-" + id + ".trace";
    p.staging = p.job / (".staging-" + id);
    const auto outDir = p.job / ("capture-" + id);
    bool sent = false;
    try {
        Progress(o, "Arming a " + std::to_string(t.frames) + "-frame GLES capture");
        std::ofstream(p.diagnostics, std::ios::app) << "trigger " << id << " frames " << t.frames << "\n";
        // A cancellation can arrive after the atomic control write but before
        // its acknowledgement. The cleanup targets only this request ID.
        sent = true;
        SendControl(adb, o.package, remoteDir, {{"schema", "gles-agent-control/1"}, {"request_id", id}, {"action", "arm"},
            {"frames", t.frames}, {"max_bytes", t.byteLimit}, {"duration_ms", t.durationMs}}, false);
        AwaitOptions wait;
        wait.package = o.package; wait.remoteStatus = p.remote + "/" + statusName; wait.jobId = o.jobId; wait.requestId = id;
        wait.expectedPid = expectedPid; wait.timeout = t.timeout; wait.ackTimeout = t.ackTimeout;
        wait.deviceLossGrace = t.deviceLossGrace; wait.diagnostics = p.diagnostics;
        const auto complete = AwaitStatus(adb, wait);
        auto result = RetrieveAndPublish(adb, o, p, complete, {remoteDir + "/" + traceName, remoteDir + "/" + statusName,
            remoteDir + "/agent.log", id, p.staging, outDir});
        result.manifestJson["session"] = {{"mode", "on_demand"}, {"request_id", id}, {"agent_pid", expectedPid}};
        AtomicJson(result.manifest, result.manifestJson);
        // The trace is safely on the host; free the device-side copy unless explicit diagnostics retain it.
        if (!t.retainDeviceFiles)
            adb.TryShell({"run-as", o.package, "rm", "-f", remoteDir + "/" + traceName, remoteDir + "/" + statusName}, true);
        std::error_code ignored; std::filesystem::remove_all(p.staging, ignored);
        journal = LoadJson(journalPath);
        journal.erase("recovery_pending");
        if (journal.value("full_history", false)) journal["cleanup_state"] = "history_consumed";
        journal["captures"].push_back({{"request_id", id}, {"directory", U8(outDir)}, {"trace", U8(result.trace)}, {"frames", result.frames}});
        AtomicJson(journalPath, journal);
        result.journal = journalPath;
        return result;
    } catch (...) {
        // A failed or abandoned request must not leave the agent recording: ask it to finish, then drop its files.
        try {
            if (sent) {
                SendControl(adb, o.package, remoteDir, {{"schema", "gles-agent-control/1"}, {"request_id", id + "f"}, {"action", "finish"}, {"target", id}}, true);
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                if (!t.retainDeviceFiles)
                    adb.TryShell({"run-as", o.package, "rm", "-f", remoteDir + "/" + traceName, remoteDir + "/" + statusName}, true);
            }
        } catch (...) {}
        std::error_code ignored; std::filesystem::remove_all(p.staging, ignored);
        throw;
    }
}

Json StopAndroidGles(const AdbConnection& adb, const std::filesystem::path& session,
                     const std::function<void(const std::string&)>& progress) {
    const auto journalPath = ResolveJournal(session);
    DeviceLock lock(adb.serial, adb.cancel);
    return RestoreGlesJournal(adb, journalPath, progress); // force-stops the game and removes every owned path
}
} // namespace gfx
