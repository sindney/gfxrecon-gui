#pragma once

#include <nlohmann/json.hpp>
#include <chrono>
#include <string>

namespace gfx {
// Automatic previews use the sampled base level, first layer/face, and the agent's color profile.
inline const char* GlesLiveThumbnailUnavailable(const nlohmann::json& binding) {
    if (!binding.value("texture", 0u) || binding.value("unit", -1) < 0) return "Unbound or unavailable texture";
    const auto type = binding.value("sampler_type", "");
    const auto target = binding.value("target", 0u);
    if (!((type == "sampler2D" && target == 0x0DE1) || (type == "sampler2DArray" && target == 0x8C1A) ||
          (type == "sampler3D" && target == 0x806F) || (type == "samplerCube" && target == 0x8513)))
        return "Thumbnail readback does not support this sampler type";
    if (binding.value("width", 0) <= 0 || binding.value("height", 0) <= 0 || !binding.contains("base_level"))
        return "Base-level texture metadata is unavailable";
    switch (binding.value("internal_format", 0u)) {
        case 0x1902: case 0x81A5: case 0x81A6: case 0x8CAC:
        case 0x88F0: case 0x8CAD: case 0x84F9: case 0x8D48:
            return "Thumbnail readback does not support depth or stencil textures";
        default: return nullptr;
    }
}

inline std::string GlesLiveThumbnailKey(const std::string& identity, const nlohmann::json& binding) {
    // The cache is owned by one attached session. Keep all sampled binding metadata in the key;
    // a newly sampled binding never reuses the preview of a different object, level, or sampler.
    return identity + '|' + binding.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

struct GlesLiveThumbnailRetry {
    using Clock = std::chrono::steady_clock;
    unsigned failures = 0;
    Clock::time_point notBefore{};
    bool Ready(Clock::time_point now) const { return failures < 2 && now >= notBefore; }
    void Fail(Clock::time_point now) { ++failures; notBefore = now + std::chrono::seconds(5); }
};
} // namespace gfx
