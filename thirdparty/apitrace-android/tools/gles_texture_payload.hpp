#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace gfx::gles_live::texture_payload {

inline constexpr unsigned kMaxEdge = 4096;
inline constexpr size_t kMaxBytes = size_t(kMaxEdge) * kMaxEdge * 4;
inline constexpr size_t kAstcHeaderBytes = 16;
inline constexpr std::array<std::array<unsigned, 2>, 14> kAstcBlocks{{
    {4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
    {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12},
}};

struct Layout {
    unsigned width = 0, height = 0;
    // Zero means tightly packed RGBA8. ASTC uses the corresponding GL format offset plus one.
    unsigned astc = 0;

    size_t Bytes() const {
        if (!width || !height || width > kMaxEdge || height > kMaxEdge || astc > kAstcBlocks.size()) return 0;
        if (!astc) return size_t(width) * height * 4;
        const auto& block = kAstcBlocks[astc - 1];
        return size_t((width + block[0] - 1) / block[0]) * ((height + block[1] - 1) / block[1]) * 16;
    }
};

inline Layout ReadAstc(std::string_view file) {
    if (file.size() < kAstcHeaderBytes ||
        file.substr(0, 4) != std::string_view("\x13\xab\xa1\x5c", 4)) return {};
    const auto* header = reinterpret_cast<const uint8_t*>(file.data());
    const auto u24 = [&](size_t index) {
        return unsigned(header[index]) | (unsigned(header[index + 1]) << 8) | (unsigned(header[index + 2]) << 16);
    };
    if (header[6] != 1 || u24(13) != 1) return {};
    for (size_t i = 0; i < kAstcBlocks.size(); ++i) {
        if (header[4] != kAstcBlocks[i][0] || header[5] != kAstcBlocks[i][1]) continue;
        const Layout layout{u24(7), u24(10), unsigned(i + 1)};
        return layout.Bytes() && file.size() - kAstcHeaderBytes == layout.Bytes() ? layout : Layout{};
    }
    return {};
}

} // namespace gfx::gles_live::texture_payload
