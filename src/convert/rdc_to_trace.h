#pragma once

#include "analysis/capture.h"
#include <chrono>

namespace gfx {

struct RdcVertexLayoutRepair {
    uint32_t vao, attribute, binding, stride, components, type, relativeOffset;
    bool normalized, integer;
    std::string evidence;
};

std::vector<RdcVertexLayoutRepair> ReadRdcVertexLayoutRepairs(
    const std::filesystem::path& file, const std::string& inputSha256);

Json LowerRdcFrame(const std::filesystem::path& staging, const Json& profile,
                   std::chrono::steady_clock::time_point deadline, const std::atomic_bool* cancel,
                   const std::vector<RdcVertexLayoutRepair>& repairs = {});

} // namespace gfx
