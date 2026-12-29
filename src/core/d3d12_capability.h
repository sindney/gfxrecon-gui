#pragma once
// D3D12-enabled GFXReconstruct tool set capability: the replay binary's compiled
// features, the Agility SDK runtime beside it and the three capture libraries.
#include "analysis/capture.h"
#include "core/tools.h"

#include <atomic>
#include <filesystem>
#include <string>

namespace gfx {
constexpr const char* kD3D12Api = "d3d12";

struct D3D12Capability {
    bool supported = false;  // Windows x64 host
    bool available = false;
    std::string code;        // available | missing_tool | unsupported_platform
    std::string reason;      // why it is unavailable
    std::filesystem::path tools, capture, replay, agilityRuntime;
    std::string features;    // the replay binary's --version output
};

// Everything the check needs, separated from process launching so each failure mode
// can be exercised without a real tool set.
struct D3D12ProbeInput {
    bool windowsX64 = false;
    std::string toolsDirectory, captureDirectory;
    bool replayVersionKnown = false; // false: the binary is absent or did not report
    std::string replayVersion;       // `<replay> --version` output
    std::string replayVersionError;  // why the version could not be read
};

D3D12Capability EvaluateD3D12Capability(const D3D12ProbeInput& input);
// Resolves the configured directories and runs the replay binary's --version.
// Never throws for a tool set that cannot be launched; that is reported as unavailable.
D3D12Capability ProbeD3D12Capability(const ToolMap& tools, const std::atomic_bool* cancel = nullptr);
Json D3D12CapabilityJson(const D3D12Capability& capability);
} // namespace gfx
