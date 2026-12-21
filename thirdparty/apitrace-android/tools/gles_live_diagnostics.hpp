#pragma once
// Live shader diagnostics for the Android GLES agent.
//
// Selected programs are replaced, while the application runs, with a parallel program built from the
// application's own shader objects and a built-in diagnostic view. No shader text ever arrives from
// the host: a request names a view and selects programs by fragment-source text or by identity.
//
// Pure parts (request parsing, rule validation, identity formatting) live in gles_live_rules.hpp so
// host-side tests can compile them without a device.
#include <string>

namespace gfx::gles_live {
constexpr const char* kControlSchema = "gles-live-diagnostics/1";
constexpr const char* kStatusSchema = "gles-live-diagnostics-status/1";
constexpr int kProtocolVersion = 1;
constexpr int kDensityProtocolVersion = 1;
constexpr size_t kMaxDensityVertices = 24576;

// Bounded device footprint.
constexpr size_t kMaxRules = 16;
constexpr size_t kMaxInventoryEntries = 256;
constexpr size_t kMaxPublishedEntries = 48;
constexpr size_t kMaxLiveReplacements = 512;
constexpr size_t kMaxBuildsPerGeneration = 1024;
constexpr size_t kMaxSourcePreviewBytes = 512;
constexpr size_t kMaxSourceBytes = 4 * 1024 * 1024;
constexpr size_t kMaxSourcesPerPoll = 8;
constexpr size_t kMaxFailuresPublished = 16;

// Called once from the agent's JNI_OnLoad, after the Android dispatch pointers are bound.
void Install(const std::string& jobDirectory);
// Called from the agent's own thread at the control poll interval. Never takes a lock a render
// thread can hold while waiting.
void Poll();
// Removes every replacement program and every diagnostics file. Called when the session ends.
void Shutdown();
} // namespace gfx::gles_live
