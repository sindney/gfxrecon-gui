#include "capture/gles_capture.h"
#include "core/artifacts.h"
#include "core/log.h"
#include "platform/device_lock.h"
#include "capture/live_capture.h"
#include "platform/jdwp.h"
#include <algorithm>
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
Json DefaultInjector(const std::string& host, uint16_t port, const Json& request,
    const std::function<void(JdwpClient&,uint64_t)>& beforeLoad={},bool earlyOnly=false,const std::atomic_bool* cancellation=nullptr) {
    std::atomic_bool localCancel{false};
    JdwpClient client(MakeTcpJdwpChannel(), cancellation?cancellation:&localCancel, std::chrono::seconds(20));
    try { client.Connect(host, port); }
    catch (const JdwpError& error) { throw std::runtime_error(error.code + ": " + error.what()); }
    JdwpInjectOptions options;
    options.libraryPath = request.at("library_path").get<std::string>();
    options.breakpoints = DefaultGlesBreakpoints(!earlyOnly);
    bool actionPerformed=false;
    if(beforeLoad)options.beforeLoad=[&](JdwpClient& client,uint64_t thread){beforeLoad(client,thread);actionPerformed=true;};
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
    return {{"loaded", result.loaded}, {"action_performed",actionPerformed},{"resumed", result.resumed}, {"breakpoint", result.breakpoint},
            {"thread", result.thread}, {"diagnostics", result.diagnostics}};
}
} // namespace

Json GlesAgentConfig(const GlesCaptureOptions& o, const std::string& remote, const std::string& agentSha256) {
    Json config = {{"schema", "gles-agent-config/1"}, {"serial", o.serial}, {"package", o.package}, {"job_id", o.jobId},
        {"trace_path", remote + "/capture.trace"}, {"status_path", remote + "/complete.json"},
        {"diagnostic_path", remote + "/agent.log"}, {"library_path", remote + "/libgles-agent.so"},
        {"sha256", agentSha256}, {"frame_limit", o.frames}, {"call_limit", 0}, {"byte_limit", o.byteLimit},
        {"duration_ms", o.durationMs}, {"flush_ms", o.flushMs}, {"mode", o.mode},
        {"full_history", o.fullHistory}, {"retain_shader_sources",o.retainShaderSources},{"history_max_bytes", o.historyMaxBytes}, {"history_duration_ms", o.historyDurationMs}};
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
// Stage the agent and its config, launch the app waiting for a debugger, inject over JDWP and release the forward.
// On return the app is running with the agent loaded (recording at once for "oneshot", idle for "idle").
void LaunchAndInject(const AdbConnection& adb, const GlesCaptureOptions& o, Prepared& p, Json& journal, LaunchState& st,bool withAgent=true) {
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
    st.pid = Trim(adb.Shell({"pidof", "-s", o.package}));
    Require(!st.pid.empty(), "jdwp_unavailable", "Launched app did not expose a JDWP PID");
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
    const auto injection = o.injector ? o.injector("127.0.0.1", st.port, {{"library_path", withAgent?p.remoteAgent:std::string{}},
        {"breakpoint_timeout_ms", 15000}, {"progress", true}}) : DefaultInjector("127.0.0.1", st.port, {{"library_path", p.remoteAgent}});
    std::ofstream(p.diagnostics, std::ios::app) << "JDWP " << injection.dump(2) << "\n";
    Require(injection.value(withAgent?"loaded":"action_performed", false) && injection.value("resumed", false), "native_initialization_failed",
        withAgent?"Runtime.load() did not complete native initialization":"Application source collection did not finish", injection);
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
std::string RandomId(const std::string& seed) {
    return Sha256Text(seed + std::to_string(Clock::now().time_since_epoch().count())).substr(0, 16);
}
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
        AtomicJson(p.journalPath, journal);
        std::ofstream(p.diagnostics, std::ios::app) << "session ready pid " << st.pid << "\n";
        GlesSessionResult result;
        result.jobId = o.jobId; result.directory = p.job; result.journal = p.journalPath; result.diagnostics = p.diagnostics;
        result.pid = st.pid; result.serial = o.serial; result.package = o.package;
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

Json CollectAndroidGlesProgramCache(const AdbConnection& adb,const GlesCaptureOptions& input,const std::string& source,const std::string& shaderDatabase){
    auto options=Normalize(adb,input);options.fullHistory=false;options.mode="idle";
    const auto prefix="/sdcard/Android/data/"+options.package+"/files/ProgramBinaryCache/";
    Require(source.rfind(prefix,0)==0&&source.find("..") == std::string::npos&&source.find_first_of("\r\n\\")==std::string::npos,"usage","Expected an owned application ProgramBinaryCache file");
    const auto basename=source.substr(prefix.size());Require(basename.rfind("GLSL_",0)==0&&basename.find('/')==std::string::npos,"usage","Expected a GLSL program cache basename");
    const auto running=adb.TryShell({"pidof",options.package});if(!running.Success()&&!Trim(running.output).empty())throw std::runtime_error("device_disconnected: "+running.output);
    Require(Trim(running.output).empty(),"app_running","Stop the game before collecting its protected shader cache");
    Json receipt=Json::object();
    const auto external=prefix.substr(0,prefix.size()-std::string("ProgramBinaryCache/").size());
    if(!shaderDatabase.empty())Require(shaderDatabase.rfind(external+"UE4Game/",0)==0&&shaderDatabase.find("..")==std::string::npos&&shaderDatabase.size()>std::string("/Saved/preloadshader.sqlite").size()&&shaderDatabase.substr(shaderDatabase.size()-std::string("/Saved/preloadshader.sqlite").size())=="/Saved/preloadshader.sqlite","usage","Expected an application-owned shader code database");
    options.injector=[&](const std::string& host,uint16_t port,const Json& request){
        return DefaultInjector(host,port,request,[&](JdwpClient& client,uint64_t thread){
            client.SetSingleThreadedInvocations(false);
            struct RestoreInvokeMode{JdwpClient& client;~RestoreInvokeMode(){client.SetSingleThreadedInvocations(true);}} restoreMode{client};
            auto note=[&](const std::string& message){client.AppendDiagnostic(message);std::ofstream(JobDirectory(options)/"diagnostics.log",std::ios::app)<<message<<"\n";};
            note("Source cache: resolving Java file classes at Application.onCreate");
            auto findClass=[&](const std::string& signature){
                auto classes=client.ClassesBySignature(signature);
                if(classes.empty()){
                    const auto type=client.ClassesBySignature("Ljava/lang/Class;").at(0);const auto methods=client.Methods(type.refType);
                    const auto method=std::find_if(methods.begin(),methods.end(),[](const auto& m){return m.name=="forName"&&m.signature=="(Ljava/lang/String;)Ljava/lang/Class;";});
                    Require(method!=methods.end(),"jdwp_unavailable","Class.forName is unavailable");auto name=signature.substr(1,signature.size()-2);std::replace(name.begin(),name.end(),'/','.');
                    client.InvokeStatic(type.refType,thread,method->id,{{'L',client.CreateString(name),0}});classes=client.ClassesBySignature(signature);
                }
                Require(!classes.empty(),"jdwp_unavailable","Java file class unavailable: "+signature);return classes.front();
            };
            auto method=[&](uint64_t type,const char* name,const char* signature){const auto methods=client.Methods(type);for(const auto& m:methods)if(m.name==name&&m.signature==signature)return m.id;throw JdwpError("jdwp_unavailable",std::string("Java file method unavailable: ")+name);};
            const auto inType=findClass("Ljava/io/FileInputStream;"),outType=findClass("Ljava/io/FileOutputStream;"),channelType=findClass("Ljava/nio/channels/FileChannel;");
            uint64_t in=0,out=0;
            auto close=[&]{if(out){try{client.Invoke(out,thread,outType.refType,method(outType.refType,"close","()V"),{});}catch(...){}out=0;}if(in){try{client.Invoke(in,thread,inType.refType,method(inType.refType,"close","()V"),{});}catch(...){}in=0;}};
            auto copy=[&](const std::string& from,const char* name){
                const auto destination=RemoteAbsolute(options)+"/source-"+name;const auto host=JobDirectory(options)/name;
                try{
                    note("Source cache: opening "+from);in=client.NewInstance(inType.refType,thread,method(inType.refType,"<init>","(Ljava/lang/String;)V"),{{'L',client.CreateString(from),0}});
                    const auto bytes=client.Invoke(in,thread,inType.refType,method(inType.refType,"available","()I"),{}).result.integer;
                    Require(bytes>0&&bytes<=256ll*1024*1024,"source_cache_limit","Shader cache exceeds the 256 MiB collection bound");
                    out=client.NewInstance(outType.refType,thread,method(outType.refType,"<init>","(Ljava/lang/String;)V"),{{'L',client.CreateString(destination),0}});
                    note("Source cache: transferring "+std::to_string(bytes)+" bytes inside the app context");
                    const auto inputChannel=client.Invoke(in,thread,inType.refType,method(inType.refType,"getChannel","()Ljava/nio/channels/FileChannel;"),{}).result.object;
                    const auto outputChannel=client.Invoke(out,thread,outType.refType,method(outType.refType,"getChannel","()Ljava/nio/channels/FileChannel;"),{}).result.object;
                    const auto transfer=method(channelType.refType,"transferTo","(JJLjava/nio/channels/WritableByteChannel;)J");int64_t copied=0;unsigned rounds=0;
                    while(copied<bytes){Cancelled(adb);Require(++rounds<=1024,"source_cache_limit","Application file copy exceeded its bounded transfer count");
                        const auto count=client.Invoke(inputChannel,thread,channelType.refType,transfer,{{'J',0,copied},{'J',0,bytes-copied},{'L',outputChannel,0}}).result.integer;
                        Require(count>0&&count<=bytes-copied,"source_cache_changed","Application shader cache changed or stopped transferring");copied+=count;
                    }close();
                    if(options.progress)options.progress("Retrieving genuine application shader source data");
                    auto partial=host;partial+=".partial";adb.Get(options.package,destination,partial,uint64_t(bytes));
                    Require(std::filesystem::file_size(partial)==uint64_t(bytes),"source_cache_changed","Copied shader cache size does not match its debugger receipt");
                    AtomicRename(partial,host);return Json{{"source_path",from},{"path",host.u8string()},{"bytes",bytes},{"sha256",Sha256File(host)}};
                }catch(...){close();throw;}
            };
            receipt=copy(source,"program-cache.bin");receipt["schema"]="gfx-gles-source-cache/1";receipt["package"]=options.package;receipt["serial"]=adb.serial;receipt["read_at"]="Application.onCreate before native engine initialization";
            if(!shaderDatabase.empty())receipt["shader_database"]=copy(shaderDatabase,"preloadshader.sqlite");
        },true,adb.cancel);
    };
    DeviceLock lock(adb.serial,adb.cancel);Json journal;auto prepared=Prepare(adb,options,journal);LaunchState launch;
    try{LaunchAndInject(adb,options,prepared,journal,launch,false);RestoreGlesJournal(adb,prepared.journalPath,options.progress);receipt["restored"]=true;AtomicJson(JobDirectory(options)/"source-cache.json",receipt);return receipt;}
    catch(...){if(std::filesystem::is_regular_file(prepared.journalPath))try{RestoreGlesJournal(adb,prepared.journalPath,options.progress);}catch(...){}throw;}
}

Json StopAndroidGles(const AdbConnection& adb, const std::filesystem::path& session,
                     const std::function<void(const std::string&)>& progress) {
    const auto journalPath = ResolveJournal(session);
    DeviceLock lock(adb.serial, adb.cancel);
    return RestoreGlesJournal(adb, journalPath, progress); // force-stops the game and removes every owned path
}
} // namespace gfx
