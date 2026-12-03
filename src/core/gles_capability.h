#pragma once
// Pinned apitrace 14.0 host validator and Android GLES agent capability helpers.
#include "analysis/capture.h"
#include "core/tools.h"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <string>

namespace gfx {
constexpr int kGlesAgentSchema = 1;
constexpr const char* kGlesBackend = "apitrace";
constexpr const char* kGlesApi = "gles";
constexpr const char* kGlesSerializerVersion = "apitrace-14.0";
constexpr const char* kGlesValidatorVersion = "apitrace 14.0";
constexpr int kGlesTraceVersion = 6;
// Set once the real-device acceptance gates (tasks 8.1-8.6) have passed. The public CLI reports
// capture as enabled only when this build is released AND a verified agent and validator are present.
constexpr bool kGlesReleased = true;

struct GlesValidatorInfo {
    std::string path;
    std::string version;
    bool available = false;
};
// Resolves tools["apitrace"]/["gles_validator"] and verifies the pinned version
// or capability sidecar without launching a replay. `probeVersion=false` is
// used by `doctor --no-versions` so placeholder package fixtures are not run.
GlesValidatorInfo InspectGlesValidator(const ToolMap& tools, const std::atomic_bool* cancel = nullptr,
                                       bool probeVersion = true);
// Reads the checksum-bound agent capability manifest. Throws when schema, ABI,
// serializer version, or SHA-256 do not match.
Json ReadGlesAgentCapability(const std::filesystem::path& agent, const std::atomic_bool* cancel = nullptr);
// Capabilities shared by CLI describe/doctor and published manifests.
Json GlesCapabilities(const GlesValidatorInfo& validator, const Json& agent = Json::object(), bool enabled = false);
// Saved traces keep checksum-scoped sidecars so several captures can share a folder.
// A caller that just verified the trace may reuse that operation's digest.
// This is not a timestamp-based cache across requests.
std::filesystem::path GlesTraceManifestPath(const std::filesystem::path& trace, const std::atomic_bool* cancel = nullptr,
                                          const std::string& verifiedSha256 = {});
} // namespace gfx
