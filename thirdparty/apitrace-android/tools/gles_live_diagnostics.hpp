#pragma once
// Live shader diagnostics for the Android GLES agent.
//
// Selected programs are replaced, while the application runs, with a parallel program built from the
// application's shader objects and a built-in view or an explicit custom stage override.
//
// Pure parts (request parsing, rule validation, identity formatting) live in gles_live_rules.hpp so
// host-side tests can compile them without a device.
#include <string>

namespace gfx::gles_live {
constexpr const char* kControlSchema = "gles-live-diagnostics/1";
constexpr const char* kStatusSchema = "gles-live-diagnostics-status/1";
constexpr int kProtocolVersion = 2;
constexpr int kDensityProtocolVersion = 1;
constexpr int kProgramInspectionProtocolVersion = 1;
constexpr int kTextureInspectionProtocolVersion = 1;
constexpr int kTextureReplacementProtocolVersion = 2;
constexpr int kInventoryCoverageProtocolVersion = 1;
constexpr int kReplacementEvidenceProtocolVersion = 1;
// Per-identity observed draw-target evidence, and a verified per-assignment render-side scope for
// the temporary Program ID palette. An agent that does not advertise this colors every draw of an
// assigned identity and publishes no draw_targets rows; hosts must not assume either.
constexpr int kDrawTargetEvidenceProtocolVersion = 1;
constexpr int kProgramIdScopeProtocolVersion = 1;
constexpr unsigned kTexturePreviewEdge = 512;
constexpr size_t kMaxDensityVertices = 24576;

// Bounded device footprint.
constexpr size_t kMaxInventoryEntries = 256;
constexpr size_t kMaxPublishedEntries = 48;
constexpr size_t kMaxLiveReplacements = 512;
constexpr size_t kMaxBuildsPerGeneration = 1024;
constexpr size_t kMaxSourcePreviewBytes = 512;
constexpr size_t kMaxSourceBytes = 4 * 1024 * 1024;
constexpr size_t kMaxSourcesPerPoll = 8;
constexpr size_t kMaxFailuresPublished = 16;
// The bounded convenience replacement-evidence set. Row-local evidence is not bounded by this.
constexpr size_t kMaxEvidenceEntries = 64;

// Called once from the agent's JNI_OnLoad, after the Android dispatch pointers are bound.
void Install(const std::string& jobDirectory);
// Called from the agent's own thread at the control poll interval. Never takes a lock a render
// thread can hold while waiting.
void Poll();
// Removes every replacement program and every diagnostics file. Called when the session ends.
void Shutdown();
} // namespace gfx::gles_live
