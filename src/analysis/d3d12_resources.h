#pragma once

#include "analysis/resources.h"
#include <array>

namespace gfx {
// The selector must match before any translated artifact is written.
std::vector<ResourceArtifact> ReadD3D12Resources(const std::filesystem::path& report, const Json& selector,
                                                const std::atomic_bool* cancel = nullptr);
// Decode one DXGI value to native components, or report an unsupported layout.
struct DxgiElement { unsigned bytes = 0, components = 0; };
DxgiElement DescribeDxgiElement(std::string_view format);
std::array<float, 4> DecodeDxgiElement(const uint8_t* bytes, std::string_view format, bool display = false);
} // namespace gfx
