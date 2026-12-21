#include "capture/gles_triangle_density.h"
#include "../../thirdparty/apitrace-android/tools/gles_live_diagnostics.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>

namespace gfx {
namespace {

template <size_t Components, class Distance>
std::vector<std::array<double, Components>> Clip(const std::vector<std::array<double, Components>>& polygon, Distance distance) {
    if (polygon.empty()) return {};
    std::vector<std::array<double, Components>> result;
    result.reserve(polygon.size() + 1);
    auto previous = polygon.back();
    double before = distance(previous);
    for (const auto& point : polygon) {
        const double after = distance(point);
        if ((before < 0 && after > 0) || (after < 0 && before > 0)) {
            const double t = before / (before - after);
            std::array<double, Components> crossing{};
            for (size_t axis = 0; axis < Components; ++axis)
                crossing[axis] = previous[axis] + t * (point[axis] - previous[axis]);
            result.push_back(crossing);
        }
        if (after >= 0) result.push_back(point);
        previous = point;
        before = after;
    }
    return result;
}

using Point = std::array<double, 2>;

double TwiceArea(const std::vector<Point>& polygon) {
    if (polygon.size() < 3) return 0;
    const auto& origin = polygon.front();
    double area = 0;
    for (size_t i = 1; i + 1 < polygon.size(); ++i) {
        const auto& a = polygon[i];
        const auto& b = polygon[i + 1];
        area += (a[0] - origin[0]) * (b[1] - origin[1]) - (a[1] - origin[1]) * (b[0] - origin[0]);
    }
    return std::abs(area);
}

std::vector<Point> Project(const std::array<std::array<double, 4>, 3>& triangle, int width, int height) {
    std::vector<std::array<double, 4>> clipped(triangle.begin(), triangle.end());
    for (size_t axis = 0; axis < 3 && clipped.size() >= 3; ++axis) {
        clipped = Clip(clipped, [axis](const auto& p) { return p[3] + p[axis]; });
        clipped = Clip(clipped, [axis](const auto& p) { return p[3] - p[axis]; });
    }
    std::vector<Point> projected;
    projected.reserve(clipped.size());
    for (const auto& p : clipped) {
        if (p[3] <= 0) continue;
        projected.push_back({std::clamp((p[3] + p[0]) * width / (2 * p[3]), 0.0, double(width)),
                             std::clamp((p[3] - p[1]) * height / (2 * p[3]), 0.0, double(height))});
    }
    return projected;
}

bool Overlaps(const std::vector<Point>& polygon, int left, int top, int right, int bottom) {
    auto clipped = Clip(polygon, [left](const auto& p) { return p[0] - left; });
    clipped = Clip(clipped, [right](const auto& p) { return right - p[0]; });
    clipped = Clip(clipped, [top](const auto& p) { return p[1] - top; });
    clipped = Clip(clipped, [bottom](const auto& p) { return bottom - p[1]; });
    return TwiceArea(clipped) > 0;
}

struct LegendBin { unsigned minimum; const char* hex; std::array<uint8_t, 3> rgb; };
constexpr LegendBin kLegend[] = {
    {0, "#f4f4f4", {244, 244, 244}}, {1, "#fcbba1", {252, 187, 161}},
    {2, "#fc9272", {252, 146, 114}}, {5, "#fb6a4a", {251, 106, 74}},
    {17, "#cb181d", {203, 24, 29}}, {65, "#a50f15", {165, 15, 21}}, {257, "#67000d", {103, 0, 13}},
};
constexpr unsigned kPixelsPerTile = 4;

} // namespace

GlesTriangleDensity MeasureGlesTriangleDensity(const std::filesystem::path& positions, size_t vertices,
    const std::array<int, 4>& viewport, unsigned tileSize, const std::atomic_bool* cancel) {
    using Json = nlohmann::json;
    const int width = viewport[2], height = viewport[3];
    if (vertices < 3 || vertices % 3 || vertices > gles_live::kMaxDensityVertices ||
        width < 1 || height < 1 || width > 16384 || height > 16384)
        throw std::runtime_error("density_unavailable: The live sample exceeds the geometry or viewport bounds");
    if (tileSize < 1 || tileSize > 256) throw std::runtime_error("usage: --tile-size must be in [1, 256]");
    const int tile = int(tileSize);
    const int columns = (width + tile - 1) / tile, rows = (height + tile - 1) / tile;
    if (size_t(rows) * columns > 256 * 1024)
        throw std::runtime_error("density_unavailable: The tile-grid budget is exceeded; use a larger --tile-size");
    std::vector<std::vector<unsigned>> counts(rows, std::vector<unsigned>(columns));
    unsigned projected = 0, small = 0, hits = 0, peak = 0;
    size_t candidates = 0;
    std::ifstream input(positions, std::ios::binary);
    for (size_t i = 0; i < vertices; i += 3) {
        if (cancel && cancel->load()) throw std::runtime_error("cancelled: Live triangle density cancelled");
        std::array<std::array<double, 4>, 3> triangle{};
        for (auto& vertex : triangle) {
            for (double& coordinate : vertex) {
                float value = 0;
                input.read(reinterpret_cast<char*>(&value), sizeof value);
                if (!input || !std::isfinite(value)) throw std::runtime_error("density_unavailable: Invalid clip position stream");
                coordinate = value;
            }
        }
        const auto polygon = Project(triangle, width, height);
        const double area2 = TwiceArea(polygon);
        if (area2 <= 0) continue;
        ++projected;
        if (area2 >= 2) continue;
        ++small;
        double left = width, top = height, right = 0, bottom = 0;
        for (const auto& p : polygon) {
            left = std::min(left, p[0]); right = std::max(right, p[0]);
            top = std::min(top, p[1]); bottom = std::max(bottom, p[1]);
        }
        const int x0 = int(left / tile), x1 = int(std::ceil(right / tile));
        const int y0 = int(top / tile), y1 = int(std::ceil(bottom / tile));
        const size_t tiles = size_t(x1 - x0) * (y1 - y0);
        candidates += tiles;
        if (candidates > 250000) throw std::runtime_error("density_unavailable: The overlap-work budget is exceeded; use a larger --tile-size");
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                if (tiles == 1 || Overlaps(polygon, x * tile, y * tile, std::min((x + 1) * tile, width), std::min((y + 1) * tile, height))) {
                    peak = std::max(peak, ++counts[y][x]);
                    ++hits;
                }
            }
        }
    }
    if (input.peek() != std::ifstream::traits_type::eof()) throw std::runtime_error("density_unavailable: Trailing clip position data");

    GlesTriangleDensity result;
    auto legend = Json::array();
    for (size_t i = 0; i < std::size(kLegend); ++i) {
        const Json maximum = i + 1 == std::size(kLegend) ? Json(nullptr) : Json(kLegend[i + 1].minimum - 1);
        legend.push_back({{"min_inclusive", kLegend[i].minimum}, {"max_inclusive", maximum}, {"color", kLegend[i].hex}});
    }
    result.summary = {{"schema", "gfx-gles-live-triangle-density/1"}, {"gl_viewport_xywh", viewport},
        {"scope", "pre-cull, pre-scissor, pre-rasterization, pre-depth"},
        {"metric", "Projected triangles with clipped area strictly between zero and one square pixel, counted once per tile with positive overlap"},
        {"grid", {{"origin", "viewport top-left"}, {"tile_size_px", tile}, {"columns", columns}, {"rows", rows}}},
        {"counts", {{"assembled_triangles", vertices / 3}, {"positive_projected_triangles", projected},
                    {"small_projected_triangles", small}, {"tile_hits", hits}, {"max_tile_count", peak}}},
        {"legend", {{"bins", std::move(legend)}, {"png_pixels_per_tile_edge", kPixelsPerTile}}}};
    result.tiles = counts;
    auto& heatmap = result.heatmap;
    heatmap.width = columns * kPixelsPerTile;
    heatmap.height = rows * kPixelsPerTile;
    heatmap.rgba.resize(size_t(heatmap.width) * heatmap.height * 4);
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < columns; ++x) {
            const auto bin = std::find_if(std::rbegin(kLegend), std::rend(kLegend), [&](const auto& b) { return counts[y][x] >= b.minimum; });
            for (unsigned dy = 0; dy < kPixelsPerTile; ++dy) {
                for (unsigned dx = 0; dx < kPixelsPerTile; ++dx) {
                    const auto at = ((size_t(y) * kPixelsPerTile + dy) * heatmap.width + x * kPixelsPerTile + dx) * 4;
                    std::copy(bin->rgb.begin(), bin->rgb.end(), heatmap.rgba.begin() + at);
                    heatmap.rgba[at + 3] = 255;
                }
            }
        }
    }
    return result;
}

} // namespace gfx
