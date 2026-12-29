#include "analysis/index.h"
#include "analysis/state.h"

#include <fstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <functional>
#include <algorithm>
#include <charconv>
#include <limits>

namespace gfx {
std::string D3D12ShaderExtension(std::string_view stage) {
    if (stage == "VS") return ".vso";
    if (stage == "PS") return ".pso";
    if (stage == "DS") return ".dso";
    if (stage == "HS") return ".hso";
    if (stage == "GS") return ".gso";
    if (stage == "CS") return ".cso";
    return {};
}
bool IsGlFrameBoundary(std::string_view name) {
    return name == "eglSwapBuffers" || name == "eglSwapBuffersWithDamageEXT" || name == "eglSwapBuffersWithDamageKHR" ||
        name == "CGLFlushDrawable" || name == "SwapBuffers" || name == "wglSwapBuffers" ||
        name == "wglSwapLayerBuffers" || name == "wglSwapMultipleBuffers" ||
        name == "glXSwapBuffers" || name == "glXSwapBuffersMscOML";
}
namespace {
std::optional<uint32_t> GlesCount(const Json& value) {
    if (!value.is_number_integer()) return {};
    const auto count = value.get<uint64_t>();
    if (count > (std::numeric_limits<int32_t>::max)()) return {};
    return static_cast<uint32_t>(count);
}

std::optional<DrawCounts> CountGlesDraw(const std::string& name, const Json& args) {
    if (name.find("Indirect") != std::string::npos) return {};
    auto count = args.value("count", Json{});
    const bool multi = name.rfind("glMultiDraw", 0) == 0;
    if (multi) {
        const auto draws = GlesCount(args.value("drawcount", Json{}));
        if (!draws) return {};
        if (count.is_string()) {
            auto text = count.get<std::string>();
            // apitrace prints a one-element array as &value and longer arrays in braces.
            if (text.size() >= 2 && text.front() == '{' && text.back() == '}') {
                text.front() = '['; text.back() = ']';
            } else if (!text.empty() && text.front() == '&') {
                text.front() = '['; text.push_back(']');
            }
            count = Json::parse(text, nullptr, false);
        }
        if (*draws == 0) count = Json::array();
        if (!count.is_array() || count.size() != *draws) return {};
    }

    DrawCounts result;
    result.indexed = name.find("Elements") != std::string::npos;
    if (name.find("Instanced") != std::string::npos) {
        const auto instances = GlesCount(args.value("instancecount", args.value("primcount", Json{})));
        if (!instances) return {};
        result.instances = *instances;
    }
    const auto mode = args.value("mode", Json{});
    auto numericMode = GlesCount(mode).value_or(0);
    if (mode.is_string()) {
        const auto& text = mode.get_ref<const std::string&>();
        if (text == "GL_TRIANGLES") numericMode = 4;
        else if (text == "GL_TRIANGLE_STRIP") numericMode = 5;
        else if (text == "GL_TRIANGLE_FAN") numericMode = 6;
        else if (text.rfind("0x", 0) == 0 || text.rfind("0X", 0) == 0) {
            const auto parsed = std::from_chars(text.data() + 2, text.data() + text.size(), numericMode, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) numericMode = 0;
        }
    }
    if (numericMode >= 4 && numericMode <= 6) result.triangles = 0;
    const auto add = [&](const Json& value) {
        const auto elements = GlesCount(value);
        if (!elements) return false;
        result.elements += *elements;
        if (result.triangles) *result.triangles += numericMode == 4 ? *elements / 3 : *elements - std::min(*elements, 2u);
        return true;
    };
    if (multi) {
        if (!std::all_of(count.begin(), count.end(), add)) return {};
    } else if (!add(count)) {
        return {};
    }
    if (result.triangles) *result.triangles *= result.instances;
    return result;
}

bool ReadLine(std::istream& input, std::string& line) {
    line.clear();
    for (;;) {
        char chunk[4096]; input.getline(chunk, sizeof(chunk));
        const auto read = input.gcount();
        if (!read && input.eof()) return !line.empty();
        const bool delimiter = !input.fail() && !input.eof();
        const auto count = static_cast<size_t>(read - (delimiter ? 1 : 0));
        if (line.size() + count > 64 * 1024 * 1024) throw std::runtime_error("Capture record exceeds 64 MiB limit");
        line.append(chunk, count);
        if (delimiter || input.eof()) return true;
        if (input.bad()) throw std::runtime_error("I/O failure reading capture record");
        input.clear(input.rdstate() & ~std::ios::failbit);
    }
}
uint64_t Id(const Json& object, const char* key) {
    if (!object.is_object() || !object.contains(key)) return 0;
    const auto& v = object[key];
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer() && v.get<int64_t>() >= 0) return v.get<uint64_t>();
    return 0;
}
std::string Str(const Json& object, const char* key, const std::string& fallback = {}) {
    if (!object.is_object() || !object.contains(key)) return fallback;
    const auto& v = object[key];
    return v.is_string() ? v.get<std::string>() : v.is_null() ? fallback : v.dump();
}
std::string Stage(const Json& s) {
    if (s.is_string()) return s.get<std::string>();
    if (s.is_number()) {
        switch (s.get<uint32_t>()) {
        case 1: return "VK_SHADER_STAGE_VERTEX_BIT";
        case 16: return "VK_SHADER_STAGE_FRAGMENT_BIT";
        case 32: return "VK_SHADER_STAGE_COMPUTE_BIT";
        }
    }
    return s.dump();
}
class D3D12Tracker {
public:
    explicit D3D12Tracker(Capture& capture, const std::atomic_bool* cancel) : capture_(capture), cancel_(cancel) {}
    void Call(Event& event, const Json& call) {
        const auto object = call.value("object", Json::object());
        event.receiver = Id(object, "handle");
        event.receiverType = Str(object, "type");
        if (event.receiver) event.objects.push_back(event.receiver);
        const auto args = call.value("args", Json::object());
        const auto& name = event.name;
        const bool ok = !call.contains("return") || Str(call, "return") == "S_OK";
        const auto list = event.receiver;
        const bool listCall = event.receiverType.rfind("ID3D12GraphicsCommandList", 0) == 0;
        event.draw = listCall && (DumpDraw(name) || name == "DispatchMesh" || name == "DispatchRays");
        if (listCall) event.commandBuffer = list;
        Create(event, args, ok);
        if (name == "SetName" && ok && event.receiver && args.contains("Name") && args["Name"].is_string()) {
            auto& entry = capture_.objects[event.receiver];
            if (entry.type.empty()) entry.type = event.receiverType;
            entry.name = args["Name"].get<std::string>();
        }
        if (name == "CreateRenderTargetView" || name == "CreateDepthStencilView" || name == "CreateShaderResourceView" || name == "CreateUnorderedAccessView") {
            const auto descriptor = args.value("DestDescriptor", Json{});
            const auto heap = Id(descriptor, "heap_id");
            const auto resource = Id(args, "pResource");
            if (heap) views_[{heap, Id(descriptor, "index")}] = {{"resource", resource}, {"description", args.value("pDesc", Json{})}};
            if (resource) event.objects.push_back(resource);
        }
        if (name == "CreateCommandList" && ok) Start(Id(args, "ppCommandList"), event.block, Id(args, "pInitialState"));
        if (listCall && name == "Reset") {
            if (ok) Start(list, event.block, Id(args, "pInitialState"));
            else unreliable_.insert(list);
        } else if (listCall && name == "Close") {
            if (ok && recordings_.count(list)) recordings_.at(list).closed = true;
        } else if (listCall && (event.draw || name == "ExecuteBundle" || IsBinding(name))) {
            const auto found = recordings_.find(list);
            if (found != recordings_.end() && !found->second.closed)
                found->second.commands.push_back({capture_.events.size(), event.block, name, args});
        } else if (name == "ExecuteCommandLists" && event.receiverType == "ID3D12CommandQueue") {
            const auto submit = submit_++;
            const auto lists = args.value("ppCommandLists", Json::array());
            if (!lists.is_array() || lists.size() != Id(args, "NumCommandLists")) return;
            for (size_t slot = 0; slot < lists.size(); ++slot) {
                const auto id = Id(Json{{"id", lists[slot]}}, "id");
                const auto found = recordings_.find(id);
                if (found == recordings_.end() || !found->second.closed) continue;
                if (id) event.objects.push_back(id);
                const auto& recording = found->second;
                Binding state;
                state.data["pipeline"] = recording.pipeline;
                uint64_t ordinal = 0;
                const Invocation parent{id, recording.block, recording.generation, 0, uint32_t(slot)};
                Walk(recording, state, event, submit, slot, ordinal, parent, {}, 0, unreliable_.count(id) == 0);
            }
        }
    }
private:
    static bool DumpDraw(std::string_view name) {
        return name == "DrawInstanced" || name == "DrawIndexedInstanced" || name == "Dispatch" || name == "ExecuteIndirect";
    }
    static bool IsBinding(std::string_view name) {
        return name == "SetPipelineState" || name == "SetDescriptorHeaps" || name == "ClearState" ||
            name.rfind("SetGraphicsRoot", 0) == 0 || name.rfind("SetComputeRoot", 0) == 0 ||
            name == "OMSetRenderTargets" || name == "BeginRenderPass" || name == "EndRenderPass" ||
            name == "RSSetViewports" || name == "RSSetScissorRects" || name == "IASetPrimitiveTopology" ||
            name == "IASetVertexBuffers" || name == "IASetIndexBuffer";
    }
    struct Command { size_t event; uint64_t block; std::string name; Json args; };
    struct Recording { uint64_t block, generation, pipeline; bool closed = false; std::vector<Command> commands; };
    struct Binding { Json data = Json::object(); std::shared_ptr<const Json> snapshot; };
    void Start(uint64_t list, uint64_t block, uint64_t pipeline) {
        if (!list) return;
        recordings_.insert_or_assign(list, Recording{block, ++generations_[list], pipeline});
        unreliable_.erase(list);
    }
    void Create(Event& event, const Json& args, bool ok) {
        if (!ok || (event.name.rfind("Create", 0) != 0 && event.name != "D3D12CreateDevice" && event.name != "GetBuffer")) return;
        static const std::pair<const char*, const char*> outputs[] = {
            {"ppDevice", "ID3D12Device"}, {"ppCommandList", "ID3D12GraphicsCommandList"},
            {"ppCommandAllocator", "ID3D12CommandAllocator"}, {"ppCommandQueue", "ID3D12CommandQueue"},
            {"ppPipelineState", "ID3D12PipelineState"}, {"ppvRootSignature", "ID3D12RootSignature"},
            {"ppvHeap", "ID3D12DescriptorHeap"}, {"ppvResource", "ID3D12Resource"}, {"ppResource", "ID3D12Resource"},
            {"ppSwapChain", "IDXGISwapChain"}, {"ppSurface", "ID3D12Resource"}};
        for (const auto& [field, type] : outputs) {
            const auto id = Id(args, field);
            if (!id) continue;
            auto& entry = capture_.objects[id];
            entry.type = type; entry.created = event.block; entry.createInfo = args;
            event.objects.push_back(id);
            if (std::string_view(field) != "ppPipelineState") continue;
            const auto desc = args.value("pDesc", Json::object());
            capture_.pipelineInfo[id] = desc;
            static const char* stages[] = {"VS", "PS", "DS", "HS", "GS", "CS"};
            for (const auto* stage : stages) {
                const auto code = desc.is_object() ? desc.value(stage, Json{}) : Json{};
                if (Id(code, "BytecodeLength")) capture_.pipelines[id].push_back({id, stage, "", {{"byte_length", Id(code, "BytecodeLength")}}});
            }
        }
    }
    Json Target(const Json& descriptor, uint64_t offset = 0) const {
        if (!descriptor.is_object()) return nullptr;
        const auto heap = Id(descriptor, "heap_id"), index = Id(descriptor, "index") + offset;
        const auto found = views_.find({heap, index});
        return {{"heap_id", heap}, {"index", index}, {"view", found == views_.end() ? Json{} : found->second}};
    }
    void Bind(Binding& state, const Command& cmd) {
        auto& data = state.data;
        const auto& name = cmd.name;
        const auto& args = cmd.args;
        const auto get = [&](const char* key) { return args.value(key, Json{}); };
        state.snapshot.reset();
        if (name == "ClearState") data = {{"pipeline", Id(args, "pPipelineState")}};
        else if (name == "SetPipelineState") data["pipeline"] = Id(args, "pPipelineState");
        else if (name == "SetDescriptorHeaps") {
            if (!data.contains("descriptor_heaps") || data["descriptor_heaps"] != get("ppDescriptorHeaps")) {
                for (const auto* stage : {"graphics", "compute"}) {
                    const auto bindings = data.find(std::string(stage) + "_root_parameters");
                    if (bindings != data.end()) for (auto it = bindings->begin(); it != bindings->end();) {
                        if (it->contains("BaseDescriptor")) it = bindings->erase(it); else ++it;
                    }
                }
            }
            data["descriptor_heaps"] = get("ppDescriptorHeaps");
        } else if (name.rfind("SetGraphicsRoot", 0) == 0 || name.rfind("SetComputeRoot", 0) == 0) {
            const std::string stage = name.rfind("SetGraphics", 0) == 0 ? "graphics" : "compute";
            const auto signature = stage + "_root_signature", params = stage + "_root_parameters";
            if (name.find("RootSignature") != std::string::npos) {
                if (!data.contains(signature) || data[signature] != get("pRootSignature")) data.erase(params);
                data[signature] = get("pRootSignature");
            } else {
                const auto slot = std::to_string(Id(args, "RootParameterIndex"));
                if (name.find("32BitConstant") != std::string::npos) {
                    auto& parameter = data[params][slot];
                    if (!parameter.is_object() || !parameter.contains("constants")) parameter = {{"constants", Json::object()}};
                    auto& constants = parameter["constants"];
                    const auto start = Id(args, "DestOffsetIn32BitValues");
                    const auto values = get("pSrcData");
                    if (values.is_array()) for (size_t i = 0; i < values.size(); ++i) constants[std::to_string(start + i)] = values[i];
                    else if (args.contains("SrcData")) constants[std::to_string(start)] = args["SrcData"];
                    else parameter["unresolved_write"] = args;
                } else data[params][slot] = args;
            }
        } else if (name == "IASetPrimitiveTopology") data["topology"] = get("PrimitiveTopology");
        else if (name == "IASetIndexBuffer") data["index_buffer"] = get("pView");
        else if (name == "IASetVertexBuffers") {
            const auto base = Id(args, "StartSlot");
            const auto views = get("pViews");
            if (views.is_array()) for (size_t i = 0; i < views.size(); ++i) data["vertex_buffers"][std::to_string(base + i)] = views[i];
            else if (Id(args, "NumViews")) data.erase("vertex_buffers");
        } else if (name == "RSSetViewports") data["viewports"] = get("pViewports");
        else if (name == "RSSetScissorRects") data["scissors"] = get("pRects");
        else if (name == "OMSetRenderTargets" || name == "BeginRenderPass") {
            auto colors = Json::array();
            if (name == "BeginRenderPass") {
                const auto views = get("pRenderTargets");
                if (views.is_array()) for (const auto& view : views) colors.push_back(Target(view.value("cpuDescriptor", Json{})));
                const auto depth = get("pDepthStencil");
                data["depth_target"] = Target(depth.is_object() ? depth.value("cpuDescriptor", Json{}) : Json{});
                data["render_pass"] = cmd.block;
            } else {
                const auto views = get("pRenderTargetDescriptors");
                if (views.is_array()) {
                    if (get("RTsSingleHandleToDescriptorRange") == true && !views.empty()) {
                        for (uint64_t i = 0; i < std::min<uint64_t>(Id(args, "NumRenderTargetDescriptors"), 8); ++i) colors.push_back(Target(views[0], i));
                    } else for (const auto& view : views) colors.push_back(Target(view));
                }
                data["depth_target"] = Target(get("pDepthStencilDescriptor"));
            }
            data["render_targets"] = std::move(colors);
        } else if (name == "EndRenderPass") data.erase("render_pass");
    }
    static std::optional<DrawCounts> Count(const Command& cmd, const Json& state) {
        const bool indexed = cmd.name == "DrawIndexedInstanced";
        if (!indexed && cmd.name != "DrawInstanced") return {};
        const auto key = indexed ? "IndexCountPerInstance" : "VertexCountPerInstance";
        if (!cmd.args.contains(key) || !cmd.args.contains("InstanceCount")) return {};
        DrawCounts count{Id(cmd.args, key), {}, uint32_t(Id(cmd.args, "InstanceCount")), indexed};
        const auto topology = Str(state, "topology");
        if (topology == "D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST") count.triangles = (count.elements / 3) * count.instances;
        if (!indexed && topology == "D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP") count.triangles = (count.elements - std::min<uint64_t>(2, count.elements)) * count.instances;
        return count;
    }
    void Walk(const Recording& recording, Binding& state, const Event& submitEvent, uint64_t submit, size_t slot,
              uint64_t& ordinal, const Invocation& parent, const std::optional<Invocation>& child, uint64_t bundleBlock, bool exact) {
        if (child && recording.pipeline) { state.data["pipeline"] = recording.pipeline; state.snapshot.reset(); }
        for (const auto& cmd : recording.commands) {
            if (cancel_ && cancel_->load()) throw std::runtime_error("Import cancelled");
            if (IsBinding(cmd.name)) { Bind(state, cmd); continue; }
            if (cmd.name == "ExecuteBundle") {
                const auto bundle = Id(cmd.args, "pCommandList");
                const auto found = recordings_.find(bundle);
                if (child || found == recordings_.end() || !found->second.closed) {
                    exact = false; state.data = Json::object(); state.snapshot.reset(); continue;
                }
                const auto& rec = found->second;
                const bool bundleExact = unreliable_.count(bundle) == 0;
                Walk(rec, state, submitEvent, submit, slot, ordinal, parent,
                     Invocation{bundle, rec.block, rec.generation, cmd.block, 0}, cmd.block, exact && bundleExact);
                exact = exact && bundleExact;
                continue;
            }
            auto& event = capture_.events.at(cmd.event);
            if (!state.snapshot) state.snapshot = std::make_shared<const Json>(state.data);
            if (!event.state) { event.state = state.snapshot; event.pipeline = Id(state.data, "pipeline"); event.drawCounts = Count(cmd, state.data); }
            Execution execution;
            execution.event = cmd.event; execution.frame = submitEvent.frame; execution.submit = submitEvent.block;
            execution.begin = recording.block; execution.generation = recording.generation; execution.primary = !child;
            execution.invocations = {parent}; execution.invocationPath = {parent.commandBuffer};
            if (child) { execution.invocations.push_back(*child); execution.invocationPath.push_back(child->commandBuffer); }
            execution.d3d12State = state.snapshot;
            const bool counted = DumpDraw(cmd.name);
            const auto limit = uint64_t(std::numeric_limits<int32_t>::max());
            if (counted && exact && submit <= limit && slot <= limit && ordinal <= limit)
                execution.d3d12Dump = D3D12DumpSelector{uint32_t(submit), uint32_t(slot), uint32_t(ordinal), bundleBlock ? bundleBlock : cmd.block};
            else execution.unavailable = counted ? "The D3D12 recording cannot be matched exactly to the backend selector" :
                                                   "The pinned D3D12 backend does not count this command for resource readback";
            if (counted) ++ordinal;
            capture_.executions.push_back(std::move(execution));
        }
    }
    Capture& capture_;
    const std::atomic_bool* cancel_;
    uint64_t submit_ = 0;
    std::unordered_map<uint64_t, Recording> recordings_;
    std::unordered_map<uint64_t, uint64_t> generations_;
    std::unordered_set<uint64_t> unreliable_;
    std::map<std::pair<uint64_t, uint64_t>, Json> views_;
};
} // namespace
Json Execution::DumpRequest() const {
    if (!valid) throw std::runtime_error(unavailable);
    if (!begin || !submit) throw std::runtime_error("Execution has no resolved command-buffer recording/submission");
    Json result{{"BeginCommandBuffer", Json::array()}, {"QueueSubmit", Json::array()}};
    if (invocations.empty()) {
        if (!primary) throw std::runtime_error("Secondary invocation context is unavailable");
        result["BeginCommandBuffer"].push_back(begin); result["QueueSubmit"].push_back(submit);
    } else for (auto it = invocations.rbegin(); it != invocations.rend(); ++it) {
        if (!it->begin) throw std::runtime_error("A command-buffer recording in this invocation is unresolved");
        result["BeginCommandBuffer"].push_back(it->begin); result["QueueSubmit"].push_back(submit);
    }
    return result;
}
Json Capture::ReadEvent(size_t i) const {
    const auto& e = events.at(i);
    std::ifstream input(jsonl, std::ios::binary);
    input.seekg(static_cast<std::streamoff>(e.offset));
    std::string line;
    if (!ReadLine(input, line)) throw std::runtime_error("Capture record is no longer readable");
    return Json::parse(line);
}
void ReadIndexedGlesDrawCounts(Capture& capture, const std::atomic_bool* cancel) {
    if (!capture.IsGlTrace()) return;
    std::ifstream input(capture.jsonl, std::ios::binary);
    std::string line;
    for (auto& event : capture.events) {
        if (!event.draw || event.name.rfind("glDispatch", 0) == 0 || event.name.find("Indirect") != std::string::npos) continue;
        if (cancel && cancel->load()) throw std::runtime_error("GLES draw count read cancelled");
        input.seekg(static_cast<std::streamoff>(event.offset));
        if (!ReadLine(input, line)) throw std::runtime_error("Indexed GLES draw record is no longer readable");
        const auto record = Json::parse(line);
        const auto& call = record.at("function");
        if (const auto args = call.find("args"); args != call.end() && args->is_object())
            event.drawCounts = CountGlesDraw(event.name, *args);
    }
}
std::string Capture::SearchText(size_t index) const {
    const auto& event = events.at(index);
    std::string text = std::to_string(event.block) + " " + event.name + " " + event.label;
    if (!event.receiverType.empty()) text += " " + event.receiverType + "::" + event.name;
    const auto pipeline = objects.find(event.pipeline);
    if (pipeline != objects.end()) text += " " + pipeline->second.name;
    for (const auto id : event.objects) {
        text += " " + std::to_string(id);
        const auto object = objects.find(id);
        if (object != objects.end()) text += " " + object->second.name;
    }
    return text;
}
std::string Capture::ModuleEditLimitation(uint64_t module) const {
    if (IsD3D12()) return "Shader editing and replacement are unavailable for D3D12 captures.";
    if (!module) return "Inline and shader-object replacement identities are not validated; an ordinary captured shader module is required.";
    for (const auto& event : events) if (event.name.find("PipelineBinar") != std::string::npos)
        return "Captured pipeline binaries may bypass shader replacement. Editing is disabled for this capture until binary invalidation is validated.";
    bool referenced = false;
    for (const auto& [pipeline, stages] : pipelines) {
        if (std::none_of(stages.begin(), stages.end(), [&](const auto& stage) { return stage.module == module; })) continue;
        referenced = true;
        const auto info = pipelineInfo.find(pipeline);
        if (info == pipelineInfo.end()) return "Referencing pipeline creation information is unavailable; replacement scope cannot be verified.";
        const auto text = info->second.dump();
        for (const auto token : {"PIPELINE_LIBRARY_CREATE_INFO", "GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO", "PIPELINE_BINARY_INFO", "SHADER_MODULE_CREATE_INFO"})
            if (text.find(token) != std::string::npos) return "A referencing pipeline uses an unvalidated library, inline module, or binary path. Editing is disabled for this module.";
    }
    return referenced ? "" : "No verified ordinary pipeline reference exists for this module.";
}
Json Capture::DumpRequest(size_t index) const {
    const auto& execution = executions.at(index);
    if (IsD3D12()) {
        if (!execution.d3d12Dump) throw std::runtime_error(execution.unavailable.empty() ? "D3D12 execution has no verified readback selector" : execution.unavailable);
        const auto& selector = *execution.d3d12Dump;
        return {{"api", "d3d12"}, {"submit", selector.submit}, {"command", selector.list}, {"draw_call", selector.draw},
                {"block_index", selector.backendDrawBlock}, {"execute_block_index", execution.submit},
                {"recorded_block_index", events.at(execution.event).block}};
    }
    auto request = execution.DumpRequest();
    const auto& event = events.at(execution.event);
    // Upstream selectors identify calls and submissions, but not two identical
    // CB references inside a single submit/execute array. Never pick a neighbor.
    for (size_t other = 0; other < executions.size(); ++other) {
        if (other == index || executions[other].event != execution.event || executions[other].submit != execution.submit) continue;
        const auto& contexts = executions[other].invocations;
        if (contexts.size() != execution.invocations.size()) continue;
        bool same = true;
        for (size_t level = 0; level < contexts.size(); ++level)
            same &= contexts[level].begin == execution.invocations[level].begin && contexts[level].execute == execution.invocations[level].execute;
        if (same) throw std::runtime_error("Repeated identical command-buffer references in one submission cannot be uniquely selected by this replay backend");
    }
    const bool dispatch = event.name.rfind("vkCmdDispatch", 0) == 0;
    const char* operation = dispatch ? "Dispatch" : "Draw";
    request[operation] = Json::array(); request["RenderPass"] = Json::array();
    const auto contexts = execution.invocations.empty() ? std::vector<Invocation>{{event.commandBuffer, execution.begin, execution.generation, 0, 0, execution.renderScope}} : execution.invocations;
    bool scope = false;
    for (size_t n = contexts.size(); n > 0; --n) {
        const auto level = n - 1;
        request[operation].push_back(level == contexts.size() - 1 ? Json::array({event.block}) : Json::array());
        request["RenderPass"].push_back(Json::array({contexts[level].renderScope}));
        scope |= contexts[level].renderScope.size() >= 2;
        if (contexts.size() > 1) {
            if (!request.contains("ExecuteCommands")) request["ExecuteCommands"] = Json::array();
            request["ExecuteCommands"].push_back(level + 1 < contexts.size() ?
                Json::array({Json::array({contexts[level + 1].execute, contexts[level + 1].begin})}) : Json::array({Json::array()}));
        }
    }
    if (!dispatch && !scope) throw std::runtime_error("Draw has no complete resolved render scope");
    if (dispatch) request.erase("RenderPass");
    return request;
}

std::shared_ptr<Capture> ReadCapture(const std::filesystem::path& file, const std::atomic_bool* cancel, bool d3d12) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open converted capture: " + file.u8string());
    auto capture = std::make_shared<Capture>();
    capture->jsonl = file;
    capture->source = file;
    if (d3d12) capture->header["api"] = "d3d12";
    StateTracker state(*capture);
    D3D12Tracker dx(*capture, cancel);
    std::unordered_map<uint64_t, uint64_t> boundGraphics, boundCompute;
    struct Recording {
        uint64_t begin = 0, generation = 0;
        size_t currentScope = static_cast<size_t>(-1);
        std::vector<std::vector<uint64_t>> scopes;
        struct Command { size_t event; size_t scope; std::vector<uint64_t> secondary; std::vector<uint64_t> versions; };
        std::vector<Command> commands;
    };
    std::unordered_map<uint64_t, Recording> recordings;
    std::unordered_map<uint64_t, uint64_t> commandPools, versions;
    uint32_t frame = 1, markerFrame = 1;
    uint64_t warmupFrames = 0;
    uint64_t glFbo = 0, glProgram = 0;
    std::string glMarker;
    struct GlBindings { uint64_t fbo = 0, program = 0; std::string marker; };
    std::unordered_map<std::string, GlBindings> glContexts;
    std::unordered_map<uint64_t, std::string> glCurrentContexts;
    std::string glContext;
    std::shared_ptr<const Json> glState;
    bool glStateDirty = true;
    size_t lineNumber = 0;
    std::string line;
    for (;;) {
        if (cancel && cancel->load()) throw std::runtime_error("Import cancelled");
        const auto offset = input.tellg();
        if (!ReadLine(input, line)) break;
        ++lineNumber;
        if (line.empty() || line == "\r") continue;
        if (line.size() > 64 * 1024 * 1024) throw std::runtime_error("Capture record exceeds 64 MiB limit");
        Json record;
        try { record = Json::parse(line); }
        catch (const Json::exception& e) {
            throw std::runtime_error("Invalid JSONL at line " + std::to_string(lineNumber) + ": " + e.what());
        }
        if (record.contains("header")) {
            capture->header = record["header"];
            if (d3d12) capture->header["api"] = "d3d12";
            if (capture->IsGles()) {
                capture->android = true;
                const auto replay = capture->header.value("replay", Json::object());
                warmupFrames = replay.value("indexed_window", false) ? 0 : replay.value("warmup_frames", uint64_t{0});
            }
            continue;
        }
        if (record.contains("state") && record["state"].is_object()) {
            const auto marker = record["state"].value("marker_type", std::string{});
            if (marker != "BeginMarker" && marker != "EndMarker") throw std::runtime_error("Unknown state snapshot marker");
            capture->header["inspector_snapshot_application_frame"] = Id(record["state"], "frame_number");
            continue;
        }
        if (record.contains("frame")) {
            const auto& marker = record["frame"];
            if (marker.value("marker_type", std::string{}) == "EndMarker") {
                const auto number = Id(marker, "frame_number");
                if (markerFrame == UINT32_MAX) throw std::runtime_error("Capture-relative frame number exceeds supported range");
                capture->header["inspector_application_frames"][std::to_string(markerFrame)] = number;
                frame = ++markerFrame;
            }
            continue;
        }
        if (!record.contains("index")) throw std::runtime_error("Missing block index at line " + std::to_string(lineNumber));
        const char* kind = record.contains("function") ? "function" : record.contains("method") ? "method" : record.contains("meta") ? "meta" : nullptr;
        Event event;
        event.block = Id(record, "index");
        event.offset = static_cast<uint64_t>(offset);
        if (!capture->events.empty() && event.block <= capture->events.back().block)
            throw std::runtime_error("Non-increasing block index at line " + std::to_string(lineNumber));
        event.frame = capture->IsGles() ? (uint64_t(frame) <= warmupFrames ? 0u : static_cast<uint32_t>(uint64_t(frame) - warmupFrames)) : frame;
        if (kind && capture->IsD3D12()) {
            const auto& call = record[kind];
            event.name = Str(call, "name", kind);
            event.thread = Id(call, "thread");
            dx.Call(event, call);
            capture->events.push_back(std::move(event));
            continue;
        }
        if (kind) {
            const auto& call = record[kind];
            event.name = call.value("name", std::string(kind));
            if (event.name == "vkCreateAndroidSurfaceKHR") capture->android = true;
            event.thread = Id(call, "thread");
            const auto args = call.value("args", Json::object());
            if (event.name == "vkCreateDevice" && args.contains("pCreateInfo") && args["pCreateInfo"].is_object()) {
                const auto extensions = args["pCreateInfo"].value("ppEnabledExtensionNames", Json::array());
                if (extensions.is_array()) for (const auto& extension : extensions)
                    if (extension.is_string() && extension.get<std::string>().rfind("VK_ANDROID_", 0) == 0) capture->android = true;
            }
            event.commandBuffer = Id(args, "commandBuffer");
            if (event.name == "vkAllocateCommandBuffers" && args.value("pCommandBuffers", Json{}).is_array()) {
                const auto pool = Id(args.value("pAllocateInfo", Json::object()), "commandPool");
                for (const auto& cb : args["pCommandBuffers"]) if (cb.is_number_unsigned() || cb.is_number_integer()) commandPools[cb.get<uint64_t>()] = pool;
            }
            if (event.name == "vkFreeCommandBuffers" && args.value("pCommandBuffers", Json{}).is_array()) {
                for (const auto& cb : args["pCommandBuffers"]) if (cb.is_number_unsigned() || cb.is_number_integer()) {
                    const auto id = cb.get<uint64_t>(); recordings.erase(id); commandPools.erase(id); boundGraphics.erase(id); boundCompute.erase(id);
                }
            }
            if (event.name == "vkBeginCommandBuffer" || event.name == "vkResetCommandBuffer") {
                boundGraphics.erase(event.commandBuffer);
                boundCompute.erase(event.commandBuffer);
                auto& recording = recordings[event.commandBuffer];
                const auto generation = ++versions[event.commandBuffer];
                recording = {}; recording.generation = generation;
                if (event.name == "vkBeginCommandBuffer") recording.begin = event.block;
            }
            if (event.name == "vkResetCommandPool" || event.name == "vkDestroyCommandPool") {
                const auto pool = Id(args, "commandPool");
                for (const auto& [cb, owningPool] : commandPools) if (owningPool == pool) {
                    recordings.erase(cb); boundGraphics.erase(cb); boundCompute.erase(cb);
                }
            }
            auto& recording = recordings[event.commandBuffer];
            const bool renderBegin = event.name == "vkCmdBeginRenderPass" || event.name == "vkCmdBeginRenderPass2" ||
                event.name == "vkCmdBeginRenderPass2KHR" || event.name == "vkCmdBeginRendering" || event.name == "vkCmdBeginRenderingKHR";
            const bool renderEnd = event.name == "vkCmdEndRenderPass" || event.name == "vkCmdEndRenderPass2" ||
                event.name == "vkCmdEndRenderPass2KHR" || event.name == "vkCmdEndRendering" || event.name == "vkCmdEndRenderingKHR";
            if (renderBegin) {
                recording.currentScope = recording.scopes.size();
                recording.scopes.push_back({event.block});
            } else if (recording.currentScope != static_cast<size_t>(-1) &&
                (renderEnd || event.name.rfind("vkCmdNextSubpass", 0) == 0)) {
                recording.scopes[recording.currentScope].push_back(event.block);
                if (renderEnd) recording.currentScope = static_cast<size_t>(-1);
            }
            if (event.name == "vkCmdBindPipeline") {
                const auto point = args.value("pipelineBindPoint", Json{});
                const bool compute = (point.is_string() && point.get<std::string>().find("COMPUTE") != std::string::npos) || point == 1;
                (compute ? boundCompute : boundGraphics)[event.commandBuffer] = Id(args, "pipeline");
            }
            if (event.name == "vkCmdBindShadersEXT") { boundGraphics.erase(event.commandBuffer); boundCompute.erase(event.commandBuffer); }
            const bool draw = event.name.rfind("vkCmdDraw", 0) == 0;
            const bool dispatch = event.name.rfind("vkCmdDispatch", 0) == 0;
            event.draw = draw || dispatch;
            const auto result = call.value("return", Json{});
            const bool successful = !(result.is_string() && result.get<std::string>().rfind("VK_ERROR", 0) == 0) &&
                !(result.is_number_integer() && result.get<int64_t>() < 0);
            state.Observe(event, args, successful);
            if (event.draw) {
                const auto& bindings = dispatch ? boundCompute : boundGraphics;
                const auto it = bindings.find(event.commandBuffer);
                if (it != bindings.end()) event.pipeline = it->second;
                recording.commands.push_back({capture->events.size(), recording.currentScope, {}});
            }
            if (event.name == "vkCmdExecuteCommands" && args.contains("pCommandBuffers") && args["pCommandBuffers"].is_array()) {
                Recording::Command command{capture->events.size(), recording.currentScope, args["pCommandBuffers"].get<std::vector<uint64_t>>(), {}};
                for (const auto cb : command.secondary) command.versions.push_back(versions[cb]);
                recording.commands.push_back(std::move(command));
            }
            if (event.name == "vkQueueSubmit" || event.name == "vkQueueSubmit2" || event.name == "vkQueueSubmit2KHR") {
                std::function<void(uint64_t, std::vector<Invocation>, uint64_t, uint32_t)> execute;
                execute = [&](uint64_t cb, std::vector<Invocation> path, uint64_t call, uint32_t ordinal) {
                    const auto found = recordings.find(cb);
                    if (found == recordings.end() || !found->second.begin) {
                        capture->limitations.push_back("Submission " + std::to_string(event.block) + " references an unavailable/reset command buffer " + std::to_string(cb)); return;
                    }
                    if (path.size() >= 32 || std::any_of(path.begin(), path.end(), [&](const auto& context) { return context.commandBuffer == cb; }))
                        throw std::runtime_error("Invalid recursive secondary command-buffer invocation");
                    const bool primary = path.empty();
                    const auto& gen = found->second;
                    for (const auto& cmd : gen.commands) {
                        auto contexts = path;
                        Invocation context{cb, gen.begin, gen.generation, call, ordinal, {}};
                        if (cmd.scope < gen.scopes.size()) context.renderScope = gen.scopes[cmd.scope];
                        const auto& recorded = capture->events[cmd.event];
                        if (recorded.state) context.renderTargets = recorded.state->value("renderTargets", Json{});
                        contexts.push_back(std::move(context));
                        if (!cmd.secondary.empty()) {
                            for (size_t child = 0; child < cmd.secondary.size(); ++child) {
                                const auto secondary = cmd.secondary[child];
                                if (child >= cmd.versions.size() || versions[secondary] != cmd.versions[child]) {
                                    capture->limitations.push_back("Secondary recording changed after vkCmdExecuteCommands at block " + std::to_string(capture->events[cmd.event].block)); continue;
                                }
                                execute(secondary, contexts, capture->events[cmd.event].block, static_cast<uint32_t>(child));
                            }
                        } else {
                            Execution execution;
                            execution.event = cmd.event; execution.submit = event.block; execution.begin = gen.begin;
                            execution.generation = gen.generation; execution.frame = frame;
                            execution.invocations = std::move(contexts); execution.primary = primary;
                            for (const auto& invocation : execution.invocations) execution.invocationPath.push_back(invocation.commandBuffer);
                            if (cmd.scope < gen.scopes.size()) execution.renderScope = gen.scopes[cmd.scope];
                            state.Resolve(execution, recorded);
                            capture->executions.push_back(std::move(execution));
                        }
                    }
                };
                auto submits = args.value("pSubmits", Json::array());
                if (submits.is_object()) submits = Json::array({submits});
                if (submits.is_array()) for (const auto& submit : submits) {
                    const auto buffers = submit.value("pCommandBuffers", Json::array());
                    uint32_t ordinal = 0;
                    if (buffers.is_array()) for (const auto& cb : buffers) if (cb.is_number()) execute(cb.get<uint64_t>(), {}, 0, ordinal++);
                    for (const auto& info : submit.value("pCommandBufferInfos", Json::array())) execute(Id(info, "commandBuffer"), {}, 0, ordinal++);
                }
            }
            if (event.name == "vkCreateGraphicsPipelines" || event.name == "vkCreateComputePipelines") {
                const auto infos = args.value("pCreateInfos", Json::array());
                const auto handles = args.value("pPipelines", Json::array());
                if (infos.is_array() && handles.is_array()) {
                    for (size_t i = 0; i < std::min(infos.size(), handles.size()); ++i) {
                        if (!handles[i].is_number_unsigned() && !handles[i].is_number_integer()) continue;
                        auto stages = infos[i].value("pStages", Json::array());
                        if (infos[i].contains("stage")) stages = Json::array({infos[i]["stage"]});
                        for (const auto& stage : stages) {
                            capture->pipelines[handles[i].get<uint64_t>()].push_back({Id(stage, "module"),
                                Stage(stage.value("stage", Json{})), stage.value("pName", std::string("main")), stage.value("pSpecializationInfo", Json{})});
                        }
                    }
                }
            }
            if (event.name == "vkQueuePresentKHR" || IsGlFrameBoundary(event.name)) ++frame;
            if (capture->IsGlTrace()) {
                const char* api = capture->IsDesktopGl() ? "OpenGL" : "OpenGL ES";
                const auto returned = call.value("return", Json{});
                if ((event.name == "eglMakeCurrent" && returned == true) ||
                    (event.name == "CGLSetCurrentContext" && (returned == "kCGLNoError" || returned == 0))) {
                    glCurrentContexts[event.thread] = args.value("ctx", Json{}).dump();
                } else if (event.name == "wglMakeCurrent" || event.name == "wglMakeContextCurrentARB" ||
                           event.name == "wglMakeContextCurrentEXT") {
                    if (returned == true || returned == 1 || returned == "TRUE")
                        glCurrentContexts[event.thread] = args.value("hglrc", Json{}).dump();
                } else if (event.name == "glXMakeCurrent" || event.name == "glXMakeContextCurrent") {
                    if (returned == true || returned == 1)
                        glCurrentContexts[event.thread] = args.value("ctx", Json{}).dump();
                }
                const auto current = glCurrentContexts.find(event.thread);
                const auto context = current != glCurrentContexts.end() ? current->second : "unknown-thread-" + std::to_string(event.thread);
                if (context != glContext) {
                    glContext = context;
                    const auto& bindings = glContexts[glContext];
                    glFbo = bindings.fbo; glProgram = bindings.program; glMarker = bindings.marker;
                    glStateDirty = true;
                }
                if (event.name == "glBindFramebuffer") {
                    const auto target = Str(args, "target");
                    if (target == "GL_FRAMEBUFFER" || target == "GL_DRAW_FRAMEBUFFER" || args.value("target", Json{}) == 0x8D40 || args.value("target", Json{}) == 0x8CA9) {
                        const auto nextFbo = Id(args, "framebuffer");
                        if (nextFbo != glFbo) { glFbo = nextFbo; glStateDirty = true; }
                    }
                } else if (event.name == "glUseProgram") {
                    const auto nextProg = Id(args, "program");
                    if (nextProg != glProgram) { glProgram = nextProg; glStateDirty = true; }
                    if (glProgram && !capture->pipelineInfo.count(glProgram)) {
                        capture->pipelineInfo[glProgram] = {{"api", api}, {"program", glProgram}};
                        capture->objects[glProgram] = {"GLProgram", "Program " + std::to_string(glProgram), event.block, 0, {{"program", glProgram}}};
                        // Program identity is known; shader stages are not known until attachments are recorded.
                        capture->pipelines.try_emplace(glProgram);
                    }
                } else if (event.name == "glCreateShader" && call.contains("return")) {
                    const auto id = Id(call, "return");
                    const auto type = Str(args, "type", "GL_FRAGMENT_SHADER");
                    if (id) capture->objects[id] = {"GLShader", "Shader " + std::to_string(id) + " (" + type + ")", event.block, 0, {{"type", type}}};
                } else if (event.name == "glShaderSource") {
                    const auto id = Id(args, "shader");
                    auto& obj = capture->objects[id];
                    if (obj.type.empty()) { obj.type = "GLShader"; obj.name = "Shader " + std::to_string(id); obj.created = event.block; }
                    obj.createInfo["source"] = Str(args, "string", Str(args, "arg2"));
                } else if (event.name == "glAttachShader") {
                    const auto prog = Id(args, "program"), sh = Id(args, "shader");
                    if (prog && sh) {
                        const auto type = Str(capture->objects[sh].createInfo, "type");
                        const std::string stageName = type.find("VERTEX") != std::string::npos ? "VK_SHADER_STAGE_VERTEX_BIT" :
                            type.find("COMPUTE") != std::string::npos ? "VK_SHADER_STAGE_COMPUTE_BIT" : "VK_SHADER_STAGE_FRAGMENT_BIT";
                        auto& list = capture->pipelines[prog];
                        list.erase(std::remove_if(list.begin(), list.end(), [&](const ShaderStage& s) { return s.module == prog; }), list.end());
                        list.push_back({sh, stageName, "main", Json::object()});
                        capture->pipelineInfo[prog] = {{"api", api}, {"program", prog}};
                    }
                } else if (event.name == "glPushGroupMarkerEXT" || event.name == "glPushDebugGroupKHR" || event.name == "glPushDebugGroup") {
                    glMarker = Str(args, "marker", Str(args, "message"));
                    glStateDirty = true;
                }
                glContexts[glContext] = {glFbo, glProgram, glMarker};
                const bool glDraw = event.name.rfind("glDrawElements", 0) == 0 || event.name.rfind("glDrawArrays", 0) == 0 ||
                    event.name.rfind("glDrawRangeElements", 0) == 0 || event.name.rfind("glMultiDrawArrays", 0) == 0 ||
                    event.name.rfind("glMultiDrawElements", 0) == 0;
                const bool glDispatch = event.name.rfind("glDispatchCompute", 0) == 0;
                event.commandBuffer = glFbo;
                event.pipeline = glProgram;
                if (glStateDirty) {
                    glState = std::make_shared<const Json>(Json{{"dynamic", {{"framebuffer", glFbo}, {"program", glProgram}, {"marker", glMarker}, {"context", glContext}}}});
                    glStateDirty = false;
                }
                event.state = glState;
                if (glDraw || glDispatch) {
                    event.draw = true;
                    if (glDraw) event.drawCounts = CountGlesDraw(event.name, args);
                    event.label = "FBO " + std::to_string(glFbo) + " / Program " + std::to_string(glProgram) + (glMarker.empty() ? "" : " / " + glMarker);
                    if (glProgram) event.objects.push_back(glProgram);
                    Execution exec;
                    exec.event = capture->events.size();
                    exec.submit = event.frame;
                    exec.begin = glFbo + 1;
                    exec.generation = 1;
                    exec.frame = event.frame;
                    exec.renderScope = {glFbo, glFbo};
                    exec.invocations = {{glFbo, glFbo + 1, 1, 0, 0, {glFbo}}};
                    exec.primary = true;
                    exec.valid = false;
                    exec.unavailable = capture->IsDesktopGl() ? "Desktop glretrace supplies frame and draw previews." :
                        "GLES resources require owned device replay; static trace browsing does not contain GPU readbacks.";
                    exec.notes.push_back(std::string(api) + " draw call (FBO " + std::to_string(glFbo) + ", Program " + std::to_string(glProgram) + ")");
                    if (event.frame) capture->executions.push_back(std::move(exec));
                }
            }
        } else {
            event.name = record.contains("annotation") ? "Annotation" : "Capture metadata";
        }
        capture->events.push_back(std::move(event));
    }
    if (input.bad()) throw std::runtime_error("I/O failure reading capture");
    if (capture->events.empty()) throw std::runtime_error("Capture has no indexed events");
    capture->frames = capture->IsD3D12() && markerFrame > 1 ? markerFrame - 1 : capture->events.back().frame;
    if (capture->IsDesktopGl()) {
        // Calls after the final swap are normally application teardown.
        const auto lastFrame = std::max(1u, frame - 1);
        capture->frames = lastFrame;
        for (auto it = capture->events.rbegin(); it != capture->events.rend() && it->frame > lastFrame; ++it)
            it->frame = lastFrame;
        while (!capture->executions.empty() && capture->executions.back().frame > lastFrame)
            capture->executions.pop_back();
        capture->limitations.push_back("Desktop OpenGL replay provides frame and draw previews through glretrace. The call index describes recorded state.");
    } else if (capture->IsGles()) {
        capture->limitations.push_back("Bindings observed after recording starts do not reconstruct earlier context/resource contents. Mid-session apitrace slices are inspection-only without initial-state serialization.");
        capture->limitations.push_back("Program and framebuffer identity may be unknown before their first recorded bind; GL shader stages are shown only when shader attachments were recorded.");
    } else capture->limitations.push_back("Offline state describes recorded bindings and CPU descriptor values at submission. Cross-queue writes, aliasing, and device-address resource contents require replay validation.");
    if (std::any_of(capture->events.begin(), capture->events.end(), [](const auto& event) { return event.name == "vkCmdBindShadersEXT" || event.name == "vkCreateShadersEXT"; }))
        capture->limitations.push_back("Shader-object state and replacement identities are unavailable; raw calls remain inspectable.");
    return capture;
}
} // namespace gfx
