#pragma once

#include "core/image_io.h"
#include <array>
#include <atomic>

namespace gfx {

struct GlesTriangleDensity {
    nlohmann::json summary;
    nlohmann::json tiles;
    Image heatmap;
};

// The stream is little-endian binary32 clip-space xyzw, in assembled triangle order.
GlesTriangleDensity MeasureGlesTriangleDensity(const std::filesystem::path& positions, size_t vertices,
    const std::array<int, 4>& viewport, unsigned tileSize, const std::atomic_bool* cancel);

} // namespace gfx
