#pragma once

#include "analysis/capture.h"
#include <chrono>

namespace gfx {

Json LowerRdcFrame(const std::filesystem::path& staging, const Json& profile,
                   std::chrono::steady_clock::time_point deadline, const std::atomic_bool* cancel);

} // namespace gfx
