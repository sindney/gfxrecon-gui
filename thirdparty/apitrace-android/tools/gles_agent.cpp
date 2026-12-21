#include "gles_agent.hpp"
#include "gles_hook_profile.hpp"
#include "gles_hook_table.hpp"
#include "gles_live_diagnostics.hpp"
#include "sha256.h"
#include "xhook.h"
#include "trace_writer_local.hpp"

#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace gfx::gles_agent {
namespace {
constexpr const char* kTag = "GLES_AGENT";
// xhook compiles patterns with POSIX basic regex (no alternation or groups). Application
// modules live under /data (app lib dir, app-private files); platform and vendor libraries
// (/system, /vendor, /apex) are deliberately left unpatched.
constexpr const char* kAppModulePattern = "^/data/.*\\.so$";
constexpr auto kControlPoll = std::chrono::milliseconds(50);

std::mutex g_mutex;     // arm/finalize state. Render threads never take it while holding the writer mutex.
std::mutex g_logMutex;  // diagnostics file only
// True only while a bounded recording is armed. The patched apitrace writer consults it on every
// traced GL/EGL call and takes a lock-free skip path when it is false, so the idle cost is one
// atomic load per call.
std::atomic<bool> g_recording{false};
struct Bounds { uint64_t frames = 1, calls = 0, bytes = 0, durationMs = 0; };
Bounds g_bounds;
std::string g_requestId, g_activeTrace, g_activeStatus, g_state = "idle";
std::atomic<uint64_t> g_calls{0};
std::atomic<uint64_t> g_frames{0};
std::atomic<uint64_t> g_writerBytes{0};
std::chrono::steady_clock::time_point g_start;
Config g_config;
void* g_self = nullptr;
void* g_tracer = nullptr;
std::string g_limiter;
std::string g_error;
size_t g_hooks = 0, g_resolved = 0, g_refreshes = 0, g_unresolved = 0;
std::string g_handledRequest;
std::atomic<bool> g_historyArmed{false};
bool g_historyFinished = false;
uint64_t g_prefixFrames = 0;
std::string g_historyOutput;
std::chrono::steady_clock::time_point g_historyStart;

// The profile as the agent reports it: the configured name, or "prefixes" when a bring-up
// diagnostic prefix list overrides the selection.
std::string ProfileName() {
    return g_config.symbolPrefixes.empty() ? g_config.hookProfile : "prefixes";
}
hook_profile::Profile HookProfile() {
    hook_profile::Profile profile;
    profile.name = g_config.hookProfile;
    profile.draws = g_config.hookDraws;
    profile.symbolPrefixes = g_config.symbolPrefixes;
    return profile;
}

std::string Trim(std::string value) {
    const char* ws = " \t\r\n";
    const auto first = value.find_first_not_of(ws);
    const auto last = value.find_last_not_of(ws);
    return first == std::string::npos ? "" : value.substr(first, last - first + 1);
}
static std::string Hex64Bytes(const uint8_t* data, size_t size) {
    static const char* hex = "0123456789abcdef"; std::string out; out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) { out += hex[data[i] >> 4]; out += hex[data[i] & 15]; }
    return out;
}
static uint64_t StatFileSize(const char* path) { struct stat value{}; return stat(path, &value) == 0 ? (uint64_t)value.st_size : 0; }
static std::string Sha256HexFile(const char* path) { uint8_t digest[32]; gles_sha256_file(path, digest); return Hex64Bytes(digest, 32); }
std::string JsonString(const std::string& value, const std::string& fallback = "") {
    std::string out;
    for (unsigned char c : value) {
        if (c == '"' || c == '\\') { out += '\\'; out += (char)c; }
        else if (c < 0x20) { char hex[7]; snprintf(hex, sizeof hex, "\\u%04x", c); out += hex; }
        else out += (char)c;
    }
    return out.empty() ? fallback : out;
}
std::string JsonField(const std::string& text, const std::string& key) {
    const auto quoted = '"' + key + '"';
    const auto at = text.find(quoted);
    if (at == std::string::npos) return {};
    const auto colon = text.find(':', at + quoted.size());
    if (colon == std::string::npos) return {};
    auto value = colon + 1;
    while (value < text.size() && isspace((unsigned char)text[value])) ++value;
    if (value >= text.size()) return {};
    if (text[value] == '"') {
        std::string out; ++value;
        for (; value < text.size(); ++value) {
            if (text[value] == '"') return out;
            if (text[value] == '\\' && value + 1 < text.size()) { out += text[++value]; continue; }
            out += text[value];
        }
        return {};
    }
    const auto end = text.find_first_of(",}\n\r ", value);
    return Trim(text.substr(value, end == std::string::npos ? std::string::npos : end - value));
}
uint64_t JsonNumber(const std::string& text, const std::string& key, uint64_t fallback) {
    const auto value = JsonField(text, key);
    if (value.empty()) return fallback;
    char* end = nullptr;
    const auto number = strtoull(value.c_str(), &end, 10);
    return end && *end == 0 ? number : fallback;
}
bool AbsolutePrivatePath(const std::string& path) {
    return path.size() > 8 && path.rfind("/data/data/", 0) == 0 && path.find("..") == std::string::npos &&
           path.find('\'') == std::string::npos && path.find('\n') == std::string::npos;
}
std::string Parent(const std::string& path) {
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? "" : path.substr(0, slash);
}
// Request IDs become file names, so only a conservative alphabet is accepted.
bool SafeRequestId(const std::string& id) {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
}

void AtomicWrite(const std::string& path, const std::string& contents) {
    const auto pending = path + ".partial";
    { std::ofstream out(pending, std::ios::binary | std::ios::trunc); out << contents; out.flush(); if (!out) return; }
    rename(pending.c_str(), path.c_str());
}
std::string StatusJson(bool complete) {
    const auto bytes = static_cast<uint64_t>(StatFileSize(g_activeTrace.c_str()));
    const auto calls = g_calls.load(), frames = g_frames.load();
    std::ostringstream out;
    out << "{\"schema\":\"" << kStatusSchema << "\",\"complete\":" << (complete ? "true" : "false")
        << ",\"state\":\"" << g_state << "\",\"request_id\":\"" << JsonString(g_requestId) << "\""
        << ",\"backend\":\"" << kBackend << "\",\"api\":\"" << kApi << "\""
        << ",\"serial\":\"" << JsonString(g_config.serial) << "\",\"package\":\"" << JsonString(g_config.package) << "\""
        << ",\"job_id\":\"" << JsonString(g_config.jobId) << "\",\"pid\":" << getpid()
        << ",\"agent_version\":\"" << kAgentVersion << "\",\"serializer_version\":\"" << kSerializerVersion << "\""
        << ",\"frame_count\":" << frames << ",\"call_count\":" << calls << ",\"bytes\":" << bytes
        << ",\"full_history\":" << (g_config.history ? "true" : "false")
        << ",\"retain_shader_sources\":" << (g_config.retainShaderSources ? "true" : "false")
        << ",\"warmup_frames\":" << g_prefixFrames
        << ",\"window_frames\":" << (frames >= g_prefixFrames ? frames - g_prefixFrames : 0)
        << ",\"sha256\":\"" << (complete ? Sha256HexFile(g_activeTrace.c_str()) : std::string()) << "\""
        << ",\"status_path\":\"" << JsonString(g_activeStatus) << "\",\"trace_path\":\"" << JsonString(g_activeTrace) << "\""
        << ",\"limiting_reason\":\"" << JsonString(g_limiter) << "\",\"error_code\":\"" << JsonString(g_error) << "\""
        << ",\"diagnostics_path\":\"" << JsonString(g_config.diagnosticPath) << "\""
        << ",\"hook_profile\":\"" << JsonString(ProfileName()) << "\""
        << ",\"hook_draws\":" << (g_config.hookDraws ? "true" : "false")
        << ",\"live_diagnostics\":" << (g_config.liveDiagnostics ? "true" : "false")
        << ",\"live_diagnostics_protocol\":\"" << kDiagnosticsProtocol << "\""
        << ",\"hooks_installed\":" << g_hooks << ",\"symbols_resolved\":" << g_resolved
        << ",\"module_refreshes\":" << g_refreshes << ",\"unresolved_symbols\":" << g_unresolved << "}";
    return out.str();
}
} // namespace

std::string JsonEscape(const std::string& value) { return JsonString(value); }
extern "C" bool gfx_gles_agent_recording(void) { return g_recording.load(std::memory_order_acquire); }

Config ParseConfig(const std::string& text) {
    Config c;
    c.schema = JsonField(text, "schema").empty() ? kConfigSchema : JsonField(text, "schema");
    c.serial = JsonField(text, "serial"); c.package = JsonField(text, "package"); c.jobId = JsonField(text, "job_id");
    c.tracePath = JsonField(text, "trace_path"); c.statusPath = JsonField(text, "status_path");
    c.diagnosticPath = JsonField(text, "diagnostic_path"); c.libraryPath = JsonField(text, "library_path");
    c.agentSha256 = JsonField(text, "sha256");
    if (const auto mode = JsonField(text, "mode"); !mode.empty()) c.mode = mode;
    c.history = JsonField(text, "full_history") == "true";
    c.retainShaderSources = JsonField(text,"retain_shader_sources") != "false";
    c.historyMaxBytes = JsonNumber(text, "history_max_bytes", 536870912);
    c.historyDurationMs = JsonNumber(text, "history_duration_ms", 180000);
    if (const auto v = JsonField(text, "hooks"); !v.empty()) c.hooks = v;
    if (const auto v = JsonField(text, "refresh"); !v.empty()) c.refresh = v;
    if (const auto v = JsonField(text, "symbol_prefixes"); !v.empty()) c.symbolPrefixes = v;
    if (const auto v = JsonField(text, "hook_profile"); !v.empty()) c.hookProfile = v;
    c.hookDraws = JsonField(text, "hook_draws") == "true";
    c.liveDiagnostics = JsonField(text, "live_diagnostics") == "true";
    c.frameLimit = JsonNumber(text, "frame_limit", 1);
    c.callLimit = JsonNumber(text, "call_limit", 0);
    c.byteLimit = JsonNumber(text, "byte_limit", 0);
    c.durationMs = JsonNumber(text, "duration_ms", 0);
    c.flushMs = static_cast<uint32_t>(JsonNumber(text, "flush_ms", 250));
    // Key=value fallback is useful to pin configuration before JDWP's Runtime.load.
    if (text.find('{') == std::string::npos) {
        std::istringstream lines(text); std::string line;
        while (std::getline(lines, line)) {
            const auto equals = line.find('='); if (equals == std::string::npos) continue;
            const auto key = Trim(line.substr(0, equals)), value = Trim(line.substr(equals + 1));
            if (key == "serial") c.serial = value; else if (key == "package") c.package = value;
            else if (key == "job_id") c.jobId = value; else if (key == "trace_path") c.tracePath = value;
            else if (key == "status_path") c.statusPath = value; else if (key == "diagnostic_path") c.diagnosticPath = value;
            else if (key == "library_path") c.libraryPath = value; else if (key == "sha256") c.agentSha256 = value;
            else if (key == "mode") c.mode = value;
            else if (key == "hook_profile") c.hookProfile = value;
            else if (key == "hook_draws") c.hookDraws = value == "true" || value == "1";
            else if (key == "live_diagnostics") c.liveDiagnostics = value == "true" || value == "1";
            else if (key == "symbol_prefixes") c.symbolPrefixes = value;
            else if (key == "retain_shader_sources") c.retainShaderSources = value != "false" && value != "0";
            else if (key == "frame_limit") c.frameLimit = strtoull(value.c_str(), nullptr, 10);
            else if (key == "call_limit") c.callLimit = strtoull(value.c_str(), nullptr, 10);
            else if (key == "byte_limit") c.byteLimit = strtoull(value.c_str(), nullptr, 10);
            else if (key == "duration_ms") c.durationMs = strtoull(value.c_str(), nullptr, 10);
            else if (key == "flush_ms") c.flushMs = static_cast<uint32_t>(strtoull(value.c_str(), nullptr, 10));
        }
    }
    return c;
}
Config ReadEnvironmentConfig() {
    const char* config = getenv("GLES_AGENT_CONFIG");
    if (config && *config) return ParseConfig(config);
    const char* path = getenv("GLES_AGENT_CONFIG_FILE");
    if (path && *path) { std::ifstream input(path); return ParseConfig(std::string(std::istreambuf_iterator<char>{input}, {})); }
    // The host stages the job's JSON under the app's files/ directory. Find
    // the package from /proc/self/cmdline rather than trusting a mutable env var.
    std::ifstream cmdline("/proc/self/cmdline", std::ios::binary);
    std::string process(std::istreambuf_iterator<char>{cmdline}, {});
    if (const auto nul = process.find('\0'); nul != std::string::npos) process.resize(nul);
    if (const auto colon = process.find(':'); colon != std::string::npos) process.resize(colon);
    process = Trim(process);
    for (const auto& prefix : {"/data/data/", "/data/user/0/"}) {
        std::ifstream input(std::string(prefix) + process + "/files/gles-agent-config.json");
        if (input) return ParseConfig(std::string(std::istreambuf_iterator<char>{input}, {}));
    }
    return {};
}
bool ValidConfig(const Config& c, std::string& error) {
    if (c.schema != kConfigSchema) { error = "unsupported agent configuration schema"; return false; }
    if (c.jobId.empty() || c.serial.empty() || c.package.empty()) { error = "missing job identity"; return false; }
    if (c.mode != "oneshot" && c.mode != "idle") { error = "unknown agent mode"; return false; }
    if (c.history && (c.mode != "idle" || !c.historyMaxBytes || !c.historyDurationMs)) { error = "history requires idle session and nonzero byte/time caps"; return false; }
    if (!c.frameLimit) { error = "frame limit must be nonzero"; return false; }
    if (!c.flushMs) { error = "flush interval must be nonzero"; return false; }
    for (const auto& path : {c.tracePath, c.statusPath, c.diagnosticPath})
        if (!AbsolutePrivatePath(path)) { error = "unsafe or missing app-private path"; return false; }
    if (Parent(c.tracePath) != Parent(c.statusPath)) { error = "trace and status must share one job directory"; return false; }
    if (!hook_profile::Known(c.hookProfile)) { error = "unknown hook profile"; return false; }
    // A mode that records from load, or a full-history session, needs the recording entry points now.
    if (const auto missing = HookProfileMissing(c, true); !missing.empty() && (c.mode == "oneshot" || c.history)) {
        error = "hook profile " + c.hookProfile + " omits " + missing + ", which recording requires";
        return false;
    }
    if (c.liveDiagnostics)
        if (const auto missing = HookProfileMissing(c, false); !missing.empty()) {
            error = "hook profile " + c.hookProfile + " omits " + missing + ", which live shader diagnostics requires";
            return false;
        }
    return true;
}
const Config& CurrentConfig() { return g_config; }
std::string HookProfileName() { return ProfileName(); }
bool HookProfileSelects(const Config& config, const char* symbol) {
    hook_profile::Profile profile;
    profile.name = config.hookProfile; profile.draws = config.hookDraws; profile.symbolPrefixes = config.symbolPrefixes;
    return hook_profile::Selects(profile, symbol);
}
std::vector<std::string> HookProfileRequirements(const Config& config, bool recording) {
    return hook_profile::Requirements(recording, config.hookDraws);
}
std::string HookProfileMissing(const Config& config, bool recording) {
    hook_profile::Profile profile;
    profile.name = config.hookProfile; profile.draws = config.hookDraws; profile.symbolPrefixes = config.symbolPrefixes;
    return hook_profile::FirstMissing(profile, hook_profile::Requirements(recording, config.hookDraws));
}
void Note(const std::string& text) {
    __android_log_print(ANDROID_LOG_INFO, kTag, "%s", text.c_str());
    if (g_config.diagnosticPath.empty()) return;
    std::lock_guard<std::mutex> guard(g_logMutex);
    std::ofstream out(g_config.diagnosticPath, std::ios::app);
    out << "[" << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()
        << "] " << text << "\n";
}
void WriteIncompleteStatus(const std::string& reason, const std::string& errorCode) {
    std::lock_guard<std::mutex> guard(g_mutex);
    g_limiter = reason; g_error = errorCode; g_state = "error";
    if (g_activeStatus.empty()) g_activeStatus = g_config.statusPath;
    if (!g_activeStatus.empty()) AtomicWrite(g_activeStatus, StatusJson(false));
}
// Stops the active recording (if any) and publishes its final status. Callers must not hold the
// writer mutex: the wrappers invoke it after endLeave(), the control thread invokes it directly.
void FlushAndFinalize(const std::string& reason, const std::string& errorCode) {
    std::string note;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (!g_recording.load()) return;
        g_recording.store(false, std::memory_order_release); // new calls are skipped from here on
        g_limiter = reason; g_error = errorCode;
        trace::localWriter.stopTrace();                      // waits for an in-flight call, flushes, closes
        if (g_config.history) {
            g_historyFinished = true;
            if (!g_historyOutput.empty() && rename(g_activeTrace.c_str(), g_historyOutput.c_str()) == 0)
                g_activeTrace = g_historyOutput;
            else if (!g_historyOutput.empty()) g_error = "history_publication_failed";
        }
        g_writerBytes.store(StatFileSize(g_activeTrace.c_str()));
        const bool valid = g_calls > 0 && g_frames > 0 && g_writerBytes > 8 && g_error.empty();
        g_state = valid ? "complete" : "error";
        AtomicWrite(g_activeStatus, StatusJson(valid));
        note = "finalized request=" + g_requestId + " reason=" + reason + " calls=" + std::to_string(g_calls.load()) +
               " frames=" + std::to_string(g_frames.load()) + " bytes=" + std::to_string(g_writerBytes.load()) +
               " complete=" + (valid ? "true" : "false");
    }
    Note(note); // outside g_mutex so a slow log write never extends the critical section
}
// Arms one bounded recording. Trace and status files are per request, so consecutive recordings
// never overwrite each other and the host can reject a record that belongs to another request.
bool Arm(const std::string& requestId, const Bounds& bounds, const std::string& traceFile, const std::string& statusFile, std::string& refusal) {
    std::lock_guard<std::mutex> guard(g_mutex);
    if (g_config.history) {
        if (g_historyFinished) { refusal = "history_finished"; return false; }
        if (g_historyArmed.load()) { refusal = "busy"; return false; }
        g_requestId = requestId; g_bounds = bounds; g_activeStatus = statusFile; g_historyOutput = traceFile;
        g_prefixFrames = g_frames.load(); g_start = std::chrono::steady_clock::now();
        g_limiter.clear(); g_error.clear(); g_state = "recording";
        AtomicWrite(statusFile, StatusJson(false));
        g_historyArmed.store(true, std::memory_order_release);
        return true;
    }
    if (g_recording.load()) { refusal = "busy"; return false; }
    g_requestId = requestId; g_bounds = bounds; g_activeTrace = traceFile; g_activeStatus = statusFile;
    g_calls = 0; g_frames = 0; g_writerBytes = 0; g_limiter.clear(); g_error.clear(); g_state = "recording";
    g_start = std::chrono::steady_clock::now();
    unlink(traceFile.c_str());
    // apitrace's LocalWriter reads TRACE_FILE when it opens; it is set for every recording.
    setenv("TRACE_FILE", traceFile.c_str(), 1);
    trace::localWriter.startTrace();
    AtomicWrite(statusFile, StatusJson(false)); // acknowledgement: this request was accepted
    g_recording.store(true, std::memory_order_release);
    return true;
}
void OnCallBoundary(const char*) {
    if (!g_recording.load(std::memory_order_acquire)) return;
    const auto calls = g_calls.fetch_add(1) + 1;
    if (g_config.history && !g_historyArmed.load(std::memory_order_acquire)) return;
    if (g_bounds.calls && calls >= g_bounds.calls) FlushAndFinalize("call_limit", {});
    else if (g_bounds.durationMs && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_start).count() >= (long long)g_bounds.durationMs)
        FlushAndFinalize("duration_limit", {});
}
void OnFrameBoundary(const char* symbol, void*) {
    if (!g_recording.load(std::memory_order_acquire)) return;
    const auto frames = g_frames.fetch_add(1) + 1;
    if (g_config.history && !g_historyArmed.load(std::memory_order_acquire)) return;
    if (frames - g_prefixFrames >= g_bounds.frames) FlushAndFinalize("frame_limit", {});
    else Note(std::string("frame ") + symbol + " count=" + std::to_string(frames));
}
void OnWriterBytes(uint64_t bytes) { g_writerBytes.store(bytes); }

// One agent thread serves both modes. While recording it flushes on the configured interval and
// enforces the byte and duration bounds even if the app stops issuing GL calls; while idle it
// polls the host's control request. It never touches the writer unless a recording is active.
void HandleControl() {
    const auto dir = Parent(g_config.statusPath);
    std::ifstream input(dir + "/control.json");
    if (!input) return;
    const std::string text(std::istreambuf_iterator<char>{input}, {});
    if (JsonField(text, "schema") != kControlSchema) return;
    const auto id = JsonField(text, "request_id");
    if (!SafeRequestId(id) || id == g_handledRequest) return;
    const auto action = JsonField(text, "action");
    const auto statusFile = dir + "/status-" + id + ".json";
    if (action == "arm") {
        g_handledRequest = id;
        Bounds bounds;
        bounds.frames = JsonNumber(text, "frames", 1); bounds.calls = JsonNumber(text, "calls", 0);
        bounds.bytes = JsonNumber(text, "max_bytes", 0); bounds.durationMs = JsonNumber(text, "duration_ms", 0);
        std::string refusal;
        if (!bounds.frames) refusal = "frame limit must be nonzero";
        if (refusal.empty() && Arm(id, bounds, dir + "/capture-" + id + ".trace", statusFile, refusal)) {
            Note("armed request=" + id + " frames=" + std::to_string(bounds.frames) + " bytes=" + std::to_string(bounds.bytes) +
                 " duration_ms=" + std::to_string(bounds.durationMs));
            return;
        }
        // Rejected: answer with an explicit error so the host does not wait for its own timeout.
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto savedId = g_requestId, savedTrace = g_activeTrace, savedStatus = g_activeStatus, savedState = g_state;
        const auto savedLimiter = g_limiter, savedError = g_error;
        if (refusal != "busy") { g_requestId = id; g_activeTrace.clear(); g_activeStatus = statusFile; }
        else { g_requestId = id; g_activeStatus = statusFile; }
        g_state = "error"; g_limiter = "arm_refused";
        g_error = refusal == "busy" ? "capture_busy" : refusal == "history_finished" ? "history_limit_or_consumed" : "invalid_request";
        AtomicWrite(statusFile, StatusJson(false));
        g_requestId = savedId; g_activeTrace = savedTrace; g_activeStatus = savedStatus; g_state = savedState;
        g_limiter = savedLimiter; g_error = savedError;
        Note("arm refused request=" + id + ": " + refusal);
    } else if (action == "finish") {
        g_handledRequest = id;
        if (g_recording.load() && g_requestId == JsonField(text, "target")) FlushAndFinalize("stop_requested", {});
    }
}
void AgentThread() {
    auto lastFlush = std::chrono::steady_clock::now();
    for (;;) {
        std::this_thread::sleep_for(kControlPoll);
        if (g_config.mode == "idle") HandleControl();
        if (g_config.liveDiagnostics) gles_live::Poll();
        if (!g_recording.load()) { lastFlush = std::chrono::steady_clock::now(); continue; }
        const auto now = std::chrono::steady_clock::now();
        if (g_config.history && std::chrono::duration_cast<std::chrono::milliseconds>(now - g_historyStart).count() >= (long long)g_config.historyDurationMs) {
            FlushAndFinalize("history_duration_limit", "history_limit_or_consumed"); continue;
        }
        if ((!g_config.history || g_historyArmed.load()) && g_bounds.durationMs && std::chrono::duration_cast<std::chrono::milliseconds>(now - g_start).count() >= (long long)g_bounds.durationMs) {
            FlushAndFinalize("duration_limit", {}); continue;
        }
        if (now - lastFlush < std::chrono::milliseconds(std::max(1u, g_config.flushMs))) continue;
        lastFlush = now;
        trace::localWriter.flush();
        const auto bytes = StatFileSize(g_activeTrace.c_str());
        g_writerBytes.store(bytes);
        if (g_config.history && bytes >= g_config.historyMaxBytes) FlushAndFinalize("history_byte_limit", "history_limit_or_consumed");
        else if (g_bounds.bytes && bytes >= g_bounds.bytes) FlushAndFinalize("byte_limit", {});
    }
}

bool RetainShaderSources(){return g_config.retainShaderSources;}

void* ResolveTracerSymbol(const char* symbol, void* realFunction) {
    if (!g_tracer || !symbol || !realFunction || realFunction == g_self) return realFunction;
    // A profile that does not select the entry point leaves the application's own resolution alone.
    if (!HookProfileSelects(g_config, symbol)) return realFunction;
    void* wrapper = dlsym(g_tracer, symbol);
    dlerror(); // clear stale diagnostics; only a non-null dlsym result counts as success
    if (!wrapper || wrapper == realFunction) { ++g_unresolved; return realFunction; }
    ++g_resolved;
    return wrapper;
}
void* ResolveDynamicSymbol(const char* symbol, void* realFunction) {
    if (!symbol || ((!strncmp(symbol, "egl", 3) && symbol[3] && std::isupper((unsigned char)symbol[3])) ||
        (!strncmp(symbol, "gl", 2) && symbol[2] && std::isupper((unsigned char)symbol[2])))) return ResolveTracerSymbol(symbol, realFunction);
    return realFunction;
}
void* OnDlopenImpl(const char* name, int flags, void* result) { if (name) RefreshHooks(name); return result; }
void* OnAndroidDlopenExtImpl(const char* name, int flags, const void* info, void* result) { if (name) RefreshHooks(name); return result; }
void* OnDlsymImpl(void* handle, const char* symbol, void* result) { return ResolveDynamicSymbol(symbol, result); }

// Diagnostic filter (empty = every symbol): "egl", "gl", or a full name such as "glGetString".
// Superseded by the hook profile; kept so existing bring-up configurations keep their meaning.
bool SymbolSelected(const char* symbol) { return HookProfileSelects(g_config, symbol); }
void InstallHooks(void* tracerHandle, void* selfHandle, void*) {
    g_tracer = tracerHandle; g_self = selfHandle;
    if (!g_tracer) { WriteIncompleteStatus("initialization_failed", "tracer_unavailable"); return; }
    const auto profile = HookProfile();
    // xhook patches PLT JUMP_SLOT plus .rel(a).dyn GLOB_DAT/ABS relocations with
    // temporary RW page protection, then restores the original protection.
    xhook_ignore(".*libgles-agent\\.so$", nullptr);
    xhook_ignore(".*egltrace\\.so$", nullptr);
    xhook_ignore(".*/libc\\.so$", nullptr);
    xhook_ignore(".*/libdl\\.so$", nullptr);
    size_t registered = 0, bad = 0, selected = 0;
    for (size_t i = 0; i < kTracerSymbolCount; ++i) {
        const char* symbol = kTracerSymbols[i];
        if (!hook_profile::Selects(profile, symbol)) continue;
        ++selected;
        void* wrapper = dlsym(g_tracer, symbol); dlerror();
        if (!wrapper) { ++bad; continue; }
        // Only application modules are patched. Hooking libEGL, libandroid_runtime, libhwui or the
        // vendor drivers re-enters the tracer from inside the platform's own EGL locks (observed:
        // main thread stuck in EGL14.eglGetDisplay) and also hooks dlopen inside libEGL's loader.
        if (xhook_register(kAppModulePattern, symbol, wrapper, nullptr) == 0) ++registered; else ++bad;
    }

    // The loader entry points are intercepted under every profile, including "none".
    xhook_register(kAppModulePattern, "dlsym", reinterpret_cast<void*>(&gles_agent_dlsym), nullptr);
    xhook_register(kAppModulePattern, "dlopen", reinterpret_cast<void*>(&gles_agent_dlopen), nullptr);
    xhook_register(kAppModulePattern, "android_dlopen_ext", reinterpret_cast<void*>(&gles_agent_android_dlopen_ext), nullptr);
    // System.loadLibrary() reaches android_dlopen_ext from libnativeloader, a platform module that is
    // otherwise left unpatched. Hook only its dlopen entry points so late-loaded application modules
    // are refreshed before their first EGL/GLES call.
    xhook_register(".*/libnativeloader\\.so$", "dlopen", reinterpret_cast<void*>(&gles_agent_dlopen), nullptr);
    xhook_register(".*/libnativeloader\\.so$", "android_dlopen_ext", reinterpret_cast<void*>(&gles_agent_android_dlopen_ext), nullptr);
    const int refresh = xhook_refresh(0);
    g_hooks = registered; g_unresolved = bad;
    Note("JNI_OnLoad pid=" + std::to_string(getpid()) + " tracer=" + std::to_string((uintptr_t)g_tracer) +
         " hook_profile=" + ProfileName() + " hook_draws=" + (g_config.hookDraws ? "true" : "false") +
         " selected=" + std::to_string(selected) + "/" + std::to_string(kTracerSymbolCount) +
         " registered=" + std::to_string(registered) + " unresolved=" + std::to_string(bad) + " refresh=" + std::to_string(refresh));
    if (!registered || refresh != 0) WriteIncompleteStatus("hook_installation_failed", "symbol_validation_failed");
}
void RefreshHooks(const char* loadedModule) {
    if (!loadedModule || g_config.refresh == "off") return;
    ++g_refreshes;
    xhook_refresh(0);
    Note("module refresh " + std::string(loadedModule));
}
jint Initialize(JavaVM*, const Config& config) {
    std::string error;
    if (!ValidConfig(config, error)) { g_config = config; WriteIncompleteStatus("configuration_invalid", error); Note("config error " + error); return JNI_ERR; }
    g_config = config;
    g_recording = false; g_calls = 0; g_frames = 0; g_writerBytes = 0;
    g_limiter.clear(); g_error.clear();
    g_activeTrace = config.tracePath; g_activeStatus = config.statusPath;
    mkdir(Parent(config.tracePath).c_str(), 0700);
    Note("library load schema=" + config.schema + " mode=" + config.mode + " agent_sha256=" + config.agentSha256 +
         " hook_profile=" + config.hookProfile + " hook_draws=" + (config.hookDraws ? "true" : "false") +
         " live_diagnostics=" + (config.liveDiagnostics ? "true" : "false"));
    dlerror();
    // The generated Android dispatch shims bind private _<name> pointers
    // explicitly because LD_PRELOAD interposition is unavailable here.
    dlerror();
    ::gles_agent_bind_android_dispatch();
    Dl_info selfInfo{};
    void* selfHandle = (dladdr(reinterpret_cast<void*>(&Initialize), &selfInfo) && selfInfo.dli_fname)
        ? dlopen(selfInfo.dli_fname, RTLD_NOW | RTLD_NOLOAD)
        : nullptr;
    if (!selfHandle && !config.libraryPath.empty())
        selfHandle = dlopen(config.libraryPath.c_str(), RTLD_NOW | RTLD_NOLOAD);
    if (!selfHandle)
        selfHandle = dlopen(nullptr, RTLD_NOW);
    if (config.history) {
        // Full-history baseline opens before hooks run. No compressed-stream concatenation or
        // lost startup state: one continuous writer runs until the bounded trigger finishes.
        g_activeTrace = Parent(config.tracePath) + "/history.trace";
        setenv("TRACE_FILE", g_activeTrace.c_str(), 1);
        trace::localWriter.startTrace();
        g_historyStart = std::chrono::steady_clock::now();
        g_recording.store(true, std::memory_order_release);
    }
    if (config.hooks == "none") Note("hooks disabled by configuration (diagnostic)");
    else InstallHooks(selfHandle, selfHandle, nullptr);
    // Live diagnostics intercept the driver pointers the dispatch shims just bound, so it is
    // installed after them and only for a session that asked for it.
    if (config.liveDiagnostics) gles_live::Install(Parent(config.statusPath));
    if (config.mode == "idle") {
        // Hooks are live but nothing is serialized and no trace file exists until a request arms one.
        g_state = "idle";
        AtomicWrite(config.statusPath, StatusJson(false));
    } else {
        // One-shot: record immediately with the configured bounds (launch-time capture).
        Bounds bounds{config.frameLimit, config.callLimit, config.byteLimit, config.durationMs};
        std::string refusal;
        if (!Arm("oneshot", bounds, config.tracePath, config.statusPath, refusal)) { WriteIncompleteStatus("arm_failed", refusal); return JNI_ERR; }
    }
    std::thread(AgentThread).detach();
    return JNI_VERSION_1_6;
}
} // namespace gfx::gles_agent

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    return gfx::gles_agent::Initialize(vm, gfx::gles_agent::ReadEnvironmentConfig());
}
extern "C" void JNICALL JNI_OnUnload(JavaVM*, void*) { gfx::gles_live::Shutdown(); }
