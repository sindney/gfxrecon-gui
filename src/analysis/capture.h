#pragma once
#include <string_view>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace gfx {
using Json = nlohmann::json;
struct DrawCounts {
    uint64_t elements = 0;
    std::optional<uint64_t> triangles;
    uint32_t instances = 1;
    bool indexed = false;
};
struct Event {
    uint64_t block = 0;
    uint64_t offset = 0;
    uint64_t thread = 0;
    uint64_t commandBuffer = 0;
    uint64_t pipeline = 0;
    uint32_t frame = 1;
    std::string name;
    bool draw = false;
    std::string label;
    std::shared_ptr<const Json> state;
    std::vector<uint64_t> objects;
    std::optional<DrawCounts> drawCounts;
    uint64_t receiver = 0;
    std::string receiverType;
};
struct ShaderStage {
    uint64_t module = 0;
    std::string stage;
    std::string entry;
    Json specialization;
};
struct ObjectInfo {
    std::string type, name;
    uint64_t created = 0, destroyed = 0;
    Json createInfo;
};
struct Invocation {
    uint64_t commandBuffer = 0, begin = 0, generation = 0;
    uint64_t execute = 0;
    uint32_t ordinal = 0;
    std::vector<uint64_t> renderScope;
    Json renderTargets;
};
struct D3D12DumpSelector {
    uint32_t submit = 0, list = 0, draw = 0;
    uint64_t backendDrawBlock = 0;
};
struct Execution {
    size_t event = 0;
    uint64_t submit = 0;
    uint64_t begin = 0;
    uint64_t generation = 0;
    uint32_t frame = 1;
    std::vector<uint64_t> renderScope;
    std::vector<uint64_t> invocationPath;
    std::vector<Invocation> invocations; // root to leaf; identities include each execute call/array slot
    bool primary = true;
    bool valid = true;
    std::string unavailable;
    Json descriptorValues;
    Json renderTargets;
    std::vector<std::string> notes;
    std::optional<D3D12DumpSelector> d3d12Dump;
    std::shared_ptr<const Json> d3d12State;
    Json DumpRequest() const;
};
struct Capture {
    std::filesystem::path jsonl;
    std::filesystem::path source;
    Json header = Json::object();
    bool IsGles() const { return header.is_object() && header.value("api", std::string{}) == "gles"; }
    bool IsDesktopGl() const { return header.is_object() && header.value("api", std::string{}) == "opengl"; }
    bool IsD3D12() const { return header.is_object() && header.value("api", std::string{}) == "d3d12"; }
    bool IsGlTrace() const { return IsGles() || IsDesktopGl(); }
    std::vector<Event> events;
    std::vector<Execution> executions;
    std::map<uint64_t, std::vector<ShaderStage>> pipelines;
    std::map<uint64_t, Json> pipelineInfo;
    std::map<uint64_t, ObjectInfo> objects;
    uint32_t frames = 1;
    bool android = false;
    std::vector<std::string> limitations;
    std::string fingerprint;
    Json ReadEvent(size_t i) const;
    Json DumpRequest(size_t execution) const;
    std::string SearchText(size_t event) const;
    std::string ModuleEditLimitation(uint64_t module) const;
};
std::string D3D12ShaderExtension(std::string_view stage);
bool IsGlFrameBoundary(std::string_view name);
std::shared_ptr<Capture> ReadCapture(const std::filesystem::path& jsonl,
                                    const std::atomic_bool* cancel = nullptr, bool d3d12 = false);
} // namespace gfx
