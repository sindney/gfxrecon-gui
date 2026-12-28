// Device-free contracts for base-pass Program ID scoping: the pure scope selection and the agent's
// own request parser. Nothing here touches a device, a session or an agent binary.
//
// The properties under test are the ones a wrong implementation would break silently:
//  * a HUD-only program is never admitted to a base-pass batch,
//  * a program that draws into both the base pass and a HUD/composite pass is admitted but only
//    scoped to the base-pass target, so its other passes keep their original shaders,
//  * framebuffer names are context-local, so the same name in another context is a different target,
//  * ranking does not fall back to total draw count, which a post-process program can dominate,
//  * a snapshot without observed target evidence yields no candidate and no scope at all.
#include "capture/gles_live_scene_scope.h"
#include "../../thirdparty/apitrace-android/tools/gles_live_rules.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {
int g_failures = 0;
void Check(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "gles live scene scope contract failed: %s\n", what);
    ++g_failures;
}
using namespace gfx;
using Json = nlohmann::json;

// Real session-local shapes: the context is a 16-hex EGL name and the digest is a 16-hex fragment
// source digest. Both are required by the agent's own identity parser. Digests are stable across
// sessions while program numbers, contexts and framebuffer names are not.
constexpr const char* kContextA = "b400007784be7670";
constexpr const char* kContextB = "00000000c0ffee00";
// Known Farmland anchors from the recorded handovers: gun body, a world/weapon material, the
// composite program, and the hand. Their program numbers differ between sessions.
constexpr const char* kGunDigest = "90e2b6fa3cb3e8cc";
constexpr const char* kWorldDigest = "955b1649bb1241c6";
constexpr const char* kCompositeDigest = "01d89bffdfd49a87";
constexpr const char* kHandDigest = "f84981f7d85a965b";
constexpr uint64_t kFrame = 900;

// One observed draw target, in the agent's own row shape.
Json Target(const char* context, uint32_t framebuffer, uint64_t draws, uint32_t samples,
            uint64_t colorDraws, uint64_t depthTestDraws, uint64_t depthWriteDraws, uint64_t geometryDraws,
            int vw = 1564, int vh = 724, uint64_t probedDraws = 0) {
    if (!probedDraws) probedDraws = std::max({colorDraws, depthTestDraws, depthWriteDraws, uint64_t(samples)});
    return Json{{"context", context}, {"framebuffer", framebuffer}, {"draws", draws}, {"sample_count", samples},
        {"last_draw_frame", kFrame}, {"color_draws", colorDraws}, {"depth_test_draws", depthTestDraws},
        {"depth_write_draws", depthWriteDraws}, {"geometry_draws", geometryDraws}, {"probed_draws", probedDraws},
        {"viewport", {0, 0, vw, vh}}};
}
Json Row(const char* identity, const char* context, uint64_t draws, uint64_t lastFrame, Json targets,
         bool resolved = true, bool retired = false) {
    return Json{{"identity", identity}, {"context", context}, {"draws", draws}, {"last_draw_frame", lastFrame},
        {"identity_resolved", resolved}, {"retired", retired}, {"draw_targets", std::move(targets)}};
}

// A base-pass scene target: color writes with depth test and depth writes enabled.
Json SceneTarget(const char* context = kContextA, uint64_t draws = 40, uint32_t samples = 40) {
    return Target(context, 52, draws, samples, draws, draws, draws, draws);
}
// A composite/HUD target on the default framebuffer: color writes, no depth writes.
Json HudTarget(const char* context = kContextA, uint64_t draws = 6, uint32_t samples = 6) {
    return Target(context, 0, draws, samples, draws, 0, 0, 0, 2344, 1080);
}
// A depth-only prepass: no color writes.
Json DepthOnlyTarget(const char* context = kContextA, uint64_t draws = 5, uint32_t samples = 5) {
    return Target(context, 52, draws, samples, 0, draws, draws, 0);
}

bool Has(const std::vector<GlesLiveSceneCandidate>& candidates, const std::string& identity) {
    for (const auto& candidate : candidates)
        if (candidate.identity == identity) return true;
    return false;
}
const GlesLiveSceneCandidate* Find(const std::vector<GlesLiveSceneCandidate>& candidates, const std::string& identity) {
    for (const auto& candidate : candidates)
        if (candidate.identity == identity) return &candidate;
    return nullptr;
}

void HudOnlyProgramIsNeverAdmitted() {
    // A HUD-only program that never drew into the base-pass target must not be colored as scene.
    const Json rows = Json::array({Row("ctxA:900:aaaa", kContextA, 500, kFrame, Json::array({HudTarget(kContextA, 500, 500)})),
                                    Row((std::string(kContextA) + ":671:" + kGunDigest).c_str(), kContextA, 40, kFrame, Json::array({SceneTarget()}))});
    const auto candidates = GlesLiveSceneCandidates(rows, kContextA, 52, kFrame);
    Check(candidates.size() == 1 && candidates[0].identity == std::string(kContextA) + ":671:" + kGunDigest,
          "a HUD-only program is never admitted to a base-pass batch");
    Check(!Has(candidates, "ctxA:900:aaaa"), "the composite/HUD program's identity is absent from the batch");

    // A depth-only prepass program on the same framebuffer is admitted to the target, but it is
    // not ranked as scene geometry: it never wrote color.
    const Json mixed = Json::array({Row("ctxA:942:depth", kContextA, 35, kFrame, Json::array({DepthOnlyTarget()})),
                                    Row((std::string(kContextA) + ":671:" + kGunDigest).c_str(), kContextA, 40, kFrame, Json::array({SceneTarget()}))});
    const auto ranked = GlesLiveSceneCandidates(mixed, kContextA, 52, kFrame);
    Check(ranked.size() == 2, "both programs drew into the base-pass target and are in scope");
    Check(ranked[0].identity == std::string(kContextA) + ":671:" + kGunDigest && ranked[0].scopeGeometryDraws > 0,
          "a depth-tested, depth-writing color pass ranks above a depth-only prepass");
    Check(ranked[1].scopeGeometryDraws == 0, "the depth-only prepass reports no color geometry evidence");
}

void SharedProgramIsScopedNotWidened() {
    // One identity draws the base pass and the HUD/composite pass. It is admitted, and its
    // out-of-scope draws are reported so the exclusion stays visible.
    const std::string gun = std::string(kContextA) + ":671:" + kGunDigest;
    const Json rows = Json::array({Row(gun.c_str(), kContextA, 46, kFrame, Json::array({SceneTarget(), HudTarget()}))});
    const auto candidates = GlesLiveSceneCandidates(rows, kContextA, 52, kFrame);
    Check(candidates.size() == 1, "a program shared with the HUD pass is still admitted on the scene target");
    const auto* candidate = Find(candidates, gun);
    Check(candidate && candidate->scopeDraws == 40 && candidate->otherDraws == 6,
          "the scope reports its own draws and leaves the HUD draws uncolored");
}

void ScopeIsKeyedByContextAndFramebuffer() {
    // Framebuffer names are context-local: the same number in another context is a different target.
    const Json rows = Json::array({Row("ctxB:17:bbbb", kContextB, 30, kFrame, Json::array({SceneTarget(kContextB)})),
                                    Row((std::string(kContextA) + ":671:" + kGunDigest).c_str(), kContextA, 40, kFrame, Json::array({SceneTarget(kContextA)}))});
    const auto forA = GlesLiveSceneCandidates(rows, kContextA, 52, kFrame);
    Check(forA.size() == 1 && forA[0].identity == std::string(kContextA) + ":671:" + kGunDigest,
          "a framebuffer name in another context is not the same target");
    const auto forB = GlesLiveSceneCandidates(rows, kContextB, 52, kFrame);
    Check(forB.size() == 1 && forB[0].identity == "ctxB:17:bbbb", "the other context's target selects only its own rows");
    Check(!GlesLiveDrawsIntoScope(rows[0], kContextA, 52), "a row from another context does not match this scope");
    Check(GlesLiveDrawsIntoScope(rows[1], kContextA, 52), "a row from this context matches this scope");

    // The observed list keeps both contexts separate rather than merging equal framebuffer names.
    const auto observed = GlesLiveObservedDrawTargets(rows);
    Check(observed.size() == 2, "equal framebuffer names in two contexts stay two observed targets");
    Check(observed.size() == 2 && observed[0].context == kContextB && observed[0].framebuffer == 52 &&
          observed[1].context == kContextA && observed[1].framebuffer == 52,
          "each observed target keeps its own context and framebuffer, ordered by context then name");
    Check(observed.size() == 2 && !observed[0].SameTarget(observed[1].context, observed[1].framebuffer),
          "an observed target never matches another context's framebuffer name");
}

void DefaultFramebufferIsNeverAnAutomaticScene() {
    const std::string composite = std::string(kContextA) + ":604:" + kCompositeDigest;
    const std::string gun = std::string(kContextA) + ":671:" + kGunDigest;
    const Json rows = Json::array({Row(composite.c_str(), kContextA, 3, kFrame, Json::array({HudTarget()})),
                                    Row(gun.c_str(), kContextA, 40, kFrame, Json::array({SceneTarget()}))});
    const auto observed = GlesLiveObservedDrawTargets(rows);
    Check(observed.size() == 2, "both the scene target and the default framebuffer are observed");
    const auto defaultTarget = std::find_if(observed.begin(), observed.end(), [](const GlesLiveObservedTarget& target) {
        return target.IsDefaultFramebuffer();
    });
    Check(defaultTarget != observed.end(), "the default framebuffer is offered as an explicit choice");
    Check(defaultTarget != observed.end() && defaultTarget->geometryPrograms == 0,
          "the composite/HUD target reports no depth-tested geometry evidence");
    // Choosing it yields only the programs that actually drew into it, never the scene programs.
    const auto onDefault = GlesLiveSceneCandidates(rows, kContextA, 0, kFrame);
    Check(onDefault.size() == 1 && onDefault[0].identity == composite,
          "scoping to framebuffer 0 admits only the programs that drew into it");
}

void RankingIgnoresTotalDrawCount() {
    const std::string gun = std::string(kContextA) + ":671:" + kGunDigest;
    // A post-process program on its own target out-draws the scene geometry. Ranking must not use
    // the program's total draws, or it would promote an out-of-scope program.
    const Json rows = Json::array({
        Row("ctxA:100:post", kContextA, 9000, kFrame, Json::array({Target(kContextA, 24, 9000, 9000, 9000, 0, 0, 0, 64, 64)})),
        Row(gun.c_str(), kContextA, 40, kFrame, Json::array({SceneTarget()}))});
    const auto candidates = GlesLiveSceneCandidates(rows, kContextA, 52, kFrame);
    Check(candidates.size() == 1 && candidates[0].identity == gun,
          "a high-draw-count program on another target is not admitted to the scene batch");

    // Within the scope, depth-tested color geometry ranks above a color-only pass even with fewer
    // draws, and the selected program still leads.
    const Json inScope = Json::array({
        Row("ctxA:200:flat", kContextA, 800, kFrame, Json::array({Target(kContextA, 52, 800, 800, 800, 0, 0, 0)})),
        Row(gun.c_str(), kContextA, 40, kFrame, Json::array({SceneTarget()})),
        Row("ctxA:300:late", kContextA, 10, kFrame, Json::array({SceneTarget(kContextA, 10, 10)}))});
    const auto ranked = GlesLiveSceneCandidates(inScope, kContextA, 52, kFrame);
    Check(ranked.size() == 3, "every program observed on the scope target is in scope");
    Check(ranked[0].identity == gun, "depth-tested geometry outranks a higher-draw color-only pass");
    // The order never depends on what the user has selected.

    // The recorded hand and world anchors are ordinary scene-target candidates on this target.
    const Json anchors = Json::array({
        Row((std::string(kContextA) + ":17:" + kHandDigest).c_str(), kContextA, 20, kFrame, Json::array({SceneTarget(kContextA, 20, 20)})),
        Row((std::string(kContextA) + ":2950:" + kWorldDigest).c_str(), kContextA, 30, kFrame, Json::array({SceneTarget(kContextA, 30, 30)}))});
    const auto anchorBatch = GlesLiveSceneCandidates(anchors, kContextA, 52, kFrame);
    Check(anchorBatch.size() == 2, "the known hand and world programs are in scope on the scene target");
}

void NoEvidenceYieldsNoScope() {
    // An agent without draw-target evidence publishes no `draw_targets`. Without evidence no scope
    // can be verified, so nothing may be admitted.
    const Json rows = Json::array({Json{{"identity", std::string(kContextA) + ":671:" + kGunDigest}, {"context", kContextA}, {"draws", 40},
        {"last_draw_frame", kFrame}, {"identity_resolved", true}, {"retired", false}}});
    Check(GlesLiveRowDrawTargets(rows[0]).empty(), "a row without draw_targets reports no observed target");
    Check(GlesLiveObservedDrawTargets(rows).empty(), "a snapshot without evidence offers no scope target");
    Check(GlesLiveSceneCandidates(rows, kContextA, 52, kFrame).empty(),
          "a snapshot without evidence admits no candidate");

    // A target observed with zero sampled draws is not evidence either.
    const Json stale = Json::array({Row((std::string(kContextA) + ":671:" + kGunDigest).c_str(), kContextA, 40, kFrame,
        Json::array({Target(kContextA, 52, 40, 0, 40, 40, 40, 40)}))});
    Check(GlesLiveRowDrawTargets(stale[0]).empty(), "a target with no sampled draws is not evidence");
    Check(GlesLiveSceneCandidates(stale, kContextA, 52, kFrame).empty(),
          "an unsampled target admits no candidate");

    // Eligibility and recency still gate a row that does have evidence.
    const Json gated = Json::array({
        Row("ctxA:1:unres", kContextA, 40, kFrame, Json::array({SceneTarget()}), false, false),
        Row("ctxA:2:retired", kContextA, 40, kFrame, Json::array({SceneTarget()}), true, true),
        Row("ctxA:3:old", kContextA, 40, kFrame - 500, Json::array({SceneTarget()})),
        Row("ctxA:4:fresh", kContextA, 40, kFrame, Json::array({SceneTarget()}))});
    const auto candidates = GlesLiveSceneCandidates(gated, kContextA, 52, kFrame);
    Check(candidates.size() == 1 && candidates[0].identity == "ctxA:4:fresh",
          "unresolved, retired and stale rows are never admitted");
}

void BatchPagesAndColorsAreDeterministic() {
    std::vector<Json> rows;
    for (int i = 0; i < 40; ++i)
        rows.push_back(Row(("ctxA:" + std::to_string(100 + i) + ":aaaa").c_str(), kContextA, 40, kFrame,
            Json::array({SceneTarget()})));
    Json array = Json::array();
    for (auto& row : rows) array.push_back(std::move(row));
    const auto ranked = GlesLiveSceneCandidates(array, kContextA, 52, kFrame);
    Check(ranked.size() == 40, "every program observed on the scope target is ranked");
    Check(GlesLiveScenePageCount(ranked.size()) == 2, "40 programs need two pages of 32");
    Check(GlesLiveScenePageCount(32) == 1 && GlesLiveScenePageCount(0) == 0 && GlesLiveScenePageCount(33) == 2,
          "the page count rounds up and is zero for an empty set");

    const auto first = GlesLiveSceneBatch(ranked, 0);
    const auto second = GlesLiveSceneBatch(ranked, 1);
    Check(first.size() == 32 && second.size() == 8, "the pages cover every ranked program exactly once");
    std::vector<std::string> seen;
    for (const auto& item : first) seen.push_back(item.identity);
    for (const auto& item : second) seen.push_back(item.identity);
    Check(seen.size() == ranked.size(), "the pages together hold every ranked program");
    bool unique = true;
    for (size_t i = 0; i < seen.size(); ++i)
        for (size_t j = i + 1; j < seen.size(); ++j)
            if (seen[i] == seen[j]) unique = false;
    Check(unique, "no program appears on two pages");
    Check(GlesLiveSceneBatch(ranked, 2).empty(), "a page past the end is empty");

    // A slot is never shared inside one page, and the page size is the agent's own palette size.
    auto slotsOf = [](const std::vector<GlesLiveSceneSlot>& batch) {
        std::vector<unsigned> slots;
        for (const auto& item : batch) slots.push_back(item.slot);
        return slots;
    };
    auto allUnique = [](const std::vector<unsigned>& slots) {
        for (size_t i = 0; i < slots.size(); ++i)
            for (size_t j = i + 1; j < slots.size(); ++j)
                if (slots[i] == slots[j]) return false;
        return true;
    };
    const auto firstSlots = slotsOf(first), secondSlots = slotsOf(second);
    Check(allUnique(firstSlots) && allUnique(secondSlots), "no page colors two programs alike");
    bool inRange = true;
    for (const auto slot : firstSlots) if (slot < 1 || slot > kGlesLivePaletteSlots) inRange = false;
    for (const auto slot : secondSlots) if (slot < 1 || slot > kGlesLivePaletteSlots) inRange = false;
    Check(inRange, "every slot is inside the agent's palette");
    Check(kGlesLivePaletteSlots == gles_live::rules::kProgramIdColors,
          "the page size is the agent's own palette size");

    // The same snapshot gives the same colors.
    const auto again = GlesLiveSceneBatch(GlesLiveSceneCandidates(array, kContextA, 52, kFrame), 0);
    bool stable = again.size() == first.size();
    for (size_t i = 0; stable && i < first.size(); ++i)
        stable = again[i].identity == first[i].identity && again[i].slot == first[i].slot;
    Check(stable, "an unchanged snapshot produces the same page with the same colors");

    // A program takes its preferred slot unless another program on the same page holds it.
    for (const auto& item : second) {
        if (item.slot == GlesLivePreferredSlot(item.identity)) continue;
        const auto wanted = GlesLivePreferredSlot(item.identity);
        bool held = false;
        for (const auto& other : second) if (other.slot == wanted) held = true;
        Check(held, "a moved color only gives way to another program on its own page");
    }
    Check(GlesLivePreferredSlot("ctxA:100:aaaa") == GlesLivePreferredSlot("ctxA:100:aaaa"),
          "a program's preferred color depends only on its identity");

    // A smaller page is allowed; a page never exceeds the palette.
    const auto small = GlesLiveSceneBatch(ranked, 0, 4);
    Check(small.size() == 4 && allUnique(slotsOf(small)), "a smaller page is honored and still unique");
    Check(GlesLiveSceneBatch(ranked, 0, 64).size() == 32, "a page can never exceed the palette size");
}

void BoundedStateProbeKeepsItsDenominator() {
    // The agent probes draw-time state for a bounded prefix of a target's draws, so the state
    // counts carry a probed denominator. A busy target must still be observed and admitted; only
    // its state counts are bounded.
    const std::string busy = std::string(kContextA) + ":671:" + kGunDigest;
    const Json rows = Json::array({Row(busy.c_str(), kContextA, 5000, kFrame,
        Json::array({Target(kContextA, 52, 5000, 5000, 64, 64, 64, 64, 1564, 724, 64)}))});
    const auto targets = GlesLiveRowDrawTargets(rows[0]);
    Check(targets.size() == 1, "a busy target is still observed");
    Check(targets.size() == 1 && targets[0].StateProbed() && targets[0].probedDraws == 64,
          "the state counts carry their bounded probed denominator");
    Check(targets.size() == 1 && targets[0].draws == 5000 && targets[0].sampleCount == 5000,
          "draw and sample counts are not truncated by the state probe budget");
    const auto candidates = GlesLiveSceneCandidates(rows, kContextA, 52, kFrame);
    Check(candidates.size() == 1 && candidates[0].identity == busy, "a busy target is still admitted");

    // A target whose state was never probed reports no geometry evidence rather than a false zero
    // census: it is still an observed target and still in scope.
    const Json unprobed = Json::array({Row(busy.c_str(), kContextA, 10, kFrame,
        Json::array({Json{{"context", kContextA}, {"framebuffer", 52}, {"draws", 10}, {"sample_count", 10},
            {"last_draw_frame", kFrame}, {"probed_draws", 0}}}))});
    const auto bare = GlesLiveRowDrawTargets(unprobed[0]);
    Check(bare.size() == 1 && !bare[0].StateProbed() && !bare[0].ObservedGeometry(),
          "an unprobed target reports no geometry evidence");
    Check(GlesLiveSceneCandidates(unprobed, kContextA, 52, kFrame).size() == 1,
          "an unprobed but observed target is still in scope");
}

void AgentParsesScopedAssignments() {
    using namespace gfx::gles_live::rules;
    constexpr const char* kSchema = "gles-live-diagnostics/1";
    constexpr int kProtocol = 2;
    const auto parse = [&](const std::string& body) {
        return Parse(std::string("{\"schema\":\"") + kSchema + "\",\"protocol_version\":" + std::to_string(kProtocol) +
                     ",\"request_id\":\"r1\"," + body + "}", kSchema, kProtocol);
    };
    const auto scoped = parse(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                              kContextA + ":671:" + kGunDigest + "\",\"color_slot\":3,\"draw_fbo\":52}]");
    Check(scoped.valid && scoped.assignments.size() == 1, "a scoped assignment parses");
    Check(scoped.valid && scoped.assignments.size() == 1 && scoped.assignments[0].drawFbo &&
          *scoped.assignments[0].drawFbo == 52, "the assignment carries its verified render-side scope");
    Check(scoped.valid && scoped.assignments.size() == 1 && scoped.assignments[0].colorSlot == 3,
          "a scope does not change the palette slot");

    // An unscoped assignment keeps the older behavior, so an older host still works.
    const auto unscoped = parse(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                kContextA + ":671:" + kGunDigest + "\",\"color_slot\":3}]");
    Check(unscoped.valid && unscoped.assignments.size() == 1 && !unscoped.assignments[0].drawFbo,
          "an unscoped assignment colors every draw of the identity");

    // A changed scope is a different assignment, not a renewal of the same one.
    Check(scoped.valid && unscoped.valid && scoped.assignments.size() == 1 && unscoped.assignments.size() == 1 &&
          scoped.assignments[0].Key() != unscoped.assignments[0].Key(),
          "an assignment key distinguishes a scoped palette entry from an unscoped one");

    const auto badScope = parse(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                kContextA + ":671:" + kGunDigest + "\",\"color_slot\":3,\"draw_fbo\":\"52\"}]");
    Check(!badScope.valid && badScope.errorCode == "program_id_invalid", "a quoted assignment scope is refused");
    const auto badScopeValue = parse(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                     kContextA + ":671:" + kGunDigest + "\",\"color_slot\":3,\"draw_fbo\":-1}]");
    Check(!badScopeValue.valid && badScopeValue.errorCode == "program_id_invalid",
          "a negative assignment scope is refused");

    // A scoped overlay still cannot smuggle shader source.
    const auto withSource = parse(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                               kContextA + ":671:" + kGunDigest + "\",\"color_slot\":1,\"draw_fbo\":52}],\"fragment_source\":\"void main(){}\"}");
    Check(!withSource.valid && withSource.errorCode == "program_id_invalid",
          "a scoped overlay cannot carry shader source");

    // One identity may hold one scoped and one unscoped assignment only if the slots differ; the
    // duplicate-identity guard still holds for an exact repeat.
    const auto duplicate = parse(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                 kContextA + ":671:" + kGunDigest + "\",\"color_slot\":1,\"draw_fbo\":52},{\"identity\":\"" +
                                 kContextA + ":671:" + kGunDigest + "\",\"color_slot\":2,\"draw_fbo\":52}]");
    Check(!duplicate.valid && duplicate.errorCode == "program_id_invalid",
          "the same identity and scope cannot be assigned twice");

    // An older host that sends no scope at all still parses, and a scoped assignment on the same
    // identity with a different slot is still refused as a duplicate identity.
    const auto legacy = parse(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                              kContextA + ":671:" + kGunDigest + "\",\"color_slot\":1},{\"identity\":\"" +
                              kContextA + ":671:" + kGunDigest + "\",\"color_slot\":2,\"draw_fbo\":52}]");
    Check(!legacy.valid && legacy.errorCode == "program_id_invalid",
          "one identity cannot be assigned twice, scoped or not");
}
} // namespace

int main() {
    HudOnlyProgramIsNeverAdmitted();
    SharedProgramIsScopedNotWidened();
    ScopeIsKeyedByContextAndFramebuffer();
    DefaultFramebufferIsNeverAnAutomaticScene();
    RankingIgnoresTotalDrawCount();
    NoEvidenceYieldsNoScope();
    BatchPagesAndColorsAreDeterministic();
    BoundedStateProbeKeepsItsDenominator();
    AgentParsesScopedAssignments();
    if (g_failures) {
        std::fprintf(stderr, "%d contract(s) failed\n", g_failures);
        return 1;
    }
    std::puts("GLES live base-pass scene scope contracts passed");
    return 0;
}
