#include "core/d3d12_capability.h"
#include "platform/process.h"

#include <cstring>
#include <fstream>
#include <sstream>

namespace gfx {
namespace {
constexpr uint16_t kAmd64Machine = 0x8664;
const char* const kCaptureLibraries[] = {"d3d12.dll", "dxgi.dll", "d3d12_capture.dll"};
std::string ExecutableSuffix() {
#ifdef _WIN32
    return ".exe";
#else
    return "";
#endif
}
bool HostIsWindowsX64() {
#if defined(_WIN32) && defined(_WIN64)
    return true;
#else
    return false;
#endif
}
std::string Trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}
// The version output lists one line per compiled feature; only the D3D12 build has a
// line that starts with D3D12. Anything else is treated as the wrong tool set.
bool ListsD3D12(const std::string& version) {
    std::istringstream lines(version);
    for (std::string line; std::getline(lines, line);)
        if (Trim(line).rfind("D3D12", 0) == 0) return true;
    return false;
}
// COFF machine type of a PE image; 0 when the file is not a PE image.
uint16_t PeMachine(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return 0;
    unsigned char dos[64] = {};
    in.read(reinterpret_cast<char*>(dos), sizeof(dos));
    if (in.gcount() != static_cast<std::streamsize>(sizeof(dos)) || dos[0] != 'M' || dos[1] != 'Z') return 0;
    const uint32_t pe = static_cast<uint32_t>(dos[0x3c]) | (static_cast<uint32_t>(dos[0x3d]) << 8) |
        (static_cast<uint32_t>(dos[0x3e]) << 16) | (static_cast<uint32_t>(dos[0x3f]) << 24);
    in.seekg(pe);
    char signature[4] = {};
    in.read(signature, sizeof(signature));
    if (in.gcount() != static_cast<std::streamsize>(sizeof(signature)) || std::memcmp(signature, "PE\0\0", 4) != 0) return 0;
    unsigned char machine[2] = {};
    in.read(reinterpret_cast<char*>(machine), sizeof(machine));
    if (in.gcount() != static_cast<std::streamsize>(sizeof(machine))) return 0;
    return static_cast<uint16_t>(machine[0] | (machine[1] << 8));
}
std::string Path(const std::filesystem::path& path) { return path.u8string(); }
} // namespace

D3D12Capability EvaluateD3D12Capability(const D3D12ProbeInput& input) {
    D3D12Capability result;
    result.code = "missing_tool";
    if (!input.windowsX64) {
        result.code = "unsupported_platform";
        result.reason = "D3D12 capture and replay require a Windows x64 host.";
        return result;
    }
    result.supported = true;
    if (input.toolsDirectory.empty() || input.captureDirectory.empty()) {
        result.reason = "Configure the D3D12 tool directory (d3d12_tools) and the D3D12 capture library directory (d3d12_capture).";
        return result;
    }
    result.tools = std::filesystem::u8path(input.toolsDirectory);
    result.capture = std::filesystem::u8path(input.captureDirectory);
    result.replay = result.tools / ("gfxrecon-replay" + ExecutableSuffix());
    result.agilityRuntime = result.tools / "D3D12" / "D3D12Core.dll";
    if (!std::filesystem::is_regular_file(result.replay)) {
        result.reason = "The configured D3D12 tool directory does not hold " + result.replay.filename().u8string() + ": " + Path(result.replay);
        return result;
    }
    if (!input.replayVersionKnown) {
        result.reason = "The configured D3D12 replay binary did not report its compiled features: " + Path(result.replay) +
            (input.replayVersionError.empty() ? std::string{} : " (" + input.replayVersionError + ")");
        return result;
    }
    result.features = input.replayVersion;
    if (!ListsD3D12(input.replayVersion)) {
        result.reason = "The configured replay binary does not list D3D12 among its compiled features; it is not the D3D12-enabled build: " + Path(result.replay);
        return result;
    }
    if (!std::filesystem::is_regular_file(result.agilityRuntime)) {
        result.reason = "The Agility SDK runtime is missing beside the replay binary: " + Path(result.agilityRuntime);
        return result;
    }
    for (const auto* name : kCaptureLibraries) {
        const auto library = result.capture / name;
        if (!std::filesystem::is_regular_file(library)) {
            result.reason = "The D3D12 capture library is missing: " + Path(library);
            return result;
        }
        if (PeMachine(library) != kAmd64Machine) {
            result.reason = "The D3D12 capture library is not x64: " + Path(library);
            return result;
        }
    }
    result.available = true;
    result.code = "available";
    return result;
}

D3D12Capability ProbeD3D12Capability(const ToolMap& tools, const std::atomic_bool* cancel) {
    D3D12ProbeInput input;
    input.windowsX64 = HostIsWindowsX64();
    for (const auto& [key, target] : {std::pair<const char*, std::string*>{"d3d12_tools", &input.toolsDirectory},
                                      std::pair<const char*, std::string*>{"d3d12_capture", &input.captureDirectory}}) {
        const auto found = tools.find(key);
        if (found == tools.end() || found->second.empty()) continue;
        std::error_code error;
        const auto absolute = std::filesystem::absolute(std::filesystem::u8path(found->second), error);
        *target = (error ? std::filesystem::u8path(found->second) : absolute).u8string();
    }
    if (input.windowsX64 && !input.toolsDirectory.empty()) {
        const auto replay = std::filesystem::u8path(input.toolsDirectory) / ("gfxrecon-replay" + ExecutableSuffix());
        if (std::filesystem::is_regular_file(replay)) {
            try {
                ProcessRequest request{replay.u8string(), {"--version"}};
                request.timeout = std::chrono::seconds(15);
                request.outputLimit = 1024 * 1024;
                const auto result = RunProcess(request, cancel);
                // A launch that produced no output at all says nothing about the
                // compiled features; it is reported as unreadable, never as a match.
                input.replayVersionKnown = result.Success() && !Trim(result.output).empty();
                input.replayVersion = result.output;
                if (!input.replayVersionKnown)
                    input.replayVersionError = result.cancelled ? "cancelled" : result.timedOut ? "timed out" :
                        result.Success() ? "no output" : "exited " + std::to_string(result.exitCode);
            } catch (const std::exception& error) {
                input.replayVersionError = error.what();
            }
        }
    }
    return EvaluateD3D12Capability(input);
}

Json D3D12CapabilityJson(const D3D12Capability& capability) {
    Json result{{"backend", "gfxreconstruct"}, {"supported", capability.supported},
                {"available", capability.available}, {"code", capability.code}};
    if (!capability.reason.empty()) result["reason"] = capability.reason;
    if (capability.available) {
        result["tools"] = Path(capability.tools);
        result["capture"] = Path(capability.capture);
        result["replay"] = Path(capability.replay);
        result["agility_runtime"] = Path(capability.agilityRuntime);
    }
    return result;
}
} // namespace gfx
