#pragma once
// Finite Android GLES capture: bounded job, completion evidence, validation,
// atomic publication and conflict-aware recovery. This backend is independent
// of the Vulkan/GFXReconstruct analysis model.
#include "analysis/capture.h"
#include "core/gles_capability.h"
#include "platform/adb.h"
#include <functional>

namespace gfx {
constexpr int kGlesJournalSchema = 3;
constexpr int kGlesManifestSchema = 1;

struct GlesCaptureOptions {
    std::filesystem::path output;
    std::string package, activity, launchHook, arguments;
    // Launch hooks may replace the default `am start` instead of appending options.
    bool launchHookReplacesStart = false;
    std::string serial, jobId;
    uint64_t frames = 30, durationMs = 0, byteLimit = 0;
    uint32_t flushMs = 250;
    // "oneshot": the agent records at load (launch-time capture). "idle": hooks only, armed later by a trigger.
    std::string mode = "oneshot";
    // Experimental complete-history baseline. Higher overhead, one trigger per session.
    bool fullHistory = false;
    bool retainShaderSources = true;
    uint64_t historyMaxBytes = 536870912, historyDurationMs = 180000;
    // Diagnostic overrides merged into the agent config (e.g. {"hooks":"none"}); empty for normal use.
    Json agentOptions = Json::object();
    std::filesystem::path agent, validator;
    bool enabled = false;
    std::chrono::seconds timeout{180};
    // How long ADB may be unreachable while recording before the job fails as device_disconnected.
    std::chrono::milliseconds deviceLossGrace{10000};
    std::function<void(const std::string&)> progress;
    // Test seam: callers pass a fully configured AdbConnection with a fake
    // transport; this optional function replaces the native JDWP injector.
    std::function<Json(const std::string&, uint16_t, const Json&)> injector;
};
struct GlesCaptureResult {
    std::filesystem::path trace, manifest, complete, diagnostics, journal;
    std::string jobId, sha256;
    uint64_t bytes = 0, calls = 0, frames = 0;
    bool restored = false, completeRecord = false;
    Json manifestJson;
};
// An open on-demand session: the game runs with the agent injected and idle, owned by the job journal.
struct GlesSessionResult {
    std::filesystem::path directory, journal, diagnostics;
    std::string jobId, serial, package, pid;
};
struct GlesTriggerOptions {
    std::filesystem::path session;   // job directory or device-journal.json
    std::filesystem::path validator;
    uint64_t frames = 10, durationMs = 0, byteLimit = 0;
    std::string requestId;           // optional; generated when empty
    bool retainDeviceFiles = false; // diagnostic: explicit cleanup after inspecting generated paths
    std::chrono::seconds timeout{180}, ackTimeout{15};
    std::chrono::milliseconds deviceLossGrace{10000};
    std::function<void(const std::string&)> progress;
};
struct GlesValidatorResult {
    Json info;
    uint64_t calls = 0, frames = 0;
    std::string output;
};
// Pure, device-free contract helpers used by CLI and tests.
Json GlesAgentConfig(const GlesCaptureOptions& options, const std::string& remoteDirectory, const std::string& agentSha256);
Json ValidateGlesComplete(const Json& complete, const std::string& sha256, uint64_t bytes, const Json& validatorInfo);
GlesValidatorResult ParseGlesValidatorInfo(const std::string& text);
Json PlanGlesRestoreDecision(const std::string& previous, const std::string& requested, const std::string& current);
Json GlesManifest(const GlesCaptureOptions& options, const Json& complete, const GlesValidatorResult& validator,
                  const Json& capability, const std::string& sha256, const std::filesystem::path& trace,
                  const std::filesystem::path& diagnostics, const std::filesystem::path& journal, bool restored);
// Reads a versioned GLES recovery journal and restores only owned state.
Json RestoreGlesJournal(const AdbConnection& adb, const std::filesystem::path& journal,
                        const std::function<void(const std::string&)>& progress = {});
// Runs one finite complete job. Nothing is published before successful validation.
GlesCaptureResult CaptureAndroidGles(const AdbConnection& adb, const GlesCaptureOptions& options);
// On-demand lifecycle. Each call is a finite command; the session persists in the job's device-journal.json.
// Start launches the game with the agent injected but idle (no tracing, no trace file) and returns.
GlesSessionResult StartAndroidGles(const AdbConnection& adb, const GlesCaptureOptions& options);
// Arms the idle agent for one bounded recording, waits for finalization, then retrieves, validates and
// publishes an independent trace under <session>/capture-<request>/. May be called repeatedly.
GlesCaptureResult TriggerAndroidGles(const AdbConnection& adb, const GlesTriggerOptions& options);
// Force-stops the game and releases everything the session owns (debug-app, staged files, forwards).
Json StopAndroidGles(const AdbConnection& adb, const std::filesystem::path& session,
                     const std::function<void(const std::string&)>& progress = {});
// Copies an application-owned UE GLES program cache at the established early
// debugger breakpoint, then restores the stopped app and owned debug state.
// Source caches are read only; no permissions or engine settings are changed.
Json CollectAndroidGlesProgramCache(const AdbConnection& adb,const GlesCaptureOptions& options,const std::string& source,const std::string& shaderDatabase={});
} // namespace gfx
