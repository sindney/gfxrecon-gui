#pragma once

#include <nlohmann/json.hpp>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include "../../thirdparty/apitrace-android/tools/gles_live_rules.hpp"

namespace gfx {
struct GlesLivePaletteMatch {
    unsigned slot;
    uint32_t rgb;
    int distanceSquared;
    std::string identity;
};

inline std::optional<GlesLivePaletteMatch> GlesLiveClosestPaletteColor(
    const nlohmann::json& overlay, const std::array<unsigned char, 4>& pixel) {
    if (!overlay.is_object() || overlay.value("state", "") != "active") return {};
    const auto assignments = overlay.find("assignments");
    if (assignments == overlay.end() || !assignments->is_array()) return {};
    std::optional<GlesLivePaletteMatch> best;
    for (const auto& assignment : *assignments) {
        if (!assignment.is_object() || assignment.value("state", "") != "active" ||
            !assignment.value("replacement_draws", uint64_t{0})) continue;
        const unsigned slot = assignment.value("color_slot", 0u);
        uint32_t rgb = 0;
        if (!slot || slot > gles_live::rules::kProgramIdColors ||
            !gles_live::rules::ParseColor(assignment.value("rgb", ""), rgb)) continue;
        const int r = int((rgb >> 16) & 255) - pixel[0];
        const int g = int((rgb >> 8) & 255) - pixel[1];
        const int b = int(rgb & 255) - pixel[2];
        const int distance = r * r + g * g + b * b;
        if (!best || distance < best->distanceSquared)
            best = GlesLivePaletteMatch{slot, rgb, distance, assignment.value("identity", "")};
    }
    return best;
}
struct GlesLiveReplacementLabel {
    const char* text;
    const char* detail;
    // Which drawn icon stands for this state in the Events table. The text stays the accessible
    // name used by tests and tooltips.
    enum class Icon { None, Observed, Failed, Unavailable, Pending, Stale } icon = Icon::None;
};

inline GlesLiveReplacementLabel GlesLiveReplacement(const nlohmann::json& row, bool supported,
                                                     bool connected, uint64_t generation) {
    if (!supported) return {"Unavailable", "This agent does not report replacement draw evidence.", GlesLiveReplacementLabel::Icon::Unavailable};
    if (!connected) return {"Stale", "The diagnostics session is not connected.", GlesLiveReplacementLabel::Icon::Stale};
    if (row.value("retired", false)) return {"Retired", "The original program is no longer available.", GlesLiveReplacementLabel::Icon::Unavailable};
    if (!row.value("identity_resolved", false)) return {"Unavailable", "No exact program identity is known.", GlesLiveReplacementLabel::Icon::Unavailable};
    const auto it = row.find("replacement");
    if (it == row.end() || !it->is_object()) return {"Unavailable", "The snapshot contains no evidence for this program.", GlesLiveReplacementLabel::Icon::Unavailable};
    const auto& evidence = *it;
    if (!generation || evidence.value("generation", uint64_t{0}) != generation || evidence.value("state", "") == "stale")
        return {"Stale", "Refresh the inventory for the current rule generation.", GlesLiveReplacementLabel::Icon::Stale};
    if (evidence.value("temporary_palette", false)) return {"—", "Temporary Program ID assignments are shown separately."};
    const auto state = evidence.value("state", "");
    if (state == "replaced" && evidence.value("replacement_draws", uint64_t{0}) > 0)
        return {"Observed", "Actual matching replacement draws observed for this generation.", GlesLiveReplacementLabel::Icon::Observed};
    if (state == "queued" || state == "accepted" || state == "replaced") return {"Pending", "No matching replacement draw observed yet.", GlesLiveReplacementLabel::Icon::Pending};
    if (state == "failed" || state == "skipped") return {"Failed", "The replacement was not usable on a matching variant.", GlesLiveReplacementLabel::Icon::Failed};
    if (state == "retired") return {"Retired", "The original program is no longer available.", GlesLiveReplacementLabel::Icon::Unavailable};
    if (state == "original") return {"Original", "No replacement is reported for this generation."};
    return {"Unavailable", "No supported replacement draw evidence.", GlesLiveReplacementLabel::Icon::Unavailable};
}
} // namespace gfx
