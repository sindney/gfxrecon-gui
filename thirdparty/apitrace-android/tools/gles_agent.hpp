#pragma once
// Android GLES agent lifecycle, configuration and bounded finalization.
// Compiled only into the isolated apitrace 14.0 Android egltrace target.
#include <jni.h>
#include <android/dlext.h>
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace gfx::gles_agent {
constexpr const char* kConfigSchema = "gles-agent-config/1";
constexpr const char* kStatusSchema = "gles-agent-status/1";
// On-demand mode: host writes <job dir>/control.json, agent answers with <job dir>/status-<request_id>.json.
constexpr const char* kControlSchema = "gles-agent-control/1";
// Live shader diagnostics: host writes <job dir>/diag-control.json, agent answers with <job dir>/diag-status.json.
constexpr const char* kDiagnosticsProtocol = "gles-live-diagnostics/1";
constexpr const char* kBackend = "apitrace";
constexpr const char* kApi = "gles";
constexpr const char* kAgentVersion = "1";
constexpr const char* kSerializerVersion = "apitrace-14.0";

struct Config {
    std::string schema = kConfigSchema;
    std::string serial, package, jobId;
    std::string tracePath, statusPath, diagnosticPath, libraryPath;
    uint64_t frameLimit = 1;
    uint64_t callLimit = 0;
    uint64_t byteLimit = 0;
    uint64_t durationMs = 0;
    uint32_t flushMs = 250;
    std::string agentSha256;
    // "oneshot": record at load with these bounds. "idle": install hooks, record nothing until armed.
    std::string mode = "oneshot";
    // Opt-in correctness baseline: record all calls from load until one bounded trigger finishes.
    // This is not low-overhead idle capture or a compact initial-state snapshot.
    bool history = false;
    bool retainShaderSources = true;
    uint64_t historyMaxBytes = 536870912, historyDurationMs = 180000;
    // Diagnostics: hooks "all" (default) or "none"; refresh "on" (default) re-patches after every dlopen.
    std::string hooks = "all", refresh = "on";
    // Diagnostics: only register tracer symbols whose name starts with one of these comma-separated prefixes.
    std::string symbolPrefixes;
    // Hook profile: "full" (default) registers every generated entry point. "live" registers the entry
    // points live shader diagnostics needs (glGet*, glUseProgram, glUniform*) and, with `draws`, the
    // draw entry points. "none" installs only the loader entry points. `symbolPrefixes` still
    // overrides the selection when it is not empty (bring-up diagnostics).
    std::string hookProfile = "full";
    bool hookDraws = false;
    // Live shader diagnostics: this agent answers gles-live-diagnostics/1 requests on the job directory.
    bool liveDiagnostics = false;
};

// Parses a package-neutral JSON configuration (or GLES_AGENT_CONFIG key=value
// pairs) and validates every required path and bound. Exposed for host-side tests.
Config ParseConfig(const std::string& text);
Config ReadEnvironmentConfig();
bool ValidConfig(const Config& config, std::string& error);
// True when the profile selects `symbol` (the loader entry points are always intercepted).
bool HookProfileSelects(const Config& config, const char* symbol);
// The entry points a session mode needs, in the order they are reported when one is missing.
std::vector<std::string> HookProfileRequirements(const Config& config, bool recording);
// Returns the first required entry point the profile omits, or an empty string.
std::string HookProfileMissing(const Config& config, bool recording);
// The configuration the running agent was initialized with.
const Config& CurrentConfig();
// The profile name the running agent reports ("prefixes" when a diagnostic prefix list overrides it).
std::string HookProfileName();

// Called from JNI_OnLoad before any hooks are installed. Returns JNI_VERSION_1_6
// on success; diagnostic failures leave an incomplete status record and JNI_ERR.
jint Initialize(JavaVM* vm, const Config& config);
void OnCallBoundary(const char* symbol);
inline void CallBoundary(const char* symbol) { OnCallBoundary(symbol); }
void OnFrameBoundary(const char* symbol, void* caller);
void OnWriterBytes(uint64_t bytes);
void Note(const std::string& text);
bool RetainShaderSources();
void InstallHooks(void* tracerHandle, void* selfHandle, void* caller);
void RefreshHooks(const char* loadedModule);
void* ResolveTracerSymbol(const char* symbol, void* realFunction);
void* ResolveDynamicSymbol(const char* symbol, void* realFunction);
void* OnDlopenImpl(const char* name, int flags, void* result);
void* OnAndroidDlopenExtImpl(const char* name, int flags, const void* info, void* result);
void* OnDlsymImpl(void* handle, const char* symbol, void* result);
void FlushAndFinalize(const std::string& reason, const std::string& errorCode);
void WriteIncompleteStatus(const std::string& reason, const std::string& errorCode);
std::string JsonEscape(const std::string& value);
} // namespace gfx::gles_agent

extern "C" {
void gles_agent_bind_android_dispatch();
void* gles_agent_dlsym(void*, const char*);
void* gles_agent_dlopen(const char*, int);
void* gles_agent_android_dlopen_ext(const char*, int, const android_dlextinfo*);
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved);
}
