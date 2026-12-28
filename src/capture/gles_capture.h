#pragma once
// Finite Android GLES capture: bounded job, completion evidence, validation,
// atomic publication and conflict-aware recovery. This backend is independent
// of the Vulkan/GFXReconstruct analysis model.
#include "analysis/capture.h"
#include "core/gles_capability.h"
#include "core/image_io.h"
#include "platform/adb.h"
#include <functional>
#include <optional>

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
    // Live shader diagnostics session: the agent answers gles-live-diagnostics/1 requests on the job
    // directory. Off for a plain capture session.
    bool liveDiagnostics = false;
    // Hook profile for the agent: "full" (default) or "live" (the entry points live diagnostics needs).
    std::string hookProfile = "full";
    // Adds the draw entry points to the "live" profile so per-program draw counts are available.
    bool hookDraws = false;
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
    // Live shader diagnostics: true when the session's agent implements the protocol and the
    // session was started with live diagnostics enabled.
    bool liveDiagnostics = false;
    int liveProtocol = 0;
    std::string hookProfile;
    bool drawCounts = false;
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
// ---- Live shader diagnostics ---------------------------------------------------------------------------
// Built-in views take numeric parameters. Explicit custom rules can carry a single shader stage.
constexpr const char* kGlesLiveControlSchema = "gles-live-diagnostics/1";
constexpr const char* kGlesLiveStatusSchema = "gles-live-diagnostics-status/1";
constexpr int kGlesLiveProtocol = 2;
constexpr uint64_t kGlesLiveRuleFileBytes = 256 * 1024;
struct GlesLiveRule {
    bool enabled = true;
    std::string view = "solid";
    std::string match;       // fragment source text; selects every program whose source contains it
    bool all = false;        // selects every program bound while the rule is enabled
    std::string identity;    // "<context>:<program>:<digest>" or "<program>:<digest>"
    std::string varying;     // UV views: the fragment input carrying UVs (default: first UV-like input)
    std::optional<uint32_t> drawFbo;
    double scale = 0;        // view parameter; 0: the view's default
    bool inheritInputs = false;
    int colorSlot = 0;       // program_id only: a unique one-based palette slot
    std::string color;       // solid/tint only: #RRGGBB
    std::optional<double> strength;
    std::string vertexSource, fragmentSource;
};
struct GlesLiveDiagnosticsOptions {
    std::filesystem::path session;   // job directory or device-journal.json
    std::filesystem::path inspectionArtifacts; // empty: save under session/live (CLI)
    std::string requestId;           // optional; generated when empty
    std::string expectedJobId, expectedPid; // pin an attached session across requests
    std::vector<GlesLiveRule> rules; // apply only
    std::optional<uint64_t> expectedGeneration;
    std::string ruleEdit; // optional "prepend" or "revert" for a single generation-owned GUI edit
    std::optional<uint32_t> highlightFbo;
    std::string overlayLeaseId;
    unsigned overlayLeaseMs = 0;
    std::optional<uint64_t> expectedOverlayEpoch;
    std::vector<std::pair<std::string, unsigned>> overlayAssignments;
    // Program ID only: a verified render-side scope per assignment, parallel to overlayAssignments.
    // An absent entry colors every draw of that identity. Sending any scope requires the session's
    // agent to advertise live_program_id_scope_protocol; an older agent is never sent one.
    std::vector<std::optional<uint32_t>> overlayAssignmentFbos;
    std::string label;               // screenshot only
    std::string identity;            // density and program inspection
    std::string textureSampler;      // program inspection preview
    std::filesystem::path textureFile; // texture replacement
    std::filesystem::path textureBatch;
    std::string textureOverrideId;
    unsigned textureObject = 0;
    std::optional<unsigned> textureMip;
    bool textureFullSize = false;
    bool thumbnailOnly = false;      // read the bounded sampler preview to RAM; no host artifacts
    bool inventoryDrawn = false, inventoryUnlisted = false;
    unsigned inventoryFrames = 0, inventoryLimit = 0;
    std::string inventoryCursor;
    unsigned textureLayer = 0, textureFace = 0;
    unsigned tileSize = 16;
    std::chrono::seconds timeout{30}, ackTimeout{15};
    std::chrono::milliseconds deviceLossGrace{10000};
    std::function<void(const std::string&)> progress;
};
struct GlesLiveDiagnosticsResult {
    std::string requestId, action;
    Json status;                      // the agent's diagnostics status record
    std::filesystem::path screenshot; // screenshot only
    std::filesystem::path record;     // screenshot only: the rule set, counters and time beside the image
    Json density;                     // density only: summary and artifact paths
    Json program;                     // inspect only: interface and source paths
    Image thumbnail;                 // GUI-only, bounded RGBA preview
};
// Pure, device-free helpers used by the CLI, the GUI and the tests.
std::vector<std::string> GlesLiveViews();
bool GlesLiveViewKnown(const std::string& view);
// Parses and validates a rule-set file: gles-live-rules/1 JSON ({"rules": [...]} or a bare array).
// Throws "usage: ..." before anything contacts the device.
std::vector<GlesLiveRule> ParseGlesLiveRules(const std::string& text);
Json GlesLiveRulesJson(const std::vector<GlesLiveRule>& rules);
Json GlesLiveRequestJson(const std::string& requestId, const std::string& action, const std::vector<GlesLiveRule>& rules);
// The protocol version an agent manifest declares (0 when the agent has no live diagnostics).
int GlesLiveAgentProtocol(const Json& capability);
// The local journal identifies the device; discovery never picks a default ADB device.
struct GlesLiveSessionInfo {
    std::filesystem::path journal;
    std::string serial, package, pid, jobId;
    bool observedDraws = false, programInspection = false, textureInspection = false;
    bool uvChecker = false, conditionalRules = false, highlight = false, drawFbo = false;
    bool flashHighlight = false, programIdOverlay = false, replacementEvidence = false;
    // Per-identity observed draw-target evidence and a verified per-assignment render-side Program
    // ID scope. An older agent advertises neither, so the host must fall back to coloring every
    // draw of an assigned identity and must not present any render-pass claim.
    bool drawTargetEvidence = false, programIdScope = false;
    Json agent;
};
GlesLiveSessionInfo ReadGlesLiveSession(const std::filesystem::path& session);
GlesLiveSessionInfo ValidateGlesLiveSession(const AdbConnection& adb, const std::filesystem::path& session);
// One finite live diagnostics action on an open session.
// Each checks the session, the device, the application and the agent's protocol before writing anything.
GlesLiveDiagnosticsResult GlesLiveDiagnostics(const AdbConnection& adb, const GlesLiveDiagnosticsOptions& options,
                                              const std::string& action);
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
} // namespace gfx
