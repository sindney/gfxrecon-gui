#pragma once

#include "analysis/capture.h"
#include "core/tools.h"
#include <chrono>

namespace gfx {

constexpr const char* kRdcDecoderVersion = "1.43";
constexpr uint32_t kRdcFrameSchema = 0x23;

std::filesystem::path ManagedRdcDecoderDirectory(const std::filesystem::path& settingsDir);

struct RdcDecoder {
    std::string path, identity, reason;
    bool available = false;
};

RdcDecoder InspectRdcDecoder(const ToolMap& tools, const std::atomic_bool* cancel, bool probeVersion = true);
Json ProbeAndroidGlesRdc(const std::filesystem::path& source);
void ExportRdc(const RdcDecoder& decoder, const std::filesystem::path& stagedRdc,
               std::chrono::milliseconds timeout, const std::atomic_bool* cancel);

} // namespace gfx
