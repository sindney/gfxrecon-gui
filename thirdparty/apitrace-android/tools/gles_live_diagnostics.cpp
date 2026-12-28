// Live shader diagnostics for the Android GLES agent. See gles_live_diagnostics.hpp for the contract.
//
// Interception works at the private driver pointers (`_gl*`) the Android dispatch shims bind. The
// application's modules are hooked to the apitrace wrappers, and those wrappers call through these
// pointers, so swapping a pointer here sees every call of that entry point from the application,
// however it resolved the symbol. The agent's own calls use the saved real pointers.
//
// Locking. g_mutex is only ever held for a short, GL-free section, by the render threads and by the
// agent's own thread alike, so neither ever waits on the other. An entry is immutable once it is
// published except for its atomics: a rule change publishes a new entry, and a thread that still
// holds the old one keeps a consistent view (and keeps the old replacement program alive, because
// the driver defers deleting a program that is current). Builds run on the calling thread under a
// try-locked g_buildMutex; when it is held the original program is bound for that call.
#include "gles_live_diagnostics.hpp"
#include "gles_live_rules.hpp"
#include "gles_hook_profile.hpp"
#include "gles_shader_interface.hpp"
#include "gles_agent.hpp"
#include "glproc.hpp"
#include "sha256.h"

#include <android/log.h>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <locale>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace gfx::gles_live {
namespace {

constexpr GLint kDrop = INT32_MIN;
enum State { kUnknown = 0, kNoMatch = 1, kReplaced = 2, kFailed = 3, kSkipped = 4 };
constexpr const char* kStatusFile = "diag-status.json";
constexpr const char* kControlFile = "diag-control.json";
constexpr const char* kDensityFile = "diag-density.bin";
constexpr const char* kVertexFile = "diag-program.vert";
constexpr const char* kFragmentFile = "diag-program.frag";
constexpr const char* kTextureFile = "diag-texture.rgba";
constexpr uint64_t kMaxRuleSourceReads = 4096;
constexpr auto kInventorySampleTime = std::chrono::milliseconds(1500);
constexpr int kUvTargetCellPixels = 16;
// Render-side evidence bounds. A program that draws into more framebuffers than this keeps its
// per-target rows bounded and reports the remainder as overflow rather than growing without limit.
constexpr size_t kMaxDrawTargetsPerProgram = 8;
// Draw-time state queries are far more expensive than a bind or a draw counter, so each target
// probes them only for a bounded prefix of its draws in one sample interval. The counts are
// therefore evidence over that prefix, and the probed denominator is published beside them so a
// reader never mistakes a bounded sample for a whole-frame census.
constexpr uint32_t kMaxTargetStateProbes = 64;

using Key = std::pair<uintptr_t, GLuint>;

struct CoverageSource {
    size_t bytes = 0;
    uint64_t digest = 0;
    bool failed = false;
    std::string preview;
};

// Coverage survives replacement-cache eviction. One row is created only after an actual draw.
struct DrawCoverage {
    Key key;
    std::shared_ptr<std::atomic<uint64_t>> binds, draws, sample;
    std::atomic<uint64_t> lastDrawFrame{0};
    std::shared_ptr<const CoverageSource> source; // guarded by g_mutex
    bool evicted = false, retired = false;
};

// Render-side evidence: the draw framebuffers one program actually drew into. It is collected only
// while an inventory sample interval is open, so idle draws pay no query, and it is bounded per
// program. It records what was observed; it never decides which target is the scene.
struct DrawTarget {
    GLuint fbo = 0;
    std::shared_ptr<std::atomic<uint64_t>> draws = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> sample = std::make_shared<std::atomic<uint64_t>>(0);
    std::atomic<uint64_t> lastDrawFrame{0};
    // Draw-time state observed on this target, used only to describe what was seen. GLES cannot
    // tell scene geometry from HUD by program identity or framebuffer number alone, so these are
    // reported as evidence for a human to verify, never as an automatic scene decision.
    std::shared_ptr<std::atomic<uint64_t>> colorDraws = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> depthTestDraws = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> depthWriteDraws = std::make_shared<std::atomic<uint64_t>>(0);
    // Draws with color writes enabled, depth test enabled and depth writes enabled: the state a
    // depth-tested, depth-writing color geometry pass uses. Still not a scene proof.
    std::shared_ptr<std::atomic<uint64_t>> geometryDraws = std::make_shared<std::atomic<uint64_t>>(0);
    // Draws whose state was actually probed, so the bounded state counts above can be read as a
    // fraction of a known denominator rather than as a whole-frame census.
    std::shared_ptr<std::atomic<uint64_t>> probedDraws = std::make_shared<std::atomic<uint64_t>>(0);
    // The last viewport observed on this target, in framebuffer pixels. Narrow or atlas viewports
    // are reported so a reader can tell them apart from a full-frame pass.
    std::array<GLint, 4> viewport{0, 0, 0, 0};
    std::atomic<bool> viewportSeen{false};
};
struct DrawTargetSet {
    std::vector<std::shared_ptr<DrawTarget>> targets; // bounded by kMaxDrawTargetsPerProgram
    uint64_t overflow = 0;                            // draws on framebuffers beyond the bound
};
// A plain snapshot copy of one observed target, safe to keep in an inventory page.
struct DrawTargetEvidence {
    GLuint fbo = 0;
    uint64_t draws = 0, lastDrawFrame = 0;
    uint32_t sampleCount = 0;
    uint64_t colorDraws = 0, depthTestDraws = 0, depthWriteDraws = 0, geometryDraws = 0, probedDraws = 0;
    bool viewportSeen = false;
    std::array<GLint, 4> viewport{0, 0, 0, 0};
};

struct UniformCopy {
    GLenum type;
    GLint arraySize, count, from, to;
};

struct Entry {
    std::shared_ptr<std::atomic<uint64_t>> binds = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> draws = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> sample = std::make_shared<std::atomic<uint64_t>>(0);
    std::atomic<DrawCoverage*> coverage{nullptr};
    uintptr_t context = 0;
    GLuint program = 0;
    uint64_t generation = 0;            // rule generation this entry was decided for
    std::atomic<int> state{kUnknown};
    std::atomic<GLuint> replacement{0}; // 0: the original program is bound
    std::atomic<bool> seeded{false};
    int rule = -1;
    std::string view;                   // view of the built replacement
    std::string failure;                // driver message, for a failed build
    std::string varyingMismatches;      // JSON array attached to a custom link failure
    size_t sourceBytes = 0;
    uint64_t sourceDigest = 0;
    std::atomic<bool> sourceRead{false}, sourceFailed{false};
    std::string preview;
    std::atomic<uint64_t> lastBind{0};  // bind sequence number, for eviction
    std::vector<GLint> locations;       // original location -> replacement location (-1: drop)
    std::vector<UniformCopy> drawUniforms;
    std::vector<std::pair<GLuint, GLuint>> drawBlocks;
    std::atomic<uint64_t> scopedDraws{0};
    // Matching draws that actually ran under this entry's replacement program. A build that never
    // drew stays distinguishable from one that did.
    std::atomic<uint64_t> replacementDraws{0};
    // Matching draws where a temporary pulse or palette was composed over this persistent
    // replacement, so the persistent view itself was not the visible executable.
    std::atomic<uint64_t> maskedDraws{0};
    bool temporary = false;
    bool es3 = false;
    bool directUniformWrites = false;  // glProgramUniform* is core in GLES 3.1+
};

// A fresh entry carrying the inventory facts of `from` (its counters are shared, so the counts
// survive a rebuild). The atomics make Entry non-copyable, hence the explicit function.
std::shared_ptr<Entry> CloneFor(const Entry& from) {
    auto entry = std::make_shared<Entry>();
    entry->binds = from.binds;
    entry->draws = from.draws;
    entry->sample = from.sample;
    entry->coverage.store(from.coverage.load());
    entry->context = from.context;
    entry->program = from.program;
    entry->generation = from.generation;
    entry->state.store(from.state.load());
    entry->replacement.store(0);
    entry->seeded.store(false);
    entry->rule = from.rule;
    entry->view = from.view;
    entry->failure = from.failure;
    entry->varyingMismatches = from.varyingMismatches;
    entry->sourceBytes = from.sourceBytes;
    entry->sourceDigest = from.sourceDigest;
    entry->sourceRead.store(from.sourceRead.load());
    entry->sourceFailed.store(from.sourceFailed.load());
    entry->preview = from.preview;
    entry->lastBind.store(from.lastBind.load());
    return entry;
}

std::mutex g_mutex;       // rules, entry map, pending deletes. Never held across a GL call.
std::mutex g_buildMutex;  // one replacement build at a time; only ever try-locked.
std::map<Key, std::shared_ptr<Entry>> g_entries;
using DrawKey = std::pair<Key, std::optional<GLuint>>;
std::map<DrawKey, std::shared_ptr<Entry>> g_drawEntries;
std::vector<GLuint> g_drawScopes;
bool g_drawFallback = false;
std::atomic<bool> g_drawScoped{false};
std::map<Key, DrawCoverage*> g_boundCoverage;
std::vector<std::unique_ptr<DrawCoverage>> g_drawCoverage;
// Render-side targets per program, guarded by g_mutex. Only sampled during a list interval.
std::map<Key, DrawTargetSet> g_drawTargets;
std::atomic<uint64_t> g_presentedFrames{0};
std::vector<rules::Rule> g_rules;
std::optional<uint64_t> g_ownedRuleGeneration;
using LiveClock = std::chrono::steady_clock;

// A temporary Program ID palette. It composes at draw time and never becomes a persistent rule, so
// enabling, renewing or releasing it leaves the rule generation, the rule set and texture overrides
// untouched. `leaseId` is a local ownership token: it is compared on requests and never published.
struct OverlayAssignment {
    rules::PaletteAssignment target;
    uint64_t replacementDraws = 0;
    std::string failure;
    const char* state = "pending"; // pending | active | failed
    // Draws of this identity that were deliberately left uncolored because the bound draw
    // framebuffer did not match the assignment's verified render-side scope. It is evidence that
    // the scope excluded work, not a failure and not a claim about the excluded pass.
    uint64_t outOfScopeDraws = 0;
};
struct Overlay {
    std::string leaseId;
    uint64_t epoch = 0; // bumps only when the assignment set is actually replaced
    LiveClock::time_point deadline;
    // Terminal marker once the overlay stops being used: expired | released | cancelled.
    const char* restState = "expired";
    bool released = false;
    std::vector<OverlayAssignment> assignments;
    // Built palette programs, keyed by their original program. Retired to g_pendingOverlayDeletes.
    std::map<Key, std::shared_ptr<Entry>> entries;
    std::string lastLeaseId; // retained after expiry so a status reader sees why it lapsed
};
std::shared_ptr<Overlay> g_overlay;
std::atomic<bool> g_overlayArmed{false};
uint64_t g_overlayEpoch = 0; // guarded by g_mutex
std::vector<std::pair<uintptr_t, GLuint>> g_pendingOverlayDeletes;
// Why the retained overlay record is no longer active. Empty while the lease holds.
std::string g_overlayReason;

struct Highlight {
    std::string id;
    rules::Rule target;
    const char* state = "pending";
    const char* mode = "continuous"; // continuous: the existing Locate highlight; flash: bounded alternation
    bool flashes = false;
    // Set when the pulse runs inside an active overlay: only the selected identity bypasses its palette.
    bool insideOverlay = false;
    std::string reason;
    LiveClock::time_point armingDeadline, started{}, deadline{};
    uint64_t draws = 0;
    uint64_t phaseDraws = 0;
    bool highlightPhase = false;
    std::shared_ptr<Entry> entry;
};
// Pulse lifecycle shares the rule commit lock. No GL operations hold it.
std::shared_ptr<Highlight> g_highlight;
std::atomic<bool> g_highlightArmed{false};
std::vector<std::pair<uintptr_t, GLuint>> g_pendingDeletes, g_pendingHighlightDeletes;

void FinishHighlight(const char* state, std::string reason) {
    if (!g_highlightArmed.load()) return;
    auto& pulse = *g_highlight;
    pulse.state = state;
    pulse.reason = std::move(reason);
    if (pulse.entry) {
        if (const auto replacement = pulse.entry->replacement.exchange(0))
            g_pendingHighlightDeletes.emplace_back(pulse.entry->context, replacement);
        pulse.entry.reset();
    }
    g_highlightArmed.store(false);
}
void ExpireHighlight(LiveClock::time_point now) {
    if (!g_highlightArmed.load()) return;
    const auto& pulse = *g_highlight;
    if (pulse.started != LiveClock::time_point{} && now >= pulse.deadline)
        FinishHighlight("expired", pulse.flashes && pulse.insideOverlay
            ? "Restored the assigned palette color"
            : "Restored the current persistent view");
    else if (pulse.started == LiveClock::time_point{} && now >= pulse.armingDeadline)
        FinishHighlight("failed", "No eligible matching draw within five seconds");
}

// Retires every program the overlay built. The names go to their owning context's reap list; no GL
// call is made here, and no persistent rule, generation or texture override is touched.
void WithdrawOverlay(const char* state) {
    if (!g_overlay) return;
    auto& overlay = *g_overlay;
    for (const auto& item : overlay.entries) {
        if (const auto program = item.second->replacement.exchange(0)) g_pendingOverlayDeletes.emplace_back(item.first.first, program);
        item.second->state.store(kNoMatch);
    }
    overlay.entries.clear();
    for (auto& assignment : overlay.assignments) {
        if (std::strcmp(assignment.state, "active") == 0 || std::strcmp(assignment.state, "pending") == 0) assignment.state = state;
        assignment.replacementDraws = 0;
        assignment.outOfScopeDraws = 0;
    }
    g_overlayArmed.store(false);
}

// Lease expiry needs no host action: the palette simply stops being used.
void ExpireOverlay(LiveClock::time_point now) {
    if (!g_overlay || !g_overlayArmed.load() || now < g_overlay->deadline) return;
    g_overlay->lastLeaseId = g_overlay->leaseId;
    g_overlay->released = true;
    g_overlay->restState = "expired";
    WithdrawOverlay("expired");
    g_overlayReason = "The Program ID overlay lease expired";
    if (g_highlightArmed.load() && g_highlight->insideOverlay)
        FinishHighlight("cancelled", "The Program ID overlay lease expired");
}
std::string g_directory;
std::string g_handledRequest;
std::string g_lastFailure;
struct PendingStatus {
    std::string id, action;
    std::chrono::steady_clock::time_point due;
    bool drawn = false, unlisted = false;
    unsigned frames = 0, limit = 0;
};
PendingStatus g_pendingStatus;
struct ProgramSample {
    std::string id;
    rules::Rule target;
    std::chrono::steady_clock::time_point deadline;
    std::atomic<bool> started{false}, done{false};
    std::string error;
};
struct DensitySample : ProgramSample {
    std::array<GLint, 4> viewport{};
    std::vector<float> positions;
    bool indexed = false;
};
struct InspectionSample : ProgramSample {
    std::string vertex, fragment, interface;
    std::string textureSampler, textureError, pixels;
    std::optional<unsigned> textureMip;
    unsigned textureLayer = 0, textureFace = 0;
    bool textureFullSize = false, textureSrgb = false;
    unsigned textureWidth = 0, textureHeight = 0;
    double textureMilliseconds = 0;
};
std::shared_ptr<DensitySample> g_density;
std::atomic<bool> g_densityArmed{false};
std::shared_ptr<InspectionSample> g_inspection;
std::atomic<bool> g_inspectionArmed{false};
struct TextureOverride {
    std::string id, uniform, digest, pixels;
    rules::Rule target;
    texture_payload::Layout layout;
    unsigned original = 0;
    GLuint replacement = 0;
    GLint originalLocation = -1, unitLimit = 0;
    GLint level = 0;
    GLenum format = 0;
    std::atomic<uint64_t> draws{0}, conflicts{0};
    bool ready = false;
};
using TextureSet = std::vector<std::shared_ptr<TextureOverride>>;
struct TextureBatch {
    std::string id, errorCode, error;
    TextureSet uploads, proposed;
    std::chrono::steady_clock::time_point deadline;
    bool done = false;
};
std::mutex g_textureMutex;
std::mutex g_texturePrepareMutex; // try-locked on draw, so validation and commit cannot cross contexts mid-draw
std::shared_ptr<TextureBatch> g_pendingTextures;
std::shared_ptr<const TextureSet> g_activeTextures;
std::vector<std::pair<uintptr_t, GLuint>> g_textureDeletes;
std::atomic<bool> g_textureWork{false};
bool g_installed = false;
bool g_drawsIntercepted = false;
unsigned g_uniformHooks = 0; // uniform entry points whose wrapper is installed
std::atomic<uint64_t> g_generation{1};
std::atomic<bool> g_active{false};   // a rule set with at least one enabled rule
std::atomic<uint64_t> g_sequence{0};

std::atomic<uint64_t> g_programsSeen{0}, g_bindsOriginal{0}, g_bindsReplacement{0}, g_drawsReplacement{0},
    g_builds{0}, g_deleted{0}, g_failures{0}, g_errorsDrained{0}, g_uniformsTranslated{0},
    g_uniformsSeeded{0}, g_uniformsDropped{0}, g_uniformsUnmapped{0}, g_lockSkips{0}, g_sourceReads{0},
    g_buildsThisGeneration{0}, g_boundHit{0}, g_droppedEntries{0}, g_ruleSourceReads{0};
std::atomic<size_t> g_live{0};
// A list request samples on the render path; the control thread never owns a GL context.
std::atomic<uint32_t> g_sampleEpoch{0};
uint32_t g_nextSampleEpoch = 0; // control thread only
auto g_sampleBucket = std::chrono::steady_clock::time_point{}; // guarded by g_buildMutex
unsigned g_samplesThisPoll = 0; // guarded by g_buildMutex
std::atomic<uint64_t> g_inventorySourceReads{0};
thread_local std::shared_ptr<Entry> t_entry;
thread_local GLuint t_boundReplacement = 0;
// Set for one draw while the selected identity pulses, so the temporary palette is bypassed for
// that identity only and every other assignment keeps its color.
thread_local bool t_paletteBypass = false;
// How many temporary views (a pulse or a palette) are currently bound over the persistent
// replacement. While non-zero the persistent view is masked and must not claim draw evidence.
thread_local bool t_temporaryDrew = false;

void CountSample(Entry& entry, uint32_t epoch) {
    auto previous = entry.sample->load(std::memory_order_relaxed);
    for (;;) {
        const auto recorded = uint32_t(previous >> 32);
        if (recorded > epoch) return; // an old render callback racing a newer list request
        const uint32_t count = recorded == epoch ? uint32_t(previous) : 0;
        if (count == UINT32_MAX) return;
        const auto next = (uint64_t(epoch) << 32) | (uint64_t(count) + 1);
        if (entry.sample->compare_exchange_weak(previous, next, std::memory_order_relaxed)) return;
    }
}

// Records which draw framebuffer this draw used, with the draw-time state observed on it. Only
// called while a list sample interval is open, so an ordinary draw pays no framebuffer query and no
// allocation. Framebuffer names are context-local, so the entry's own context is the key and the
// binding is read, never assumed. The state describes the pass; it never selects the scene.
void CountDrawTarget(const Entry& entry, GLuint framebuffer, uint64_t frame, uint32_t epoch) {
    std::shared_ptr<DrawTarget> target;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        auto& set = g_drawTargets[{entry.context, entry.program}];
        for (const auto& candidate : set.targets)
            if (candidate->fbo == framebuffer) { target = candidate; break; }
        if (!target) {
            if (set.targets.size() >= kMaxDrawTargetsPerProgram) { ++set.overflow; return; }
            target = std::make_shared<DrawTarget>();
            target->fbo = framebuffer;
            set.targets.push_back(target);
        }
    }
    target->draws->fetch_add(1, std::memory_order_relaxed);
    auto previous = target->lastDrawFrame.load(std::memory_order_relaxed);
    while (previous < frame && !target->lastDrawFrame.compare_exchange_weak(previous, frame, std::memory_order_relaxed)) {}
    // Draw-time state, read only inside a sample interval and only for a bounded prefix of this
    // target's draws. Each of these queries is much more expensive than the counters above, so an
    // unbounded probe would cost more than the evidence is worth on a live frame. The probed
    // denominator is published beside the counts. Sampling continues after the probe budget is
    // spent, so a busy target never disappears from the evidence.
    if (target->probedDraws->load(std::memory_order_relaxed) < kMaxTargetStateProbes) {
        target->probedDraws->fetch_add(1, std::memory_order_relaxed);
        GLboolean colorMask[4] = {GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE};
        _glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
        GLboolean depthTest = GL_FALSE, depthMask = GL_FALSE;
        _glGetBooleanv(GL_DEPTH_TEST, &depthTest);
        _glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
        const bool colorWrites = colorMask[0] || colorMask[1] || colorMask[2] || colorMask[3];
        if (colorWrites) target->colorDraws->fetch_add(1, std::memory_order_relaxed);
        if (depthTest) target->depthTestDraws->fetch_add(1, std::memory_order_relaxed);
        if (depthMask) target->depthWriteDraws->fetch_add(1, std::memory_order_relaxed);
        if (colorWrites && depthTest && depthMask) target->geometryDraws->fetch_add(1, std::memory_order_relaxed);
        GLint viewport[4] = {0, 0, 0, 0};
        _glGetIntegerv(GL_VIEWPORT, viewport);
        for (size_t i = 0; i < 4; ++i) target->viewport[i] = viewport[i];
        target->viewportSeen.store(true, std::memory_order_relaxed);
    }
    auto sampled = target->sample->load(std::memory_order_relaxed);
    for (;;) {
        const auto recorded = uint32_t(sampled >> 32);
        if (recorded > epoch) return;
        const uint32_t count = recorded == epoch ? uint32_t(sampled) : 0;
        if (count == UINT32_MAX) return;
        const auto next = (uint64_t(epoch) << 32) | (uint64_t(count) + 1);
        if (target->sample->compare_exchange_weak(sampled, next, std::memory_order_relaxed)) return;
    }
}

// `Real` is the driver pointer's own name (e.g. _glUniformMatrix2x3fv); `Var` names it without
// the leading underscore.
#define LIVE_REAL(Var, Real) static decltype(Real) real_##Var = nullptr
LIVE_REAL(UseProgram, _glUseProgram); LIVE_REAL(GetProgramiv, _glGetProgramiv);
LIVE_REAL(GetAttachedShaders, _glGetAttachedShaders); LIVE_REAL(GetShaderiv, _glGetShaderiv);
LIVE_REAL(GetShaderSource, _glGetShaderSource); LIVE_REAL(GetShaderInfoLog, _glGetShaderInfoLog);
LIVE_REAL(CreateProgram, _glCreateProgram); LIVE_REAL(CreateShader, _glCreateShader);
LIVE_REAL(ShaderSource, _glShaderSource); LIVE_REAL(CompileShader, _glCompileShader);
LIVE_REAL(AttachShader, _glAttachShader); LIVE_REAL(DetachShader, _glDetachShader);
LIVE_REAL(DeleteShader, _glDeleteShader); LIVE_REAL(DeleteProgram, _glDeleteProgram);
LIVE_REAL(BindAttribLocation, _glBindAttribLocation); LIVE_REAL(GetActiveAttrib, _glGetActiveAttrib);
LIVE_REAL(GetAttribLocation, _glGetAttribLocation); LIVE_REAL(LinkProgram, _glLinkProgram);
LIVE_REAL(ProgramBinary, _glProgramBinary); LIVE_REAL(ProgramBinaryOES, _glProgramBinaryOES);
LIVE_REAL(GetProgramInfoLog, _glGetProgramInfoLog); LIVE_REAL(GetActiveUniform, _glGetActiveUniform);
LIVE_REAL(GetUniformLocation, _glGetUniformLocation); LIVE_REAL(GetUniformfv, _glGetUniformfv);
LIVE_REAL(GetUniformiv, _glGetUniformiv); LIVE_REAL(GetUniformuiv, _glGetUniformuiv);
LIVE_REAL(GetError, _glGetError); LIVE_REAL(IsProgram, _glIsProgram);
LIVE_REAL(GetCurrentContext, _eglGetCurrentContext); LIVE_REAL(DestroyContext, _eglDestroyContext);
LIVE_REAL(GetActiveUniformBlockiv, _glGetActiveUniformBlockiv);
LIVE_REAL(GetActiveUniformBlockName, _glGetActiveUniformBlockName);
LIVE_REAL(GetUniformBlockIndex, _glGetUniformBlockIndex);
LIVE_REAL(UniformBlockBinding, _glUniformBlockBinding);
LIVE_REAL(DrawArrays, _glDrawArrays); LIVE_REAL(DrawElements, _glDrawElements);
LIVE_REAL(DrawRangeElements, _glDrawRangeElements); LIVE_REAL(DrawArraysInstanced, _glDrawArraysInstanced);
LIVE_REAL(DrawElementsInstanced, _glDrawElementsInstanced);
LIVE_REAL(DeleteTextures, _glDeleteTextures);
LIVE_REAL(SwapBuffers, _eglSwapBuffers);
LIVE_REAL(SwapBuffersWithDamageKHR, _eglSwapBuffersWithDamageKHR);
LIVE_REAL(SwapBuffersWithDamageEXT, _eglSwapBuffersWithDamageEXT);
#undef LIVE_REAL

bool Ready() {
    return real_UseProgram && real_GetProgramiv && real_GetAttachedShaders && real_GetShaderiv && real_GetShaderSource &&
           real_GetShaderInfoLog && real_CreateProgram && real_CreateShader && real_ShaderSource && real_CompileShader &&
           real_AttachShader && real_DetachShader && real_DeleteShader && real_DeleteProgram && real_BindAttribLocation &&
           real_GetActiveAttrib && real_GetAttribLocation && real_LinkProgram && real_GetProgramInfoLog &&
           real_GetActiveUniform && real_GetUniformLocation && real_GetUniformfv && real_GetUniformiv &&
           real_GetUniformuiv && real_GetError && real_GetCurrentContext && real_IsProgram &&
           real_GetActiveUniformBlockiv && real_GetActiveUniformBlockName && real_GetUniformBlockIndex &&
           real_UniformBlockBinding;
}

uint64_t Digest(const std::string& text) {
    uint64_t hash = 1469598103934665603ull; // FNV-1a; identity is per session only
    for (unsigned char c : text) { hash ^= c; hash *= 1099511628211ull; }
    return hash;
}
std::string Hex16(uint64_t value) {
    char text[17];
    snprintf(text, sizeof text, "%016llx", (unsigned long long)value);
    return text;
}
std::string ShaderDigest(const std::string& source) {
    gles_sha256_ctx ctx;
    uint8_t digest[32];
    gles_sha256_init(&ctx);
    gles_sha256_update(&ctx, source.data(), source.size());
    gles_sha256_final(&ctx, digest);
    char hex[65];
    for (size_t i = 0; i < sizeof digest; ++i) snprintf(hex + i * 2, 3, "%02x", unsigned(digest[i]));
    return hex;
}
bool WordChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }
bool ContainsIdentifier(const std::string& source, const std::string& name) {
    for (size_t at = source.find(name); at != std::string::npos; at = source.find(name, at + name.size())) {
        const auto end = at + name.size();
        if ((!at || !WordChar(source[at - 1])) && (end == source.size() || !WordChar(source[end]))) return true;
    }
    return false;
}
bool Identifier(const std::string& value) {
    if (value.empty() || value.size() > 64 || std::isdigit((unsigned char)value[0])) return false;
    for (unsigned char c : value)
        if (!std::isalnum(c) && c != '_') return false;
    return true;
}

// The offset of the definition `void main(...)`, or npos.
size_t FindMain(const std::string& text) {
    size_t at = text.find("void main");
    while (at != std::string::npos) {
        size_t next = at + 9;
        while (next < text.size() && (text[next] == ' ' || text[next] == '\t' || text[next] == '\n' || text[next] == '\r')) ++next;
        if (next < text.size() && text[next] == '(') return at;
        at = text.find("void main", at + 1);
    }
    return std::string::npos;
}

// Diagnostic builds (GLES_LIVE_DIAG) log the stage of the replacement path so a crash names it.
#ifdef GLES_LIVE_DIAG
#define LIVE_STAGE(name) __android_log_print(ANDROID_LOG_INFO, "GLES_LIVE", "stage %s", name)
#define LIVE_LOG(...) __android_log_print(ANDROID_LOG_INFO, "GLES_LIVE", __VA_ARGS__)
#else
#define LIVE_STAGE(name) ((void)0)
#define LIVE_LOG(...) ((void)0)
#endif

void DrainErrors() {
    if (!real_GetError) return;
    for (int i = 0; i < 16 && real_GetError() != GL_NO_ERROR; ++i) ++g_errorsDrained;
}
std::string InfoLog(GLuint object, bool shader) {
    GLint length = 0;
    if (shader) real_GetShaderiv(object, GL_INFO_LOG_LENGTH, &length);
    else real_GetProgramiv(object, GL_INFO_LOG_LENGTH, &length);
    if (length <= 1 || length > 65536) return "(no driver message)";
    std::string log(length, '\0');
    GLsizei written = 0;
    if (shader) real_GetShaderInfoLog(object, length, &written, &log[0]);
    else real_GetProgramInfoLog(object, length, &written, &log[0]);
    log.resize(written > 0 ? written : 0);
    for (char& c : log) if (c == '\n' || c == '\r') c = ' ';
    return log.substr(0, 400);
}
void Fail(Entry& entry, GLuint program, const std::string& message) {
    entry.failure = message;
    if (entry.temporary) return; // Locate has its own failure record, not a persistent-rule error.
    ++g_failures;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        g_lastFailure = "program " + std::to_string(program) + " (" + Hex16(uint64_t(entry.context)) + "): " + message;
    }
    gles_agent::Note("live diagnostics: " + message);
}

std::string ReadShaderSource(GLuint shader, bool& ok) {
    ok = false;
    GLint length = 0;
    real_GetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &length);
    if (length <= 1 || size_t(length) > kMaxSourceBytes) return {};
    std::string source(length, '\0');
    GLsizei written = 0;
    real_GetShaderSource(shader, length, &written, &source[0]);
    if (written <= 0) return {};
    source.resize(written);
    ok = true;
    return source;
}

// --- Source analysis and view generation ------------------------------------------------------------------

struct Declaration { std::string type, name; };

// Declarations of one storage qualifier ("in" or "out") of the given scalar/vector types, in source order.
std::vector<Declaration> Declarations(const std::string& source, const char* qualifier) {
    std::vector<Declaration> result;
    const std::string needle = std::string(qualifier) + " ";
    size_t at = 0;
    while ((at = source.find(needle, at)) != std::string::npos) {
        const bool left = at == 0 || !WordChar(source[at - 1]);
        const size_t lineEnd = source.find('\n', at);
        if (left && lineEnd != std::string::npos) {
            // "<qualifiers> <type> <name>;", with an optional layout(...) prefix.
            std::istringstream words(source.substr(at + needle.size(), lineEnd - at - needle.size()));
            std::string word, type, name;
            while (words >> word) {
                if (word == "layout" || word.rfind("layout(", 0) == 0) continue;
                if (word == "highp" || word == "mediump" || word == "lowp" || word == "flat" || word == "smooth" ||
                    word == "centroid" || word == "invariant" || word == "precise") continue;
                if (type.empty()) type = word;
                else { name = word; break; }
            }
            if (!name.empty() && name.back() == ';') name.pop_back();
            if ((type == "float" || type == "vec2" || type == "vec3" || type == "vec4") && Identifier(name))
                result.push_back({type, name});
        }
        at += needle.size();
    }
    return result;
}
int TypeSize(const std::string& type) { return type == "float" ? 1 : type == "vec2" ? 2 : type == "vec3" ? 3 : 4; }

bool UvVarying(const std::string& source, const std::string& requested, bool requireNamed,
               std::string& name, std::string& type, std::string& error) {
    auto inputs = Declarations(source, "in");
    if (inputs.empty()) inputs = Declarations(source, "varying");
    if (!requested.empty()) {
        for (const auto& input : inputs)
            if (input.name == requested) {
                if (TypeSize(input.type) < 2) { error = "input " + requested + " is not a vector"; return false; }
                name = input.name; type = input.type;
                return true;
            }
        error = "the fragment shader has no input named " + requested;
        return false;
    }
    // Prefer UV0/TEXCOORD0 even when a shader declares another UV set first.
    const Declaration* selected = nullptr;
    int best = requireNamed ? 2 : 3;
    for (const auto& input : inputs) {
        if (TypeSize(input.type) < 2) continue;
        std::string lower = input.name;
        for (char& c : lower) c = char(std::tolower((unsigned char)c));
        lower.erase(std::remove(lower.begin(), lower.end(), '_'), lower.end());
        int rank = 2;
        for (const std::string semantic : {"uv", "texcoord"}) {
            const auto position = lower.find(semantic);
            if (position == std::string::npos) continue;
            rank = std::min(rank, 1);
            const auto index = position + semantic.size();
            if (index < lower.size() && lower[index] == '0' &&
                (index + 1 == lower.size() || !std::isdigit(static_cast<unsigned char>(lower[index + 1])))) rank = 0;
        }
        if (rank < best) {
            selected = &input;
            best = rank;
        }
    }
    if (selected) { name = selected->name; type = selected->type; return true; }
    error = requireNamed ? "no named UV input; supply --varying with the UV fragment input" :
                           "the fragment shader has no vector input to read UVs from";
    return false;
}

std::string Number(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(9) << value;
    return out.str();
}

std::string ShaderRgb(uint32_t color) {
    return "vec3(" + Number(((color >> 16) & 255) / 255.0) + ", " + Number(((color >> 8) & 255) / 255.0) +
        ", " + Number((color & 255) / 255.0) + ")";
}

// Writes a vec3 RGB expression to a colour output of any supported shape. An output that carries
// alpha keeps the original value so blending and alpha test behave as the application set them.
std::string Assign(const Declaration& output, const std::string& rgb) {
    if (output.type == "float") return output.name + " = (" + rgb + ").x;\n";
    if (output.type == "vec2") return output.name + " = (" + rgb + ").xy;\n";
    if (output.type == "vec3") return output.name + " = " + rgb + ";\n";
    return output.name + " = vec4(" + rgb + ", " + output.name + ".a);\n";
}

struct ViewCode {
    bool ok = false;
    std::string error;          // why the view cannot be generated for this shader
    std::string source;         // the modified shader text
};

// Wraps the original fragment shader: main is renamed and called from a new main that writes the view.
ViewCode FragmentView(const std::string& source, const rules::Rule& rule) {
    ViewCode code;
    const size_t main = FindMain(source);
    if (main == std::string::npos) { code.error = "the fragment shader has no main function"; return code; }
    if (source.find("gfx_live_orig_main") != std::string::npos) { code.error = "the fragment shader uses the wrapper's reserved name"; return code; }
    auto outputs = Declarations(source, "out");
    if (outputs.empty() && ContainsIdentifier(source, "gl_FragColor")) outputs.push_back({"vec4", "gl_FragColor"});
    if (outputs.empty()) { code.error = "the fragment shader declares no float/vec2/vec3/vec4 colour output"; return code; }
    // A shader with several colour outputs gets the view on the first; the others keep the original value.
    const Declaration& out = outputs.front();
    std::string body;
    if (rule.view == "program_id") {
        if (out.type != "vec4" && out.type != "vec3") { code.error = "program_id requires an RGB or RGBA output"; return code; }
        body = Assign(out, ShaderRgb(rules::kProgramIdPalette[rule.colorSlot - 1]));
    } else if (rule.view == "solid") {
        body = Assign(out, ShaderRgb(rule.color));
    } else if (rule.view == "tint") {
        const auto target = out.type == "vec4" ? out.name + ".rgb" : out.name;
        auto color = ShaderRgb(rule.color);
        if (out.type == "float") color += ".x";
        if (out.type == "vec2") color += ".xy";
        body = target + " = mix(" + target + ", " + color + ", " + Number(rule.strength) + ");\n";
    } else if (rule.view == "uv" || rule.view == "uv_density") {
        std::string name, type, error;
        if (!UvVarying(source, rule.varying, rule.view == "uv_density", name, type, error)) { code.error = error; return code; }
        const std::string xy = type == "vec2" ? name : name + ".xy";
        const std::string cells = "(" + xy + " * " + Number(rule.scale) + ")";
        shader_interface::Tokens tokens(source);
        tokens.Next();
        if (rule.view == "uv") {
            body = Assign(out, "vec3(fract(" + cells + "), 0.0)");
        } else if (rule.autoScale && tokens.version >= 300) {
            // Use a common scale on both axes so the checker still shows UV stretching.
            body = "highp vec2 gfx_live_uv = " + xy + ";\n"
                   "highp vec2 gfx_live_width = fwidth(gfx_live_uv);\n"
                   "highp float gfx_live_rate = max(gfx_live_width.x, gfx_live_width.y);\n"
                   "highp float gfx_live_scale = exp2(clamp(floor(-log2(" +
                   Number(kUvTargetCellPixels) + " * max(gfx_live_rate, 1e-12))), -16.0, 16.0));\n"
                   "highp vec2 gfx_live_cell = floor(gfx_live_uv * gfx_live_scale);\n"
                   "highp float gfx_live_parity = mod(gfx_live_cell.x + gfx_live_cell.y, 2.0);\n";
            body += Assign(out, "gfx_live_rate < 1e-9 ? vec3(0.9, 0.57, 0.16) : vec3(mix(0.52, 0.82, gfx_live_parity))");
        } else {
            // Tile the original interpolated coordinates, including across negative UVs.
            const std::string parity = "mod(floor(" + cells + ".x) + floor(" + cells + ".y), 2.0)";
            body = Assign(out, "vec3(mix(0.52, 0.82, " + parity + "))");
        }
    } else {
        code.error = "view " + rule.view + " is not a fragment-stage view";
        return code;
    }
    code.source = source;
    code.source.replace(main, 9, "void gfx_live_orig_main");
    code.source += "\nvoid main()\n{\n\tgfx_live_orig_main();\n\t" + body + "}\n";
    code.ok = true;
    return code;
}

ViewCode InheritFragmentInputs(const std::string& original, const std::string& replacement) {
    ViewCode code;
    const auto inputs = shader_interface::Parse(original, "in", true);
    if (inputs.conditionalDeclarations) {
        code.error = "inherit_inputs cannot resolve conditional input or precision declarations; supply the resolved declarations explicitly";
        return code;
    }
    if (!shader_interface::Parse(replacement, "in").varyings.empty()) {
        code.error = "omit fragment input declarations when using inherit_inputs";
        return code;
    }
    shader_interface::Tokens prologue(replacement);
    const auto first = prologue.Next();
    if (first.empty() || prologue.conditionalDepth) {
        code.error = "inherit_inputs needs an unconditional first declaration after the shader preamble";
        return code;
    }
    const size_t insertion = first.data() - replacement.data();
    code.source = replacement;
    code.source.insert(insertion, "\n" + inputs.inputDeclarations);
    code.ok = true;
    return code;
}

std::string VaryingMismatches(const std::string& companion, const std::string& original,
                             const std::string& replacement, bool vertexOverride) {
    using shader_interface::Varying;
    const auto expected = shader_interface::Parse(original, vertexOverride ? "out" : "in");
    const auto other = shader_interface::Parse(companion, vertexOverride ? "in" : "out");
    const auto supplied = shader_interface::Parse(replacement, vertexOverride ? "out" : "in");
    const auto find = [](const auto& varyings, const Varying& target) {
        const auto byLocation = std::find_if(varyings.begin(), varyings.end(), [&](const Varying& item) {
            return !item.conditional && item.location && item.location == target.location;
        });
        if (byLocation != varyings.end()) return byLocation;
        return std::find_if(varyings.begin(), varyings.end(), [&](const Varying& item) {
            return !item.conditional && item.name == target.name;
        });
    };
    const auto quote = [](std::string_view word) {
        return "\"" + gles_agent::JsonEscape(std::string(word.substr(0, 256))) + "\"";
    };
    const auto number = [](const std::optional<int>& value) { return value ? std::to_string(*value) : "null"; };
    std::ostringstream out;
    size_t count = 0;
    const auto compare = [&](const Varying& item, const Varying* peer) {
        if (item.conditional || count >= 64) return;
        const auto actual = find(supplied.varyings, item);
        std::vector<const char*> reasons;
        if (actual == supplied.varyings.end()) reasons.push_back("missing");
        else {
            if (actual->type != item.type || actual->block != item.block) reasons.push_back("type");
            if (actual->blockMembers != item.blockMembers) reasons.push_back("block_members");
            if (actual->dimensions != item.dimensions) reasons.push_back("array_size");
            if (actual->location != item.location && actual->location && item.location) reasons.push_back("location");
            if (actual->interpolation != item.interpolation) reasons.push_back("interpolation");
            if (actual->centroid != item.centroid) reasons.push_back("centroid");
            if (actual->sample != item.sample) reasons.push_back("sample");
            if (!actual->precision.empty() && !item.precision.empty() && actual->precision != item.precision)
                reasons.push_back("precision");
        }
        if (reasons.empty()) return;
        out << (count++ ? "," : "[") << "{\"name\":" << quote(item.name)
            << ",\"expected_type\":" << quote(item.type) << ",\"expected_array_size\":" << number(item.arraySize)
            << ",\"expected_location\":" << number(item.location ? item.location : (peer ? peer->location : std::nullopt))
            << ",\"actual_type\":" << (actual != supplied.varyings.end() ? quote(actual->type) : "null")
            << ",\"actual_array_size\":" << (actual != supplied.varyings.end() ? number(actual->arraySize) : "null")
            << ",\"actual_location\":" << (actual != supplied.varyings.end() ? number(actual->location) : "null")
            << ",\"differences\":[";
        for (size_t i = 0; i < reasons.size(); ++i) out << (i ? "," : "") << quote(reasons[i]);
        out << "]}";
    };
    for (const auto& item : expected.varyings) {
        const auto peer = find(other.varyings, item);
        compare(item, peer != other.varyings.end() ? &*peer : nullptr);
    }
    for (const auto& item : other.varyings) {
        if (find(expected.varyings, item) == expected.varyings.end()) compare(item, nullptr);
    }
    if (!vertexOverride && !companion.empty()) {
        for (const auto& item : supplied.varyings) {
            if (item.conditional || count >= 64 || find(expected.varyings, item) != expected.varyings.end() ||
                find(other.varyings, item) != other.varyings.end()) continue;
            out << (count++ ? "," : "[") << "{\"name\":" << quote(item.name)
                << ",\"expected_type\":null,\"expected_location\":null,\"expected_array_size\":null"
                << ",\"actual_type\":" << quote(item.type) << ",\"actual_location\":" << number(item.location)
                << ",\"actual_array_size\":" << number(item.arraySize) << ",\"differences\":[\"no_vertex_output\"]}";
        }
    }
    if (count) out << ']';
    return out.str();
}

// --- Uniforms -----------------------------------------------------------------------------------------------

// GL uniform type values (the enum names differ between header sets).
bool SamplerType(GLenum type) {
    switch (type) {
    case 0x8B5E: case 0x8B5F: case 0x8B60: case 0x8B62: case 0x8D66: case 0x8DC1: case 0x8DC2: case 0x8DC3:
    case 0x8DC4: case 0x8DC5: case 0x8DC9: case 0x8DCA: case 0x8DCB: case 0x8DCC: case 0x8DCF: case 0x8DD0:
    case 0x8DD1: case 0x8DD2: case 0x8DD3: case 0x8DD4: case 0x8DD7: case 0x8DD8:
        return true;
    default: return false;
    }
}

const char* GlslType(GLenum type) {
#define GLSL_TYPE(token, name) case token: return #name
    switch (type) {
    GLSL_TYPE(GL_FLOAT, float); GLSL_TYPE(GL_FLOAT_VEC2, vec2); GLSL_TYPE(GL_FLOAT_VEC3, vec3); GLSL_TYPE(GL_FLOAT_VEC4, vec4);
    GLSL_TYPE(GL_FLOAT_MAT2, mat2); GLSL_TYPE(GL_FLOAT_MAT3, mat3); GLSL_TYPE(GL_FLOAT_MAT4, mat4);
    GLSL_TYPE(GL_FLOAT_MAT2x3, mat2x3); GLSL_TYPE(GL_FLOAT_MAT2x4, mat2x4); GLSL_TYPE(GL_FLOAT_MAT3x2, mat3x2);
    GLSL_TYPE(GL_FLOAT_MAT3x4, mat3x4); GLSL_TYPE(GL_FLOAT_MAT4x2, mat4x2); GLSL_TYPE(GL_FLOAT_MAT4x3, mat4x3);
    GLSL_TYPE(GL_INT, int); GLSL_TYPE(GL_INT_VEC2, ivec2); GLSL_TYPE(GL_INT_VEC3, ivec3); GLSL_TYPE(GL_INT_VEC4, ivec4);
    GLSL_TYPE(GL_UNSIGNED_INT, uint); GLSL_TYPE(GL_UNSIGNED_INT_VEC2, uvec2); GLSL_TYPE(GL_UNSIGNED_INT_VEC3, uvec3); GLSL_TYPE(GL_UNSIGNED_INT_VEC4, uvec4);
    GLSL_TYPE(GL_BOOL, bool); GLSL_TYPE(GL_BOOL_VEC2, bvec2); GLSL_TYPE(GL_BOOL_VEC3, bvec3); GLSL_TYPE(GL_BOOL_VEC4, bvec4);
    GLSL_TYPE(GL_SAMPLER_2D, sampler2D); GLSL_TYPE(GL_SAMPLER_3D, sampler3D); GLSL_TYPE(GL_SAMPLER_CUBE, samplerCube);
    GLSL_TYPE(GL_SAMPLER_2D_SHADOW, sampler2DShadow); GLSL_TYPE(GL_SAMPLER_CUBE_SHADOW, samplerCubeShadow);
    GLSL_TYPE(GL_SAMPLER_2D_ARRAY, sampler2DArray); GLSL_TYPE(GL_SAMPLER_2D_ARRAY_SHADOW, sampler2DArrayShadow);
    GLSL_TYPE(GL_INT_SAMPLER_2D, isampler2D); GLSL_TYPE(GL_INT_SAMPLER_3D, isampler3D);
    GLSL_TYPE(GL_INT_SAMPLER_CUBE, isamplerCube); GLSL_TYPE(GL_INT_SAMPLER_2D_ARRAY, isampler2DArray);
    GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_2D, usampler2D); GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_3D, usampler3D);
    GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_CUBE, usamplerCube); GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_2D_ARRAY, usampler2DArray);
    GLSL_TYPE(GL_SAMPLER_BUFFER, samplerBuffer); GLSL_TYPE(GL_INT_SAMPLER_BUFFER, isamplerBuffer);
    GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_BUFFER, usamplerBuffer);
    GLSL_TYPE(GL_SAMPLER_CUBE_MAP_ARRAY, samplerCubeArray); GLSL_TYPE(GL_SAMPLER_CUBE_MAP_ARRAY_SHADOW, samplerCubeArrayShadow);
    GLSL_TYPE(GL_INT_SAMPLER_CUBE_MAP_ARRAY, isamplerCubeArray); GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_CUBE_MAP_ARRAY, usamplerCubeArray);
    GLSL_TYPE(GL_SAMPLER_2D_MULTISAMPLE, sampler2DMS); GLSL_TYPE(GL_INT_SAMPLER_2D_MULTISAMPLE, isampler2DMS);
    GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE, usampler2DMS);
    GLSL_TYPE(GL_SAMPLER_2D_MULTISAMPLE_ARRAY, sampler2DMSArray);
    GLSL_TYPE(GL_INT_SAMPLER_2D_MULTISAMPLE_ARRAY, isampler2DMSArray);
    GLSL_TYPE(GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE_ARRAY, usampler2DMSArray);
    GLSL_TYPE(0x8D66, samplerExternalOES);
    default: return "unknown";
    }
#undef GLSL_TYPE
}

GLint MapLocation(const Entry& entry, GLint location);

void RestoreWithdrawnProgram(uintptr_t context) {
    if (!t_boundReplacement || t_entry->context != context || t_entry->replacement.load() == t_boundReplacement) return;
    real_UseProgram(t_entry->program);
    t_boundReplacement = 0;
}

static void APIENTRY LiveUniformBlockBinding(GLuint program, GLuint block, GLuint binding) {
    real_UniformBlockBinding(program, block, binding);
    if (!g_active.load()) return;
    const auto context = (uintptr_t)real_GetCurrentContext();
    GLuint replacement = 0;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto found = g_entries.find({context, program});
        if (found != g_entries.end()) replacement = found->second->replacement.load();
    }
    if (!replacement) return;
    char name[256] = {};
    GLsizei length = 0;
    real_GetActiveUniformBlockName(program, block, sizeof name, &length, name);
    if (length <= 0 || length >= GLsizei(sizeof name) - 1) return;
    const GLuint mapped = real_GetUniformBlockIndex(replacement, name);
    if (mapped != GL_INVALID_INDEX) real_UniformBlockBinding(replacement, mapped, binding);
}

template <class Setter, class DirectSetter, class... Values>
void WriteUniform(Setter setter, DirectSetter directSetter, GLint location, Values... values) {
    if (t_boundReplacement && location >= 0) {
        const auto context = (uintptr_t)real_GetCurrentContext();
        RestoreWithdrawnProgram(context);
        if (t_boundReplacement && t_entry->context == context) {
            // The application may cache this value and never send it again after live-clear.
            if (directSetter && t_entry->directUniformWrites) {
                directSetter(t_entry->program, location, values...);
            } else {
                real_UseProgram(t_entry->program);
                setter(location, values...);
                real_UseProgram(t_boundReplacement);
            }
            location = MapLocation(*t_entry, location);
        }
    }
    if (location != kDrop) setter(location, values...);
}

#define LIVE_UNIFORM(Name, Signature, ...) \
    static decltype(_gl##Name) real_gl##Name = nullptr; \
    static void APIENTRY Live##Name Signature { WriteUniform(real_gl##Name, _glProgram##Name, location, __VA_ARGS__); }
#define LIVE_UNIFORMS(T, Suffix) \
    LIVE_UNIFORM(Uniform1##Suffix, (GLint location, T a), a) \
    LIVE_UNIFORM(Uniform2##Suffix, (GLint location, T a, T b), a, b) \
    LIVE_UNIFORM(Uniform3##Suffix, (GLint location, T a, T b, T c), a, b, c) \
    LIVE_UNIFORM(Uniform4##Suffix, (GLint location, T a, T b, T c, T d), a, b, c, d) \
    LIVE_UNIFORM(Uniform1##Suffix##v, (GLint location, GLsizei count, const T* data), count, data) \
    LIVE_UNIFORM(Uniform2##Suffix##v, (GLint location, GLsizei count, const T* data), count, data) \
    LIVE_UNIFORM(Uniform3##Suffix##v, (GLint location, GLsizei count, const T* data), count, data) \
    LIVE_UNIFORM(Uniform4##Suffix##v, (GLint location, GLsizei count, const T* data), count, data)
#define LIVE_MATRIX(Size) \
    LIVE_UNIFORM(UniformMatrix##Size##fv, (GLint location, GLsizei count, GLboolean transpose, const GLfloat* data), count, transpose, data)
LIVE_UNIFORMS(GLfloat, f)
LIVE_UNIFORMS(GLint, i)
LIVE_UNIFORMS(GLuint, ui)
LIVE_MATRIX(2) LIVE_MATRIX(3) LIVE_MATRIX(4)
LIVE_MATRIX(2x3) LIVE_MATRIX(2x4) LIVE_MATRIX(3x2) LIVE_MATRIX(3x4) LIVE_MATRIX(4x2) LIVE_MATRIX(4x3)
#undef LIVE_MATRIX
#undef LIVE_UNIFORMS
#undef LIVE_UNIFORM

struct UniformInfo { std::string name; GLenum type; GLint size; };
std::vector<UniformInfo> ActiveUniforms(GLuint program, GLint limit = 4096) {
    std::vector<UniformInfo> result;
    GLint uniforms = 0;
    real_GetProgramiv(program, GL_ACTIVE_UNIFORMS, &uniforms);
    for (GLint i = 0; i < uniforms && i < limit; ++i) {
        GLint size = 0; GLenum type = 0; GLsizei nameLength = 0; char name[1024] = {};
        real_GetActiveUniform(program, i, sizeof name, &nameLength, &size, &type, name);
        if (nameLength <= 0 || nameLength >= GLsizei(sizeof name) || size <= 0) continue; // truncated or invalid
        result.push_back({std::string(name, size_t(nameLength)), type, size});
    }
    return result;
}
// Reflection normally names an array's first element with [0]. For members
// of aggregate uniforms the subscript may appear before a field name.
std::vector<std::string> ElementNames(const UniformInfo& info) {
    if (info.size == 1) return {info.name};
    const auto index = info.name.rfind("[0]");
    const auto prefix = info.name.substr(0, index);
    const auto suffix = index == std::string::npos ? std::string{} : info.name.substr(index + 3);
    std::vector<std::string> names;
    names.reserve(size_t(info.size));
    for (GLint i = 0; i < info.size; ++i)
        names.push_back(prefix + "[" + std::to_string(i) + "]" + suffix);
    return names;
}

// Components one uniform type holds, or 0 for a type that is not copied by value.
int TypeComponents(GLenum type) {
    switch (type) {
    case 0x1406: case 0x1404: case 0x8B56: case 0x1405: return 1; // float, int, bool, uint
    case 0x8B50: case 0x8B53: case 0x8B57: case 0x8DC6: return 2;
    case 0x8B51: case 0x8B54: case 0x8B58: case 0x8DC7: return 3;
    case 0x8B52: case 0x8B55: case 0x8B59: case 0x8DC8: return 4;
    case GL_FLOAT_MAT2: return 4;
    case GL_FLOAT_MAT2x3: case GL_FLOAT_MAT3x2: return 6;
    case GL_FLOAT_MAT2x4: case GL_FLOAT_MAT4x2: return 8;
    case GL_FLOAT_MAT3: return 9;
    case GL_FLOAT_MAT3x4: case GL_FLOAT_MAT4x3: return 12;
    case GL_FLOAT_MAT4: return 16;
    default: return 0;
    }
}

// A GLES getter reads the element at its location. Locations in this run have
// been verified by name for both programs. Pack the elements for one setter
// call, with separate scratch space for drivers that write beyond one element.
bool CopyUniform(GLenum type, GLint arraySize, GLint count, GLuint original, GLint from, GLint to) {
    const int components = SamplerType(type) ? 1 : TypeComponents(type);
    if (!components || count <= 0 || count > arraySize) return false;
    const size_t declared = size_t(components) * size_t(arraySize);
    if (declared > 4096) return false;
    const size_t packed = size_t(components) * size_t(count);
    const size_t capacity = packed + declared + 64;
    thread_local std::vector<GLfloat> floats;
    thread_local std::vector<GLint> ints;
    thread_local std::vector<GLuint> uints;
    const auto copy = [&](auto& values, auto getter, auto setter, auto... parameters) {
        if (!getter || !setter) return false;
        if (values.size() < capacity) values.resize(capacity);
        auto* scratch = values.data() + packed;
        for (GLint element = 0; element < count; ++element) {
            getter(original, from + element, scratch);
            std::copy_n(scratch, components, values.data() + size_t(element) * size_t(components));
        }
        setter(to, count, parameters..., values.data());
        return true;
    };
    if (SamplerType(type)) return copy(ints, real_GetUniformiv, real_glUniform1iv);
    switch (type) {
    case 0x1404: case 0x8B56: return copy(ints, real_GetUniformiv, real_glUniform1iv);
    case 0x8B53: case 0x8B57: return copy(ints, real_GetUniformiv, real_glUniform2iv);
    case 0x8B54: case 0x8B58: return copy(ints, real_GetUniformiv, real_glUniform3iv);
    case 0x8B55: case 0x8B59: return copy(ints, real_GetUniformiv, real_glUniform4iv);
    case 0x1405: return copy(uints, real_GetUniformuiv, real_glUniform1uiv);
    case 0x8DC6: return copy(uints, real_GetUniformuiv, real_glUniform2uiv);
    case 0x8DC7: return copy(uints, real_GetUniformuiv, real_glUniform3uiv);
    case 0x8DC8: return copy(uints, real_GetUniformuiv, real_glUniform4uiv);
    case 0x1406: return copy(floats, real_GetUniformfv, real_glUniform1fv);
    case 0x8B50: return copy(floats, real_GetUniformfv, real_glUniform2fv);
    case 0x8B51: return copy(floats, real_GetUniformfv, real_glUniform3fv);
    case 0x8B52: return copy(floats, real_GetUniformfv, real_glUniform4fv);
    case 0x8B5A: return copy(floats, real_GetUniformfv, real_glUniformMatrix2fv, GL_FALSE);
    case 0x8B5B: return copy(floats, real_GetUniformfv, real_glUniformMatrix3fv, GL_FALSE);
    case 0x8B5C: return copy(floats, real_GetUniformfv, real_glUniformMatrix4fv, GL_FALSE);
    case 0x8B65: return copy(floats, real_GetUniformfv, real_glUniformMatrix2x3fv, GL_FALSE);
    case 0x8B66: return copy(floats, real_GetUniformfv, real_glUniformMatrix2x4fv, GL_FALSE);
    case 0x8B67: return copy(floats, real_GetUniformfv, real_glUniformMatrix3x2fv, GL_FALSE);
    case 0x8B68: return copy(floats, real_GetUniformfv, real_glUniformMatrix3x4fv, GL_FALSE);
    case 0x8B69: return copy(floats, real_GetUniformfv, real_glUniformMatrix4x2fv, GL_FALSE);
    case 0x8B6A: return copy(floats, real_GetUniformfv, real_glUniformMatrix4x3fv, GL_FALSE);
    default: return false;
    }
}

std::vector<UniformCopy> UniformCopies(const Entry& entry, GLuint original) {
    std::vector<UniformCopy> copies;
    const auto uniforms = ActiveUniforms(original);
    LIVE_LOG("seed program %u uniforms %zu", original, uniforms.size());
    for (const UniformInfo& info : uniforms) {
        const auto names = ElementNames(info);
        LIVE_LOG("seed uniform %s type 0x%x size %d", info.name.c_str(), info.type, info.size);
        for (size_t at = 0; at < names.size();) {
            const GLint from = real_GetUniformLocation(original, names[at].c_str());
            if (from < 0 || size_t(from) >= entry.locations.size()) { ++at; continue; }
            const GLint to = entry.locations[size_t(from)];
            if (to < 0) { ++at; continue; }
            GLint count = 1;
            while (at + size_t(count) < names.size() && from + count >= 0 && size_t(from + count) < entry.locations.size() &&
                   real_GetUniformLocation(original, names[at + size_t(count)].c_str()) == from + count &&
                   entry.locations[size_t(from + count)] == to + count)
                ++count;
            LIVE_LOG("seed copy %s from %d to %d count %d", names[at].c_str(), from, to, count);
            copies.push_back({info.type, info.size, count, from, to});
            at += size_t(count);
        }
    }
    return copies;
}

void SyncUniforms(const std::vector<UniformCopy>& copies, GLuint original) {
    for (const auto& copy : copies)
        if (CopyUniform(copy.type, copy.arraySize, copy.count, original, copy.from, copy.to))
            g_uniformsSeeded += uint64_t(copy.count);
}

// Called with the replacement bound and the program's own context current.
void SeedUniforms(const Entry& entry, GLuint original) {
    SyncUniforms(UniformCopies(entry, original), original);
    LIVE_STAGE("seed:copied");
    DrainErrors();
}

// --- Replacement --------------------------------------------------------------------------------------------

bool ShaderStages(GLuint program, GLuint& vertex, GLuint& fragment) {
    GLint attached = 0;
    real_GetProgramiv(program, GL_ATTACHED_SHADERS, &attached);
    if (attached < 1 || attached > 8) return false;
    GLuint shaders[8] = {};
    GLsizei count = 0;
    real_GetAttachedShaders(program, 8, &count, shaders);
    int others = 0;
    for (GLsizei i = 0; i < count && i < 8; ++i) {
        GLint type = 0;
        real_GetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
        if (type == GL_VERTEX_SHADER && !vertex) vertex = shaders[i];
        else if (type == GL_FRAGMENT_SHADER && !fragment) fragment = shaders[i];
        else ++others;
    }
    return vertex && fragment && !others;
}

void StoreSource(Entry& entry, const std::string& source, bool ok) {
    entry.sourceFailed = !ok;
    entry.sourceRead = ok;
    entry.sourceBytes = source.size();
    entry.sourceDigest = ok ? Digest(source) : 0;
    entry.preview = source.substr(0, kMaxSourcePreviewBytes);
}

void CopyAttributeLocations(GLuint original, GLuint clone) {
    GLint attributes = 0;
    real_GetProgramiv(original, GL_ACTIVE_ATTRIBUTES, &attributes);
    for (GLint i = 0; i < attributes && i < 256; ++i) {
        GLint size = 0; GLenum type = 0; GLsizei length = 0; char name[256] = {};
        real_GetActiveAttrib(original, i, sizeof name, &length, &size, &type, name);
        if (length <= 0 || std::strncmp(name, "gl_", 3) == 0) continue;
        const GLint location = real_GetAttribLocation(original, name);
        if (location >= 0) real_BindAttribLocation(clone, location, name);
    }
}

void CopyBlockBindings(GLuint original, GLuint clone, std::vector<std::pair<GLuint, GLuint>>* mapping = nullptr) {
    GLint blocks = 0;
    real_GetProgramiv(original, GL_ACTIVE_UNIFORM_BLOCKS, &blocks);
    for (GLint i = 0; i < blocks && i < 64; ++i) {
        GLint binding = 0;
        real_GetActiveUniformBlockiv(original, i, GL_UNIFORM_BLOCK_BINDING, &binding);
        char name[256] = {};
        GLsizei length = 0;
        real_GetActiveUniformBlockName(original, i, sizeof name, &length, name);
        const GLuint index = real_GetUniformBlockIndex(clone, name);
        if (index != GL_INVALID_INDEX) {
            real_UniformBlockBinding(clone, index, GLuint(binding));
            if (mapping) mapping->emplace_back(GLuint(i), index);
        }
    }
}

std::string ResourceName(GLuint program, GLenum interface, GLuint index) {
    char name[1024] = {};
    GLsizei length = 0;
    _glGetProgramResourceName(program, interface, index, sizeof name, &length, name);
    if (length <= 0 || length >= GLsizei(sizeof name) - 1) return {};
    return std::string(name, size_t(length));
}

std::string ResourceBlock(GLuint program, GLenum interface, GLuint index) {
    const GLenum property = GL_BLOCK_INDEX;
    GLint block = -1;
    _glGetProgramResourceiv(program, interface, index, 1, &property, 1, nullptr, &block);
    if (block < 0) return "-";
    return ResourceName(program, interface == GL_UNIFORM ? GL_UNIFORM_BLOCK : GL_SHADER_STORAGE_BLOCK, GLuint(block));
}

std::string CheckResources(GLuint original, GLuint replacement, GLenum interface, const char* label,
                           std::initializer_list<GLenum> properties, bool exactCount = false) {
    GLint count = 0;
    _glGetProgramInterfaceiv(replacement, interface, GL_ACTIVE_RESOURCES, &count);
    if (exactCount) {
        GLint originalCount = 0;
        _glGetProgramInterfaceiv(original, interface, GL_ACTIVE_RESOURCES, &originalCount);
        if (originalCount != count) return std::string("changed active ") + label + " count";
    }
    if (count < 0 || count > 4096) return std::string("too many active ") + label + " resources";
    std::vector<GLint> before(properties.size()), after(properties.size());
    for (GLint i = 0; i < count; ++i) {
        const auto name = ResourceName(replacement, interface, GLuint(i));
        if (name.empty()) return std::string("could not read an active ") + label + " name";
        const auto old = _glGetProgramResourceIndex(original, interface, name.c_str());
        if (old == GL_INVALID_INDEX) return std::string("added active ") + label + " " + name;
        const auto size = GLsizei(properties.size());
        _glGetProgramResourceiv(original, interface, old, size, properties.begin(), size, nullptr, before.data());
        _glGetProgramResourceiv(replacement, interface, GLuint(i), size, properties.begin(), size, nullptr, after.data());
        if (before != after) return std::string("changed active ") + label + " " + name;
        if (interface == GL_UNIFORM || interface == GL_BUFFER_VARIABLE) {
            const auto block = ResourceBlock(replacement, interface, GLuint(i));
            if (block.empty() || block != ResourceBlock(original, interface, old))
                return std::string("changed the buffer of ") + label + " " + name;
        }
    }
    return {};
}

std::string CheckCustomInterface(GLuint original, GLuint replacement) {
    GLint atomicBuffers = 0;
    _glGetProgramInterfaceiv(replacement, GL_ATOMIC_COUNTER_BUFFER, GL_ACTIVE_RESOURCES, &atomicBuffers);
    if (atomicBuffers) return "active atomic counters are unsupported in custom shaders";
    auto error = CheckResources(original, replacement, GL_PROGRAM_INPUT, "vertex input", {GL_TYPE, GL_ARRAY_SIZE, GL_LOCATION});
    if (error.empty()) error = CheckResources(original, replacement, GL_PROGRAM_OUTPUT, "fragment output", {GL_TYPE, GL_ARRAY_SIZE, GL_LOCATION}, true);
    if (error.empty()) error = CheckResources(original, replacement, GL_UNIFORM, "uniform", {GL_TYPE, GL_ARRAY_SIZE, GL_OFFSET, GL_ARRAY_STRIDE, GL_MATRIX_STRIDE, GL_IS_ROW_MAJOR});
    if (error.empty()) error = CheckResources(original, replacement, GL_UNIFORM_BLOCK, "uniform block", {GL_BUFFER_BINDING, GL_BUFFER_DATA_SIZE});
    if (error.empty()) error = CheckResources(original, replacement, GL_SHADER_STORAGE_BLOCK, "storage block", {GL_BUFFER_BINDING, GL_BUFFER_DATA_SIZE});
    if (error.empty()) error = CheckResources(original, replacement, GL_BUFFER_VARIABLE, "storage member",
        {GL_TYPE, GL_ARRAY_SIZE, GL_OFFSET, GL_ARRAY_STRIDE, GL_MATRIX_STRIDE, GL_IS_ROW_MAJOR, GL_TOP_LEVEL_ARRAY_SIZE, GL_TOP_LEVEL_ARRAY_STRIDE});
    if (real_GetError() != GL_NO_ERROR && error.empty()) return "could not inspect the linked shader interface";
    return error;
}

constexpr GLint kMaxInspectResources = 256;

struct LiveTexture {
    std::string name;
    GLenum type = 0, target = 0;
    GLint unit = -1, object = 0, sampler = 0, base = 0, max = 0;
    GLint width = 0, height = 0, depth = 1, format = 0, compressed = 0;
    GLint minFilter = 0, magFilter = 0, wrapS = 0, wrapT = 0, wrapR = 0, compareMode = 0;
};

struct TextureTarget {
    std::string_view type;
    GLenum target, binding;
};

constexpr TextureTarget kTextureTargets[] = {
    {"2D", GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D},
    {"2DArray", GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BINDING_2D_ARRAY},
    {"3D", GL_TEXTURE_3D, GL_TEXTURE_BINDING_3D},
    {"Cube", GL_TEXTURE_CUBE_MAP, GL_TEXTURE_BINDING_CUBE_MAP},
    {"ExternalOES", 0x8D65, 0x8D67},
    {"Buffer", GL_TEXTURE_BUFFER, GL_TEXTURE_BINDING_BUFFER},
    {"2DMS", GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_BINDING_2D_MULTISAMPLE},
    {"2DMSArray", GL_TEXTURE_2D_MULTISAMPLE_ARRAY, GL_TEXTURE_BINDING_2D_MULTISAMPLE_ARRAY},
    {"CubeArray", GL_TEXTURE_CUBE_MAP_ARRAY, GL_TEXTURE_BINDING_CUBE_MAP_ARRAY},
};

const TextureTarget* SamplerTarget(GLenum type) {
    std::string_view name = GlslType(type);
    const auto sampler = name.find("sampler");
    if (sampler == name.npos) return nullptr;
    name.remove_prefix(sampler + 7);
    if (name.size() > 6 && name.substr(name.size() - 6) == "Shadow") name.remove_suffix(6);
    for (const auto& target : kTextureTargets) if (target.type == name) return &target;
    return nullptr;
}

bool InspectableTexture(GLenum target) {
    return target == GL_TEXTURE_2D || target == GL_TEXTURE_2D_ARRAY ||
           target == GL_TEXTURE_3D || target == GL_TEXTURE_CUBE_MAP;
}

constexpr GLenum kAstcLinear = 0x93B0, kAstcSrgb = 0x93D0;
bool AstcColorFormat(GLenum format, GLenum first) {
    return format >= first && format < first + texture_payload::kAstcBlocks.size();
}

bool SrgbColorFormat(GLenum format) {
    return format == GL_SRGB8_ALPHA8 || format == GL_SRGB8 || AstcColorFormat(format, kAstcSrgb) ||
           format == GL_COMPRESSED_SRGB8_ETC2 || format == GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2 ||
           format == GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC;
}

void DescribeTexture(LiveTexture& texture, GLint mip, unsigned face) {
    const GLenum levelTarget = texture.target == GL_TEXTURE_CUBE_MAP
        ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : texture.target;
    _glGetTexLevelParameteriv(levelTarget, mip, GL_TEXTURE_WIDTH, &texture.width);
    _glGetTexLevelParameteriv(levelTarget, mip, GL_TEXTURE_HEIGHT, &texture.height);
    _glGetTexLevelParameteriv(levelTarget, mip, GL_TEXTURE_INTERNAL_FORMAT, &texture.format);
    _glGetTexLevelParameteriv(levelTarget, mip, GL_TEXTURE_COMPRESSED, &texture.compressed);
    if (texture.target == GL_TEXTURE_2D_ARRAY || texture.target == GL_TEXTURE_3D)
        _glGetTexLevelParameteriv(levelTarget, mip, GL_TEXTURE_DEPTH, &texture.depth);
}

std::vector<LiveTexture> BoundTextures(GLuint program, const std::vector<UniformInfo>& uniforms, bool& truncated) {
    std::vector<LiveTexture> rows;
    GLint active = GL_TEXTURE0, units = 0;
    _glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    _glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &units);
    for (const auto& uniform : uniforms) {
        const auto* target = SamplerTarget(uniform.type);
        if (!target) continue;
        for (const auto& name : ElementNames(uniform)) {
            if (rows.size() >= 128) { truncated = true; break; }
            const GLint location = real_GetUniformLocation(program, name.c_str());
            if (location < 0) continue;
            std::vector<GLint> values(size_t(uniform.size), -1);
            real_GetUniformiv(program, location, values.data());
            auto& row = rows.emplace_back();
            row.name = name;
            row.type = uniform.type;
            row.target = target->target;
            row.unit = values.front();
            if (row.unit < 0 || row.unit >= units) continue;
            _glActiveTexture(GL_TEXTURE0 + row.unit);
            _glGetIntegerv(target->binding, &row.object);
            _glGetIntegerv(GL_SAMPLER_BINDING, &row.sampler);
            if (row.object && InspectableTexture(row.target)) {
                const auto getSampler = [&](GLenum name, GLint& value) {
                    if (row.sampler) _glGetSamplerParameteriv(GLuint(row.sampler), name, &value);
                    else _glGetTexParameteriv(row.target, name, &value);
                };
                getSampler(GL_TEXTURE_MIN_FILTER, row.minFilter);
                getSampler(GL_TEXTURE_MAG_FILTER, row.magFilter);
                getSampler(GL_TEXTURE_WRAP_S, row.wrapS);
                getSampler(GL_TEXTURE_WRAP_T, row.wrapT);
                getSampler(GL_TEXTURE_WRAP_R, row.wrapR);
                getSampler(GL_TEXTURE_COMPARE_MODE, row.compareMode);
                _glGetTexParameteriv(row.target, GL_TEXTURE_BASE_LEVEL, &row.base);
                _glGetTexParameteriv(row.target, GL_TEXTURE_MAX_LEVEL, &row.max);
                DescribeTexture(row, row.base, 0);
            }
        }
        if (rows.size() >= 128) { truncated = true; break; }
    }
    _glActiveTexture(GLenum(active));
    return rows;
}

void WriteTextures(std::ostream& out, const std::vector<LiveTexture>& rows) {
    out << '[';
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        out << (i ? "," : "") << "{\"uniform\":\"" << gles_agent::JsonEscape(row.name) << "\""
            << ",\"sampler_type\":\"" << GlslType(row.type) << "\",\"unit\":" << row.unit
            << ",\"texture\":" << row.object << ",\"sampler_object\":" << row.sampler
            << ",\"target\":" << row.target;
        if (row.width > 0 && row.height > 0)
            out << ",\"base_level\":" << row.base << ",\"max_level\":" << row.max
                << ",\"width\":" << row.width << ",\"height\":" << row.height << ",\"depth\":" << row.depth
                << ",\"internal_format\":" << row.format << ",\"compressed\":" << (row.compressed ? "true" : "false")
                << ",\"sampling\":{\"min_filter\":" << row.minFilter << ",\"mag_filter\":" << row.magFilter
                << ",\"wrap_s\":" << row.wrapS << ",\"wrap_t\":" << row.wrapT << ",\"wrap_r\":" << row.wrapR
                << ",\"compare_mode\":" << row.compareMode << '}';
        out << '}';
    }
    out << ']';
}

// The mutex protects pointer publication and retirement. No GL operation runs while it is held.
void UpdateTextureWork() {
    g_textureWork.store(g_pendingTextures || g_activeTextures || !g_textureDeletes.empty());
}

// Called under g_textureMutex. A prepared image can only be deleted on its owning context.
void RetireTexture(const TextureOverride& texture) {
    g_textureDeletes.emplace_back(uintptr_t(texture.target.identityContext), texture.replacement);
}

void RejectTextureBatch(TextureBatch& batch, const char* code, const std::string& error) {
    if (batch.done) return;
    for (const auto& upload : batch.uploads)
        if (upload->ready) RetireTexture(*upload);
    batch.done = true;
    batch.errorCode = code;
    batch.error = error;
}

void ReapTextures(uintptr_t context) {
    std::vector<GLuint> textures;
    {
        std::unique_lock<std::mutex> lock(g_textureMutex, std::try_to_lock);
        if (!lock) return;
        const auto first = std::remove_if(g_textureDeletes.begin(), g_textureDeletes.end(), [&](const auto& item) {
            if (item.first != context) return false;
            textures.push_back(item.second);
            return true;
        });
        g_textureDeletes.erase(first, g_textureDeletes.end());
        UpdateTextureWork();
    }
    if (!textures.empty()) real_DeleteTextures(GLsizei(textures.size()), textures.data());
}

static void APIENTRY LiveDeleteTextures(GLsizei count, const GLuint* textures) {
    if (count > 0 && textures && g_textureWork.load()) {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        const auto deletes = [&](unsigned object) {
            return std::find(textures, textures + count, object) != textures + count;
        };
        // GL names can be shared by EGL contexts. Revoke conservatively when the selected name is deleted.
        if (g_pendingTextures && !g_pendingTextures->done &&
            std::any_of(g_pendingTextures->proposed.begin(), g_pendingTextures->proposed.end(),
                        [&](const auto& texture) { return deletes(texture->original); })) {
            RejectTextureBatch(*g_pendingTextures, "texture_unavailable", "The application deleted a texture in the requested set");
        }
        if (g_activeTextures && std::any_of(g_activeTextures->begin(), g_activeTextures->end(),
                                           [&](const auto& texture) { return deletes(texture->original); })) {
            TextureSet remaining;
            for (const auto& texture : *g_activeTextures) {
                if (deletes(texture->original)) RetireTexture(*texture);
                else remaining.push_back(texture);
            }
            g_activeTextures = remaining.empty() ? nullptr : std::make_shared<TextureSet>(std::move(remaining));
        }
        UpdateTextureWork();
    }
    real_DeleteTextures(count, textures);
}

class TextureUnit {
public:
    explicit TextureUnit(GLint unit) : unit_(unit) {
        _glGetIntegerv(GL_ACTIVE_TEXTURE, &previous_);
        _glActiveTexture(GL_TEXTURE0 + unit);
        _glGetIntegerv(GL_TEXTURE_BINDING_2D, &original_);
    }
    ~TextureUnit() {
        if (bound_) {
            _glActiveTexture(GL_TEXTURE0 + unit_);
            _glBindTexture(GL_TEXTURE_2D, GLuint(original_));
        }
        RestoreSelector();
    }
    GLuint Object() const { return GLuint(original_); }
    void Bind(GLuint object) {
        _glBindTexture(GL_TEXTURE_2D, object);
        bound_ = true;
    }
    void RestoreSelector() const { _glActiveTexture(GLenum(previous_)); }
private:
    GLint unit_, previous_ = GL_TEXTURE0, original_ = 0;
    bool bound_ = false;
};

std::string UploadTexture(TextureOverride& replacement, const LiveTexture& original) {
    const auto& layout = replacement.layout;
    const auto format = GLenum(original.format);
    const bool astc = AstcColorFormat(format, kAstcSrgb) || AstcColorFormat(format, kAstcLinear);
    const bool srgb = SrgbColorFormat(format);
    if (!astc && format != GL_RGBA8 && format != GL_SRGB8_ALPHA8)
        return "Texture replacement supports RGBA8, sRGB RGBA8 and ASTC color textures";
    if (layout.astc && !astc) return "An ASTC replacement requires an original ASTC texture";
    if (GLint(layout.width) != original.width || GLint(layout.height) != original.height)
        return "Replacement dimensions differ from the original texture's base level";

    TextureUnit unit(original.unit);
    GLint unpack = 0;
    const GLenum pixelStore[] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SKIP_ROWS};
    GLint previous[4]{};
    _glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
    _glGenTextures(1, &replacement.replacement);
    if (!replacement.replacement) return "Could not create the replacement texture";
    const GLint level = original.base;
    const GLenum storage = layout.astc ? (srgb ? kAstcSrgb : kAstcLinear) + layout.astc - 1 :
                           (srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8);
    const GLenum textureParams[] = {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T,
                                    GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B, GL_TEXTURE_SWIZZLE_A};
    GLint parameters[8]{};
    for (size_t i = 0; i < std::size(textureParams); ++i)
        _glGetTexParameteriv(GL_TEXTURE_2D, textureParams[i], &parameters[i]);
    unit.Bind(replacement.replacement);
    for (size_t i = 0; i < std::size(textureParams); ++i)
        _glTexParameteri(GL_TEXTURE_2D, textureParams[i], parameters[i]);
    _glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, level);
    _glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, level);
    for (size_t i = 0; i < std::size(pixelStore); ++i) {
        _glGetIntegerv(pixelStore[i], &previous[i]);
        _glPixelStorei(pixelStore[i], i == 0 ? 1 : 0);
    }
    _glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    if (layout.astc)
        _glCompressedTexImage2D(GL_TEXTURE_2D, level, storage, original.width, original.height, 0,
                                GLsizei(replacement.pixels.size()), replacement.pixels.data());
    else
        _glTexImage2D(GL_TEXTURE_2D, level, storage, original.width, original.height, 0, GL_RGBA,
                      GL_UNSIGNED_BYTE, replacement.pixels.data());
    _glBindBuffer(GL_PIXEL_UNPACK_BUFFER, GLuint(unpack));
    for (size_t i = 0; i < std::size(pixelStore); ++i) _glPixelStorei(pixelStore[i], previous[i]);
    LiveTexture uploaded;
    uploaded.target = GL_TEXTURE_2D;
    DescribeTexture(uploaded, level, 0);
    if (uploaded.width != original.width || uploaded.height != original.height || GLenum(uploaded.format) != storage)
        return "The GLES driver did not allocate the requested replacement image";
    replacement.level = level;
    replacement.format = storage;
    return {};
}

bool MatchesTextureProgram(const TextureOverride& texture, const Entry& entry) {
    return texture.target.identityContext == uint64_t(entry.context) && texture.target.identityProgram == entry.program;
}

// An empty optional means this draw did not bind the requested original texture.
std::optional<std::string> PrepareTexture(TextureOverride& pending, const Entry& entry) {
    std::string error;
    if (pending.originalLocation < 0) {
        GLint major = 0, minor = 0;
        const auto* version = reinterpret_cast<const char*>(_glGetString(GL_VERSION));
        if (!version || sscanf(version, "OpenGL ES %d.%d", &major, &minor) != 2 || major < 3 || (major == 3 && minor < 1)) {
            error = "Texture replacement requires GLES 3.1 or newer";
        } else {
            const auto uniforms = ActiveUniforms(entry.program, kMaxInspectResources);
            const auto found = std::find_if(uniforms.begin(), uniforms.end(), [&](const UniformInfo& uniform) {
                return uniform.name == pending.uniform;
            });
            if (found != uniforms.end() && found->type == GL_SAMPLER_2D && found->size == 1)
                pending.originalLocation = real_GetUniformLocation(entry.program, pending.uniform.c_str());
            if (pending.originalLocation < 0) error = "Texture replacement requires an active scalar sampler2D in the original program";
            _glGetIntegerv(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS, &pending.unitLimit);
        }
    }
    if (error.empty()) {
        LiveTexture original;
        original.target = GL_TEXTURE_2D;
        real_GetUniformiv(entry.program, pending.originalLocation, &original.unit);
        if (original.unit < 0 || original.unit >= pending.unitLimit) return std::nullopt;
        TextureUnit unit(original.unit);
        if (unit.Object() != pending.original) return std::nullopt;
        GLuint vertex = 0, fragment = 0;
        bool sourceOk = false;
        if (!ShaderStages(entry.program, vertex, fragment) ||
            Hex16(Digest(ReadShaderSource(fragment, sourceOk))) != pending.target.identityDigest || !sourceOk) {
            error = "The program source changed. Refresh the live program inventory.";
        } else {
            _glGetTexParameteriv(original.target, GL_TEXTURE_BASE_LEVEL, &original.base);
            DescribeTexture(original, original.base, 0);
            error = UploadTexture(pending, original);
        }
    }
    return error;
}

struct TextureMatch {
    TextureOverride* texture = nullptr;
    GLint unit = -1;
};

struct TextureBindings {
    std::array<TextureMatch, rules::kMaxTextureOverrides> rows{};
    size_t size = 0;

    bool Conflicts(size_t row) const {
        for (size_t other = 0; other < size; ++other)
            if (other != row && rows[other].unit == rows[row].unit) return true;
        return false;
    }
};

TextureBindings MatchTextureBindings(const TextureSet& textures, const Entry& entry) {
    TextureBindings matches;
    const auto program = t_boundReplacement ? t_boundReplacement : entry.program;
    const bool resolved = entry.sourceRead.load() && !entry.sourceFailed.load();
    std::optional<std::string> digest;
    for (const auto& texture : textures) {
        if (!texture->ready || !MatchesTextureProgram(*texture, entry)) continue;
        if (resolved) {
            if (!digest) digest = Hex16(entry.sourceDigest);
            if (*digest != texture->target.identityDigest) continue;
        }
        const auto location = t_boundReplacement ? real_GetUniformLocation(program, texture->uniform.c_str()) : texture->originalLocation;
        if (location < 0) continue;
        GLint unit = -1;
        real_GetUniformiv(program, location, &unit);
        if (unit < 0 || unit >= texture->unitLimit) continue;
        TextureUnit binding(unit);
        if (binding.Object() == texture->original) matches.rows[matches.size++] = {texture.get(), unit};
    }
    return matches;
}

void ServiceTextureBatch(const Entry& entry) {
    std::shared_ptr<TextureBatch> batch;
    {
        std::unique_lock<std::mutex> lock(g_textureMutex, std::try_to_lock);
        if (!lock || !g_pendingTextures || g_pendingTextures->done) return;
        batch = g_pendingTextures;
    }
    if (std::none_of(batch->uploads.begin(), batch->uploads.end(), [&](const auto& upload) {
        return MatchesTextureProgram(*upload, entry);
    })) return;
    std::unique_lock<std::mutex> prepare(g_texturePrepareMutex, std::try_to_lock);
    if (!prepare) return;
    for (const auto& upload : batch->uploads) {
        if (!MatchesTextureProgram(*upload, entry)) continue;
        {
            std::lock_guard<std::mutex> lock(g_textureMutex);
            if (g_pendingTextures != batch || batch->done || std::chrono::steady_clock::now() >= batch->deadline) return;
            if (upload->ready) continue;
        }
        auto result = PrepareTexture(*upload, entry);
        if (!result) continue;
        std::string().swap(upload->pixels);
        bool staged = false;
        {
            std::lock_guard<std::mutex> lock(g_textureMutex);
            if (g_pendingTextures == batch && !batch->done) {
                if (std::chrono::steady_clock::now() >= batch->deadline && result->empty())
                    *result = "The texture upload exceeded its deadline";
                if (result->empty()) {
                    upload->ready = true;
                    staged = true;
                } else {
                    RejectTextureBatch(*batch, "texture_unavailable", *result);
                }
            }
            UpdateTextureWork();
        }
        if (!staged) {
            if (upload->replacement) real_DeleteTextures(1, &upload->replacement);
            return;
        }
    }

    // Read every matching unit before changing any bindings. A later draw can
    // introduce a new alias, so the active set also checks on every draw.
    const auto bindings = MatchTextureBindings(batch->proposed, entry);
    std::lock_guard<std::mutex> lock(g_textureMutex);
    if (g_pendingTextures != batch || batch->done) return;
    for (size_t i = 0; i < bindings.size; ++i) {
        if (!bindings.Conflicts(i)) continue;
        const auto& match = bindings.rows[i];
        RejectTextureBatch(*batch, "texture_conflict", "Multiple texture overrides target unit " +
                           std::to_string(match.unit) + " for program " + match.texture->target.identity);
        UpdateTextureWork();
        return;
    }
    if (std::chrono::steady_clock::now() >= batch->deadline ||
        !std::all_of(batch->uploads.begin(), batch->uploads.end(), [](const auto& upload) { return upload->ready; })) return;
    if (g_activeTextures) {
        for (const auto& old : *g_activeTextures) {
            if (std::find(batch->proposed.begin(), batch->proposed.end(), old) == batch->proposed.end()) RetireTexture(*old);
        }
    }
    g_activeTextures = std::make_shared<TextureSet>(batch->proposed);
    batch->done = true;
    UpdateTextureWork();
}

class ScopedTextureOverride {
public:
    ScopedTextureOverride() {
        if (!g_textureWork.load() || !t_entry) return;
        const auto& entry = *t_entry;
        if ((uintptr_t)real_GetCurrentContext() != entry.context) return;
        ReapTextures(entry.context);
        ServiceTextureBatch(entry);
        std::shared_ptr<const TextureSet> active;
        {
            std::unique_lock<std::mutex> lock(g_textureMutex, std::try_to_lock);
            if (!lock) return;
            active = g_activeTextures;
        }
        if (!active) return;
        const auto matches = MatchTextureBindings(*active, entry);
        for (size_t i = 0; i < matches.size; ++i) {
            auto& texture = *matches.rows[i].texture;
            if (matches.Conflicts(i)) {
                texture.conflicts.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            auto& binding = bindings_[i].emplace(matches.rows[i].unit);
            binding.Bind(texture.replacement);
            binding.RestoreSelector();
            texture.draws.fetch_add(1, std::memory_order_relaxed);
        }
    }
private:
    std::array<std::optional<TextureUnit>, rules::kMaxTextureOverrides> bindings_;
};

// A compute shader avoids touching framebuffer, raster, viewport and vertex state. Use a free
// indexed SSBO slot so an application's existing range binding is never changed.
std::string PreviewTexture(InspectionSample& sample, const LiveTexture& binding) {
    if (!binding.object) return "No texture is bound to this sampler";
    if (binding.type != GL_SAMPLER_2D && binding.type != GL_SAMPLER_2D_ARRAY &&
        binding.type != GL_SAMPLER_3D && binding.type != GL_SAMPLER_CUBE)
        return "Previews require a floating-point color sampler for 2D, 2D array, 3D or cube textures";
    GLint previous = 0, active = 0, storage = 0, slots = 0;
    GLboolean feedback = GL_FALSE;
    _glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &feedback);
    if (feedback) return "Texture preview is unavailable during active transform feedback";
    _glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
    _glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    _glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &storage);
    _glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &slots);
    GLint slot = 0;
    for (; slot < slots; ++slot) {
        GLint buffer = 0;
        _glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, slot, &buffer);
        if (!buffer) break;
    }
    if (slot == slots) return "Texture preview needs one unbound shader storage buffer slot";

    auto level = binding;
    const auto mip = sample.textureMip.value_or(unsigned(level.base));
    sample.textureMip = mip;
    if (GLint(mip) < level.base || GLint(mip) > level.max)
        return "Requested mip lies outside the texture's active level range";
    if ((sample.textureFace && level.target != GL_TEXTURE_CUBE_MAP) ||
        (sample.textureLayer && level.target != GL_TEXTURE_3D && level.target != GL_TEXTURE_2D_ARRAY))
        return "Requested face or layer does not apply to this texture target";
    _glActiveTexture(GL_TEXTURE0 + level.unit);
    DescribeTexture(level, GLint(mip), sample.textureFace);
    _glActiveTexture(GLenum(active));
    if (level.width <= 0 || level.height <= 0 || GLint(sample.textureLayer) >= level.depth)
        return "Requested texture subresource is not allocated";
    if (level.format == GL_DEPTH_COMPONENT || level.format == GL_DEPTH_COMPONENT16 ||
        level.format == GL_DEPTH_COMPONENT24 || level.format == GL_DEPTH_COMPONENT32F ||
        level.format == GL_DEPTH24_STENCIL8 || level.format == GL_DEPTH32F_STENCIL8 ||
        level.format == GL_DEPTH_STENCIL || level.format == GL_STENCIL_INDEX8)
        return "Depth and stencil textures are outside the live color preview profile";

    if (sample.textureFullSize && std::max(level.width, level.height) > GLint(texture_payload::kMaxEdge))
        return "The requested subresource exceeds the 4096-pixel full-size export limit";
    const double ratio = sample.textureFullSize ? 1.0 : std::min(1.0, double(kTexturePreviewEdge) / std::max(level.width, level.height));
    const int width = std::max(1, int(level.width * ratio)), height = std::max(1, int(level.height * ratio));
    const GLsizeiptr bytes = GLsizeiptr(width) * height * 4;
    GLint64 maxStorage = 0;
    _glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &maxStorage);
    if (bytes + GLsizeiptr(sizeof(uint32_t)) > maxStorage) return "The texture exceeds the GPU readback buffer limit";
    sample.textureSrgb = sample.textureFullSize && SrgbColorFormat(GLenum(level.format));
    std::string coord = "uv";
    if (level.target == GL_TEXTURE_2D_ARRAY) coord = "vec3(uv, " + Number(sample.textureLayer) + ")";
    if (level.target == GL_TEXTURE_3D) coord = "vec3(uv, " + Number((sample.textureLayer + 0.5) / level.depth) + ")";
    if (level.target == GL_TEXTURE_CUBE_MAP) {
        const char* faces[] = {"vec3(1,-q.y,-q.x)", "vec3(-1,-q.y,q.x)", "vec3(q.x,1,q.y)",
                               "vec3(q.x,-1,-q.y)", "vec3(q.x,-q.y,1)", "vec3(-q.x,-q.y,-1)"};
        coord = faces[sample.textureFace];
    }
    const auto extent = std::to_string(width) + "," + std::to_string(height);
    const std::string encode = sample.textureSrgb
        ? "pixel.rgb=mix(12.92*pixel.rgb,1.055*pow(max(pixel.rgb,vec3(0)),vec3(1.0/2.4))-0.055,greaterThan(pixel.rgb,vec3(0.0031308)));\n" : "";
    const std::string source = "#version 310 es\nprecision highp float; precision highp int;\n"
        "layout(local_size_x=8, local_size_y=8) in;\nlayout(std430,binding=" + std::to_string(slot) +
        ") writeonly buffer Preview { uint rgba[]; };\nuniform highp " + GlslType(level.type) + " input_image;\n"
        "void main() { ivec2 p=ivec2(gl_GlobalInvocationID.xy); ivec2 extent=ivec2(" + extent +
        "); if (any(greaterThanEqual(p, extent))) return;\n"
        "vec2 uv=(vec2(p.x, extent.y-1-p.y)+0.5)/vec2(extent); vec2 q=uv*2.0-1.0;\n"
        "vec4 pixel=textureLod(input_image," + coord + "," + Number(mip - unsigned(level.base)) + ");\n" +
        encode + "rgba[p.y*extent.x+p.x]=packUnorm4x8(pixel);\n"
        "if (all(equal(p, ivec2(0)))) rgba[extent.x*extent.y]=0x47584652u; }\n";
    const GLuint shader = real_CreateShader(GL_COMPUTE_SHADER);
    const auto* text = source.c_str();
    real_ShaderSource(shader, 1, &text, nullptr);
    real_CompileShader(shader);
    GLint ok = 0;
    real_GetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    const GLuint program = ok ? real_CreateProgram() : 0;
    if (program) {
        real_AttachShader(program, shader);
        real_LinkProgram(program);
        real_GetProgramiv(program, GL_LINK_STATUS, &ok);
    }
    real_DeleteShader(shader);
    if (!ok || !program) {
        if (program) real_DeleteProgram(program);
        return "Could not compile or link the texture preview program";
    }
    GLuint buffer = 0, sampler = 0;
    _glGenBuffers(1, &buffer);
    _glGenSamplers(1, &sampler);
    if (buffer && sampler) {
        _glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER,
            GLint(mip) == level.base ? GL_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
        _glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        _glBindSampler(level.unit, sampler);
        const uint32_t zero = 0;
        const auto bufferBytes = bytes + GLsizeiptr(sizeof zero);
        _glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
        _glBufferData(GL_SHADER_STORAGE_BUFFER, bufferBytes, nullptr, GL_STREAM_READ);
        _glBufferSubData(GL_SHADER_STORAGE_BUFFER, bytes, sizeof zero, &zero);
        _glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, buffer);
        real_UseProgram(program);
        _glProgramUniform1i(program, real_GetUniformLocation(program, "input_image"), level.unit);
        _glDispatchCompute((width + 7) / 8, (height + 7) / 8, 1);
        _glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        if (const auto* pixels = static_cast<const char*>(_glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, bufferBytes, GL_MAP_READ_BIT))) {
            uint32_t marker = 0;
            std::memcpy(&marker, pixels + bytes, sizeof marker);
            if (marker == 0x47584652u) sample.pixels.assign(pixels, size_t(bytes));
            if (!_glUnmapBuffer(GL_SHADER_STORAGE_BUFFER)) sample.pixels.clear();
        }
        real_UseProgram(GLuint(previous));
        _glBindBufferBase(GL_SHADER_STORAGE_BUFFER, slot, 0);
        _glBindBuffer(GL_SHADER_STORAGE_BUFFER, GLuint(storage));
        _glBindSampler(level.unit, GLuint(level.sampler));
    }
    if (buffer) _glDeleteBuffers(1, &buffer);
    if (sampler) _glDeleteSamplers(1, &sampler);
    real_DeleteProgram(program);
    if (sample.pixels.empty()) return "GPU texture readback failed";
    sample.textureWidth = width;
    sample.textureHeight = height;
    return {};
}

void WriteProgramResources(std::ostream& out, GLuint program, GLenum interface, bool buffers, bool& truncated) {
    GLint count = 0;
    _glGetProgramInterfaceiv(program, interface, GL_ACTIVE_RESOURCES, &count);
    const GLenum attributes[] = {GL_TYPE, GL_ARRAY_SIZE, GL_LOCATION};
    const GLenum bindings[] = {GL_BUFFER_BINDING, GL_BUFFER_DATA_SIZE};
    const GLsizei size = buffers ? 2 : 3;
    truncated |= count > kMaxInspectResources;
    out << '[';
    bool first = true;
    for (GLint i = 0; i < count && i < kMaxInspectResources; ++i) {
        const auto name = ResourceName(program, interface, GLuint(i));
        if (name.empty()) { truncated = true; continue; }
        GLint values[3] = {};
        _glGetProgramResourceiv(program, interface, GLuint(i), size, buffers ? bindings : attributes, size, nullptr, values);
        if (!first) out << ',';
        first = false;
        out << "{\"name\":\"" << gles_agent::JsonEscape(name) << "\"";
        if (buffers) out << ",\"binding\":" << values[0] << ",\"bytes\":" << values[1];
        else out << ",\"type\":\"" << GlslType(GLenum(values[0])) << "\",\"gl_type\":" << values[0]
                 << ",\"array_size\":" << values[1] << ",\"location\":" << values[2];
        out << '}';
    }
    out << ']';
}

std::string InspectProgram(InspectionSample& sample, GLuint program, bool atDraw) {
    GLuint vertex = 0, fragment = 0;
    if (!ShaderStages(program, vertex, fragment)) return "the original program needs one attached vertex and fragment shader";
    bool foundFragment = false;
    sample.fragment = ReadShaderSource(fragment, foundFragment);
    if (!foundFragment || Hex16(Digest(sample.fragment)) != sample.target.identityDigest)
        return "the selected fragment source is unavailable or no longer matches the identity; refresh live-list";
    bool foundVertex = false;
    sample.vertex = ReadShaderSource(vertex, foundVertex);

    int major = 0, minor = 0;
    const auto* version = reinterpret_cast<const char*>(_glGetString(GL_VERSION));
    const bool reflect = version && sscanf(version, "OpenGL ES %d.%d", &major, &minor) == 2 &&
        (major > 3 || (major == 3 && minor >= 1)) && _glGetProgramInterfaceiv && _glGetProgramResourceName && _glGetProgramResourceiv;
    GLint uniformCount = 0;
    real_GetProgramiv(program, GL_ACTIVE_UNIFORMS, &uniformCount);
    const auto uniforms = ActiveUniforms(program, kMaxInspectResources);
    bool truncated = uniformCount > GLint(uniforms.size());
    std::ostringstream out;
    out << "{\"program_interface_query_available\":" << (reflect ? "true" : "false") << ",\"vertex_inputs\":";
    if (reflect) WriteProgramResources(out, program, GL_PROGRAM_INPUT, false, truncated);
    else out << "[]";
    out << ",\"fragment_outputs\":";
    if (reflect) WriteProgramResources(out, program, GL_PROGRAM_OUTPUT, false, truncated);
    else out << "[]";
    out << ",\"uniform_blocks\":";
    if (reflect) WriteProgramResources(out, program, GL_UNIFORM_BLOCK, true, truncated);
    else out << "[]";
    out << ",\"storage_blocks\":";
    if (reflect) WriteProgramResources(out, program, GL_SHADER_STORAGE_BLOCK, true, truncated);
    else out << "[]";
    out << ",\"uniforms\":[";
    std::ostringstream samplers;
    bool firstSampler = true;
    for (size_t i = 0; i < uniforms.size(); ++i) {
        const auto& field = uniforms[i];
        const char* type = GlslType(field.type);
        const auto location = real_GetUniformLocation(program, field.name.c_str());
        const auto describe = [&](std::ostream& target) {
            target << "{\"name\":\"" << gles_agent::JsonEscape(field.name) << "\",\"type\":\"" << type
                   << "\",\"gl_type\":" << field.type << ",\"array_size\":" << field.size << ",\"location\":" << location;
        };
        if (i) out << ',';
        describe(out);
        out << '}';
        if (!SamplerType(field.type) && std::strstr(type, "sampler") == nullptr) continue;
        if (!firstSampler) samplers << ',';
        firstSampler = false;
        describe(samplers);
        if (location >= 0 && field.size <= 4096) {
            // Drivers can return a complete array even when querying its first location.
            std::vector<GLint> values(size_t(field.size) + 64);
            real_GetUniformiv(program, location, values.data());
            samplers << ",\"texture_unit\":" << values.front();
        }
        samplers << '}';
    }
    out << "],\"samplers\":[" << samplers.str() << "],\"interface_truncated\":" << (truncated ? "true" : "false");
    if (!atDraw || !reflect) {
        const char* why = !atDraw ? "Texture bindings require draw interception" : "Texture inspection requires GLES 3.1 or newer";
        out << ",\"textures_unavailable\":\"" << why << "\"";
        if (!sample.textureSampler.empty()) sample.textureError = why;
    } else {
        GLint effective = 0, framebuffer = 0;
        _glGetIntegerv(GL_CURRENT_PROGRAM, &effective);
        _glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        bool textureLimit = truncated;
        const auto bindings = BoundTextures(program, uniforms, textureLimit);
        out << ",\"draw\":{\"original_program\":" << program << ",\"effective_program\":" << effective
            << ",\"framebuffer\":" << framebuffer << ",\"rule_generation\":" << g_generation.load() << "},\"textures\":";
        WriteTextures(out, bindings);
        if (effective && GLuint(effective) != program) {
            GLint count = 0;
            real_GetProgramiv(GLuint(effective), GL_ACTIVE_UNIFORMS, &count);
            textureLimit |= count > kMaxInspectResources;
            out << ",\"effective_textures\":";
            WriteTextures(out, BoundTextures(GLuint(effective), ActiveUniforms(GLuint(effective), kMaxInspectResources), textureLimit));
        }
        out << ",\"textures_truncated\":" << (textureLimit ? "true" : "false");
        if (!sample.textureSampler.empty()) {
            const auto it = std::find_if(bindings.begin(), bindings.end(), [&](const LiveTexture& texture) {
                return texture.name == sample.textureSampler;
            });
            if (it == bindings.end()) sample.textureError = "Sampler was not found in the original program's bound texture inventory";
            else {
                const auto start = std::chrono::steady_clock::now();
                sample.textureError = PreviewTexture(sample, *it);
                sample.textureMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            }
        }
    }
    out << '}';
    sample.interface = out.str();
    return {};
}

void MaybeInspectProgram(uintptr_t context, GLuint program, bool atDraw) {
    if (!g_inspectionArmed.load()) return;
    if (g_drawsIntercepted && !atDraw) return;
    const auto sample = std::atomic_load(&g_inspection);
    if (!sample || context != sample->target.identityContext || program != sample->target.identityProgram ||
        std::chrono::steady_clock::now() >= sample->deadline || sample->started.exchange(true)) return;
    sample->error = InspectProgram(*sample, program, atDraw);
    sample->done.store(true);
}

// Decides `entry` for the current generation. The caller owns the current GL context and
// build lock, and the rebuilt entry is not published yet.
void BuildInto(Entry& entry, GLuint program, uintptr_t context, const std::vector<rules::Rule>& ruleSet,
               bool drawTime = false, std::optional<GLuint> framebuffer = {}) {
    const auto scope = [&](const rules::Rule& rule) {
        return !rule.drawFbo || rule.drawFbo == framebuffer;
    };
    const auto candidate = [=](const rules::Rule& rule) {
        return rule.enabled && scope(rule) && (rule.all || !rule.hasIdentity ||
               (rule.identityProgram == program && (!rule.identityContext || rule.identityContext == context)));
    };
    if (!std::any_of(ruleSet.begin(), ruleSet.end(), candidate)) { entry.state.store(kNoMatch); return; }
    if (!entry.temporary && g_ruleSourceReads.load() >= kMaxRuleSourceReads) { entry.state.store(kSkipped); ++g_boundHit; return; }

    GLuint vertex = 0, fragment = 0;
    if (!entry.temporary) ++g_ruleSourceReads;
    if (!ShaderStages(program, vertex, fragment)) { entry.state.store(kSkipped); return; }
    bool sourceOk = false;
    const std::string fragmentSource = ReadShaderSource(fragment, sourceOk);
    ++g_sourceReads;
    StoreSource(entry, fragmentSource, sourceOk);
    if (!sourceOk) { entry.state.store(kSkipped); return; }
    LIVE_STAGE("build:source");

    // First enabled rule that selects the program.
    const rules::Rule* selected = nullptr;
    for (const auto& rule : ruleSet) {
        if (!rule.enabled || !scope(rule)) continue;
        if (rule.all) { selected = &rule; break; }
        if (!rule.match.empty() && fragmentSource.find(rule.match) == std::string::npos) continue;
        if (rule.hasIdentity) {
            if (rule.identityProgram != program) continue;
            if (rule.identityContext && rule.identityContext != uint64_t(context)) continue;
            if (rule.identityDigest != Hex16(entry.sourceDigest)) continue;
        }
        selected = &rule;
        break;
    }
    if (!selected) { entry.state.store(kNoMatch); return; }
    entry.rule = int(selected - ruleSet.data());
    entry.view = selected->view;
    int major = 0, minor = 0;
    const auto* version = reinterpret_cast<const char*>(_glGetString(GL_VERSION));
    if (version && sscanf(version, "OpenGL ES %d.%d", &major, &minor) == 2)
        entry.directUniformWrites = major > 3 || (major == 3 && minor >= 1);
    entry.es3 = major >= 3;

    if (!entry.temporary && (g_buildsThisGeneration.load() >= kMaxBuildsPerGeneration || g_live.load() >= kMaxLiveReplacements)) {
        ++g_boundHit;
        entry.state.store(kSkipped);
        return;
    }

    ViewCode generated;
    const std::string* source = nullptr;
    const bool custom = selected->view == "custom";
    const bool vertexOverride = custom && selected->vertexSource;
    if (custom) {
        if (!entry.directUniformWrites) {
            entry.state.store(kFailed);
            Fail(entry, program, "custom stage overrides require OpenGL ES 3.1 or newer");
            return;
        }
        GLint separable = 0, feedback = 0;
        real_GetProgramiv(program, GL_PROGRAM_SEPARABLE, &separable);
        real_GetProgramiv(program, GL_TRANSFORM_FEEDBACK_VARYINGS, &feedback);
        if (separable || feedback) {
            entry.state.store(kFailed);
            Fail(entry, program, "custom stage overrides require a monolithic program without transform feedback outputs");
            return;
        }
        source = vertexOverride ? selected->vertexSource.get() : selected->fragmentSource.get();
        if (selected->inheritInputs) {
            generated = InheritFragmentInputs(fragmentSource, *source);
            if (!generated.ok) {
                entry.state.store(kFailed);
                Fail(entry, program, generated.error);
                return;
            }
            source = &generated.source;
        }
    } else {
        generated = FragmentView(fragmentSource, *selected);
        if (!generated.ok) {
            entry.state.store(kFailed);
            Fail(entry, program, "view " + selected->view + " cannot be generated: " + generated.error);
            return;
        }
        source = &generated.source;
    }

    if (!entry.temporary) ++g_buildsThisGeneration;
    LIVE_STAGE("build:generate");
    const GLuint replacement = real_CreateProgram();
    const GLuint modified = real_CreateShader(vertexOverride ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
    const char* text = source->c_str();
    const GLint textLength = GLint(source->size());
    real_ShaderSource(modified, 1, &text, &textLength);
    real_CompileShader(modified);
    GLint status = 0;
    real_GetShaderiv(modified, GL_COMPILE_STATUS, &status);
    if (status != GL_TRUE) {
        entry.state.store(kFailed);
        Fail(entry, program, std::string(vertexOverride ? "vertex" : "fragment") + " compile failed for view " + selected->view + ": " + InfoLog(modified, true));
        real_DeleteShader(modified);
        real_DeleteProgram(replacement);
        DrainErrors();
        return;
    }
    real_AttachShader(replacement, vertexOverride ? modified : vertex);
    real_AttachShader(replacement, vertexOverride ? fragment : modified);
    CopyAttributeLocations(program, replacement);
    real_LinkProgram(replacement);
    status = 0;
    real_GetProgramiv(replacement, GL_LINK_STATUS, &status);
    if (status != GL_TRUE) {
        entry.state.store(kFailed);
        Fail(entry, program, "link failed for view " + selected->view + ": " + InfoLog(replacement, false));
        if (custom) {
            bool retained = false;
            const auto vertexSource = ReadShaderSource(vertex, retained);
            entry.varyingMismatches = vertexOverride
                ? VaryingMismatches(fragmentSource, vertexSource, *source, true)
                : VaryingMismatches(vertexSource, fragmentSource, *source, false);
        }
        real_DetachShader(replacement, modified);
        real_DeleteShader(modified);
        real_DeleteProgram(replacement);
        DrainErrors();
        return;
    }
    real_DetachShader(replacement, modified);
    real_DeleteShader(modified);
    LIVE_STAGE("build:linked");

    // The application sets uniform-block bindings on the original only when its cached value changes.
    if (entry.es3) CopyBlockBindings(program, replacement, drawTime ? &entry.drawBlocks : nullptr);
    if (custom) {
        const auto error = CheckCustomInterface(program, replacement);
        if (!error.empty()) {
            entry.state.store(kFailed);
            Fail(entry, program, "custom shader interface mismatch: " + error);
            real_DeleteProgram(replacement);
            DrainErrors();
            return;
        }
    }

    // Map every original uniform location to the replacement's location for the same name.
    for (const UniformInfo& info : ActiveUniforms(program)) {
        for (const std::string& name : ElementNames(info)) {
            const GLint from = real_GetUniformLocation(program, name.c_str());
            if (from < 0) continue;
            const GLint to = real_GetUniformLocation(replacement, name.c_str());
            if (size_t(from) >= entry.locations.size()) entry.locations.resize(size_t(from) + 1, -1);
            entry.locations[size_t(from)] = to;
        }
    }
    if (drawTime) entry.drawUniforms = UniformCopies(entry, program);
    DrainErrors(); // leave no GL error for the application's own checks
    LIVE_STAGE("build:mapped");

    entry.replacement.store(replacement);
    entry.state.store(kReplaced);
    ++g_builds;
    ++g_live;
}

// Sample source on the owning render thread, only when the host asks for an inventory.
// The caller holds g_mutex. The digest and retained preview outlive the replacement entry.
void RememberCoverageSource(const Entry& entry) {
    auto* coverage = entry.coverage.load(std::memory_order_relaxed);
    if (!coverage || (!entry.sourceRead.load() && !entry.sourceFailed.load())) return;
    coverage->source = std::make_shared<CoverageSource>(CoverageSource{
        entry.sourceBytes, entry.sourceDigest, entry.sourceFailed.load(), entry.preview});
}

void RestoreCoverage(Entry& entry, DrawCoverage& coverage) {
    entry.coverage.store(&coverage, std::memory_order_relaxed);
    entry.binds = coverage.binds;
    entry.draws = coverage.draws;
    entry.sample = coverage.sample;
    if (coverage.source) {
        const auto& source = *coverage.source;
        entry.sourceBytes = source.bytes;
        entry.sourceDigest = source.digest;
        entry.preview = source.preview;
        entry.sourceFailed.store(source.failed);
        entry.sourceRead.store(!source.failed);
    }
}

DrawCoverage& TrackDraw(Entry& entry) {
    if (auto* coverage = entry.coverage.load(std::memory_order_relaxed)) return *coverage;
    std::lock_guard<std::mutex> guard(g_mutex);
    const Key key{entry.context, entry.program};
    const auto found = g_boundCoverage.find(key);
    if (found != g_boundCoverage.end()) {
        // Usually assigned at bind. A bound entry can also outlive a sweep of its cache slot.
        entry.coverage.store(found->second, std::memory_order_relaxed);
        return *found->second;
    }
    auto coverage = std::make_unique<DrawCoverage>();
    coverage->key = key;
    coverage->binds = entry.binds;
    coverage->draws = entry.draws;
    coverage->sample = entry.sample;
    auto* row = coverage.get();
    g_drawCoverage.push_back(std::move(coverage));
    g_boundCoverage.emplace(key, row);
    entry.coverage.store(row, std::memory_order_relaxed);
    const auto resident = g_entries.find(key);
    row->evicted = resident == g_entries.end() || resident->second.get() != &entry;
    RememberCoverageSource(entry);
    return *row;
}

void RetireCoverage(const Key& key) {
    const auto found = g_boundCoverage.find(key);
    if (found != g_boundCoverage.end()) {
        found->second->retired = true;
        g_boundCoverage.erase(found);
    }
}

// Observed draw targets belong to one program object in one context. A relinked, deleted or
// recreated program name must not inherit the previous object's render-side evidence.
void RetireDrawTargets(const Key& key) { g_drawTargets.erase(key); }

void WithdrawDrawPrograms(std::map<DrawKey, std::shared_ptr<Entry>>::iterator first,
                          std::map<DrawKey, std::shared_ptr<Entry>>::iterator last) {
    for (auto item = first; item != last; ++item) {
        if (const auto program = item->second->replacement.exchange(0))
            g_pendingDeletes.emplace_back(item->first.first.first, program);
    }
    g_drawEntries.erase(first, last);
}

void WithdrawProgramDraws(const Key& key) {
    const auto first = g_drawEntries.lower_bound({key, std::nullopt});
    auto last = first;
    while (last != g_drawEntries.end() && last->first.first == key) ++last;
    WithdrawDrawPrograms(first, last);
}

// The application relinking or replacing a program invalidates any temporary view built from it.
// Called with g_mutex held.
void InvalidateTemporaryTargets(uintptr_t context, GLuint program) {
    if (g_highlightArmed.load() && g_highlight->target.identityContext == context &&
        g_highlight->target.identityProgram == program)
        FinishHighlight("cancelled", "The application relinked the selected program");
    if (g_overlayArmed.load() && g_overlay) {
        const auto found = g_overlay->entries.find({context, program});
        if (found != g_overlay->entries.end()) {
            if (const auto replacement = found->second->replacement.exchange(0))
                g_pendingOverlayDeletes.emplace_back(context, replacement);
            g_overlay->entries.erase(found);
        }
        // The built program is gone, so the slot must stop claiming a live palette color. The next
        // matching draw rebuilds it against the relinked program and reports a mismatch as failed.
        for (auto& assignment : g_overlay->assignments)
            if (assignment.target.identityContext == context && assignment.target.identityProgram == program &&
                std::strcmp(assignment.state, "failed") != 0) {
                assignment.state = "pending";
                assignment.replacementDraws = 0;
            }
    }
}
void InvalidateHighlightTarget(uintptr_t context, GLuint program) {
    if (!g_highlightArmed.load() && !g_overlayArmed.load()) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    InvalidateTemporaryTargets(context, program);
}
static void APIENTRY LiveLinkProgram(GLuint program) {
    InvalidateHighlightTarget(uintptr_t(real_GetCurrentContext()), program);
    real_LinkProgram(program);
}
template<auto& Real>
void APIENTRY LiveProgramBinary(GLuint program, GLenum format, const void* binary, GLsizei length) {
    InvalidateHighlightTarget(uintptr_t(real_GetCurrentContext()), program);
    Real(program, format, binary, length);
}

static GLuint APIENTRY LiveCreateProgram() {
    const GLuint program = real_CreateProgram();
    const auto context = uintptr_t(real_GetCurrentContext());
    if (!program || !context) return program;
    InvalidateHighlightTarget(context, program);
    const Key key{context, program};
    std::lock_guard<std::mutex> guard(g_mutex);
    RetireCoverage(key);
    RetireDrawTargets(key);
    WithdrawProgramDraws(key);
    const auto found = g_entries.find(key);
    if (found != g_entries.end()) {
        if (const auto replacement = found->second->replacement.exchange(0)) g_pendingDeletes.emplace_back(context, replacement);
        g_entries.erase(found);
    }
    return program;
}

static void APIENTRY LiveDeleteProgram(GLuint program) {
    real_DeleteProgram(program);
    if (!program) return;
    const auto context = uintptr_t(real_GetCurrentContext());
    InvalidateHighlightTarget(context, program);
    if (real_IsProgram(program)) return; // a current object may remain usable after delete
    std::lock_guard<std::mutex> guard(g_mutex);
    RetireCoverage({context, program});
    RetireDrawTargets({context, program});
    WithdrawProgramDraws({context, program});
    if (g_overlay) {
        const auto found = g_overlay->entries.find({context, program});
        if (found != g_overlay->entries.end()) g_overlay->entries.erase(found);
        for (auto& assignment : g_overlay->assignments)
            if (assignment.target.identityContext == context && assignment.target.identityProgram == program &&
                std::strcmp(assignment.state, "failed") != 0) {
                assignment.state = "cancelled";
                assignment.replacementDraws = 0;
            }
    }
}

// Unknown entries stay eligible when the per-interval budget or build lock is busy.
void ResolveInventorySource(const std::shared_ptr<Entry>& entry) {
    // Live counts are a bounded sample, so give a never-resolved program one attempt
    // per residency rather than re-querying a driver that returns no retained source.
    if (entry->sourceRead || entry->sourceFailed) return;
    std::unique_lock<std::mutex> build(g_buildMutex, std::try_to_lock);
    if (!build.owns_lock()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_sampleBucket >= std::chrono::milliseconds(125)) {
        g_sampleBucket = now;
        g_samplesThisPoll = 0;
    }
    if (g_samplesThisPoll >= kMaxSourcesPerPoll) return;
    ++g_samplesThisPoll;
    ++g_inventorySourceReads;
    GLuint vertex = 0, fragment = 0;
    bool ok = false;
    std::string source;
    if (ShaderStages(entry->program, vertex, fragment)) {
        source = ReadShaderSource(fragment, ok);
        ++g_sourceReads;
    }
    std::lock_guard<std::mutex> guard(g_mutex);
    StoreSource(*entry, source, ok);
    RememberCoverageSource(*entry);
}

// Deletes replacement programs the application no longer has bound. The context must be current.
void Reap(uintptr_t context) {
    std::vector<GLuint> ids;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto collect = [&](auto& pending) {
            const auto end = std::remove_if(pending.begin(), pending.end(), [&](const auto& item) {
                if (item.first != context) return false;
                ids.push_back(item.second);
                return true;
            });
            pending.erase(end, pending.end());
        };
        collect(g_pendingDeletes);
        collect(g_pendingHighlightDeletes);
        collect(g_pendingOverlayDeletes);
    }
    for (const GLuint id : ids) {
        real_DeleteProgram(id);
        ++g_deleted;
        --g_live;
    }
}

// Drops entries whose program the application deleted, and keeps the inventory bounded. Called from a
// render thread with its context current, at most once a second per thread.
void Sweep(uintptr_t context) {
    thread_local std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return;
    last = now;
    std::vector<std::pair<Key, std::shared_ptr<Entry>>> candidates;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        for (const auto& item : g_entries)
            if (item.first.first == context) candidates.push_back(item);
    }
    size_t checked = 0;
    for (const auto& candidate : candidates) {
        if (checked >= 8) break;
        ++checked;
        if (real_IsProgram(candidate.first.second)) continue;
        GLuint orphan = 0;
        {
            std::lock_guard<std::mutex> guard(g_mutex);
            const auto found = g_entries.find(candidate.first);
            if (found == g_entries.end() || found->second != candidate.second) continue;
            orphan = candidate.second->replacement.exchange(0);
            candidate.second->state.store(kSkipped);
            RetireCoverage(candidate.first);
            RetireDrawTargets(candidate.first);
            WithdrawProgramDraws(candidate.first);
            g_entries.erase(found);
            ++g_droppedEntries;
        }
        if (orphan) { real_DeleteProgram(orphan); ++g_deleted; --g_live; }
    }
    DrainErrors();
    std::lock_guard<std::mutex> guard(g_mutex);
    if (g_entries.size() <= kMaxInventoryEntries) return;
    // Evict the least recently bound entries that hold no replacement.
    std::vector<std::pair<uint64_t, Key>> victims;
    for (const auto& item : g_entries)
        if (!item.second->replacement.load()) victims.push_back({item.second->lastBind, item.first});
    std::sort(victims.begin(), victims.end());
    for (const auto& victim : victims) {
        if (g_entries.size() <= kMaxInventoryEntries) break;
        const auto coverage = g_boundCoverage.find(victim.second);
        if (coverage != g_boundCoverage.end()) coverage->second->evicted = true;
        g_entries.erase(victim.second);
        ++g_droppedEntries;
    }
}

static void APIENTRY LiveUseProgram(GLuint program) {
    t_entry.reset();
    t_boundReplacement = 0;
    if (!program) { real_UseProgram(program); return; }
    const uintptr_t context = (uintptr_t)real_GetCurrentContext();
    if (!context) { real_UseProgram(program); return; }
    Reap(context);
    if (g_textureWork.load()) ReapTextures(context);
    Sweep(context);

    const Key key{context, program};
    std::shared_ptr<Entry> entry;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto found = g_entries.find(key);
        if (found == g_entries.end()) {
            if (!real_IsProgram(program)) { DrainErrors(); real_UseProgram(program); return; } // stale name; not an inventory entry
            entry = std::make_shared<Entry>();
            entry->context = context;
            entry->program = program;
            const auto coverage = g_boundCoverage.find(key);
            if (coverage != g_boundCoverage.end()) RestoreCoverage(*entry, *coverage->second);
            g_entries[key] = entry;
            ++g_programsSeen;
        } else {
            entry = found->second;
        }
        entry->lastBind = ++g_sequence;
        ++*entry->binds;
    }

    t_entry = entry;
    MaybeInspectProgram(context, program, false);
    if (!g_drawsIntercepted) {
        if (const auto epoch = g_sampleEpoch.load()) {
            CountSample(*entry, epoch);
            ResolveInventorySource(entry);
        }
    }
    if (g_active.load() && !g_drawScoped.load() && entry->generation != g_generation.load()) {
        // Never block another GL thread on a compile: bind the original for this call and retry later.
        std::unique_lock<std::mutex> build(g_buildMutex, std::try_to_lock);
        if (!build.owns_lock()) {
            ++g_lockSkips;
            ++g_bindsOriginal;
            real_UseProgram(program);
            return;
        }
        std::vector<rules::Rule> ruleSet;
        uint64_t generation;
        {
            std::lock_guard<std::mutex> guard(g_mutex);
            ruleSet = g_rules;
            generation = g_generation.load();
            const auto found = g_entries.find(key);
            if (found != g_entries.end()) entry = found->second;
        }
        if (entry->generation != generation) {
            // The previous replacement for this program goes first; the driver keeps it alive for any
            // thread that still has it bound.
            if (const GLuint stale = entry->replacement.exchange(0)) { real_DeleteProgram(stale); ++g_deleted; --g_live; }
            auto rebuilt = CloneFor(*entry);
            rebuilt->generation = generation;
            rebuilt->state.store(kUnknown);
            rebuilt->rule = -1;
            rebuilt->view.clear();
            rebuilt->failure.clear();
            rebuilt->varyingMismatches.clear();
            rebuilt->locations.clear();
            BuildInto(*rebuilt, program, context, ruleSet);
            GLuint discard = 0;
            {
                std::lock_guard<std::mutex> guard(g_mutex);
                const auto found = g_entries.find(key);
                if (g_generation.load() != generation || !g_active.load() || g_drawScoped.load()) {
                    discard = rebuilt->replacement.exchange(0);
                } else if (found != g_entries.end() && found->second->generation == generation) {
                    entry = found->second;
                    discard = rebuilt->replacement.exchange(0);
                } else {
                    g_entries[key] = rebuilt;
                    entry = rebuilt;
                    RememberCoverageSource(*rebuilt);
                }
            }
            if (discard) { real_DeleteProgram(discard); ++g_deleted; --g_live; }
        }
    }

    t_entry = entry;
    const auto replacement = entry->replacement.load();
    if (g_active.load() && !g_drawScoped.load() && entry->generation == g_generation.load() && replacement) {
        t_boundReplacement = replacement;
        ++g_bindsReplacement;
        LIVE_STAGE("bind:replacement");
        real_UseProgram(replacement);
        if (!entry->seeded.load()) {
            LIVE_STAGE("seed:begin");
            SeedUniforms(*entry, program);
            LIVE_STAGE("seed:end");
            entry->seeded.store(true);
        }
        return;
    }
    ++g_bindsOriginal;
    real_UseProgram(program);
}

GLint MapLocation(const Entry& entry, GLint location) {
    if (size_t(location) >= entry.locations.size()) { ++g_uniformsUnmapped; return kDrop; }
    const GLint mapped = entry.locations[size_t(location)];
    if (mapped < 0) { ++g_uniformsDropped; return kDrop; }
    ++g_uniformsTranslated;
    return mapped;
}

// Draw interception is optional: without it per-program draw counts are reported as unavailable.
void CountDraw() {
    const uintptr_t context = (uintptr_t)real_GetCurrentContext();
    if (!context) return;
    // An EGL context can migrate between threads with its current program still bound.
    if (!t_entry || t_entry->context != context) {
        GLint current = 0;
        _glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        if (!current) return; // separable pipelines have no single current program
        std::lock_guard<std::mutex> guard(g_mutex);
        const Key key{context, GLuint(current)};
        const auto original = g_entries.find(key);
        const auto replacement = std::find_if(g_entries.begin(), g_entries.end(), [&](const auto& item) {
            return item.first.first == context && item.second->replacement.load() == GLuint(current);
        });
        t_boundReplacement = 0;
        if (original != g_entries.end()) t_entry = original->second;
        else if (replacement != g_entries.end()) {
            t_entry = replacement->second;
            t_boundReplacement = GLuint(current);
        } else {
            auto entry = std::make_shared<Entry>();
            entry->context = context;
            entry->program = GLuint(current);
            const auto coverage = g_boundCoverage.find(key);
            if (coverage != g_boundCoverage.end()) RestoreCoverage(*entry, *coverage->second);
            entry->lastBind = ++g_sequence;
            g_entries[key] = entry;
            t_entry = std::move(entry);
            ++g_programsSeen;
        }
    }
    RestoreWithdrawnProgram(context);
    Reap(context);
    const auto& entry = t_entry;
    if (!entry || entry->context != context) return;
    auto& coverage = TrackDraw(*entry);
    ++*coverage.draws;
    const auto frame = g_presentedFrames.load(std::memory_order_relaxed) + 1;
    auto previous = coverage.lastDrawFrame.load(std::memory_order_relaxed);
    while (previous < frame && !coverage.lastDrawFrame.compare_exchange_weak(previous, frame, std::memory_order_relaxed)) {}
    if (const auto epoch = g_sampleEpoch.load()) {
        CountSample(*entry, epoch);
        // Render-side evidence costs one query per draw, so it is gathered only while a list
        // sample interval is open. It records the bound target; it never selects the scene.
        GLint framebuffer = 0;
        _glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        CountDrawTarget(*entry, GLuint(framebuffer), frame, epoch);
    }
    ResolveInventorySource(entry);
}

std::shared_ptr<Entry> DrawEntry(const Entry& original, GLuint framebuffer) {
    const Key program{original.context, original.program};
    std::optional<GLuint> selector;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (!g_drawScoped.load()) return {};
        if (std::find(g_drawScopes.begin(), g_drawScopes.end(), framebuffer) != g_drawScopes.end())
            selector = framebuffer;
        else if (!g_drawFallback) return {};
        const auto found = g_drawEntries.find({program, selector});
        if (found != g_drawEntries.end()) return found->second;
        generation = g_generation.load();
        if (g_drawEntries.size() >= kMaxRuleSourceReads) return {};
    }

    std::unique_lock<std::mutex> build(g_buildMutex, std::try_to_lock);
    if (!build) { ++g_lockSkips; return {}; }
    const DrawKey key{program, selector};
    std::vector<rules::Rule> rules;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (g_generation.load() != generation) return {};
        const auto found = g_drawEntries.find(key);
        if (found != g_drawEntries.end()) return found->second;
        rules = g_rules;
    }
    auto variant = std::make_shared<Entry>();
    variant->context = original.context;
    variant->program = original.program;
    variant->generation = generation;
    variant->binds = original.binds;
    variant->draws = original.draws;
    variant->sample = original.sample;
    variant->coverage.store(original.coverage.load());
    BuildInto(*variant, original.program, original.context, rules, true, selector);
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (g_generation.load() == generation) {
            g_drawEntries.emplace(key, variant);
            RememberCoverageSource(*variant);
            return variant;
        }
    }
    if (const auto discard = variant->replacement.exchange(0)) {
        real_DeleteProgram(discard);
        ++g_deleted;
        --g_live;
    }
    return {};
}

// The uniform-block bindings the application set on the original, mirrored onto a draw-time
// replacement. Called with the original program as `from`, so the application's current bindings
// are honored even when it only sets them on a cached-value change.
void MirrorBlockBindings(const Entry& entry, GLuint replacement) {
    for (const auto& block : entry.drawBlocks) {
        GLint binding = 0;
        real_GetActiveUniformBlockiv(entry.program, block.first, GL_UNIFORM_BLOCK_BINDING, &binding);
        real_UniformBlockBinding(replacement, block.second, GLuint(binding));
    }
}

// Binds a draw-time replacement and verifies the driver accepted it. A failed bind is rolled back
// and reported, so evidence is never counted for a replacement that did not actually draw.
bool BindDrawReplacement(const Entry& entry, GLuint replacement, GLuint original) {
    DrainErrors();
    real_UseProgram(replacement);
    if (entry.es3) MirrorBlockBindings(entry, replacement);
    SyncUniforms(entry.drawUniforms, original);
    if (real_GetError() == GL_NO_ERROR) return true;
    real_UseProgram(original);
    DrainErrors();
    return false;
}

class ScopedDrawProgram {
public:
    ScopedDrawProgram() {
        if (!g_drawScoped.load() || !t_entry || t_boundReplacement ||
            t_entry->context != uintptr_t(real_GetCurrentContext())) return;
        GLint framebuffer = 0;
        _glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        const auto entry = DrawEntry(*t_entry, GLuint(framebuffer));
        if (!entry || entry->generation != g_generation.load()) return;
        const GLuint replacement = entry->replacement.load();
        if (!replacement) return;
        if (entry->es3) {
            GLboolean feedback = GL_FALSE;
            _glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &feedback);
            if (feedback) return;
        }
        const auto original = entry->program;
        if (!BindDrawReplacement(*entry, replacement, original)) {
            // The persistent view could not be bound, so this draw must not count as a replacement
            // draw and no later temporary view may be composed on top of it.
            std::lock_guard<std::mutex> lock(g_mutex);
            if (entry->failure.empty()) entry->failure = "The driver refused to bind or initialize the replacement program";
            entry->state.store(kFailed);
            return;
        }
        original_ = original;
        previous_ = t_boundReplacement;
        entry_ = entry;
        t_boundReplacement = replacement; // texture and inspection hooks see the actual executable
        ++g_bindsReplacement;
    }
    ~ScopedDrawProgram() {
        if (!original_) return;
        real_UseProgram(original_);
        t_boundReplacement = previous_;
    }
    const std::shared_ptr<Entry>& EntryForDraw() const { return entry_; }
private:
    GLuint original_ = 0, previous_ = 0;
    std::shared_ptr<Entry> entry_;
};

// A temporary pulse for one exact identity. `continuous` keeps the original Locate behavior: the
// highlight program is bound for every matching draw of the window. `flash` alternates the normal
// view with the highlight on the agent's own clock, at most one cycle per second, and bypasses any
// temporary palette for the selected identity only.
class ScopedProgramIdPulse {
public:
    ScopedProgramIdPulse() {
        if (!g_highlightArmed.load() || !t_entry) return;
        std::shared_ptr<Highlight> pulse;
        std::shared_ptr<Entry> entry;
        bool highlightPhase = true;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto now = LiveClock::now();
            ExpireHighlight(now);
            if (!g_highlightArmed.load()) return;
            pulse = g_highlight;
            if (pulse->target.identityContext != t_entry->context || pulse->target.identityProgram != t_entry->program) return;
            entry = pulse->entry;
            if (pulse->flashes && pulse->started != LiveClock::time_point{}) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - pulse->started).count();
                highlightPhase = (elapsed / std::chrono::milliseconds(rules::kFlashPhaseMs).count()) % 2 == 0;
                pulse->highlightPhase = highlightPhase;
            }
        }
        if (t_entry->context != uintptr_t(real_GetCurrentContext())) return;
        // Draw FBO names are context-local. Verify the current binding, not a
        // name from another context or an unobserved/default guess.
        if (pulse->target.drawFbo) {
            GLint framebuffer = 0;
            _glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
            if (GLuint(framebuffer) != *pulse->target.drawFbo) return;
        }
        // Only now does this draw belong to the pulse. The palette is bypassed for this identity from
        // here on, so a draw the pulse does not govern keeps its assigned palette color.
        t_paletteBypass = true;
        if (!highlightPhase) {
            // The normal phase draws the persistent or original view. The pulse has already been
            // admitted, so this phase only counts; nothing is bound here.
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_highlightArmed.load() && g_highlight == pulse) ++pulse->phaseDraws;
            return;
        }
        bool built = false;
        if (!entry) {
            std::unique_lock<std::mutex> build(g_buildMutex, std::try_to_lock);
            if (!build) return;
            entry = std::make_shared<Entry>();
            entry->context = t_entry->context;
            entry->program = t_entry->program;
            entry->temporary = true;
            BuildInto(*entry, entry->program, entry->context, {pulse->target}, true, pulse->target.drawFbo);
            if (!entry->replacement.load()) {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_highlightArmed.load() && g_highlight == pulse)
                    FinishHighlight("failed", entry->failure.empty()
                        ? "The original program identity or retained shader is no longer available" : entry->failure);
                return; // nothing published and nothing bound
            }
            built = true;
        }
        if (!entry->replacement.load()) return;
        if (entry->es3) {
            GLboolean feedback = GL_FALSE;
            _glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &feedback);
            if (feedback) return;
        }
        // Commit admission only after a successful bind and uniform copy. The
        // control thread can withdraw the program but cannot delete it on this context.
        const GLuint replacement = entry->replacement.load();
        if (!replacement) return;
        GLint before = 0;
        _glGetIntegerv(GL_CURRENT_PROGRAM, &before);
        if (!before) return;
        const bool valid = BindDrawReplacement(*entry, replacement, GLuint(before));
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto now = LiveClock::now();
            ExpireHighlight(now);
            if (g_highlightArmed.load() && g_highlight == pulse) {
                if (!valid) FinishHighlight("failed", "The driver refused to bind or initialize the highlight program");
                else {
                    if (pulse->started == LiveClock::time_point{}) {
                        pulse->started = now;
                        pulse->deadline = now + std::chrono::milliseconds(rules::kHighlightPulseMs);
                        pulse->state = "active";
                        pulse->highlightPhase = true;
                    }
                    ++pulse->draws;
                    ++pulse->phaseDraws;
                    restore_ = GLuint(before);
                    if (built) pulse->entry = entry; // published only now that a draw actually used it
                }
            }
        }
        if (!restore_) {
            // BindDrawReplacement already restored `before` on failure. A program built by this call
            // was never published, so retire it here instead of leaking it into the pulse record.
            if (built) {
                if (const auto discard = entry->replacement.exchange(0)) { real_DeleteProgram(discard); ++g_deleted; --g_live; }
            }
            return;
        }
        previous_ = t_boundReplacement;
        t_boundReplacement = replacement; // texture hooks see the executable that actually draws
        t_temporaryDrew = true;
    }
    ~ScopedProgramIdPulse() {
        if (restore_) {
            real_UseProgram(restore_);
            t_boundReplacement = previous_;
        }
        t_paletteBypass = false;
    }
private:
    GLuint restore_ = 0, previous_ = 0;
};

// The temporary Program ID palette, composed at draw time over whatever the persistent rules bound.
// It never rewrites the rule set, never changes the generation and never clears texture overrides.
class ScopedProgramIdOverlay {
public:
    ScopedProgramIdOverlay() {
        if (!g_overlayArmed.load() || t_paletteBypass || !t_entry) return;
        std::shared_ptr<Overlay> overlay;
        std::shared_ptr<Entry> entry;
        rules::PaletteAssignment target;
        size_t index = SIZE_MAX;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ExpireOverlay(LiveClock::now());
            if (!g_overlayArmed.load() || !g_overlay) return;
            overlay = g_overlay;
            const Key key{t_entry->context, t_entry->program};
            for (size_t i = 0; i < overlay->assignments.size(); ++i) {
                const auto& candidate = overlay->assignments[i].target;
                if (candidate.identityContext == key.first && candidate.identityProgram == key.second) { index = i; break; }
            }
            if (index == SIZE_MAX) return;
            if (std::strcmp(overlay->assignments[index].state, "failed") == 0) return;
            target = overlay->assignments[index].target; // copied under the lock
            const auto found = overlay->entries.find(key);
            if (found != overlay->entries.end()) entry = found->second;
        }
        if (t_entry->context != uintptr_t(real_GetCurrentContext())) return;
        // A render-side scope is verified against the bound draw framebuffer on every draw.
        // Framebuffer names are context-local: the assignment was matched on this entry's own
        // context above and the current EGL context is confirmed here, so a name from another
        // context or a stale assumption can never color a pass it does not match. An out-of-scope
        // draw is counted and left exactly as the persistent rules left it.
        if (target.drawFbo) {
            GLint framebuffer = 0;
            _glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
            if (GLuint(framebuffer) != *target.drawFbo) {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_overlayArmed.load() && g_overlay == overlay && index < overlay->assignments.size())
                    ++overlay->assignments[index].outOfScopeDraws;
                return;
            }
        }
        // True when this call built the entry and still has to publish it. A published entry is
        // only ever bound after a validated bind, so a slot never reports `active` without drawing.
        bool built = false;
        if (!entry) {
            std::unique_lock<std::mutex> build(g_buildMutex, std::try_to_lock);
            if (!build) return;
            rules::Rule rule;
            rule.enabled = true;
            rule.view = "program_id";
            rule.hasIdentity = true;
            rule.identityContext = target.identityContext;
            rule.identityProgram = target.identityProgram;
            rule.identityDigest = target.identityDigest;
            rule.colorSlot = target.colorSlot;
            entry = std::make_shared<Entry>();
            entry->context = t_entry->context;
            entry->program = t_entry->program;
            entry->temporary = true; // excluded from the persistent build and source budgets
            BuildInto(*entry, entry->program, entry->context, {rule}, true, {});
            built = true;
            if (!entry->replacement.load()) {
                const auto state = entry->state.load();
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_overlayArmed.load() && g_overlay == overlay && index < overlay->assignments.size()) {
                    auto& assignment = overlay->assignments[index];
                    // A skipped build has no decision yet and may succeed later; a mismatch or a
                    // driver failure is reported instead of silently drawing the original.
                    if (state == kSkipped) assignment.state = "pending";
                    else {
                        assignment.state = "failed";
                        assignment.failure = entry->failure.empty()
                            ? "The program identity or retained shader no longer matches this assignment"
                            : entry->failure;
                    }
                }
                return; // nothing was published and no program is bound
            }
        }
        const GLuint replacement = entry->replacement.load();
        if (!replacement) return;
        if (entry->es3) {
            GLboolean feedback = GL_FALSE;
            _glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &feedback);
            if (feedback) return;
        }
        GLint before = 0;
        _glGetIntegerv(GL_CURRENT_PROGRAM, &before);
        if (!before) return;
        if (!BindDrawReplacement(*entry, replacement, GLuint(before))) {
            // A palette program the driver refuses must not claim a slot or a draw. Retire it so the
            // next matching draw rebuilds and reports the failure instead of looping silently.
            GLuint discard = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                discard = entry->replacement.exchange(0);
                if (g_overlayArmed.load() && g_overlay == overlay && index < overlay->assignments.size()) {
                    auto& assignment = overlay->assignments[index];
                    assignment.state = "failed";
                    assignment.failure = "The driver refused to bind or initialize the palette program";
                }
                if (g_overlayArmed.load() && g_overlay == overlay) g_overlay->entries.erase(Key{t_entry->context, t_entry->program});
            }
            if (discard) { real_DeleteProgram(discard); ++g_deleted; --g_live; }
            return;
        }
        if (built) {
            GLuint discard = 0;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                ExpireOverlay(LiveClock::now());
                const Key key{t_entry->context, t_entry->program};
                if (!g_overlayArmed.load() || g_overlay != overlay || index >= overlay->assignments.size() ||
                    overlay->entries.size() >= rules::kProgramIdColors) {
                    // The overlay moved on while this program was being built.
                    discard = entry->replacement.exchange(0);
                } else if (overlay->entries.find(key) == overlay->entries.end()) {
                    overlay->entries.emplace(key, entry);
                    overlay->assignments[index].state = "active";
                    overlay->assignments[index].failure.clear();
                } else {
                    // Another thread published this identity first; keep that one.
                    discard = entry->replacement.exchange(0);
                }
            }
            if (discard) {
                real_UseProgram(GLuint(before));
                DrainErrors();
                real_DeleteProgram(discard);
                ++g_deleted;
                --g_live;
                return;
            }
        }
        restore_ = GLuint(before);
        previous_ = t_boundReplacement;
        t_boundReplacement = replacement; // texture overrides follow the executable that draws
        ++g_bindsReplacement;
        t_temporaryDrew = true;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_overlayArmed.load() && g_overlay == overlay && index < overlay->assignments.size())
                ++overlay->assignments[index].replacementDraws;
        }
    }
    ~ScopedProgramIdOverlay() {
        if (restore_) {
            real_UseProgram(restore_);
            t_boundReplacement = previous_;
        }
    }
private:
    GLuint restore_ = 0, previous_ = 0;
};

class DrawDiagnostics {
public:
    DrawDiagnostics() {
        t_temporaryDrew = false;
        if (g_inspectionArmed.load() && t_entry && t_entry->context == uintptr_t(real_GetCurrentContext()))
            MaybeInspectProgram(t_entry->context, t_entry->program, true);
        // The pulse decides whether this identity bypasses its palette, so it runs before the overlay.
        pulse_.emplace();
        overlay_.emplace();
        // Texture override matching must see the final executable, not the underlying shader.
        texture_.emplace();
    }
    ~DrawDiagnostics() {
        if (!t_boundReplacement) return;
        ++g_drawsReplacement;
        auto entry = shader_.EntryForDraw();
        const bool scoped = bool(entry);
        if (!entry && t_entry && t_entry->replacement.load() == t_boundReplacement) entry = t_entry;
        if (!entry || entry->generation != g_generation.load()) return;
        if (t_temporaryDrew) ++entry->maskedDraws;
        else {
            ++entry->replacementDraws;
            if (scoped) ++entry->scopedDraws;
        }
    }
private:
    ScopedDrawProgram shader_;
    std::optional<ScopedProgramIdPulse> pulse_;
    std::optional<ScopedProgramIdOverlay> overlay_;
    std::optional<ScopedTextureOverride> texture_;
};

struct DensityFeedback {
    GLint original = 0, oldFeedback = 0, oldBuffer = 0;
    GLuint program = 0, feedback = 0, buffer = 0, query = 0;
    GLsync fence = nullptr;
    bool bound = false;

    ~DensityFeedback() {
        if (bound) {
            _glDisable(GL_RASTERIZER_DISCARD);
            real_UseProgram(GLuint(original));
            _glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, GLuint(oldFeedback));
            _glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, GLuint(oldBuffer));
        }
        if (fence) _glDeleteSync(fence);
        if (query) _glDeleteQueries(1, &query);
        if (buffer) _glDeleteBuffers(1, &buffer);
        if (feedback) _glDeleteTransformFeedbacks(1, &feedback);
        if (program) real_DeleteProgram(program);
        DrainErrors();
    }
};

template <class Draw>
std::string CaptureDensity(DensitySample& sample, GLsizei count, bool indexed, const Draw& draw) {
    int major = 0, minor = 0;
    const auto* version = reinterpret_cast<const char*>(_glGetString(GL_VERSION));
    if (!version || sscanf(version, "OpenGL ES %d.%d", &major, &minor) != 2 || major < 3 || (major == 3 && minor < 1))
        return "live-density requires an OpenGL ES 3.1 or newer context";
    const bool es32 = major > 3 || minor >= 2;
    if (indexed && !es32) return "indexed live-density requires OpenGL ES 3.2";
    if (indexed && _glIsEnabled(GL_PRIMITIVE_RESTART_FIXED_INDEX)) return "primitive restart is unsupported by live-density";
    if (_glIsEnabled(GL_RASTERIZER_DISCARD)) return "rasterizer discard is already enabled";
    const auto* extensions = reinterpret_cast<const char*>(_glGetString(GL_EXTENSIONS));
    if (extensions && std::strstr(extensions, "GL_EXT_clip_control")) {
        GLint origin = 0, depth = 0;
        _glGetIntegerv(0x935C, &origin); // GL_CLIP_ORIGIN
        _glGetIntegerv(0x935D, &depth);  // GL_CLIP_DEPTH_MODE
        if (origin != 0x8CA1 || depth != 0x935E) return "live-density requires the canonical GLES clip volume and origin";
    }
    GLboolean feedbackActive = GL_FALSE;
    _glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &feedbackActive);
    if (feedbackActive) return "the application already has active transform feedback";
    for (const GLenum target : {GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, GL_ANY_SAMPLES_PASSED,
                               GL_ANY_SAMPLES_PASSED_CONSERVATIVE, GL_PRIMITIVES_GENERATED}) {
        if (target == GL_PRIMITIVES_GENERATED && !es32) continue;
        GLint query = 0;
        _glGetQueryiv(target, GL_CURRENT_QUERY, &query);
        if (query) return "the application has an active primitive or occlusion query";
    }
    DensityFeedback scratch;
    _glGetIntegerv(GL_CURRENT_PROGRAM, &scratch.original);
    const auto original = GLuint(scratch.original);
    if (original != sample.target.identityProgram) return "the selected program is no longer bound";
    GLuint vertex = 0, fragment = 0;
    if (!ShaderStages(original, vertex, fragment)) return "the selected program needs one attached vertex and fragment shader";
    bool hasSource = false;
    const auto source = ReadShaderSource(fragment, hasSource);
    if (!hasSource || Hex16(Digest(source)) != sample.target.identityDigest) return "fragment source no longer matches the selected identity";
    GLint storage = 0, atomic = 0, separable = 0;
    _glGetProgramInterfaceiv(original, GL_SHADER_STORAGE_BLOCK, GL_ACTIVE_RESOURCES, &storage);
    real_GetProgramiv(original, GL_ACTIVE_ATOMIC_COUNTER_BUFFERS, &atomic);
    real_GetProgramiv(original, GL_PROGRAM_SEPARABLE, &separable);
    if (storage || atomic || separable) return "live-density requires a monolithic program without storage blocks or atomic counters";
    const auto uniforms = ActiveUniforms(original);
    for (const auto& uniform : uniforms) {
        if (!TypeComponents(uniform.type) && !SamplerType(uniform.type)) return "live-density cannot copy an active uniform type";
    }
    _glGetIntegerv(GL_VIEWPORT, sample.viewport.data());
    if (sample.viewport[2] < 1 || sample.viewport[3] < 1) return "the selected draw has an empty viewport";
    if (real_GetError() != GL_NO_ERROR) return "could not read the selected draw state";

    scratch.program = real_CreateProgram();
    if (!scratch.program) return "could not allocate a feedback program";
    real_AttachShader(scratch.program, vertex);
    real_AttachShader(scratch.program, fragment);
    CopyAttributeLocations(original, scratch.program);
    const char* position = "gl_Position";
    _glTransformFeedbackVaryings(scratch.program, 1, &position, GL_INTERLEAVED_ATTRIBS);
    real_LinkProgram(scratch.program);
    GLint linked = 0;
    real_GetProgramiv(scratch.program, GL_LINK_STATUS, &linked);
    if (!linked) return "feedback link failed: " + InfoLog(scratch.program, false);
    CopyBlockBindings(original, scratch.program);

    _glGetIntegerv(GL_TRANSFORM_FEEDBACK_BINDING, &scratch.oldFeedback);
    _glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &scratch.oldBuffer);
    scratch.bound = true;
    real_UseProgram(scratch.program);
    for (const auto& uniform : uniforms) {
        const auto names = ElementNames(uniform);
        for (size_t i = 0; i < names.size();) {
            const GLint to = real_GetUniformLocation(scratch.program, names[i].c_str());
            if (to < 0) { ++i; continue; }
            const GLint from = real_GetUniformLocation(original, names[i].c_str());
            GLint adjacent = 1;
            while (i + adjacent < names.size() &&
                real_GetUniformLocation(original, names[i + adjacent].c_str()) == from + adjacent &&
                real_GetUniformLocation(scratch.program, names[i + adjacent].c_str()) == to + adjacent) ++adjacent;
            if (from < 0 || !CopyUniform(uniform.type, uniform.size, adjacent, original, from, to))
                return "could not copy the selected draw's vertex program state";
            i += adjacent;
        }
    }

    const GLsizeiptr bytes = GLsizeiptr(count / 3 * 3) * 4 * sizeof(float);
    _glGenTransformFeedbacks(1, &scratch.feedback);
    _glGenBuffers(1, &scratch.buffer);
    _glGenQueries(1, &scratch.query);
    if (!scratch.feedback || !scratch.buffer || !scratch.query) return "could not allocate transform feedback resources";
    _glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, scratch.feedback);
    _glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, scratch.buffer);
    _glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
    _glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, scratch.buffer);
    _glEnable(GL_RASTERIZER_DISCARD);
    if (real_GetError() != GL_NO_ERROR) return "could not prepare the transform feedback buffer";
    _glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, scratch.query);
    if (real_GetError() != GL_NO_ERROR) return "could not start the feedback query";
    _glBeginTransformFeedback(GL_TRIANGLES);
    const bool active = real_GetError() == GL_NO_ERROR;
    if (active) {
        draw();
        _glEndTransformFeedback();
    }
    _glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
    if (!active || real_GetError() != GL_NO_ERROR) return "the driver refused transform feedback for the selected draw";
    scratch.fence = _glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!scratch.fence) return "could not create a feedback fence";
    const GLenum waited = _glClientWaitSync(scratch.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000);
    if (waited != GL_ALREADY_SIGNALED && waited != GL_CONDITION_SATISFIED) return "the transform feedback fence did not signal within 100 ms";
    GLuint written = 0;
    _glGetQueryObjectuiv(scratch.query, GL_QUERY_RESULT, &written);
    if (written != GLuint(count / 3)) return "the driver did not return every assembled triangle";
    const auto* positions = static_cast<const float*>(_glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, bytes, GL_MAP_READ_BIT));
    if (!positions) return "could not read transform feedback positions";
    sample.positions.assign(positions, positions + written * 12);
    if (!_glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER) ||
        !std::all_of(sample.positions.begin(), sample.positions.end(), [](float value) { return std::isfinite(value); }))
        return "transform feedback returned invalid clip positions";
    if (std::all_of(sample.positions.begin(), sample.positions.end(), [](float value) { return value == 0.0f; }))
        return "transform feedback returned only zero clip coordinates";
    sample.indexed = indexed;
    return {};
}

template <class Draw>
void MaybeSampleDensity(GLenum mode, GLsizei count, bool indexed, const Draw& draw) {
    if (!g_densityArmed.load() || mode != GL_TRIANGLES || count < 3 || !t_entry) return;
    const auto sample = std::atomic_load(&g_density);
    if (!sample || t_entry->program != sample->target.identityProgram ||
        (uintptr_t)real_GetCurrentContext() != sample->target.identityContext ||
        std::chrono::steady_clock::now() >= sample->deadline || sample->started.exchange(true)) return;
    if (g_active.load() || t_boundReplacement) sample->error = "clear the live shader rules before sampling triangle density";
    else if (size_t(count) > kMaxDensityVertices) sample->error = "the selected draw exceeds the live triangle density vertex limit";
    else sample->error = CaptureDensity(*sample, count, indexed, draw);
    sample->done.store(true);
}

static void APIENTRY LiveDrawArrays(GLenum mode, GLint first, GLsizei count) {
    CountDraw();
    const auto draw = [&] { real_DrawArrays(mode, first, count); };
    MaybeSampleDensity(mode, count, false, draw);
    const DrawDiagnostics diagnostics;
    draw();
}
static void APIENTRY LiveDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    CountDraw();
    const auto draw = [&] { real_DrawElements(mode, count, type, indices); };
    MaybeSampleDensity(mode, count, true, draw);
    const DrawDiagnostics diagnostics;
    draw();
}
static void APIENTRY LiveDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void* indices) {
    CountDraw();
    const DrawDiagnostics diagnostics;
    real_DrawRangeElements(mode, start, end, count, type, indices);
}
static void APIENTRY LiveDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instances) {
    CountDraw();
    const DrawDiagnostics diagnostics;
    real_DrawArraysInstanced(mode, first, count, instances);
}
static void APIENTRY LiveDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instances) {
    CountDraw();
    const DrawDiagnostics diagnostics;
    real_DrawElementsInstanced(mode, count, type, indices, instances);
}

template<typename Signature, Signature& Dispatch>
struct ObservedDraw;

template<typename... Args, void(APIENTRY *&Dispatch)(Args...)>
struct ObservedDraw<void(APIENTRY *)(Args...), Dispatch> {
    static inline void(APIENTRY *real)(Args...) = nullptr;
    static void APIENTRY Call(Args... args) {
        CountDraw();
        const DrawDiagnostics diagnostics;
        real(args...);
    }
    static void Install() {
        if (Dispatch) {
            real = Dispatch;
            Dispatch = Call;
        }
    }
};

static EGLBoolean EGLAPIENTRY LiveDestroyContext(EGLDisplay display, EGLContext destroyed) {
    const auto context = uintptr_t(destroyed);
    const auto result = real_DestroyContext(display, destroyed);
    if (result != EGL_TRUE) return result;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_highlightArmed.load() && g_highlight->target.identityContext == context)
        FinishHighlight("cancelled", "The selected EGL context was destroyed");
    if (g_overlay) {
        // Palette programs on a dead context die with it; their names must not be reaped later,
        // because an EGL handle can be recycled for a different context.
        for (auto it = g_overlay->entries.begin(); it != g_overlay->entries.end();) {
            if (it->first.first != context) { ++it; continue; }
            if (const auto replacement = it->second->replacement.exchange(0)) { ++g_deleted; --g_live; (void)replacement; }
            it = g_overlay->entries.erase(it);
        }
        for (auto& assignment : g_overlay->assignments)
            if (assignment.target.identityContext == context && std::strcmp(assignment.state, "failed") != 0) assignment.state = "cancelled";
    }
    // Dead contexts must not leave names in the reap list: an EGL handle can
    // be recycled for a different context. Their GL objects die with them.
    const auto drop = [&](auto& pending) {
        const auto end = std::remove_if(pending.begin(), pending.end(), [&](const auto& item) {
            if (item.first != context) return false;
            ++g_deleted;
            --g_live;
            return true;
        });
        pending.erase(end, pending.end());
    };
    drop(g_pendingHighlightDeletes);
    drop(g_pendingOverlayDeletes);
    return result;
}

static EGLBoolean EGLAPIENTRY LiveSwapBuffers(EGLDisplay display, EGLSurface surface) {
    const auto result = real_SwapBuffers(display, surface);
    if (result == EGL_TRUE) g_presentedFrames.fetch_add(1, std::memory_order_relaxed);
    return result;
}

template<auto& RealSwap>
EGLBoolean EGLAPIENTRY LiveSwapWithDamage(EGLDisplay display, EGLSurface surface, const EGLint* rects, EGLint count) {
    const auto result = RealSwap(display, surface, rects, count);
    if (result == EGL_TRUE) g_presentedFrames.fetch_add(1, std::memory_order_relaxed);
    return result;
}

// --- Status -------------------------------------------------------------------------------------------------

std::string Json(const std::string& value) { return gles_agent::JsonEscape(value); }

struct Row {
    uintptr_t context; GLuint program; uint64_t binds, draws; uint32_t recent; int state; size_t bytes; uint64_t digest;
    bool sourceRead, sourceFailed, current; std::string view, preview, failure, varyingMismatches;
    bool drawVariant = false;
    std::optional<GLuint> drawFbo;
    uint64_t scopedDraws = 0;
    uint64_t replacementDraws = 0;
    bool drawCounts = false;
};

// Per-identity replacement evidence for the current generation. It never reports an earlier
// generation's draws as current, and it separates a temporary palette from a persistent rule.
struct Evidence {
    const char* state = "original";
    uint64_t replacementDraws = 0;
    // Matching draws where a temporary pulse or palette was composed over this replacement, so the
    // persistent view was not the visible executable.
    uint64_t maskedDraws = 0;
    std::string view, failure;
    bool temporaryPalette = false;
    std::optional<GLuint> drawFbo;
};

const char* EvidenceState(const Entry& entry, uint64_t currentGeneration, bool resolved) {
    if (!resolved) return "unresolved";
    if (entry.generation != currentGeneration) return entry.replacementDraws.load() ? "stale" : "original";
    switch (entry.state.load()) {
    case kReplaced: return entry.replacementDraws.load() ? "replaced" : "accepted";
    case kFailed: return "failed";
    case kSkipped: return "skipped";
    case kNoMatch: return "original";
    default: return entry.replacementDraws.load() ? "replaced" : "queued";
    }
}

void WriteEvidence(std::ostream& out, const Evidence& evidence, uint64_t generation) {
    out << "{\"state\":\"" << evidence.state << "\",\"generation\":" << generation
        << ",\"replacement_draws\":" << evidence.replacementDraws
        << ",\"masked_draws\":" << evidence.maskedDraws
        << ",\"view\":\"" << Json(evidence.view) << "\""
        << ",\"temporary_palette\":" << (evidence.temporaryPalette ? "true" : "false")
        << ",\"draw_fbo\":";
    if (evidence.drawFbo) out << *evidence.drawFbo; else out << "null";
    out << ",\"failure\":\"" << Json(evidence.failure) << "\"}";
}

struct InventoryRow {
    Key key;
    uint64_t binds = 0, draws = 0, lastFrame = 0;
    uint32_t recent = 0;
    std::shared_ptr<const CoverageSource> source;
    bool cached = false, evicted = false, retired = false, replaced = false, ordinarilyListed = false;
    std::string view;
    // Row-local replacement evidence captured with the snapshot, so every page of the inventory
    // carries the same per-identity column instead of only the bounded top-level set.
    Evidence evidence;
    uint64_t evidenceGeneration = 0;
    // Render-side evidence: the draw framebuffers this program was observed drawing into during
    // the sample interval, with the draws and last frame seen on each. It reports what was
    // observed; it never decides which target is the scene.
    std::vector<DrawTargetEvidence> targets;
    uint64_t targetOverflow = 0;
};

struct InventorySnapshot {
    std::string id;
    unsigned limit = 0, frames = 0;
    bool drawn = false, unlisted = false;
    uint64_t currentFrame = 0, completedFrames = 0;
    size_t observed = 0, evicted = 0, outsideCache = 0, retired = 0, unresolved = 0;
    size_t omitted = 0, sampledOmitted = 0, latestOmitted = 0;
    std::vector<InventoryRow> rows;
};

InventorySnapshot g_inventorySnapshot; // control thread only, replaced at the next new query

InventorySnapshot SampleInventory(const PendingStatus& query, uint32_t epoch) {
    InventorySnapshot snapshot;
    snapshot.id = query.id;
    snapshot.limit = query.limit ? query.limit : unsigned(kMaxInventoryEntries);
    snapshot.frames = query.frames;
    snapshot.drawn = query.drawn;
    snapshot.unlisted = query.unlisted;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto generation = g_generation.load();
        // A framebuffer-scoped rule lives in g_drawEntries, not in the original program cache.
        // Index these variants once so each coverage row can report the best observed evidence.
        std::multimap<Key, std::pair<std::optional<GLuint>, const Entry*>> variants;
        for (const auto& [key, entry] : g_drawEntries) {
            if (entry->generation == generation && entry->coverage.load() && (entry->replacement.load() || !entry->failure.empty()))
                variants.emplace(key.first, std::make_pair(key.second, entry.get()));
        }
        snapshot.rows.reserve(g_drawCoverage.size());
        for (const auto& item : g_drawCoverage) {
            const auto& coverage = *item;
            const auto sample = coverage.sample->load(std::memory_order_relaxed);
            const auto recent = uint32_t(sample >> 32) == epoch ? uint32_t(sample) : 0;
            const auto found = g_entries.find(coverage.key);
            const bool cached = found != g_entries.end() && found->second->coverage.load() == &coverage;
            const bool replaced = cached && found->second->replacement.load() && found->second->generation == generation;
            InventoryRow row{coverage.key, coverage.binds->load(), coverage.draws->load(), coverage.lastDrawFrame.load(),
                recent, coverage.source, cached, coverage.evicted, coverage.retired, replaced, false,
                replaced ? found->second->view : std::string{}, Evidence{}, generation};
            const bool resolved = row.source && !row.source->failed;
            if (coverage.retired) {
                row.evidence.state = "retired";
            } else if (cached) {
                const auto& entry = *found->second;
                row.evidence.state = EvidenceState(entry, generation, resolved && entry.sourceRead.load());
                row.evidence.replacementDraws = entry.replacementDraws.load();
                row.evidence.maskedDraws = entry.maskedDraws.load();
                row.evidence.view = entry.view;
                row.evidence.failure = entry.failure;
            } else {
                // Outside the entry cache the replacement itself is gone, so no current-generation
                // draw evidence can be claimed for it.
                row.evidence.state = resolved ? "unsupported" : "unresolved";
                row.evidence.replacementDraws = 0;
            }
            const auto evidenceRank = [](const char* state) {
                const std::string_view text(state);
                if (text == "replaced") return 4;
                if (text == "failed" || text == "skipped") return 3;
                if (text == "accepted") return 2;
                if (text == "queued") return 1;
                return 0;
            };
            const auto [first, last] = variants.equal_range(coverage.key);
            for (auto variant = first; variant != last; ++variant) {
                const auto& [fbo, entry] = variant->second;
                if (entry->coverage.load() != &coverage || !resolved || coverage.retired) continue;
                const auto draws = entry->replacementDraws.load();
                const auto state = EvidenceState(*entry, generation, true);
                const auto rank = evidenceRank(state), current = evidenceRank(row.evidence.state);
                if (rank > current || (rank == current && draws > row.evidence.replacementDraws)) {
                    row.evidence.state = state;
                    row.evidence.replacementDraws = draws;
                    row.evidence.maskedDraws = entry->maskedDraws.load();
                    row.evidence.drawFbo = fbo;
                    row.evidence.view = entry->view;
                    row.evidence.failure = entry->failure;
                }
            }
            // Render-side evidence for this identity. Only targets actually observed drawing in
            // this sample interval are reported; a stale target from an earlier interval is
            // excluded so a reader never sees a target the program no longer draws into.
            if (const auto targets = g_drawTargets.find(coverage.key); targets != g_drawTargets.end()) {
                row.targetOverflow = targets->second.overflow;
                for (const auto& target : targets->second.targets) {
                    const auto sampled = target->sample->load(std::memory_order_relaxed);
                    const auto seen = uint32_t(sampled >> 32) == epoch ? uint32_t(sampled) : 0;
                    if (!seen) continue;
                    row.targets.push_back(DrawTargetEvidence{target->fbo, target->draws->load(std::memory_order_relaxed),
                                                              target->lastDrawFrame.load(std::memory_order_relaxed), seen,
                                                              target->colorDraws->load(std::memory_order_relaxed),
                                                              target->depthTestDraws->load(std::memory_order_relaxed),
                                                              target->depthWriteDraws->load(std::memory_order_relaxed),
                                                              target->geometryDraws->load(std::memory_order_relaxed),
                                                              target->probedDraws->load(std::memory_order_relaxed),
                                                              target->viewportSeen.load(std::memory_order_relaxed),
                                                              target->viewport});
                }
                // Stable order: busiest target first, then framebuffer name, so a refresh with
                // unchanged evidence cannot reshuffle the rows.
                std::stable_sort(row.targets.begin(), row.targets.end(), [](const DrawTargetEvidence& a, const DrawTargetEvidence& b) {
                    if (a.draws != b.draws) return a.draws > b.draws;
                    return a.fbo < b.fbo;
                });
            }
            snapshot.rows.push_back(std::move(row));
        }
        snapshot.completedFrames = g_presentedFrames.load(std::memory_order_relaxed);
        snapshot.currentFrame = snapshot.completedFrames + 1;
    }
    std::stable_sort(snapshot.rows.begin(), snapshot.rows.end(), [](const InventoryRow& a, const InventoryRow& b) {
        if (a.recent != b.recent) return a.recent > b.recent;
        if (a.recent == 0 && a.lastFrame != b.lastFrame) return a.lastFrame > b.lastFrame;
        if (a.draws != b.draws) return a.draws > b.draws;
        return a.key < b.key;
    });
    snapshot.observed = snapshot.rows.size();
    for (size_t i = 0; i < snapshot.rows.size(); ++i) {
        auto& row = snapshot.rows[i];
        row.ordinarilyListed = i < kMaxInventoryEntries && row.recent > 0;
        snapshot.evicted += row.evicted;
        snapshot.outsideCache += !row.cached;
        snapshot.retired += row.retired;
        snapshot.unresolved += !row.source || row.source->failed;
        if (!row.ordinarilyListed) {
            ++snapshot.omitted;
            snapshot.sampledOmitted += row.recent > 0;
            snapshot.latestOmitted += row.lastFrame >= snapshot.currentFrame - 1;
        }
    }
    const auto firstFrame = snapshot.completedFrames >= query.frames ? snapshot.completedFrames - query.frames + 1 : 1;
    snapshot.rows.erase(std::remove_if(snapshot.rows.begin(), snapshot.rows.end(), [&](const InventoryRow& row) {
        if (query.unlisted && row.ordinarilyListed) return true;
        if (query.frames && row.lastFrame < firstFrame) return true;
        return !query.drawn && !query.unlisted && !query.frames && row.recent == 0;
    }), snapshot.rows.end());
    return snapshot;
}

void WriteInventoryRow(std::ostream& out, const InventoryRow& row, uint64_t currentGeneration) {
    const auto context = Hex16(uint64_t(row.key.first));
    const auto digest = Hex16(row.source ? row.source->digest : 0);
    const bool resolved = row.source && !row.source->failed;
    out << "{\"identity\":\"" << context << ":" << row.key.second << ":" << digest
        << "\",\"context\":\"" << context << "\",\"program\":" << row.key.second
        << ",\"binds\":" << row.binds << ",\"draws\":" << row.draws
        << ",\"sample_count\":" << row.recent << ",\"last_draw_frame\":" << row.lastFrame
        << ",\"in_entry_cache\":" << (row.cached ? "true" : "false")
        << ",\"evicted_from_entry_cache\":" << (row.evicted ? "true" : "false")
        << ",\"retired\":" << (row.retired ? "true" : "false")
        << ",\"ordinary_first_page\":" << (row.ordinarilyListed ? "true" : "false")
        << ",\"identity_resolved\":" << (resolved ? "true" : "false")
        << ",\"replaced\":" << (row.replaced ? "true" : "false")
        << ",\"state\":\"" << (row.replaced ? "replaced" : "original") << "\",\"view\":\"" << Json(row.view)
        << "\",\"fragment_bytes\":" << (row.source ? row.source->bytes : 0)
        << ",\"fragment_digest\":\"" << digest << "\",\"preview\":";
    if (resolved) out << "\"" << Json(row.source->preview) << "\""; else out << "null";
    const char* reason = resolved ? "" : row.source ? "fragment source unavailable from driver" :
        "source not resolved within the draw-time budget";
    out << ",\"preview_reason\":\"" << reason << "\"";
    // A page read from a retained snapshot after a generation change must never claim that a
    // replacement drew under the new generation.
    Evidence item = row.evidence;
    if (row.evidenceGeneration != currentGeneration && item.replacementDraws) item.state = "stale";
    out << ",\"replacement\":";
    WriteEvidence(out, item, row.evidenceGeneration);
    // Observed render-side targets for this identity. An empty array means no draw target was
    // observed in this sample interval, which is different from drawing only into framebuffer 0.
    // `context` is published because framebuffer names are context-local: a name alone cannot
    // identify a target across contexts or across sessions.
    out << ",\"draw_targets\":[";
    for (size_t i = 0; i < row.targets.size(); ++i) {
        const auto& target = row.targets[i];
        if (i) out << ',';
        out << "{\"context\":\"" << context << "\",\"framebuffer\":" << target.fbo
            << ",\"draws\":" << target.draws
            << ",\"sample_count\":" << target.sampleCount
            << ",\"last_draw_frame\":" << target.lastDrawFrame
            << ",\"color_draws\":" << target.colorDraws
            << ",\"depth_test_draws\":" << target.depthTestDraws
            << ",\"depth_write_draws\":" << target.depthWriteDraws
            << ",\"geometry_draws\":" << target.geometryDraws
            << ",\"probed_draws\":" << target.probedDraws
            << ",\"viewport\":";
        if (target.viewportSeen)
            out << '[' << target.viewport[0] << ',' << target.viewport[1] << ','
                << target.viewport[2] << ',' << target.viewport[3] << ']';
        else out << "null";
        out << '}';
    }
    out << "],\"draw_targets_omitted\":" << row.targetOverflow;
    out << "}";
}

void WriteStatus(const std::string& requestId, const std::string& action, const std::string& errorCode, const std::string& error,
                 uint32_t inventoryEpoch = 0, const DensitySample* density = nullptr, const InspectionSample* inspection = nullptr,
                 const InventorySnapshot* inventory = nullptr, size_t offset = 0, const std::string& provingLease = {}) {
    std::vector<Row> rows;
    std::vector<rules::Rule> active;
    std::ostringstream extra;
    uint64_t generation = 0;
    size_t pendingDeletes = 0, live = 0, retained = 0;
    // Evidence for every published identity, keyed by identity and scoped variant, so each row can
    // carry its own replacement column on every page.
    std::map<std::pair<Key, std::optional<GLuint>>, Evidence> evidence;
    const auto published = [&](size_t count) { return std::min(count, inventoryEpoch ? kMaxInventoryEntries : kMaxPublishedEntries); };
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto now = LiveClock::now();
        generation = g_generation.load();
        const auto record = [&](const Entry& entry, const std::optional<GLuint>& drawFbo) {
            const bool resolved = entry.sourceRead.load() && !entry.sourceFailed.load();
            Evidence item;
            item.state = EvidenceState(entry, generation, resolved);
            item.replacementDraws = entry.replacementDraws.load();
            item.maskedDraws = entry.maskedDraws.load();
            item.view = entry.view;
            item.failure = entry.failure;
            item.drawFbo = drawFbo;
            auto& slot = evidence[{Key{entry.context, entry.program}, drawFbo}];
            // Prefer the variant that actually drew a replacement over one that did not.
            if (slot.replacementDraws == 0 || item.replacementDraws > 0) slot = item;
        };
        for (const auto& item : g_entries) {
            const auto& entry = *item.second;
            if (entry.replacement.load()) ++live;
            const auto sample = entry.sample->load();
            const auto recent = inventoryEpoch && uint32_t(sample >> 32) == inventoryEpoch ? uint32_t(sample) : 0;
            if (inventoryEpoch && recent == 0) continue;
            rows.push_back({item.first.first, item.first.second, entry.binds->load(), entry.draws->load(), recent,
                            entry.state.load(), entry.sourceBytes, entry.sourceDigest, entry.sourceRead.load(),
                            entry.sourceFailed.load(), entry.generation == generation, entry.view, entry.preview,
                            entry.failure, entry.varyingMismatches, false, {}, entry.scopedDraws.load(),
                            entry.replacementDraws.load()});
            record(entry, {});
        }
        for (const auto& item : g_drawEntries) {
            const auto& entry = *item.second;
            if (entry.replacement.load()) ++live;
            if (inventoryEpoch || (entry.failure.empty() && !entry.replacement.load())) continue;
            rows.push_back({entry.context, entry.program, entry.binds->load(), entry.draws->load(), 0,
                            entry.state.load(), entry.sourceBytes, entry.sourceDigest, entry.sourceRead.load(),
                            entry.sourceFailed.load(), entry.generation == generation, entry.view, entry.preview,
                            entry.failure, entry.varyingMismatches, true, item.first.second, entry.scopedDraws.load(),
                            entry.replacementDraws.load()});
            record(entry, item.first.second);
        }
        retained = g_entries.size();
        active = g_rules;
        ExpireHighlight(now);
        ExpireOverlay(now);
        pendingDeletes = g_pendingDeletes.size() + g_pendingHighlightDeletes.size() + g_pendingOverlayDeletes.size();
        const auto millis = [](LiveClock::time_point time) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
        };
        if (g_highlight) {
            const auto& pulse = *g_highlight;
            extra << ",\"highlight\":{\"request_id\":\"" << Json(pulse.id) << "\",\"identity\":\"" << Json(pulse.target.identity)
                << "\",\"state\":\"" << pulse.state << "\",\"reason\":\"" << Json(pulse.reason)
                << "\",\"mode\":\"" << pulse.mode << "\""
                << ",\"lease_id_present\":" << (pulse.insideOverlay ? "true" : "false")
                << ",\"pulse_phase\":\"" << (pulse.flashes && pulse.started != LiveClock::time_point{} && !pulse.highlightPhase
                                             ? "normal" : "highlight") << "\""
                << ",\"phase_draws\":" << pulse.phaseDraws << ",\"draw_fbo\":";
            if (pulse.target.drawFbo) extra << *pulse.target.drawFbo; else extra << "null";
            extra << ",\"started_monotonic_ms\":" << millis(pulse.started) << ",\"deadline_monotonic_ms\":" << millis(pulse.deadline)
                << ",\"highlighted_draws\":" << pulse.draws << '}';
        }
        if (g_overlay) {
            // The record is retained after expiry or release so a status reader learns why the
            // palette stopped. `lease_id` is never published: `lease_epoch` is the non-secret marker.
            const auto& overlay = *g_overlay;
            const bool active = g_overlayArmed.load();
            extra << ",\"program_id_overlay\":{\"lease_epoch\":" << overlay.epoch
                << ",\"owned\":" << (!provingLease.empty() && overlay.leaseId == provingLease ? "true" : "false")
                << ",\"state\":\"" << (active ? "active" : overlay.restState) << "\""
                << ",\"reason\":\"" << Json(active ? std::string{} : g_overlayReason) << "\""
                << ",\"expires_monotonic_ms\":" << millis(overlay.deadline) << ",\"assignments\":[";
            for (size_t i = 0; i < overlay.assignments.size(); ++i) {
                const auto& assignment = overlay.assignments[i];
                if (i) extra << ',';
                extra << "{\"identity\":\"" << Json(assignment.target.identity)
                    << "\",\"color_slot\":" << assignment.target.colorSlot
                    << ",\"rgb\":\"" << rules::FormatColor(rules::kProgramIdPalette[assignment.target.colorSlot - 1]) << "\""
                    << ",\"state\":\"" << assignment.state << "\""
                    << ",\"replacement_draws\":" << assignment.replacementDraws
                    << ",\"out_of_scope_draws\":" << assignment.outOfScopeDraws
                    << ",\"draw_fbo\":";
                // The verified render-side scope this assignment actually applies to. `null`
                // means every draw of the identity is colored.
                if (assignment.target.drawFbo) extra << *assignment.target.drawFbo; else extra << "null";
                extra << ",\"failure\":\"" << Json(assignment.failure) << "\"}";
            }
            extra << "]}";
        }
        if (g_ownedRuleGeneration && !active.empty()) {
            const auto& rule = active.front();
            const Key key{uintptr_t(rule.identityContext), GLuint(rule.identityProgram)};
            uint64_t draws = 0;
            std::string failure;
            for (auto it = g_drawEntries.lower_bound({key, std::nullopt}); it != g_drawEntries.end() && it->first.first == key; ++it) {
                const auto& entry = *it->second;
                if (entry.generation != *g_ownedRuleGeneration || entry.sourceDigest == 0 ||
                    Hex16(entry.sourceDigest) != rule.identityDigest || entry.rule != 0) continue;
                draws += entry.scopedDraws.load();
                if (!entry.failure.empty()) failure = entry.failure;
            }
            extra << ",\"owned_edit\":{\"generation\":" << *g_ownedRuleGeneration << ",\"identity\":\"" << Json(rule.identity)
                << "\",\"replacement_draws\":" << draws << ",\"failure\":\"" << Json(failure) << "\"}";
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.recent != b.recent) return a.recent > b.recent;
        const auto aUse = g_drawsIntercepted ? a.draws : a.binds;
        const auto bUse = g_drawsIntercepted ? b.draws : b.binds;
        if (aUse != bUse) return aUse > bUse;
        return a.program < b.program;
    });

    std::ostringstream out;
    out << std::setprecision(17);
    out << "{\"schema\":\"" << kStatusSchema << "\",\"protocol_version\":" << kProtocolVersion
        << ",\"request_id\":\"" << Json(requestId) << "\",\"action\":\"" << Json(action) << "\""
        << ",\"ok\":" << (errorCode.empty() ? "true" : "false")
        << ",\"error_code\":\"" << Json(errorCode) << "\",\"error\":\"" << Json(error) << "\""
        << ",\"generation\":" << generation << extra.str()
        << ",\"hook_profile\":\"" << Json(gles_agent::HookProfileName()) << "\""
        << ",\"draw_counts_available\":" << (g_drawsIntercepted ? "true" : "false")
        << ",\"draw_counts_reason\":\"" << (g_drawsIntercepted ? "" : "the session's hook profile does not intercept draw calls") << "\""
        << ",\"capabilities\":{\"program_id_overlay\":" << (g_drawsIntercepted ? "true" : "false")
        << ",\"program_id_flash\":" << (g_drawsIntercepted ? "true" : "false")
        << ",\"replacement_evidence\":" << kReplacementEvidenceProtocolVersion
        // Both require draw interception: the target evidence is collected on the draw path and
        // the scope is verified against the bound draw framebuffer on every draw.
        << ",\"draw_target_evidence\":" << (g_drawsIntercepted ? kDrawTargetEvidenceProtocolVersion : 0)
        << ",\"program_id_scope\":" << (g_drawsIntercepted ? kProgramIdScopeProtocolVersion : 0)
        << ",\"program_id_lease_max_ms\":" << rules::kMaxProgramIdLeaseMs
        << ",\"program_id_slots\":" << rules::kProgramIdColors
        << ",\"flash_phase_ms\":" << rules::kFlashPhaseMs << "}"
        << ",\"views\":[";
    const auto views = rules::AvailableViews();
    for (size_t i = 0; i < rules::AvailableViewCount(); ++i) out << (i ? "," : "") << "\"" << views[i] << "\"";
    out << "],\"rules\":[";
    for (size_t i = 0; i < active.size(); ++i) {
        const auto& rule = active[i];
        out << (i ? "," : "") << "{\"enabled\":" << (rule.enabled ? "true" : "false") << ",\"view\":\"" << Json(rule.view) << "\""
            << ",\"all\":" << (rule.all ? "true" : "false")
            << ",\"match\":\"" << Json(rule.match) << "\",\"identity\":\"" << Json(rule.identity) << "\""
            << ",\"varying\":\"" << Json(rule.varying) << "\"";
        if (rule.autoScale)
            out << ",\"auto_scale\":true,\"target_cell_pixels\":" << kUvTargetCellPixels << ",\"legacy_scale\":" << rule.scale;
        else out << ",\"scale\":" << rule.scale;
        if (rule.inheritInputs) out << ",\"inherit_inputs\":true";
        if (rule.drawFbo) out << ",\"draw_fbo\":" << *rule.drawFbo;
        if (rule.colorSlot)
            out << ",\"color_slot\":" << rule.colorSlot << ",\"diagnostic_rgb\":\"" << rules::FormatColor(rules::kProgramIdPalette[rule.colorSlot - 1]) << "\"";
        if (rules::ColorView(rule.view)) {
            const auto color = rules::FormatColor(rule.color);
            out << ",\"color\":\"" << color << "\",\"diagnostic_rgb\":\"" << color << "\"";
        }
        if (rule.view == "tint") out << ",\"strength\":" << rule.strength;
        if (rule.vertexSource) out << ",\"vertex_source_sha256\":\"" << ShaderDigest(*rule.vertexSource) << "\"";
        if (rule.fragmentSource) out << ",\"fragment_source_sha256\":\"" << ShaderDigest(*rule.fragmentSource) << "\"";
        out << '}';
    }
    out << "],\"inventory_sample\":";
    const size_t pageEnd = inventory ? std::min(inventory->rows.size(), offset + inventory->limit) : 0;
    if (inventory) out << "{\"duration_ms\":" << kInventorySampleTime.count()
        << ",\"counted\":\"draws\",\"entries\":" << pageEnd - offset
        << ",\"truncated\":" << (pageEnd < inventory->rows.size() ? "true" : "false") << "}";
    else if (inventoryEpoch) out << "{\"duration_ms\":" << kInventorySampleTime.count()
        << ",\"counted\":\"" << (g_drawsIntercepted ? "draws" : "binds") << "\",\"entries\":" << published(rows.size())
        << ",\"truncated\":" << (rows.size() > published(rows.size()) ? "true" : "false") << "}";
    else out << "null";
    if (inventory) {
        out << ",\"inventory_page\":{\"snapshot\":\"" << Json(inventory->id)
            << "\",\"offset\":" << offset << ",\"limit\":" << inventory->limit << ",\"matched\":" << inventory->rows.size()
            << ",\"next_cursor\":";
        if (pageEnd < inventory->rows.size()) out << "\"" << Json(inventory->id) << "." << pageEnd << "\"";
        else out << "null";
        out << "},\"inventory_coverage\":{\"drawn\":" << inventory->observed
            << ",\"drawn_evicted\":" << inventory->evicted << ",\"drawn_outside_cache\":" << inventory->outsideCache
            << ",\"retired\":" << inventory->retired << ",\"identity_unresolved\":" << inventory->unresolved
            << ",\"drawn_outside_first_page\":" << inventory->omitted
            << ",\"sampled_outside_first_page\":" << inventory->sampledOmitted
            << ",\"latest_intervals_outside_first_page\":" << inventory->latestOmitted
            << ",\"completed_frames\":" << inventory->completedFrames << ",\"current_frame\":" << inventory->currentFrame
            << ",\"filter_drawn\":" << (inventory->drawn ? "true" : "false") << ",\"filter_last_frames\":" << inventory->frames
            << ",\"filter_unlisted\":" << (inventory->unlisted ? "true" : "false") << "}";
    }
    std::shared_ptr<const TextureSet> textures;
    {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        textures = g_activeTextures;
    }
    const auto writeTexture = [&](const TextureOverride& texture) {
        out << "{\"id\":\"" << texture.id << "\",\"identity\":\"" << Json(texture.target.identity)
            << "\",\"uniform\":\"" << Json(texture.uniform) << "\""
            << ",\"original_texture\":" << texture.original << ",\"replacement_texture\":" << texture.replacement
            << ",\"mip\":" << texture.level << ",\"width\":" << texture.layout.width << ",\"height\":" << texture.layout.height
            << ",\"internal_format\":" << texture.format << ",\"sha256\":\"" << texture.digest
            << "\",\"matching_draws\":" << texture.draws.load(std::memory_order_relaxed)
            << ",\"conflicting_draws\":" << texture.conflicts.load(std::memory_order_relaxed) << '}';
    };
    out << ",\"texture_override\":";
    if (textures && textures->size() == 1) writeTexture(*textures->front());
    else out << "null";
    out << ",\"texture_overrides\":[";
    if (textures) {
        for (size_t i = 0; i < textures->size(); ++i) {
            if (i) out << ',';
            writeTexture(*(*textures)[i]);
        }
    }
    out << ']';
    if (density) {
        out << ",\"density_sample\":{\"schema\":\"gles-live-density-sample/1\",\"identity\":\"" << Json(density->target.identity)
            << "\",\"function\":\"" << (density->indexed ? "glDrawElements" : "glDrawArrays")
            << "\",\"vertices\":" << density->positions.size() / 4 << ",\"viewport\":[";
        for (size_t i = 0; i < density->viewport.size(); ++i) out << (i ? "," : "") << density->viewport[i];
        out << "]}";
    }
    if (inspection) {
        out << ",\"program_inspection\":{\"schema\":\"gles-live-program-inspection/1\",\"identity\":\""
            << Json(inspection->target.identity) << "\",\"interface\":" << inspection->interface
            << ",\"vertex_bytes\":" << inspection->vertex.size()
            << ",\"vertex_sha256\":\"" << (inspection->vertex.empty() ? "" : ShaderDigest(inspection->vertex))
            << "\",\"fragment_bytes\":" << inspection->fragment.size()
            << ",\"fragment_sha256\":\"" << ShaderDigest(inspection->fragment) << "\"";
        if (!inspection->textureSampler.empty()) {
            out << ",\"texture_preview\":{\"uniform\":\"" << Json(inspection->textureSampler) << "\""
                << ",\"layer\":" << inspection->textureLayer
                << ",\"face\":" << inspection->textureFace << ",\"capture_ms\":" << inspection->textureMilliseconds;
            if (inspection->textureMip) out << ",\"mip\":" << *inspection->textureMip;
            if (inspection->textureFullSize) out << ",\"full_size\":true,\"color_encoding\":\"" <<
                (inspection->textureSrgb ? "srgb" : "sampled") << "\"";
            if (inspection->pixels.empty()) out << ",\"unavailable\":\"" << Json(inspection->textureError) << "\"";
            else out << ",\"width\":" << inspection->textureWidth << ",\"height\":" << inspection->textureHeight
                     << ",\"encoding\":\"rgba8-sampled\",\"sha256\":\"" << ShaderDigest(inspection->pixels) << "\"";
            out << '}';
        }
        out << '}';
    }
    out << ",\"counters\":{"
        << "\"programs_seen\":" << g_programsSeen.load() << ",\"inventory_entries\":" << retained
        << ",\"inventory_dropped\":" << g_droppedEntries.load()
        << ",\"binds_original\":" << g_bindsOriginal.load() << ",\"binds_replacement\":" << g_bindsReplacement.load()
        << ",\"draws_replacement\":";
    if (g_drawsIntercepted) out << g_drawsReplacement.load(); else out << "null";
    out << ",\"replacements_built\":" << g_builds.load() << ",\"replacements_deleted\":" << g_deleted.load()
        << ",\"replacements_live\":" << live << ",\"replacements_pending_delete\":" << pendingDeletes
        << ",\"uniforms_translated\":" << g_uniformsTranslated.load() << ",\"uniforms_seeded\":" << g_uniformsSeeded.load()
        << ",\"uniforms_dropped\":" << g_uniformsDropped.load() << ",\"uniforms_unmapped\":" << g_uniformsUnmapped.load()
        << ",\"build_failures\":" << g_failures.load() << ",\"gl_errors_drained\":" << g_errorsDrained.load()
        << ",\"build_lock_skips\":" << g_lockSkips.load() << ",\"builds_this_generation\":" << g_buildsThisGeneration.load()
        << ",\"bounds_hit\":" << g_boundHit.load() << ",\"sources_read\":" << g_sourceReads.load()
        << ",\"rule_sources_read\":" << g_ruleSourceReads.load()
        << ",\"inventory_source_attempts\":" << g_inventorySourceReads.load()
        << "},\"last_failure\":\"" << Json(g_lastFailure) << "\",\"programs\":[";
    if (inventory) {
        for (size_t i = offset; i < pageEnd; ++i) {
            if (i != offset) out << ',';
            WriteInventoryRow(out, inventory->rows[i], generation);
        }
    } else for (size_t i = 0; i < published(rows.size()); ++i) {
        const Row& row = rows[i];
        const std::string identity = Hex16(uint64_t(row.context)) + ":" + std::to_string(row.program) + ":" + Hex16(row.digest);
        out << (i ? "," : "") << "{\"identity\":\"" << identity << "\",\"context\":\"" << Hex16(uint64_t(row.context)) << "\""
            << ",\"program\":" << row.program << ",\"binds\":" << row.binds << ",\"draws\":";
        if (g_drawsIntercepted) out << row.draws; else out << "null";
        if (inventoryEpoch) out << ",\"sample_count\":" << row.recent;
        out << ",\"replaced\":" << (row.state == kReplaced ? "true" : "false")
            << ",\"view\":\"" << Json(row.view) << "\",\"state\":\""
            << (row.state == kReplaced ? "replaced" : row.state == kFailed ? "failed" : row.state == kSkipped ? "skipped" : "original") << "\""
            << ",\"fragment_bytes\":" << row.bytes << ",\"fragment_digest\":\"" << Hex16(row.digest) << "\""
            << ",\"preview\":";
        if (row.sourceRead) out << "\"" << Json(row.preview) << "\""; else out << "null";
        const char* reason = row.sourceRead ? "" : row.sourceFailed ? "fragment source unavailable from driver" : "not resolved in this sample";
        out << ",\"preview_reason\":\"" << reason << "\"";
        if (row.drawVariant) {
            out << ",\"draw_fbo\":";
            if (row.drawFbo) out << *row.drawFbo; else out << "null";
            out << ",\"scoped_draws\":" << row.scopedDraws;
        }
        if (!row.failure.empty() && row.current) out << ",\"failure\":\"" << Json(row.failure) << "\"";
        // Row-local replacement evidence, so a large inventory carries its own column on every page.
        const auto found = evidence.find({Key{row.context, row.program}, row.drawVariant ? row.drawFbo : std::optional<GLuint>{}});
        Evidence item = found != evidence.end() ? found->second : Evidence{};
        if (!row.drawVariant && row.current && row.state == kReplaced) item.state = row.replacementDraws ? "replaced" : "accepted";
        if (!row.drawVariant && row.current && row.replacementDraws) item.replacementDraws = row.replacementDraws;
        if (row.drawVariant) item.drawFbo = row.drawFbo;
        if (item.view.empty()) item.view = row.view;
        out << ",\"replacement\":";
        WriteEvidence(out, item, generation);
        out << "}";
    }
    out << "]";
    // A bounded convenience set covering the identities a persistent rule or an overlay assignment
    // selects, including framebuffer-scoped variants. The per-row column above stays authoritative.
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        std::vector<std::pair<std::string, Evidence>> selected;
        const auto add = [&](const Key& key, const std::string& digest, const std::optional<GLuint>& drawFbo) {
            const auto found = evidence.find({key, drawFbo});
            if (found == evidence.end() || selected.size() >= kMaxEvidenceEntries) return;
            selected.push_back({Hex16(uint64_t(key.first)) + ":" + std::to_string(key.second) + ":" + digest, found->second});
        };
        for (const auto& rule : active) {
            if (!rule.enabled || !rule.hasIdentity || !rule.identityContext) continue;
            const Key key{uintptr_t(rule.identityContext), GLuint(rule.identityProgram)};
            add(key, rule.identityDigest, rule.drawFbo);
            if (!rule.drawFbo) add(key, rule.identityDigest, {});
        }
        if (g_overlay) {
            for (const auto& assignment : g_overlay->assignments) {
                const Key key{uintptr_t(assignment.target.identityContext), GLuint(assignment.target.identityProgram)};
                const auto found = evidence.find({key, std::optional<GLuint>{}});
                Evidence item;
                if (found != evidence.end()) item = found->second;
                item.temporaryPalette = true;
                item.replacementDraws = assignment.replacementDraws;
                item.view = "program_id";
                if (std::strcmp(assignment.state, "failed") == 0) { item.state = "failed"; item.failure = assignment.failure; }
                else if (std::strcmp(assignment.state, "active") == 0) item.state = assignment.replacementDraws ? "replaced" : "accepted";
                else if (std::strcmp(assignment.state, "pending") == 0) item.state = "queued";
                else item.state = "original";
                if (selected.size() < kMaxEvidenceEntries)
                    selected.push_back({assignment.target.identity, std::move(item)});
            }
        }
        out << ",\"replacement_evidence\":{\"generation\":" << generation << ",\"entries\":[";
        for (size_t i = 0; i < selected.size(); ++i) {
            if (i) out << ',';
            out << "{\"identity\":\"" << selected[i].first << "\",\"replacement\":";
            WriteEvidence(out, selected[i].second, generation);
            out << '}';
        }
        out << "]}";
    }
    out << ",\"failures\":[";
    size_t failures = 0;
    for (const Row& row : rows) {
        if (row.failure.empty() || !row.current || failures >= kMaxFailuresPublished) continue;
        out << (failures++ ? "," : "") << "{\"identity\":\"" << Hex16(uint64_t(row.context)) << ":" << row.program << ":" << Hex16(row.digest)
            << "\",\"program\":" << row.program << ",\"view\":\"" << Json(row.view) << "\",\"message\":\"" << Json(row.failure) << "\"";
        if (!row.varyingMismatches.empty())
            out << ",\"varying_mismatches_basis\":\"retained_and_submitted_glsl_declarations\",\"varying_mismatches\":" << row.varyingMismatches;
        if (row.drawVariant && row.drawFbo) out << ",\"draw_fbo\":" << *row.drawFbo;
        out << '}';
    }
    out << "]}";
    const std::string path = g_directory + "/" + kStatusFile;
    {
        std::ofstream file(path + ".partial", std::ios::binary | std::ios::trunc);
        file << out.str();
        if (!file) return;
    }
    rename((path + ".partial").c_str(), path.c_str());
}

bool PublishDiagnosticFile(const char* name, const void* data, size_t bytes) {
    const auto path = g_directory + "/" + name;
    const auto pending = path + ".partial";
    std::ofstream file(pending, std::ios::binary | std::ios::trunc);
    file.write(static_cast<const char*>(data), std::streamsize(bytes));
    file.close();
    if (file && rename(pending.c_str(), path.c_str()) == 0) return true;
    unlink(pending.c_str());
    return false;
}

void PublishDensity() {
    const auto sample = std::atomic_load(&g_density);
    if (!sample) return;
    const bool done = sample->done.load();
    if (!done && std::chrono::steady_clock::now() < sample->deadline) return;
    g_densityArmed.store(false);
    std::atomic_store(&g_density, std::shared_ptr<DensitySample>{});
    if (!done) {
        WriteStatus(sample->id, "density", "density_unavailable", "No supported draw matched the program within 5 seconds");
        return;
    }
    if (!sample->error.empty()) {
        WriteStatus(sample->id, "density", "density_unavailable", sample->error);
        return;
    }
    if (!PublishDiagnosticFile(kDensityFile, sample->positions.data(), sample->positions.size() * sizeof(float))) {
        WriteStatus(sample->id, "density", "density_unavailable", "Could not publish transform feedback positions");
        return;
    }
    WriteStatus(sample->id, "density", "", "", 0, sample.get());
}

void PublishInspection() {
    const auto sample = std::atomic_load(&g_inspection);
    if (!sample) return;
    const bool done = sample->done.load();
    if (!done && std::chrono::steady_clock::now() < sample->deadline) return;
    g_inspectionArmed.store(false);
    std::atomic_store(&g_inspection, std::shared_ptr<InspectionSample>{});
    if (!done) {
        WriteStatus(sample->id, "inspect", "inspection_unavailable", "The selected program did not draw or rebind within 5 seconds");
    } else if (!sample->error.empty()) {
        WriteStatus(sample->id, "inspect", "inspection_unavailable", sample->error);
    } else if ((!sample->vertex.empty() && !PublishDiagnosticFile(kVertexFile, sample->vertex.data(), sample->vertex.size())) ||
               !PublishDiagnosticFile(kFragmentFile, sample->fragment.data(), sample->fragment.size()) ||
               (!sample->pixels.empty() && !PublishDiagnosticFile(kTextureFile, sample->pixels.data(), sample->pixels.size()))) {
        WriteStatus(sample->id, "inspect", "inspection_unavailable", "Could not publish the program inspection artifacts");
    } else {
        WriteStatus(sample->id, "inspect", "", "", 0, nullptr, sample.get());
    }
}

void PublishTextureOverride() {
    std::shared_ptr<TextureBatch> batch;
    {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        if (!g_pendingTextures || (!g_pendingTextures->done &&
            std::chrono::steady_clock::now() < g_pendingTextures->deadline)) return;
        if (!g_pendingTextures->done)
            RejectTextureBatch(*g_pendingTextures, "texture_unavailable", "Not every requested texture was observed and uploaded within 5 seconds");
        batch = std::move(g_pendingTextures);
        UpdateTextureWork();
    }
    WriteStatus(batch->id, "texture-apply", batch->errorCode, batch->error);
}

void QueueTextureOverride(const rules::Request& request) {
    const auto& id = request.requestId;
    if (!g_drawsIntercepted || !real_DeleteTextures || std::string_view(gles_agent::HookProfileName()) != "full") {
        WriteStatus(id, "texture-apply", "texture_unavailable", "Texture replacement requires the full hook profile and draw interception");
        return;
    }
    auto batch = std::make_shared<TextureBatch>();
    batch->id = id;
    for (size_t i = 0; i < request.textures.size(); ++i) {
        const auto& upload = request.textures[i];
        const auto path = g_directory + "/" + rules::TextureUploadFile(id, i);
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        std::string pixels;
        if (input.tellg() == std::streamoff(upload.layout.Bytes())) {
            pixels.resize(upload.layout.Bytes());
            input.seekg(0);
            input.read(pixels.data(), std::streamsize(pixels.size()));
            if (!input) pixels.clear();
        }
        input.close();
        unlink(path.c_str());
        if (pixels.size() != upload.layout.Bytes() || ShaderDigest(pixels) != upload.digest) {
            WriteStatus(id, "texture-apply", "texture_unavailable", "Texture payload is missing, incomplete, or has the wrong digest");
            return;
        }
        auto texture = std::make_shared<TextureOverride>();
        texture->target = upload.target;
        texture->uniform = upload.sampler;
        texture->original = upload.object;
        texture->layout = upload.layout;
        texture->digest = upload.digest;
        texture->pixels = std::move(pixels);
        texture->id = ShaderDigest(Hex16(upload.target.identityContext) + ":" + std::to_string(upload.target.identityProgram) +
                                 ":" + upload.target.identityDigest + "\n" + upload.sampler + "\n" + std::to_string(upload.object));
        batch->uploads.push_back(std::move(texture));
    }
    batch->deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string error;
    {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        if (g_pendingTextures) error = "A texture batch is already pending";
        else {
            if (g_activeTextures) batch->proposed = *g_activeTextures;
            for (const auto& upload : batch->uploads) {
                const auto existing = std::find_if(batch->proposed.begin(), batch->proposed.end(),
                                                   [&](const auto& texture) { return texture->id == upload->id; });
                if (existing == batch->proposed.end()) batch->proposed.push_back(upload);
                else *existing = upload;
            }
            size_t bytes = 0;
            for (const auto& texture : batch->proposed) bytes += texture->layout.Bytes();
            if (batch->proposed.size() > rules::kMaxTextureOverrides || bytes > rules::kMaxTextureOverrideBytes)
                error = "The resulting texture set exceeds eight overrides or 128 MiB of payloads";
            else {
                g_pendingTextures = std::move(batch);
                UpdateTextureWork();
            }
        }
    }
    if (!error.empty()) WriteStatus(id, "texture-apply", "texture_unavailable", error);
}

void ClearTextureOverrides(const rules::Request& request) {
    bool found = request.textureOverrideId.empty();
    {
        std::lock_guard<std::mutex> lock(g_textureMutex);
        TextureSet remaining;
        if (g_activeTextures) {
            for (const auto& texture : *g_activeTextures) {
                if (request.textureOverrideId.empty() || texture->id == request.textureOverrideId) {
                    RetireTexture(*texture);
                    found = true;
                } else remaining.push_back(texture);
            }
        }
        if (found) {
            if (g_pendingTextures) RejectTextureBatch(*g_pendingTextures, "texture_unavailable", "The pending batch was cleared");
            g_activeTextures = remaining.empty() ? nullptr : std::make_shared<TextureSet>(std::move(remaining));
            UpdateTextureWork();
        }
    }
    WriteStatus(request.requestId, "texture-clear", found ? "" : "texture_unavailable",
                found ? "" : "The selected texture override is no longer active");
}

std::string ApplyRequest(const rules::Request& request) {
    size_t reaped = 0;
    bool clear = false;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (request.expectedGeneration && *request.expectedGeneration != g_generation.load())
            return "The persistent rule generation has changed; refresh before editing";
        auto next = request.rules;
        if (request.ruleEdit == "prepend") {
            if (g_ownedRuleGeneration) return "Revert the already-owned shader edit before applying another";
            if (g_rules.size() >= rules::kMaxRules) return "There is no room in the existing shader rule set";
            next.insert(next.end(), g_rules.begin(), g_rules.end());
        } else if (request.ruleEdit == "revert") {
            if (g_ownedRuleGeneration != request.expectedGeneration || g_rules.empty())
                return "The current rule generation is not owned by this edit";
            next.assign(std::next(g_rules.begin()), g_rules.end());
        }
        clear = std::none_of(next.begin(), next.end(), [](const auto& rule) { return rule.enabled; });
        FinishHighlight("cancelled", "Persistent shader rules changed");
        // A committed rule set supersedes any temporary view. The overlay and its pulse are
        // cancelled without restoring an older rule snapshot.
        if (g_overlayArmed.load()) {
            g_overlay->lastLeaseId = g_overlay->leaseId;
            g_overlay->released = true;
            g_overlay->restState = "cancelled";
            WithdrawOverlay("cancelled");
            g_overlayReason = "Persistent shader rules changed";
        }
        WithdrawDrawPrograms(g_drawEntries.begin(), g_drawEntries.end());
        g_drawScopes.clear();
        g_drawFallback = false;
        for (const auto& rule : next) {
            if (!rule.enabled) continue;
            if (rule.drawFbo) g_drawScopes.push_back(*rule.drawFbo);
            else g_drawFallback = true;
        }
        // Generation-owned edits must take effect even for programs that draw
        // without rebinding. Use the existing draw-scoped path with a fallback
        // for non-FBO rules, including the arrangement restored by Revert.
        const bool forceDraw = g_drawsIntercepted && request.expectedGeneration.has_value() && !clear;
        const bool drawScoped = forceDraw || !g_drawScopes.empty();
        g_rules = std::move(next);
        g_buildsThisGeneration.store(0);
        if (clear || drawScoped) {
            // Avoid retaining obsolete bound variants when switching to the draw path.
            for (auto& item : g_entries) {
                if (const GLuint id = item.second->replacement.exchange(0)) {
                    item.second->state.store(kNoMatch);
                    g_pendingDeletes.push_back({item.first.first, id});
                    ++reaped;
                }
            }
        }
        const auto generation = g_generation.fetch_add(1) + 1;
        g_ownedRuleGeneration = request.ruleEdit == "prepend" ? std::optional<uint64_t>(generation) : std::nullopt;
        g_drawScoped.store(drawScoped);
        g_active.store(!clear);
    }
    gles_agent::Note("live diagnostics: " + (clear ? std::string("rule set cleared, ") : std::string("rule set committed, ")) +
                     std::to_string(reaped) + " replacement(s) withdrawn, generation " + std::to_string(g_generation.load()));
    return {};
}

} // namespace

void Install(const std::string& jobDirectory) {
    if (g_installed) return;
    g_installed = true;
    g_directory = jobDirectory;
#define LIVE_BIND(Var, Real) real_##Var = Real
    LIVE_BIND(UseProgram, _glUseProgram); LIVE_BIND(GetProgramiv, _glGetProgramiv);
    LIVE_BIND(GetAttachedShaders, _glGetAttachedShaders); LIVE_BIND(GetShaderiv, _glGetShaderiv);
    LIVE_BIND(GetShaderSource, _glGetShaderSource); LIVE_BIND(GetShaderInfoLog, _glGetShaderInfoLog);
    LIVE_BIND(CreateProgram, _glCreateProgram); LIVE_BIND(CreateShader, _glCreateShader);
    LIVE_BIND(ShaderSource, _glShaderSource); LIVE_BIND(CompileShader, _glCompileShader);
    LIVE_BIND(AttachShader, _glAttachShader); LIVE_BIND(DetachShader, _glDetachShader);
    LIVE_BIND(DeleteShader, _glDeleteShader); LIVE_BIND(DeleteProgram, _glDeleteProgram);
    LIVE_BIND(BindAttribLocation, _glBindAttribLocation); LIVE_BIND(GetActiveAttrib, _glGetActiveAttrib);
    LIVE_BIND(GetAttribLocation, _glGetAttribLocation); LIVE_BIND(LinkProgram, _glLinkProgram);
    LIVE_BIND(ProgramBinary, _glProgramBinary); LIVE_BIND(ProgramBinaryOES, _glProgramBinaryOES);
    LIVE_BIND(GetProgramInfoLog, _glGetProgramInfoLog); LIVE_BIND(GetActiveUniform, _glGetActiveUniform);
    LIVE_BIND(GetUniformLocation, _glGetUniformLocation); LIVE_BIND(GetUniformfv, _glGetUniformfv);
    LIVE_BIND(GetUniformiv, _glGetUniformiv); LIVE_BIND(GetUniformuiv, _glGetUniformuiv);
    LIVE_BIND(GetError, _glGetError); LIVE_BIND(IsProgram, _glIsProgram);
    LIVE_BIND(GetCurrentContext, _eglGetCurrentContext); LIVE_BIND(DestroyContext, _eglDestroyContext);
    LIVE_BIND(GetActiveUniformBlockiv, _glGetActiveUniformBlockiv);
    LIVE_BIND(GetActiveUniformBlockName, _glGetActiveUniformBlockName);
    LIVE_BIND(GetUniformBlockIndex, _glGetUniformBlockIndex);
    LIVE_BIND(UniformBlockBinding, _glUniformBlockBinding);
    LIVE_BIND(DrawArrays, _glDrawArrays); LIVE_BIND(DrawElements, _glDrawElements);
    LIVE_BIND(DrawRangeElements, _glDrawRangeElements); LIVE_BIND(DrawArraysInstanced, _glDrawArraysInstanced);
    LIVE_BIND(DrawElementsInstanced, _glDrawElementsInstanced);
    LIVE_BIND(DeleteTextures, _glDeleteTextures);
    LIVE_BIND(SwapBuffers, _eglSwapBuffers);
    LIVE_BIND(SwapBuffersWithDamageKHR, _eglSwapBuffersWithDamageKHR);
    LIVE_BIND(SwapBuffersWithDamageEXT, _eglSwapBuffersWithDamageEXT);
#undef LIVE_BIND
    if (!Ready()) {
        gles_agent::Note("live diagnostics disabled: a required GL entry point is missing");
        return;
    }
// The driver pointer is the one to test: the saved pointer starts null by definition.
    unsigned installedUniformHooks = 0;
#define LIVE_SWAP(Name) do { if (_gl##Name) { real_gl##Name = _gl##Name; _gl##Name = Live##Name; ++installedUniformHooks; } } while (0)
    LIVE_SWAP(Uniform1f); LIVE_SWAP(Uniform2f); LIVE_SWAP(Uniform3f); LIVE_SWAP(Uniform4f);
    LIVE_SWAP(Uniform1i); LIVE_SWAP(Uniform2i); LIVE_SWAP(Uniform3i); LIVE_SWAP(Uniform4i);
    LIVE_SWAP(Uniform1ui); LIVE_SWAP(Uniform2ui); LIVE_SWAP(Uniform3ui); LIVE_SWAP(Uniform4ui);
    LIVE_SWAP(Uniform1fv); LIVE_SWAP(Uniform2fv); LIVE_SWAP(Uniform3fv); LIVE_SWAP(Uniform4fv);
    LIVE_SWAP(Uniform1iv); LIVE_SWAP(Uniform2iv); LIVE_SWAP(Uniform3iv); LIVE_SWAP(Uniform4iv);
    LIVE_SWAP(Uniform1uiv); LIVE_SWAP(Uniform2uiv); LIVE_SWAP(Uniform3uiv); LIVE_SWAP(Uniform4uiv);
    LIVE_SWAP(UniformMatrix2fv); LIVE_SWAP(UniformMatrix3fv); LIVE_SWAP(UniformMatrix4fv);
    LIVE_SWAP(UniformMatrix2x3fv); LIVE_SWAP(UniformMatrix2x4fv); LIVE_SWAP(UniformMatrix3x2fv);
    LIVE_SWAP(UniformMatrix3x4fv); LIVE_SWAP(UniformMatrix4x2fv); LIVE_SWAP(UniformMatrix4x3fv);
#undef LIVE_SWAP
    _glUseProgram = LiveUseProgram;
    if (real_DeleteTextures && std::string_view(gles_agent::HookProfileName()) == "full") _glDeleteTextures = LiveDeleteTextures;
    _glUniformBlockBinding = LiveUniformBlockBinding;
    // Draw counts exist only when the profile hooked the draw entry points in the application.
    const auto& config = gles_agent::CurrentConfig();
    g_drawsIntercepted = gles_agent::HookProfileSelects(config, "glDrawElements") &&
                         gles_agent::HookProfileSelects(config, "glDrawArrays");
    if (g_drawsIntercepted) {
        if (real_DrawArrays) _glDrawArrays = LiveDrawArrays;
        if (real_DrawElements) _glDrawElements = LiveDrawElements;
        if (real_DrawRangeElements) _glDrawRangeElements = LiveDrawRangeElements;
        if (real_DrawArraysInstanced) _glDrawArraysInstanced = LiveDrawArraysInstanced;
        if (real_DrawElementsInstanced) _glDrawElementsInstanced = LiveDrawElementsInstanced;
#define GFX_INSTALL_DRAW(name) \
        if (gles_agent::HookProfileSelects(config, #name)) ObservedDraw<decltype(_##name), _##name>::Install();
        GFX_GLES_EXTRA_DRAW_SYMBOLS(GFX_INSTALL_DRAW)
#undef GFX_INSTALL_DRAW
        if (real_SwapBuffers && gles_agent::HookProfileSelects(config, "eglSwapBuffers")) _eglSwapBuffers = LiveSwapBuffers;
        if (real_SwapBuffersWithDamageKHR && gles_agent::HookProfileSelects(config, "eglSwapBuffersWithDamageKHR"))
            _eglSwapBuffersWithDamageKHR = LiveSwapWithDamage<real_SwapBuffersWithDamageKHR>;
        if (real_SwapBuffersWithDamageEXT && gles_agent::HookProfileSelects(config, "eglSwapBuffersWithDamageEXT"))
            _eglSwapBuffersWithDamageEXT = LiveSwapWithDamage<real_SwapBuffersWithDamageEXT>;
        if (gles_agent::HookProfileSelects(config, "glCreateProgram")) _glCreateProgram = LiveCreateProgram;
        if (gles_agent::HookProfileSelects(config, "glDeleteProgram")) _glDeleteProgram = LiveDeleteProgram;
        if (gles_agent::HookProfileSelects(config, "glLinkProgram")) _glLinkProgram = LiveLinkProgram;
        if (real_DestroyContext && gles_agent::HookProfileSelects(config, "eglDestroyContext")) _eglDestroyContext = LiveDestroyContext;
        if (real_ProgramBinary && gles_agent::HookProfileSelects(config, "glProgramBinary")) _glProgramBinary = LiveProgramBinary<real_ProgramBinary>;
        if (real_ProgramBinaryOES && gles_agent::HookProfileSelects(config, "glProgramBinaryOES")) _glProgramBinaryOES = LiveProgramBinary<real_ProgramBinaryOES>;
    }
    g_uniformHooks = installedUniformHooks;
    gles_agent::Note("live diagnostics installed, draw interception " + std::string(g_drawsIntercepted ? "on" : "off") +
                     ", uniform wrappers " + std::to_string(installedUniformHooks));
}

void Poll() {
    if (!g_installed || !Ready()) return;
    if (g_highlightArmed.load() || g_overlayArmed.load()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto now = LiveClock::now();
        ExpireHighlight(now);
        ExpireOverlay(now);
    }
    PublishDensity();
    PublishInspection();
    PublishTextureOverride();
    std::string text;
    {
        std::ifstream input(g_directory + "/" + kControlFile, std::ios::binary | std::ios::ate);
        const auto size = std::streamoff(input.tellg());
        if (size > 0 && size <= std::streamoff(rules::kMaxRequestBytes)) {
            text.resize(size_t(size));
            input.seekg(0);
            input.read(text.data(), std::streamsize(text.size()));
            if (!input) text.clear();
        }
    }
    if (!g_pendingStatus.id.empty() && std::chrono::steady_clock::now() >= g_pendingStatus.due) {
        const auto epoch = g_pendingStatus.action == "list" ? g_sampleEpoch.exchange(0) : 0;
        if (epoch && g_drawsIntercepted) {
            g_inventorySnapshot = SampleInventory(g_pendingStatus, epoch);
            if (g_pendingStatus.frames && !g_inventorySnapshot.completedFrames) {
                g_inventorySnapshot = {};
                WriteStatus(g_pendingStatus.id, "list", "inventory_unavailable", "No successful EGL presentations have been observed");
            } else {
                WriteStatus(g_pendingStatus.id, "list", "", "", 0, nullptr, nullptr, &g_inventorySnapshot);
            }
        } else WriteStatus(g_pendingStatus.id, g_pendingStatus.action, "", "", epoch);
        g_pendingStatus.id.clear();
    }
    if (text.empty()) {
        // Publish one initial record so the host can tell a capable agent from an old one.
        if (g_handledRequest.empty()) {
            g_handledRequest = "-";
            WriteStatus("", "status", "", "");
        }
        return;
    }
    // A request with no usable ID still needs an explicit answer; it is named by its error.
    std::string id;
    if (!rules::Field(text, "request_id", id) || id.empty() || id.size() > 64) id = "-";
    if (id == g_handledRequest) return;
    g_handledRequest = id;
    const auto request = rules::Parse(text, kControlSchema, kProtocolVersion);
    if (g_densityArmed.exchange(false)) std::atomic_store(&g_density, std::shared_ptr<DensitySample>{});
    if (g_inspectionArmed.exchange(false)) std::atomic_store(&g_inspection, std::shared_ptr<InspectionSample>{});
    if (!request.valid) {
        gles_agent::Note("live diagnostics: rejected request " + id + ": " + request.error);
        WriteStatus(id, "", request.errorCode, request.error);
        return;
    }
    if (request.action == "list") {
        if (!request.inventoryCursor.empty()) {
            const auto& cursor = request.inventoryCursor;
            const auto prefix = g_inventorySnapshot.id + ".";
            size_t offset = 0;
            const auto end = cursor.data() + cursor.size();
            if (g_inventorySnapshot.limit && cursor.size() > prefix.size() && cursor.compare(0, prefix.size(), prefix) == 0) {
                const auto parsed = std::from_chars(cursor.data() + prefix.size(), end, offset);
                if (parsed.ec == std::errc{} && parsed.ptr == end && offset && offset < g_inventorySnapshot.rows.size() &&
                    offset % g_inventorySnapshot.limit == 0) {
                    WriteStatus(id, "list", "", "", 0, nullptr, nullptr, &g_inventorySnapshot, offset);
                    return;
                }
            }
            WriteStatus(id, "list", "inventory_cursor_expired", "Start a new live-list query to obtain a current cursor");
            return;
        }
        if (!g_drawsIntercepted && (request.inventoryDrawn || request.inventoryUnlisted || request.inventoryFrames || request.inventoryLimit)) {
            WriteStatus(id, "list", "inventory_unavailable", "Paged draw coverage requires the full hook profile or --draw-counts");
            return;
        }
        if (++g_nextSampleEpoch == 0) ++g_nextSampleEpoch;
        g_sampleEpoch.store(g_nextSampleEpoch);
        g_pendingStatus = {id, "list", std::chrono::steady_clock::now() + kInventorySampleTime,
                           request.inventoryDrawn, request.inventoryUnlisted, request.inventoryFrames, request.inventoryLimit};
        return;
    }
    if (g_pendingStatus.action == "list" && !g_pendingStatus.id.empty()) {
        g_sampleEpoch.store(0);
        g_pendingStatus.id.clear();
    }
    if (request.action == "texture-apply") {
        QueueTextureOverride(request);
        return;
    }
    if (request.action == "texture-clear") {
        ClearTextureOverrides(request);
        return;
    }
    if (request.action == "density") {
        bool textureOverride = false;
        {
            std::lock_guard<std::mutex> lock(g_textureMutex);
            textureOverride = bool(g_activeTextures);
        }
        if (!g_drawsIntercepted) {
            WriteStatus(id, "density", "density_unavailable", "Triangle density requires a session with draw interception");
        } else if (textureOverride) {
            WriteStatus(id, "density", "density_unavailable", "Run live-texture-clear before sampling triangle density");
        } else if (g_active.load()) {
            WriteStatus(id, "density", "density_unavailable", "Clear the live shader rules before sampling triangle density");
        } else {
            auto sample = std::make_shared<DensitySample>();
            sample->id = id;
            sample->target = request.programTarget;
            sample->deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            std::atomic_store(&g_density, sample);
            g_densityArmed.store(true);
        }
        return;
    }
    if (request.action == "inspect") {
        auto sample = std::make_shared<InspectionSample>();
        sample->id = id;
        sample->target = request.programTarget;
        sample->textureSampler = request.textureSampler;
        sample->textureMip = request.textureMip;
        sample->textureLayer = request.textureLayer;
        sample->textureFace = request.textureFace;
        sample->textureFullSize = request.textureFullSize;
        sample->deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        std::atomic_store(&g_inspection, sample);
        g_inspectionArmed.store(true);
        return;
    }
    if (request.action == "program-id-overlay") {
        if (!g_drawsIntercepted || gles_agent::HookProfileName() != "full") {
            WriteStatus(id, "program-id-overlay", "program_id_unavailable", "Temporary Program ID palettes require full draw interception");
            return;
        }
        std::string error;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto now = LiveClock::now();
            ExpireOverlay(now);
            const bool active = g_overlayArmed.load() && g_overlay;
            if (request.expectedLeaseEpoch) {
                // A delayed heartbeat must not recreate a lapsed overlay: the epoch has to match an
                // overlay that is still active, whatever lease now owns it.
                if (!active) error = g_overlay && g_overlay->epoch == *request.expectedLeaseEpoch
                    ? "The Program ID overlay lease is no longer active"
                    : "No Program ID overlay with lease_epoch " + std::to_string(*request.expectedLeaseEpoch) + " is active";
                else if (g_overlay->epoch != *request.expectedLeaseEpoch)
                    error = "The Program ID overlay lease epoch changed to " + std::to_string(g_overlay->epoch);
            }
            // Only the owning host may renew, replace or release an active overlay.
            if (error.empty() && active && g_overlay->leaseId != request.leaseId)
                error = "Another host owns the active Program ID overlay";
            if (error.empty()) {
                if (request.assignments.empty()) {
                    if (active) {
                        g_overlay->lastLeaseId = g_overlay->leaseId;
                        g_overlay->released = true;
                        g_overlay->restState = "released";
                        WithdrawOverlay("released");
                        g_overlayReason = "The owning host released the Program ID overlay";
                        if (g_highlightArmed.load() && g_highlight->insideOverlay)
                            FinishHighlight("cancelled", "The Program ID overlay was released");
                    }
                    // Releasing nothing is still an explicit answer, not an error. A retained record
                    // keeps the reason it already carries, so a reader still learns why it lapsed.
                } else if (active && g_overlay->leaseId == request.leaseId &&
                           g_overlay->assignments.size() == request.assignments.size() &&
                           std::all_of(g_overlay->assignments.begin(), g_overlay->assignments.end(), [&](const auto& current) {
                               return std::any_of(request.assignments.begin(), request.assignments.end(),
                                                  [&](const auto& next) { return next.Key() == current.target.Key(); });
                           })) {
                    // Renewal: identical assignments only extend the deadline. No program is rebuilt,
                    // no counter resets and a pending or active pulse is left alone.
                    g_overlay->deadline = now + std::chrono::milliseconds(request.leaseMs);
                } else {
                    auto overlay = std::make_shared<Overlay>();
                    overlay->leaseId = request.leaseId;
                    overlay->epoch = ++g_overlayEpoch;
                    overlay->deadline = now + std::chrono::milliseconds(request.leaseMs);
                    for (const auto& assignment : request.assignments)
                        overlay->assignments.push_back({assignment, 0, {}, "pending", 0});
                    if (g_overlay) {
                        g_overlay->lastLeaseId = g_overlay->leaseId;
                        g_overlay->released = true;
                        g_overlay->restState = "cancelled";
                        WithdrawOverlay("cancelled");
                    }
                    g_overlay = overlay;
                    g_overlayReason.clear();
                    g_overlayArmed.store(true);
                    if (g_highlightArmed.load() && g_highlight->insideOverlay)
                        FinishHighlight("cancelled", "The Program ID overlay was replaced");
                }
            }
        }
        WriteStatus(id, "program-id-overlay", error.empty() ? "" : "program_id_conflict", error, 0, nullptr, nullptr, nullptr, 0,
                    request.leaseId);
        return;
    }
    if (request.action == "highlight" || request.action == "program-id-flash") {
        if (!g_drawsIntercepted || gles_agent::HookProfileName() != "full") {
            WriteStatus(id, request.action, "highlight_unavailable", "Temporary highlights require full draw interception");
            return;
        }
        std::string error;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            const auto now = LiveClock::now();
            ExpireHighlight(now);
            ExpireOverlay(now);
            if (g_highlightArmed.load()) error = "Another highlight is pending or active";
            else if (request.flash && ((!request.leaseId.empty() && !g_overlayArmed.load()) ||
                         (g_overlayArmed.load() && g_overlay->leaseId != request.leaseId)))
                error = "Flashing an assigned program requires its active Program ID lease";
            else {
                g_highlight = std::make_shared<Highlight>();
                g_highlight->id = id;
                g_highlight->target = request.programTarget;
                g_highlight->flashes = request.flash;
                g_highlight->mode = request.flash ? "flash" : "continuous";
                g_highlight->insideOverlay = request.flash && g_overlayArmed.load();
                if (request.flash) {
                    // A flash alternates with one solid orange highlight, distinct from the default
                    // Locate color and from every palette slot.
                    g_highlight->target.view = "solid";
                    g_highlight->target.color = rules::kFlashColor;
                }
                g_highlight->armingDeadline = now + std::chrono::milliseconds(rules::kHighlightArmingMs);
                g_highlightArmed.store(true);
            }
        }
        const bool busy = error == "Another highlight is pending or active";
        const bool conflict = !error.empty() && !busy;
        WriteStatus(id, request.action, busy ? "highlight_busy" : conflict ? "program_id_conflict" : "", error, 0, nullptr, nullptr,
                    nullptr, 0, request.leaseId);
        return;
    }
    if (request.action == "apply" || request.action == "clear") {
        if (!g_drawsIntercepted && std::any_of(request.rules.begin(), request.rules.end(), [](const auto& rule) {
            return rule.enabled && rule.drawFbo.has_value();
        })) {
            WriteStatus(id, "apply", "draw_scope_unavailable", "Framebuffer-scoped rules require the full hook profile or --draw-counts");
            return;
        }
        const auto error = ApplyRequest(request);
        if (!error.empty()) {
            WriteStatus(id, request.action, "rule_conflict", error);
            return;
        }
        if (request.expectedGeneration) {
            // Conditional callers get the committed generation immediately and
            // can poll draw evidence separately; an overwritten reply must not
            // accidentally acknowledge a later generation.
            WriteStatus(id, request.action, "", "");
            return;
        }
        // The answer waits for the frames that follow: the next binds build (or withdraw) the
        // replacements, and the status should already show them.
        g_pendingStatus = {id, request.action, std::chrono::steady_clock::now() + std::chrono::milliseconds(request.clear ? 600 : 2500)};
        return;
    }
    WriteStatus(id, request.action, "", "");
}

void Shutdown() {
    if (!g_installed) return;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        FinishHighlight("cancelled", "Session stopped");
        if (g_overlay) {
            g_overlay->released = true;
            g_overlay->restState = "cancelled";
            WithdrawOverlay("cancelled");
            g_overlayReason = "Session stopped";
        }
        g_ownedRuleGeneration.reset();
        g_rules.clear();
        g_active.store(false);
        g_drawScoped.store(false);
        g_generation.fetch_add(1);
    }
    // Replacement programs die with the application's contexts when it exits; a render thread that
    // is still bound to one keeps it alive until then. The session's own files are removed here, and
    // the host removes the whole job directory when the session ends.
    unlink((g_directory + "/" + kControlFile).c_str());
    unlink((g_directory + "/" + kStatusFile).c_str());
    unlink((g_directory + "/" + kStatusFile + ".partial").c_str());
    unlink((g_directory + "/" + kDensityFile).c_str());
    unlink((g_directory + "/" + kDensityFile + ".partial").c_str());
    for (const auto* file : {kVertexFile, kFragmentFile}) {
        const auto path = g_directory + "/" + file;
        unlink(path.c_str());
        unlink((path + ".partial").c_str());
    }
}

} // namespace gfx::gles_live
