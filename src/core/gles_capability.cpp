#include "core/gles_capability.h"
#include "core/artifacts.h"
#include "platform/process.h"
#include <fstream>

namespace gfx {
std::filesystem::path GlesTraceManifestPath(const std::filesystem::path& trace, const std::atomic_bool* cancel,const std::string& verifiedSha256) {
    if(!verifiedSha256.empty()&&(verifiedSha256.size()!=64||verifiedSha256.find_first_not_of("0123456789abcdef")!=std::string::npos))throw std::runtime_error("Invalid verified trace digest");
    const auto assets = std::filesystem::u8path(trace.u8string() + ".assets");
    if (std::filesystem::is_directory(assets)) {
        const auto manifest = assets / (verifiedSha256.empty()?CachedSha256File(trace,cancel):verifiedSha256) / "manifest.json";
        if (std::filesystem::is_regular_file(manifest)) return manifest;
    }
    return trace.parent_path() / "manifest.json";
}
namespace {
std::string Tool(const ToolMap& tools, const char* name) {
    const auto found = tools.find(name); return found == tools.end() ? "" : found->second;
}
std::string FirstLine(std::string value) {
    const auto end = value.find_first_of("\r\n"); if (end != std::string::npos) value.resize(end);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
    return value;
}
bool IsPinnedValidatorVersion(const std::string& version) {
    return version.find("apitrace 14.0") != std::string::npos || version == "apitrace info 14.0 (pinned)";
}
} // namespace
GlesValidatorInfo InspectGlesValidator(const ToolMap& tools, const std::atomic_bool* cancel, bool probeVersion) {
    GlesValidatorInfo info;
    info.path = Tool(tools, "apitrace");
    if (info.path.empty()) info.path = Tool(tools, "gles_validator");
    if (info.path.empty()) return info;
    info.available = std::filesystem::is_regular_file(std::filesystem::u8path(info.path)); // presence; the real version/hash gate runs during capture preflight
    info.version = kGlesValidatorVersion;
    if (!probeVersion || !info.available) return info;
    // Package smoke tests use placeholders; a pinned sidecar identifies the real
    // validator without executing it. A real executable is probed with `version`.
    const auto sidecar = std::filesystem::u8path(info.path + ".capabilities.json");
    std::string declared;
    if (info.available && std::filesystem::is_regular_file(sidecar)) {
        try {
            std::ifstream input(sidecar); const auto capability = Json::parse(input);
            declared = capability.value("version", std::string{});
            const auto binaryHash = capability.value("binary_sha256", std::string{});
            if (capability.value("backend", "") != kGlesBackend || capability.value("validator_command", "") != "info" ||
                capability.value("trace_version", 0) != kGlesTraceVersion || !IsPinnedValidatorVersion(declared) ||
                (!binaryHash.empty() && Sha256File(std::filesystem::u8path(info.path), cancel) != binaryHash)) return info;
        } catch (...) { return info; }
    }
    if (declared.empty()) {
        ProcessRequest request{info.path, {"version"}}; request.timeout = std::chrono::seconds(10);
        const auto result = RunProcess(request, cancel);
        declared = FirstLine(result.Success() ? result.output : std::string{});
        if (!IsPinnedValidatorVersion(declared)) return info;
    }
    info.version = declared.empty() ? kGlesValidatorVersion : declared;
    info.available = true;
    return info;
}
Json ReadGlesAgentCapability(const std::filesystem::path& agent, const std::atomic_bool* cancel) {
    if (!std::filesystem::is_regular_file(agent)) throw std::runtime_error("Android GLES agent is missing: " + agent.u8string());
    const auto sidecar = std::filesystem::u8path(agent.u8string() + ".capabilities.json");
    std::ifstream input(sidecar);
    if (!input) throw std::runtime_error("Android GLES agent has no checksum-verified capability manifest: " + sidecar.u8string());
    const auto capability = Json::parse(input);
    const auto hash = Sha256File(agent, cancel);
    if (capability.value("schema", 0) != kGlesAgentSchema || capability.value("backend", "") != kGlesBackend ||
        capability.value("api", "") != kGlesApi || capability.value("serializer_version", "") != kGlesSerializerVersion ||
        capability.value("abi", "") != "arm64-v8a" || capability.value("trace_version", 0) != kGlesTraceVersion ||
        capability.value("binary_sha256", "") != hash)
        throw std::runtime_error("Android GLES agent capability/schema/ABI/hash mismatch: " + agent.u8string());
    return capability;
}
Json GlesCapabilities(const GlesValidatorInfo& validator, const Json& agent, bool enabled) {
    Json unsupported = Json::array({"gpu_counters", "compact_initial_state", "repeated_replayable_trigger"});
    return {{"schema", kGlesAgentSchema}, {"backend", kGlesBackend}, {"api", kGlesApi},
        {"enabled", enabled},
        {"agent_version", agent.is_object() ? agent.value("agent_version", "") : ""}, {"serializer_version", kGlesSerializerVersion},
        {"trace_version", kGlesTraceVersion}, {"validator_version", validator.version},
        {"supported_abis", Json::array({"arm64-v8a"})},
        {"supported_operations", Json::array({"capture", "trace_validation", "offline_inspection"})},
        {"capture_source_retention",{{"default_requested",true},{"agent_supported",agent.is_object()&&agent.value("source_retention_protocol",0)==1},{"compatibility_opt_out","--allow-program-binaries"}}},
        {"conditional_operations", {{"frame_replay", "Self-contained trace or full-history capture; glretrace or owned Android gles_retrace runner"},
            {"draw_replay", "Exact native call replay with complete startup state; Android device for driver-specific program binaries"},
            {"image_readback", "Owned runner inspection protocol 1: active sampler previews and color/depth attachments; unsupported layouts reported explicitly"},
            {"pipeline_inspection", "Owned runner state protocol 1: actual GL bindings/state and monolithic or separate-program stage interfaces with context/share-group identities"},
            {"shader_inspection", "Recorded or exact-binary-associated application GLSL and actual reflection; binary-only programs keep their original format/content provenance. Application-cache sources and captured runtime preprocessing remain explicit"},
            {"application_shader_sources", "Program-sources protocol 1: exact driver binary SHA-256 to supported UE Android cache v4 stage hashes and shader database rows; captured same-share-group device definitions support runtime instrumentation"},
            {"program_preparation", "Program-cache protocol 1: automatic first-open source-program warm-up in 1..8 isolated native processes, device/driver/input-keyed binary reuse, retained GLSL and source fallback; default 8 workers, GUI choice 4/8"},
            {"resident_state_replay", "State-cache and program-cache protocol 1: bounded device state reuse for covered full-history windows, with full-history replay fallback"},
            {"shader_edit", "Source-edit protocol 1: native compile/apply/reset of complete source-backed vertex/fragment programs at the selected draw; opaque/separable/storage-block paths are limited"},
            {"mesh_inspection", "Actual selected-call buffer/VAO input geometry; post-VS protocol 1 adds bounded source-backed device transform feedback; opaque binaries retain input geometry"},
            {"texture_subresource_selection", "Image-view protocol 1: real allocated mip/layer/cube-face/volume-slice readback; source allocation counts remain distinct from exported levels"},
            {"subdraw_selection", "Subdraw protocol 1: actual direct/indirect command parameters, preserved prefixes and aggregate restore; native driver support or explicit checksum-bound emulation with retained vertex source and no draw-ID access"},
            {"draw_diagnostics", "Diagnostic protocol 1: retained monolithic vertex/fragment GLSL, actual geometry/instances and pre-draw depth. Original resource samples retained; opaque binaries, separate pipelines, multisample and shader storage side effects are limited"},
            {"checkpoint_audit", "Checkpoint-audit protocol 1: checksum-bound pre-window call inventory only; never restorable GPU state. Complete serialization and restoration remain unfinished"},
            {"gui_integration", "Shared capture, browse, and replay interfaces; device frame and draw replay require complete initial state and a compatible runner"}}},
        {"unsupported_operations", std::move(unsupported)}};
}
} // namespace gfx
