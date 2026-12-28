#pragma once
// Pure, device-free selection of base-pass scene candidates for the temporary Program ID palette.
//
// Program ID colors an identity at draw time. Without a render-side scope the same identity is
// colored on every framebuffer it draws into, so a program used by both the base-pass scene and a
// HUD or post-process pass would light up the HUD too, and a HUD-only program would be attributed
// to the scene. This header turns the agent's own observed draw-target evidence into a bounded,
// verifiable scope: a candidate is admitted only when it was actually observed drawing into the
// chosen target, and its assignment is scoped to that target so its other passes keep their
// original shaders.
//
// Nothing here decides which framebuffer is the base pass. GLES cannot distinguish scene geometry
// from HUD by program identity, framebuffer number, draw size or depth state alone (see openspec
// add-gles-live-scene-triangle-density), so the scope is an explicit, user-verified assertion and
// the observed state is only reported to help verify it. No per-session framebuffer name is ever
// hardcoded: measured sessions of the same game used different names (52 and 54), so the scope must
// come from observed evidence in the current snapshot.
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace gfx {

// One draw framebuffer an identity was observed drawing into during a snapshot sample interval.
// Framebuffer names are context-local and session-local, so the context is part of the target's
// identity: the same number in another context is a different target.
struct GlesLiveDrawTarget {
    std::string context;         // hexadecimal EGL context name the row's identity belongs to
    uint32_t framebuffer = 0;
    uint64_t draws = 0;
    uint32_t sampleCount = 0;
    uint64_t lastDrawFrame = 0;
    // Draw-time state observed on this target. Evidence for a human, never a scene decision:
    // a depth-only prepass shows no color writes, a composite or HUD pass shows no depth writes.
    // The agent probes state for a bounded prefix of draws, so these are counts over `probedDraws`
    // and not a whole-frame census.
    uint64_t colorDraws = 0, depthTestDraws = 0, depthWriteDraws = 0, geometryDraws = 0, probedDraws = 0;
    bool viewportSeen = false;
    int viewport[4] = {0, 0, 0, 0};

    bool SameTarget(const std::string& otherContext, uint32_t otherFramebuffer) const {
        return framebuffer == otherFramebuffer && context == otherContext;
    }
    // Draws with color writes, depth test and depth writes all enabled: the state a depth-tested,
    // depth-writing color geometry pass uses. Still not proof of a base pass.
    bool ObservedGeometry() const { return geometryDraws > 0; }
    // True when the state counts can be read as a fraction of a known probed denominator.
    bool StateProbed() const { return probedDraws > 0; }
};

// The observed targets of one inventory row. An empty result means no target was observed for
// that row in the snapshot interval, which is not the same as "draws only into framebuffer 0".
// An agent that does not advertise draw-target evidence publishes no `draw_targets` at all, and
// every row then yields an empty list, so no scope can be verified from it.
inline std::vector<GlesLiveDrawTarget> GlesLiveRowDrawTargets(const nlohmann::json& row) {
    std::vector<GlesLiveDrawTarget> targets;
    const auto it = row.find("draw_targets");
    if (it == row.end() || !it->is_array()) return targets;
    for (const auto& item : *it) {
        if (!item.is_object() || !item.contains("framebuffer")) continue;
        const auto& framebuffer = item["framebuffer"];
        // Accept any non-negative integer: a hand-written or re-serialized record may carry a
        // signed integer literal for the same framebuffer name.
        if (!framebuffer.is_number_integer() || framebuffer.is_number_float() || framebuffer.get<int64_t>() < 0 ||
            framebuffer.get<uint64_t>() > UINT32_MAX) continue;
        GlesLiveDrawTarget target;
        target.context = item.value("context", row.value("context", std::string{}));
        target.framebuffer = framebuffer.get<uint32_t>();
        target.draws = item.value("draws", uint64_t{0});
        target.sampleCount = item.value("sample_count", uint32_t{0});
        target.lastDrawFrame = item.value("last_draw_frame", uint64_t{0});
        target.colorDraws = item.value("color_draws", uint64_t{0});
        target.depthTestDraws = item.value("depth_test_draws", uint64_t{0});
        target.depthWriteDraws = item.value("depth_write_draws", uint64_t{0});
        target.geometryDraws = item.value("geometry_draws", uint64_t{0});
        target.probedDraws = item.value("probed_draws", uint64_t{0});
        if (const auto viewport = item.find("viewport"); viewport != item.end() && viewport->is_array() && viewport->size() == 4) {
            for (size_t i = 0; i < 4; ++i) target.viewport[i] = (*viewport)[i].get<int>();
            target.viewportSeen = true;
        }
        // Only a target that was actually observed drawing in this interval counts as evidence.
        if (!target.sampleCount) continue;
        targets.push_back(target);
    }
    return targets;
}

// One distinct observed target across a snapshot, offered as a verifiable scope choice.
struct GlesLiveObservedTarget {
    std::string context;
    uint32_t framebuffer = 0;
    uint64_t draws = 0;
    uint32_t programs = 0;
    uint64_t lastDrawFrame = 0;
    // Rows observed with depth-tested, depth-writing color draws on this target.
    uint32_t geometryPrograms = 0;
    // Largest viewport observed on this target, used only to describe it. A narrow or atlas
    // viewport is not a full-frame base pass.
    int maxViewport[2] = {0, 0};

    bool SameTarget(const std::string& otherContext, uint32_t otherFramebuffer) const {
        return framebuffer == otherFramebuffer && context == otherContext;
    }
    bool IsDefaultFramebuffer() const { return framebuffer == 0; }
};

// The bounded union of observed targets, ordered by context then framebuffer so the list cannot
// reshuffle between refreshes.
inline std::vector<GlesLiveObservedTarget> GlesLiveObservedDrawTargets(const nlohmann::json& rows) {
    std::vector<GlesLiveObservedTarget> observed;
    if (!rows.is_array()) return observed;
    for (const auto& row : rows) {
        for (const auto& target : GlesLiveRowDrawTargets(row)) {
            const auto found = std::find_if(observed.begin(), observed.end(), [&](const GlesLiveObservedTarget& candidate) {
                return candidate.SameTarget(target.context, target.framebuffer);
            });
            if (found == observed.end()) {
                observed.push_back({target.context, target.framebuffer, target.draws, 1, target.lastDrawFrame,
                                    target.ObservedGeometry() ? 1u : 0u, {target.viewport[2], target.viewport[3]}});
            } else {
                found->draws += target.draws;
                ++found->programs;
                found->lastDrawFrame = std::max(found->lastDrawFrame, target.lastDrawFrame);
                found->geometryPrograms += target.ObservedGeometry() ? 1u : 0u;
                found->maxViewport[0] = std::max(found->maxViewport[0], target.viewport[2]);
                found->maxViewport[1] = std::max(found->maxViewport[1], target.viewport[3]);
            }
        }
    }
    std::sort(observed.begin(), observed.end(), [](const GlesLiveObservedTarget& a, const GlesLiveObservedTarget& b) {
        if (a.context != b.context) return a.context < b.context;
        return a.framebuffer < b.framebuffer;
    });
    return observed;
}

// One admitted base-pass candidate, already ranked.
struct GlesLiveSceneCandidate {
    std::string identity;
    uint64_t scopeDraws = 0;   // draws this identity made into the verified scope target
    uint64_t scopeSamples = 0; // draws into the scope target inside the snapshot interval
    uint64_t scopeGeometryDraws = 0;
    uint64_t otherDraws = 0;   // observed draws on targets outside the scope, left uncolored
    uint64_t lastDrawFrame = 0, draws = 0;
};

// The agent's palette size: at most this many programs can be colored at once. The value is
// checked against the agent's own constant in the contract tests.
inline constexpr size_t kGlesLivePaletteSlots = 32;

// One colored program in a batch.
struct GlesLiveSceneSlot {
    std::string identity;
    unsigned slot = 0; // one-based palette slot
};

// True when the row was observed drawing into `scope` during the snapshot interval.
inline bool GlesLiveDrawsIntoScope(const nlohmann::json& row, const std::string& context, uint32_t scope,
                                   GlesLiveDrawTarget* into = nullptr) {
    for (const auto& target : GlesLiveRowDrawTargets(row)) {
        if (!target.SameTarget(context, scope)) continue;
        if (into) *into = target;
        return true;
    }
    return false;
}

// Ranks the rows that may be colored for one verified scene target.
//
// A row is admitted only when it is eligible (resolved identity, not retired), still recent in the
// snapshot, and its own observed evidence shows it drew into `scope` in `context`. A HUD-only
// program that never drew into the base-pass target is therefore never admitted, and an admitted
// program that also draws elsewhere is colored only on `scope`, so its other passes keep their
// original shaders. A row with no observed target evidence is never admitted: without evidence the
// scope cannot be verified, and coloring it would attribute an unverified program to the scene.
//
// Ranking puts programs whose observed draws on the scope target are depth-tested, depth-writing
// color geometry first, then the scope's own draw evidence. It does not rank by a program's total
// draw count: a post-process or HUD program can out-draw scene geometry while belonging to no base
// pass. Ties resolve by identity, and nothing depends on what the user has selected, so the same
// snapshot always yields the same order and the same colors.
inline std::vector<GlesLiveSceneCandidate> GlesLiveSceneCandidates(const nlohmann::json& rows, const std::string& context,
                                                                  uint32_t scope, uint64_t frame, uint64_t recentFrames = 120) {
    std::vector<GlesLiveSceneCandidate> candidates;
    if (!rows.is_array()) return candidates;
    for (const auto& row : rows) {
        if (!row.value("identity_resolved", false) || row.value("retired", false)) continue;
        const auto identity = row.value("identity", "");
        if (identity.empty()) continue;
        const auto lastFrame = row.value("last_draw_frame", uint64_t{0});
        if (!frame || !lastFrame || lastFrame > frame || frame - lastFrame >= recentFrames) continue;
        GlesLiveDrawTarget into;
        if (!GlesLiveDrawsIntoScope(row, context, scope, &into)) continue;
        GlesLiveSceneCandidate candidate;
        candidate.identity = identity;
        candidate.scopeDraws = into.draws;
        candidate.scopeSamples = into.sampleCount;
        candidate.scopeGeometryDraws = into.geometryDraws;
        candidate.lastDrawFrame = lastFrame;
        candidate.draws = row.value("draws", uint64_t{0});
        for (const auto& target : GlesLiveRowDrawTargets(row))
            if (!target.SameTarget(context, scope)) candidate.otherDraws += target.draws;
        candidates.push_back(std::move(candidate));
    }
    std::sort(candidates.begin(), candidates.end(), [](const GlesLiveSceneCandidate& a, const GlesLiveSceneCandidate& b) {
        const bool ageometry = a.scopeGeometryDraws > 0, bgeometry = b.scopeGeometryDraws > 0;
        if (ageometry != bgeometry) return ageometry;
        if (a.scopeGeometryDraws != b.scopeGeometryDraws) return a.scopeGeometryDraws > b.scopeGeometryDraws;
        if (a.scopeSamples != b.scopeSamples) return a.scopeSamples > b.scopeSamples;
        if (a.scopeDraws != b.scopeDraws) return a.scopeDraws > b.scopeDraws;
        if (a.lastDrawFrame != b.lastDrawFrame) return a.lastDrawFrame > b.lastDrawFrame;
        return a.identity < b.identity;
    });
    return candidates;
}

// The slot a program prefers, from its identity alone. The same program therefore keeps the same
// color across batches and sessions, as long as nothing else on its batch took the slot first.
inline unsigned GlesLivePreferredSlot(const std::string& identity) {
    uint32_t hash = 2166136261u;
    for (const unsigned char c : identity) {
        hash ^= c;
        hash *= 16777619u;
    }
    return unsigned(hash % kGlesLivePaletteSlots) + 1;
}

// One page of a ranked list, at most `pageSize` programs. Each program takes its preferred slot
// unless another program on the same page already holds it, in which case the next free slot is
// used, so a page never has two programs in one color.
inline std::vector<GlesLiveSceneSlot> GlesLiveSceneBatch(const std::vector<GlesLiveSceneCandidate>& ranked, size_t page,
                                                        size_t pageSize = kGlesLivePaletteSlots) {
    std::vector<GlesLiveSceneSlot> batch;
    if (!pageSize || pageSize > kGlesLivePaletteSlots) pageSize = kGlesLivePaletteSlots;
    const size_t begin = page * pageSize;
    std::array<bool, kGlesLivePaletteSlots> used{};
    for (size_t i = begin; i < ranked.size() && i < begin + pageSize; ++i) {
        unsigned slot = GlesLivePreferredSlot(ranked[i].identity);
        while (used[slot - 1]) slot = slot % unsigned(kGlesLivePaletteSlots) + 1;
        used[slot - 1] = true;
        batch.push_back({ranked[i].identity, slot});
    }
    return batch;
}

inline size_t GlesLiveScenePageCount(size_t candidates, size_t pageSize = kGlesLivePaletteSlots) {
    if (!pageSize || pageSize > kGlesLivePaletteSlots) pageSize = kGlesLivePaletteSlots;
    return candidates ? (candidates + pageSize - 1) / pageSize : 0;
}

} // namespace gfx
