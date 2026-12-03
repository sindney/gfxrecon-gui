#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
namespace gfx {
// Reuses the native zlib decoder already linked for PNGs, with an exact bound.
std::vector<uint8_t> InflateZlibData(const uint8_t* data,size_t bytes,size_t expectedBytes);
}
