#pragma once
#include "analysis/capture.h"
#include "platform/process.h"
#include "platform/adb.h"
#include "analysis/resources.h"
#include <optional>

namespace gfx {
// A replay selector is an apitrace call number, never a GFXReconstruct block ID.
struct GlesReplaySelection {
    uint64_t call = 0;
    uint32_t frame = 1;
    bool draw = false;
};
GlesReplaySelection SelectGlesReplay(const Capture& capture, uint32_t frame, int execution = -1);
std::filesystem::path FindGlRetrace(const std::string& apitrace);
struct GlesReplayResult {
    std::filesystem::path image, diagnostics;
    bool cacheHit = false;
    Json timings = Json::object();
    std::vector<ResourceArtifact> resources;
    Json unavailable = Json::array();
    Json pipeline = Json::object();
    Json imageView = Json::object();
    Json subdraws = Json::object();
    Json checkpointAudit = Json::object();
    Json programCache = Json::object();
    std::string diagnosticUnavailable;
    bool depthPreview = false;
};
struct GlesReplayOptions {
    bool profile = false, benchmark = false, singleThread = false, fresh = false, valuePool = true, packedArrays = true;
    Json shaderOverride = Json::object();
    uint32_t meshInstance = 0;
    bool postVs = false;
    Json imageView = Json::object();
    int subdraw = -1;
    bool stageProbe = false;
    int diagnostic = 0;
    bool allowDiagnosticFallback = false;
    std::string uvVarying;
    bool checkpointAudit = false;
    bool programCache = true, preparePrograms = false, warmOnOpen = false;
    unsigned compilerWorkers = 8;
    bool stateCache = true;
    std::chrono::seconds timeout{600};
    std::filesystem::path artifactTransport;
};
// Validates selected-call identity, safe filenames and decoded resource extents.
GlesReplayResult ReadGlesInspection(const std::filesystem::path& directory, uint64_t call, bool desktop = false);
// Genuine local replay only. Mid-session traces without initial state are rejected;
// a device screenshot must never be substituted for a replayed frame or draw.
GlesReplayResult ReplayGlesTrace(const Capture& capture, const GlesReplaySelection& selection,
                               const std::filesystem::path& retrace, const std::filesystem::path& cache,
                               const std::atomic_bool* cancel = nullptr, int diagnostic = 0,
                               bool allowDiagnosticFallback = false);
GlesReplayResult ReplayOpenGlShaderOverride(const Capture& capture, const GlesReplaySelection& selection,
                                          const std::filesystem::path& retrace, const std::filesystem::path& cache,
                                          const Json& shaderOverride, const std::atomic_bool* cancel = nullptr);
// Our Android EGL pbuffer runner executes on the selected device, not a RenderDoc server.
GlesReplayResult ReplayGlesTraceAndroid(const Capture& capture, const GlesReplaySelection& selection,
                                      const AdbConnection& adb, const std::optional<std::string>& packageOverride,
                                      const std::filesystem::path& runner, const std::filesystem::path& cache,
                                      const GlesReplayOptions& options = {});
// Explicitly release our app-private input cache; host replay outputs remain available.
void CleanupGlesReplayAndroid(const AdbConnection& adb, const std::string& package,bool stateOnly = false);
} // namespace gfx
