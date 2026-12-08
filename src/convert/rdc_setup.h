#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>

namespace gfx {

inline constexpr char kRenderDocZipSha256[] = "390851e8e58b567867a452c55e9cc75c73b33950542b44bbd6494e35f8ddb052";
inline constexpr char kRenderDocZipUrl[] = "https://renderdoc.org/stable/1.43/RenderDoc_1.43_64.zip";

void DownloadRdcDecoder(const std::filesystem::path& archive, std::chrono::steady_clock::time_point deadline,
                        const std::atomic_bool* cancel);
void ExtractRdcDecoder(const std::filesystem::path& archive, const std::filesystem::path& directory,
                       std::chrono::steady_clock::time_point deadline, const std::atomic_bool* cancel);
void PublishRdcDecoder(const std::filesystem::path& staged, const std::filesystem::path& destination);

} // namespace gfx
