#include "analysis/mesh.h"
#include "analysis/d3d12_resources.h"
#include <charconv>
#include "shaders/metadata.h"
#include "core/artifacts.h"
#include <spirv_glsl.hpp>
#include <fstream>
#include <cmath>
#include <cstring>
#include <algorithm>
#include <limits>

namespace gfx {
namespace {
constexpr uint32_t kMaxVertices = 200000;
struct Format { unsigned bits, count, type; }; // type: UNORM,SNORM,USCALED,SSCALED,UINT,SINT,SFLOAT
Format Layout(uint32_t format) {
    if (format >= 98 && format <= 109) return {32, (format - 98) / 3 + 1, 4 + (format - 98) % 3};
    if (format >= 70 && format <= 97) return {16, (format - 70) / 7 + 1, (format - 70) % 7};
    if (format >= 9 && format <= 29) return {8, (format - 9) / 7 + 1, (format - 9) % 7};
    if (format >= 37 && format <= 42) return {8, 4, format - 37};
    if (format >= 44 && format <= 49) return {8, 4, format - 44};
    throw std::runtime_error("Packed, compressed, 64-bit or unknown vertex format is unavailable in this preview");
}
uint64_t Number(const Json& j, const char* key, uint64_t fallback = 0) {
    const auto found = j.find(key);
    return found != j.end() && found->is_number() ? found->get<uint64_t>() : fallback;
}
float Half(uint16_t value) {
    const auto sign = value >> 15, exponent = (value >> 10) & 31, mantissa = value & 1023;
    const float magnitude = exponent == 31 ? (mantissa ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity()) :
        exponent ? std::ldexp(1.0f + mantissa / 1024.0f, static_cast<int>(exponent) - 15) : std::ldexp(mantissa / 1024.0f, -14);
    return sign ? -magnitude : magnitude;
}
std::vector<uint8_t> Bytes(const std::filesystem::path& directory, const Json& object) {
    if (!object.value("compressedSize", Json{}).is_null()) throw std::runtime_error("Compressed mesh buffer is unsupported");
    const auto file = directory / std::filesystem::u8path(object.at("file").get<std::string>()).filename();
    if (std::filesystem::is_symlink(file) || std::filesystem::file_size(file) > 64 * 1024 * 1024) throw std::runtime_error("Mesh buffer is outside the supported 64 MiB limit");
    std::ifstream input(file, std::ios::binary); if (!input) throw std::runtime_error("Mesh buffer readback is missing");
    return {std::istreambuf_iterator<char>(input), {}};
}
uint32_t Topology(const Json& value) {
    if (value.is_number()) return value.get<uint32_t>();
    const std::string names[] = {"VK_PRIMITIVE_TOPOLOGY_POINT_LIST", "VK_PRIMITIVE_TOPOLOGY_LINE_LIST", "VK_PRIMITIVE_TOPOLOGY_LINE_STRIP", "VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST", "VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP", "VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN"};
    for (uint32_t i = 0; i < 6; ++i) if (value == names[i]) return i;
    throw std::runtime_error("This primitive topology requires an unsupported tessellation/adjacency path");
}
Json FindDraw(const Json& j, uint64_t block, uint64_t submit, unsigned depth = 0) {
    if (depth > 32) throw std::runtime_error("Mesh metadata nesting exceeds the supported limit");
    if (j.is_object() && Number(j, "drawIndex") == block && Number(j, "queueSubmitIndex") == submit) return j;
    if (j.is_structured()) for (const auto& child : j) if (child.is_structured()) { const auto found = FindDraw(child, block, submit, depth + 1); if (!found.is_null()) return found; }
    return {};
}
uint32_t FormatNumber(const Json& value) {
    if (value.is_number()) return value.get<uint32_t>();
    if (!value.is_string()) throw std::runtime_error("Missing vertex format");
    // Upstream emits numeric VkFormat for vertex attributes. Accept common named formats too.
    const auto text = value.get<std::string>();
    for (uint32_t f = 98; f <= 109; ++f) {
        const auto info = Layout(f); std::string name = "VK_FORMAT_R32";
        if (info.count > 1) name += "G32"; if (info.count > 2) name += "B32"; if (info.count > 3) name += "A32";
        name += info.type == 4 ? "_UINT" : info.type == 5 ? "_SINT" : "_SFLOAT";
        if (name == text) return f;
    }
    throw std::runtime_error("Unknown named vertex format: " + text);
}
void PostShader(MeshData& mesh, const std::filesystem::path& binary, const Json& draw, const std::filesystem::path& directory, const std::string& entry) {
    spirv_cross::CompilerGLSL shader(ReadSpirvBinary(binary)); shader.set_entry_point(entry, spv::ExecutionModelVertex);
    for (const auto capability : shader.get_declared_capabilities()) if (capability != spv::CapabilityShader && capability != spv::CapabilityMatrix)
        throw std::runtime_error("This vertex capability has not been validated for local post-VS evaluation");
    shader.update_active_builtins();
    if (!shader.has_active_builtin(spv::BuiltInPosition, spv::StorageClassOutput)) throw std::runtime_error("Vertex shader does not write Position");
    const auto active=shader.get_active_interface_variables();shader.set_enabled_interface_variables(active);
    const auto res = shader.get_shader_resources(active);
    if (!res.storage_buffers.empty() || !res.storage_images.empty() || !res.sampled_images.empty() || !res.separate_images.empty() ||
        !res.separate_samplers.empty() || !res.push_constant_buffers.empty() || !res.acceleration_structures.empty() || !res.atomic_counters.empty() || !res.subpass_inputs.empty())
        throw std::runtime_error("Post-VS preview requires unsupported storage/image/push-constant state; input geometry remains inspectable");
    for (const auto& builtin : res.builtin_inputs) if (shader.has_active_builtin(builtin.builtin, spv::StorageClassInput) &&
        builtin.builtin != spv::BuiltInVertexIndex && builtin.builtin != spv::BuiltInInstanceIndex && builtin.builtin != spv::BuiltInVertexId && builtin.builtin != spv::BuiltInInstanceId)
        throw std::runtime_error("Post-VS builtin input is not reconstructed for this path");
    std::vector<uint32_t> locations;
    for (const auto& attr : res.stage_inputs) {
        const auto location = shader.get_decoration(attr.id, spv::DecorationLocation);
        const auto& type = shader.get_type(attr.type_id);
        if (type.columns != 1 || !type.array.empty() || type.width != 32 || type.vecsize > 4) throw std::runtime_error("Matrix/array/64-bit shader input is unsupported");
        const auto found = std::find_if(mesh.attributes.begin(), mesh.attributes.end(), [&](const auto& a) { return a.location == location; });
        if (found == mesh.attributes.end()) throw std::runtime_error("Active vertex input location " + std::to_string(location) + " is unavailable. " + mesh.diagnostic);
        mesh.shaderInputs.push_back(location); locations.push_back(location);
    }
    for (mesh.idLocation = 0; mesh.idLocation < 16 && std::find(locations.begin(), locations.end(), mesh.idLocation) != locations.end(); ++mesh.idLocation) {}
    if (mesh.idLocation == 16) throw std::runtime_error("No free attribute slot is available for original vertex identities");
    const auto descriptors = draw.value("descriptors", Json::object());
    for (const auto& buffer : res.uniform_buffers) {
        if (!shader.get_type(buffer.type_id).array.empty() || mesh.uniforms.size() >= 12) throw std::runtime_error("Uniform descriptor arrays or more than 12 uniform blocks are unsupported");
        const auto set = shader.get_decoration(buffer.id, spv::DecorationDescriptorSet), binding = shader.get_decoration(buffer.id, spv::DecorationBinding);
        bool found = false;
        for (auto stage = descriptors.begin(); stage != descriptors.end(); ++stage) {
            if (stage.key().find("VERTEX") == std::string::npos && stage.key() != "vertex") continue;
            for (const auto& descriptor : stage.value()) if (Number(descriptor, "set") == set && Number(descriptor, "binding") == binding && descriptor.contains("file")) {
                if (Number(descriptor, "arrayIndex")) throw std::runtime_error("Descriptor arrays are unsupported in post-VS preview");
                auto bytes = Bytes(directory, descriptor);
                if (bytes.size() < shader.get_declared_struct_size(shader.get_type(buffer.base_type_id))) throw std::runtime_error("Uniform readback is truncated");
                mesh.uniforms.push_back({shader.get_name(buffer.base_type_id).empty() ? buffer.name : shader.get_name(buffer.base_type_id), std::move(bytes)}); found = true; break;
            }
            if (found) break;
        }
        if (!found) throw std::runtime_error("A vertex uniform-buffer readback is unavailable");
        shader.unset_decoration(buffer.id, spv::DecorationDescriptorSet); shader.unset_decoration(buffer.id, spv::DecorationBinding);
    }
    if (!shader.get_specialization_constants().empty()) throw std::runtime_error("Specialization constants require additional post-VS validation");
    auto options = shader.get_common_options(); options.version = 330; options.vulkan_semantics = false;
    options.enable_420pack_extension = false; options.vertex.fixup_clipspace = false; options.vertex.flip_vert_y = false;
    shader.set_common_options(options);
    auto source = shader.compile();
    for (size_t i=0;i<res.uniform_buffers.size();++i) mesh.uniforms[i].block = shader.get_remapped_declared_block_name(res.uniform_buffers[i].id);
    if (source.size() > 8 * 1024 * 1024) throw std::runtime_error("Reconstructed vertex source exceeds the local preview limit");
    auto replace = [&](const std::string& from, const std::string& to) { size_t pos = 0; while ((pos = source.find(from, pos)) != std::string::npos) { source.replace(pos, from.size(), to); pos += to.size(); } };
    replace("gl_VertexID", "gfx_original_vertex_id");
    replace("gl_InstanceID", "gfx_original_instance_id");
    const auto version = source.find('\n');
    source.insert(version + 1, "layout(location=" + std::to_string(mesh.idLocation) + ") in int gfx_original_vertex_id;\nuniform int gfx_original_instance_id;\n");
    mesh.vertexSource = std::move(source);
}
}
MeshPosition DecodeMeshAttribute(const std::vector<uint8_t>& bytes, size_t offset, uint32_t format) {
    const auto info = Layout(format); const size_t length = info.bits / 8 * info.count;
    if (offset > bytes.size() || length > bytes.size() - offset) throw std::runtime_error("Vertex attribute extends outside the replay buffer");
    MeshPosition result{0,0,0,1};
    for (unsigned c = 0; c < info.count; ++c) {
        uint32_t raw = 0; std::memcpy(&raw, bytes.data() + offset + c * info.bits / 8, info.bits / 8);
        const int64_t signedValue = info.bits == 8 ? static_cast<int8_t>(raw) : info.bits == 16 ? static_cast<int16_t>(raw) : static_cast<int32_t>(raw);
        if (info.type == 6) { if (info.bits == 32) std::memcpy(&result[c], &raw, 4); else if (info.bits == 16) result[c] = Half(static_cast<uint16_t>(raw)); else throw std::runtime_error("sRGB is not a supported vertex input format"); }
        else if (info.type == 0) result[c] = static_cast<float>(raw / (std::pow(2.0, info.bits) - 1));
        else if (info.type == 1) result[c] = std::max(-1.0f, static_cast<float>(signedValue / (std::pow(2.0, info.bits - 1) - 1)));
        else result[c] = info.type == 3 || info.type == 5 ? static_cast<float>(signedValue) : static_cast<float>(raw);
    }
    if(format>=44&&format<=49)std::swap(result[0],result[2]);
    return result;
}
std::vector<uint32_t> BuildMeshPrimitives(uint32_t topology, const std::vector<uint32_t>& sizes, uint32_t& primitiveSize) {
    primitiveSize = topology == 0 ? 1 : topology <= 2 ? 2 : 3;
    if (topology > 5) throw std::runtime_error("Unsupported mesh topology");
    std::vector<uint32_t> result; uint32_t base = 0;
    for (auto count : sizes) {
        if (topology == 0) for (uint32_t i = 0; i < count; ++i) result.push_back(base + i);
        if (topology == 1 || topology == 3) for (uint32_t i = 0; i + primitiveSize <= count; i += primitiveSize) for (uint32_t j = 0; j < primitiveSize; ++j) result.push_back(base + i + j);
        if (topology == 2) for (uint32_t i = 1; i < count; ++i) result.insert(result.end(), {base + i - 1, base + i});
        if (topology == 4) for (uint32_t i = 2; i < count; ++i) result.insert(result.end(), {base + i - 2 + ((i & 1) ? 1u : 0u), base + i - 1 - ((i & 1) ? 1u : 0u), base + i});
        if (topology == 5) for (uint32_t i = 2; i < count; ++i) result.insert(result.end(), {base, base + i - 1, base + i});
        base += count;
    }
    return result;
}
static MeshData DecodeMeshData(const Capture& capture, size_t occurrence, const std::filesystem::path& directory, const std::filesystem::path& binary, uint32_t instance, const std::atomic_bool* cancel, const Json& draw) {
    const auto& execution = capture.executions.at(occurrence); const auto& event = capture.events.at(execution.event);
    MeshData mesh; mesh.block = event.block; mesh.submit = execution.submit; mesh.pipeline = event.pipeline; mesh.instance = instance;
    auto cancelled = [&] { if (cancel && cancel->load()) throw std::runtime_error("Mesh readback cancelled"); }; cancelled();
    mesh.parameters = draw.at("parameters"); mesh.firstInstance = static_cast<uint32_t>(Number(mesh.parameters, "firstInstance"));
    if (instance >= Number(mesh.parameters, "instanceCount")) throw std::runtime_error("Selected instance is outside the draw");
    const auto info = capture.pipelineInfo.at(event.pipeline), input = draw.value("vertexInputState", Json::object());
    const auto dynamicInfo = info.value("pDynamicState", Json::object());
    const auto dynamicStates = dynamicInfo.is_object() ? dynamicInfo.value("pDynamicStates", Json::array()) : Json::array();
    auto dynamic = [&](uint32_t number, const char* label) {
        const std::string token(label);
        return std::any_of(dynamicStates.begin(), dynamicStates.end(), [number,token](const Json& item) { return item == number || (item.is_string() && item.get<std::string>().find(token) != std::string::npos); });
    };
    if (dynamic(1000267002,"PRIMITIVE_TOPOLOGY") || dynamic(1000377004,"PRIMITIVE_RESTART_ENABLE"))
        throw std::runtime_error("Dynamic topology/restart requires additional mesh state resolution");
    if (info.value("pVertexInputState", Json::object()).is_object() && !info.value("pVertexInputState", Json::object()).value("pNext", Json{}).is_null())
        throw std::runtime_error("Vertex-input extension/divisor state is not enabled for mesh preview");
    const auto assembly = info.value("pInputAssemblyState", Json::object());
    const auto topologyValue = assembly.value("topology", Json{}); const auto topology = Topology(topologyValue); mesh.topology = topologyValue.is_string() ? topologyValue.get<std::string>() : topologyValue.dump();
    const auto restartValue = assembly.value("primitiveRestartEnable", Json{}); const bool restart = restartValue == true || restartValue == 1 || restartValue == "VK_TRUE";
    const bool indexed = event.name.find("DrawIndexed") != std::string::npos;
    const auto count = Number(mesh.parameters, indexed ? "indexCount" : "vertexCount");
    if (!count || count > kMaxVertices) throw std::runtime_error("Mesh draw is empty or exceeds the 200,000-vertex preview limit");
    std::vector<uint32_t> segments{0};
    if (indexed) {
        const auto index = input.at("indexBuffer"); const auto type = index.value("indexType", std::string{});
        const unsigned width = type.find("UINT16") != std::string::npos ? 2 : type.find("UINT32") != std::string::npos ? 4 : type.find("UINT8") != std::string::npos ? 1 : 0;
        if (!width) throw std::runtime_error("Unsupported index type");
        const auto bytes = Bytes(directory, index); const auto first = Number(mesh.parameters, "firstIndex");
        if (first > bytes.size() / width || count > bytes.size() / width - first) throw std::runtime_error("Index readback does not cover the draw");
        for (uint64_t i = 0; i < count; ++i) {
            uint32_t id = 0; std::memcpy(&id, bytes.data() + (first + i) * width, width);
            if (restart && id == (width == 4 ? UINT32_MAX : (1u << (width * 8)) - 1)) { segments.push_back(0); continue; }
            const auto adjusted = int64_t(id) + mesh.parameters.value("vertexOffset", int64_t(0));
            if (adjusted < 0 || adjusted > INT32_MAX) throw std::runtime_error("Vertex identity is outside the supported range");
            mesh.vertexIds.push_back(static_cast<uint32_t>(adjusted)); ++segments.back();
        }
    } else for (uint32_t i = 0; i < count; ++i) { const auto id = Number(mesh.parameters, "firstVertex") + i; if (id > INT32_MAX) throw std::runtime_error("Vertex identity exceeds supported range"); mesh.vertexIds.push_back(static_cast<uint32_t>(id)); ++segments.back(); }
    mesh.primitiveIndices = BuildMeshPrimitives(topology, segments, mesh.primitiveSize);
    if (mesh.vertexIds.empty()) throw std::runtime_error("The draw contains no vertices after primitive restart");
    if (input.value("attributes", Json::array()).size() > 32) throw std::runtime_error("Mesh preview supports at most 32 vertex attributes");
    for (const auto& attr : input.value("attributes", Json::array())) {
        try {
            MeshAttribute decoded; decoded.location = static_cast<uint32_t>(Number(attr, "location")); decoded.binding = static_cast<uint32_t>(Number(attr, "binding"));
            const auto format = FormatNumber(attr.at("format")); const auto layout = Layout(format); decoded.format = "VkFormat " + std::to_string(format);
            decoded.integer = layout.type == 4 || layout.type == 5; decoded.signedInteger = layout.type == 5;
            Json binding, buffer;
            for (const auto& item : input.value("bindings", Json::array())) if (Number(item, "binding") == decoded.binding) binding = item;
            for (const auto& item : input.value("vertexBuffers", Json::array())) if (Number(item, "vertexBufferBinding") == decoded.binding) buffer = item;
            if (binding.is_null() || buffer.is_null() || !event.state) throw std::runtime_error("Vertex binding readback is unavailable");
            const auto recorded = event.state->at("vertexBuffers").at(std::to_string(decoded.binding));
            const auto bytes = Bytes(directory, buffer); auto stride = Number(binding, "stride");
            if (dynamic(1000267005,"VERTEX_INPUT_BINDING_STRIDE")) {
                if (!recorded.value("pStrides", Json{}).is_number()) throw std::runtime_error("Dynamic vertex stride was not recorded for this binding");
                stride = Number(recorded,"pStrides");
            }
            const bool instanced = binding.value("inputRate", Json{}) == "VK_VERTEX_INPUT_RATE_INSTANCE" || binding.value("inputRate", Json{}) == 1;
            for (const auto id : mesh.vertexIds) {
                if ((decoded.values.size() & 1023) == 0) cancelled();
                const auto element = instanced ? uint64_t(mesh.firstInstance) + instance : id;
                if (stride && element > (UINT64_MAX - Number(recorded, "offset") - Number(attr, "offset")) / stride) throw std::runtime_error("Vertex offset overflow");
                const auto absolute = Number(recorded, "offset") + element * stride + Number(attr, "offset");
                if (absolute < Number(buffer, "offset")) throw std::runtime_error("Vertex data precedes the dumped range");
                const auto offset = absolute - Number(buffer, "offset");
                decoded.values.push_back(DecodeMeshAttribute(bytes, static_cast<size_t>(offset), format));
                if (decoded.integer) {
                    std::array<uint32_t,4> values{0,0,0,1};
                    for (unsigned c = 0; c < layout.count; ++c) { uint32_t raw=0; std::memcpy(&raw, bytes.data()+offset+c*layout.bits/8, layout.bits/8); values[c] = decoded.signedInteger ? static_cast<uint32_t>(layout.bits==8 ? int32_t(static_cast<int8_t>(raw)) : layout.bits==16 ? int32_t(static_cast<int16_t>(raw)) : int32_t(raw)) : raw; }
                    if(format>=44&&format<=49)std::swap(values[0],values[2]);
                    decoded.integers.push_back(values);
                }
            }
            mesh.attributes.push_back(std::move(decoded));
        } catch (const std::exception& error) { mesh.diagnostic += "Location " + std::to_string(Number(attr, "location")) + ": " + error.what() + "\n"; }
    }
    if (!input.contains("attributes") || input["attributes"].empty()) mesh.diagnostic = "No vertex input attributes: geometry is generated by the shader. Use Post-VS screen space.";
    if (!draw.value("colorAttachments", Json::array()).empty()) {
        const auto extent = draw["colorAttachments"][0].value("extent", Json::array());
        if (extent.size() >= 2) { mesh.width = extent[0].get<uint32_t>(); mesh.height = extent[1].get<uint32_t>(); }
    }
    if (event.state && event.state->value("viewports", Json{}).is_object() && event.state->at("viewports").contains("0")) mesh.viewport = event.state->at("viewports")["0"];
    else if (info.value("pViewportState", Json{}).is_object() && !info["pViewportState"].value("pViewports", Json::array()).empty()) mesh.viewport = info["pViewportState"]["pViewports"][0];
    try {
        cancelled();
        const auto& stages = capture.pipelines.at(event.pipeline);
        if (stages.size() != 2) throw std::runtime_error("Tessellation, geometry and mesh-shader stages are not evaluated by the local post-VS preview");
        const auto stage = std::find_if(stages.begin(), stages.end(), [](const auto& s) { return s.stage.find("VERTEX") != std::string::npos; });
        if (stage == stages.end() || !stage->specialization.is_null()) throw std::runtime_error("Missing vertex stage or unsupported specialization data");
        PostShader(mesh, binary, draw, directory, stage->entry);
    } catch (const std::exception& error) { mesh.postDiagnostic = error.what(); }
    mesh.provenance = "Input bytes read back by replay; post-VS positions evaluated locally in OpenGL. Device-specific floating-point behavior may differ.";
    return mesh;
}
MeshData ReadD3D12MeshData(const Capture& capture,size_t occurrence,const std::vector<ResourceArtifact>& resources,
                           uint32_t instance,const std::atomic_bool* cancel) {
    const auto& execution=capture.executions.at(occurrence);
    const auto& event=capture.events.at(execution.event);
    MeshData mesh;mesh.block=event.block;mesh.submit=execution.submit;mesh.instance=instance;
    mesh.provenance="Recorded D3D12 input layout and post-draw buffer readback; input space only.";
    mesh.postDiagnostic="Post-vertex evaluation is unavailable for D3D12.";
    try {
        const bool indexed=event.name=="DrawIndexedInstanced";
        if(event.name=="ExecuteIndirect")throw std::runtime_error("Indirect geometry and counts require command argument readback.");
        if(!indexed&&event.name!="DrawInstanced")throw std::runtime_error("This D3D12 execution has no direct vertex input.");
        if(!execution.d3d12State)throw std::runtime_error("No recorded D3D12 input state.");
        const auto& state=*execution.d3d12State;
        mesh.pipeline=Number(state,"pipeline");
        const auto& info=capture.pipelineInfo.at(mesh.pipeline);
        const auto layout=info.value("InputLayout",Json::object()).value("pInputElementDescs",Json::array());
        if(!layout.is_array()||layout.size()>32)throw std::runtime_error("Invalid or unavailable D3D12 input layout");
        mesh.parameters=capture.ReadEvent(execution.event).at("method").at("args");
        mesh.topology=state.value("topology",std::string{});
        const auto topology=mesh.topology=="D3D_PRIMITIVE_TOPOLOGY_POINTLIST"?0u:mesh.topology=="D3D_PRIMITIVE_TOPOLOGY_LINELIST"?1u:
            mesh.topology=="D3D_PRIMITIVE_TOPOLOGY_LINESTRIP"?2u:mesh.topology=="D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST"?3u:
            mesh.topology=="D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP"?4u:UINT32_MAX;
        if(topology==UINT32_MAX)throw std::runtime_error("Unsupported D3D12 topology: "+mesh.topology);
        const auto count=Number(mesh.parameters,indexed?"IndexCountPerInstance":"VertexCountPerInstance");
        if(!count||count>kMaxVertices)throw std::runtime_error("D3D12 draw is empty or exceeds the input geometry preview limit");
        const auto instances=Number(mesh.parameters,"InstanceCount");
        mesh.firstInstance=static_cast<uint32_t>(Number(mesh.parameters,"StartInstanceLocation"));
        if(instance>=instances)throw std::runtime_error("Selected instance is outside the draw");
        auto address=[](const Json& view){
            const auto& value=view.at("BufferLocation");
            if(value.is_number_unsigned()||value.is_number_integer())return value.get<uint64_t>();
            const auto text=value.get<std::string>();uint64_t n=0;
            if(text.rfind("0x",0)!=0)throw std::runtime_error("Invalid D3D12 GPU address");
            const auto parsed=std::from_chars(text.data()+2,text.data()+text.size(),n,16);
            if(parsed.ec!=std::errc{}||parsed.ptr!=text.data()+text.size())throw std::runtime_error("Invalid D3D12 GPU address");
            return n;
        };
        auto read=[&](const char* role,const Json& view,uint32_t slot){
            const auto gpu=address(view),size=Number(view,"SizeInBytes");
            const ResourceArtifact* found=nullptr;
            for(const auto& a:resources)if(a.role==role && Number(a.metadata,"buffer_location")==gpu &&
                    a.size==size && (!a.metadata.contains("vertexBufferBinding")||Number(a.metadata,"vertexBufferBinding")==slot)){
                if(found)throw std::runtime_error("Ambiguous D3D12 buffer view");
                found=&a;
            }
            if(!found||found->size>64*1024*1024)throw std::runtime_error("Missing or oversized readback for "+std::string(role)+" slot "+std::to_string(slot));
            return Bytes(found->file.parent_path(),{{"file",found->file.filename().u8string()}});
        };
        std::vector<uint32_t> segments{0};
        if(indexed){
            const auto& view=state.at("index_buffer");
            const auto format=view.value("Format",std::string{});
            const uint64_t width=format=="DXGI_FORMAT_R16_UINT"?2:format=="DXGI_FORMAT_R32_UINT"?4:0;
            if(!width)throw std::runtime_error("Unsupported D3D12 index format: "+format);
            const auto bytes=read("indexBuffer",view,0);
            const auto first=Number(mesh.parameters,"StartIndexLocation");
            const auto base=mesh.parameters.value("BaseVertexLocation",int64_t(0));
            if(first>bytes.size()/width||count>bytes.size()/width-first)throw std::runtime_error("Index dump does not cover the selected D3D12 draw");
            const auto restart=info.value("IBStripCutValue",std::string{});
            for(uint64_t i=0;i<count;++i){
                uint32_t id=0;std::memcpy(&id,bytes.data()+(first+i)*width,width);
                if((topology==2||topology==4)&&((id==0xffff&&width==2&&restart=="D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF")||
                   (id==UINT32_MAX&&width==4&&restart=="D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF"))){segments.push_back(0);continue;}
                const auto vertex=int64_t(id)+base;
                if(vertex<0||vertex>UINT32_MAX)throw std::runtime_error("D3D12 base vertex is outside the input range");
                mesh.vertexIds.push_back(static_cast<uint32_t>(vertex));++segments.back();
            }
        }else{
            const auto first=Number(mesh.parameters,"StartVertexLocation");
            if(first>UINT32_MAX-count+1)throw std::runtime_error("D3D12 first vertex overflows the input range");
            for(uint64_t i=0;i<count;++i)mesh.vertexIds.push_back(static_cast<uint32_t>(first+i));
            segments.back()=static_cast<uint32_t>(count);
        }
        mesh.primitiveIndices=BuildMeshPrimitives(topology,segments,mesh.primitiveSize);
        if(mesh.primitiveSize==3)mesh.parameters["submitted_triangles"]=uint64_t(mesh.primitiveIndices.size()/3)*instances;
        bool position=false;
        std::map<uint32_t,std::vector<uint8_t>> buffers;
        std::map<uint32_t,uint64_t> nextOffsets;
        uint32_t nextAttribute=1;
        for(const auto& item:layout){
            std::string semantic=item.value("SemanticName",std::string{});
            for(auto& c:semantic)if(c>='a'&&c<='z')c=static_cast<char>(c-'a'+'A');
            const auto format=item.value("Format",std::string{});
            const auto slot=static_cast<uint32_t>(Number(item,"InputSlot"));
            const auto semanticIndex=Number(item,"SemanticIndex");
            const bool isPosition=semantic=="POSITION"&&semanticIndex==0;
            const auto semanticLabel=semantic.empty()?std::string{}:semantic+std::to_string(semanticIndex);
            try {
                const auto element=DescribeDxgiElement(format);
                if(!element.bytes)throw std::runtime_error("Unsupported vertex format "+format);
                auto offset=Number(item,"AlignedByteOffset");
                if(offset==UINT32_MAX||item.value("AlignedByteOffset",Json{})=="D3D12_APPEND_ALIGNED_ELEMENT")offset=nextOffsets[slot];
                nextOffsets[slot]=offset+element.bytes;
                const auto& view=state.at("vertex_buffers").at(std::to_string(slot));
                const auto stride=Number(view,"StrideInBytes");
                if(!stride||offset>stride||element.bytes>stride-offset)throw std::runtime_error("Invalid vertex stride or element offset");
                if(!buffers.count(slot))buffers.emplace(slot,read("vertexBuffer",view,slot));
                const auto& bytes=buffers.at(slot);
                const bool perInstance=item.value("InputSlotClass",std::string{})=="D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA";
                const auto step=Number(item,"InstanceDataStepRate");
                MeshAttribute attribute;
                attribute.location=isPosition?0:nextAttribute++;
                attribute.binding=slot;
                attribute.format=format;
                attribute.semantic=semanticLabel;
                for(auto vertex:mesh.vertexIds){
                    if(cancel&&cancel->load())throw std::runtime_error("D3D12 mesh readback cancelled");
                    const auto id=perInstance?uint64_t(mesh.firstInstance)+(step?instance/step:0):vertex;
                    if(id>(UINT64_MAX-offset)/stride)throw std::runtime_error("Vertex byte offset overflow");
                    const auto at=id*stride+offset;
                    if(at>bytes.size()||element.bytes>bytes.size()-at)throw std::runtime_error("Vertex dump does not cover the selected draw");
                    attribute.values.push_back(DecodeDxgiElement(bytes.data()+at,format));
                }
                position|=isPosition;
                mesh.attributes.push_back(std::move(attribute));
            }catch(const std::exception& error){if(cancel&&cancel->load())throw;mesh.diagnostic+=semantic+": "+error.what()+"\n";}
        }
        mesh.inputPositionUnavailable=!position;
        if(!position){mesh.diagnostic+="No readable POSITION0 input; no substitute position is used.";}
        else std::stable_sort(mesh.attributes.begin(),mesh.attributes.end(),[](const auto& a,const auto& b){return a.location<b.location;});
    }catch(const std::exception& error){if(cancel&&cancel->load())throw;mesh.diagnostic=error.what();}
    return mesh;
}
bool SupportsMeshDraw(const std::string& command){
    return command=="vkCmdDraw"||command=="vkCmdDrawIndexed"||command=="vkCmdDrawIndirect"||command=="vkCmdDrawIndexedIndirect"||
        command=="vkCmdDrawIndirectCount"||command=="vkCmdDrawIndexedIndirectCount"||command=="vkCmdDrawIndirectCountKHR"||command=="vkCmdDrawIndexedIndirectCountKHR"||command=="vkCmdDrawIndirectCountAMD"||command=="vkCmdDrawIndexedIndirectCountAMD";
}
MeshData ReadMeshData(const Capture& capture,size_t occurrence,const std::filesystem::path& directory,const std::filesystem::path& binary,uint32_t instance,const std::atomic_bool* cancel){
    const auto& execution=capture.executions.at(occurrence);const auto& event=capture.events.at(execution.event);
    if(!SupportsMeshDraw(event.name))throw std::runtime_error("This command is not supported by mesh preview");
    Json draw;
    for(const auto& file:std::filesystem::directory_iterator(directory))if(file.path().filename().u8string().find("_dr.json")!=std::string::npos){
        if(file.file_size()>16*1024*1024)throw std::runtime_error("Mesh metadata exceeds 16 MiB limit");
        std::ifstream in(file.path());draw=FindDraw(Json::parse(in),event.block,execution.submit);if(!draw.is_null())break;
    }
    if(draw.is_null())throw std::runtime_error("No matching draw readback metadata was produced");
    if(event.name.find("Indirect")==std::string::npos)return DecodeMeshData(capture,occurrence,directory,binary,instance,cancel,draw);
    const auto parameters=draw.value("parameters",Json::object());const auto args=parameters.value("indirectParams",Json::array());
    if(!args.is_array()||args.empty()||args.size()>65536)throw std::runtime_error("No valid indirect argument records were read back");
    MeshData all;all.block=event.block;all.submit=execution.submit;all.pipeline=event.pipeline;all.parameters=parameters;
    all.records.resize(args.size());all.recordDiagnostics.resize(args.size());
    bool initialized=false;uint64_t total=0;
    for(size_t record=0;record<args.size();++record){
        if(cancel&&cancel->load())throw std::runtime_error("Mesh readback cancelled");
        const auto count=Number(args[record],"indexCount",Number(args[record],"vertexCount"));
        if(!count||!Number(args[record],"instanceCount")){all.recordDiagnostics[record]="This indirect record has no drawable geometry";continue;}
        if(count>kMaxVertices||total+count>kMaxVertices){all.recordDiagnostics[record]="Indirect batch exceeds the total 200,000-vertex preview limit";continue;}
        try{
            auto direct=draw;direct["parameters"]=args[record];
            auto mesh=std::make_shared<MeshData>(DecodeMeshData(capture,occurrence,directory,binary,instance,cancel,direct));
            all.records[record]=mesh;total+=mesh->vertexIds.size();
            if(!initialized){
                auto records=std::move(all.records);auto errors=std::move(all.recordDiagnostics);all=*mesh;
                all.records=std::move(records);all.recordDiagnostics=std::move(errors);all.parameters=parameters;
                all.vertexIds.clear();all.primitiveIndices.clear();
                for(auto& attr:all.attributes){attr.values.clear();attr.integers.clear();}
                initialized=true;
            }
            // Only merge compatible decoded attributes. Keep each record available
            // independently if one record has a truncated or unavailable attribute.
            if(mesh->attributes.size()!=all.attributes.size())throw std::runtime_error("Record vertex attributes could not be merged");
            for(size_t i=0;i<all.attributes.size();++i)if(all.attributes[i].location!=mesh->attributes[i].location)throw std::runtime_error("Record attribute locations differ");
            const auto base=static_cast<uint32_t>(all.vertexIds.size());
            all.ranges.push_back({base,static_cast<uint32_t>(mesh->vertexIds.size()),mesh->firstInstance+mesh->instance});
            all.vertexIds.insert(all.vertexIds.end(),mesh->vertexIds.begin(),mesh->vertexIds.end());
            for(auto index:mesh->primitiveIndices)all.primitiveIndices.push_back(base+index);
            for(size_t i=0;i<all.attributes.size();++i){auto& a=all.attributes[i];const auto& b=mesh->attributes[i];a.values.insert(a.values.end(),b.values.begin(),b.values.end());a.integers.insert(a.integers.end(),b.integers.begin(),b.integers.end());}
            if(mesh->vertexSource.empty()){all.vertexSource.clear();all.postDiagnostic=mesh->postDiagnostic;}
        }catch(const std::exception& error){if(cancel&&cancel->load())throw;all.recordDiagnostics[record]=error.what();}
    }
    for(size_t i=0;i<all.recordDiagnostics.size();++i)if(!all.recordDiagnostics[i].empty())all.diagnostic+="Record "+std::to_string(i)+": "+all.recordDiagnostics[i]+"\n";
    if(!initialized){all.diagnostic+="No drawable indirect records for the selected instance";all.postDiagnostic=all.diagnostic;}
    return all;
}
MeshData ReadGlesMeshData(const Json& pipeline,const std::filesystem::path& directory,uint32_t instance){
    if(pipeline.value("schema",std::string{})!="gfx-gles-state/1"||!pipeline.contains("mesh"))throw std::runtime_error("The selected replay did not export GLES input geometry");
    const auto& info=pipeline.at("mesh");const auto unavailable=info.value("unavailable",std::string{});if(!unavailable.empty())throw std::runtime_error(unavailable);
    if(info.value("schema",std::string{})!="gfx-gles-input-mesh/1"||info.at("call")!=pipeline.at("call"))throw std::runtime_error("GLES mesh metadata belongs to another native call");
    MeshData mesh;mesh.block=pipeline.at("call").get<uint64_t>();mesh.parameters=info;mesh.instance=instance;mesh.firstInstance=uint32_t(Number(info,"base_instance"));mesh.target=pipeline.value("api",std::string{})=="opengl"?"Local OpenGL readback":"GLES device readback";
    mesh.provenance="Pre-draw vertex/index buffers copied on the replay device at the selected native call";
    mesh.postDiagnostic="Post-VS is separate from this input geometry; the recorded vertex executable has not been instrumented for transformed-position readback.";
    const auto count=Number(info,"count"),instances=Number(info,"instance_count",1);if(!count||count>kMaxVertices)throw std::runtime_error("GLES mesh exceeds the supported 200,000 input-element budget");
    if(instance>=instances)throw std::runtime_error("Selected mesh instance is outside the actual draw instance count");
    std::map<std::string,std::vector<uint8_t>> cache;
    Json integrity=Json::object();if(std::filesystem::is_regular_file(directory/"replay.json")){std::ifstream marker(directory/"replay.json");integrity=Json::parse(marker).value("files",Json::object());}
    const auto bytes=[&](const std::string& name)->const std::vector<uint8_t>&{
        if(name.rfind("buffer-",0)!=0||name.find('\0')!=std::string::npos||name.find_first_of("/\\:\r\n")!=std::string::npos||std::filesystem::u8path(name).extension()!=".bin")throw std::runtime_error("Invalid GLES mesh readback path");
        auto found=cache.find(name);if(found!=cache.end())return found->second;
        const auto& declared=pipeline.at("buffers");auto record=std::find_if(declared.begin(),declared.end(),[&](const auto& buffer){return buffer.value("file",std::string{})==name;});
        if(record==declared.end())throw std::runtime_error("GLES mesh buffer is not part of this selected-call readback");
        if(integrity.contains(name)&&integrity.at(name)!=Sha256File(directory/std::filesystem::u8path(name)))throw std::runtime_error("GLES mesh buffer changed after replay; replay the draw again");
        auto data=Bytes(directory,Json{{"file",name}});if(data.size()!=Number(*record,"bytes"))throw std::runtime_error("GLES mesh buffer is truncated");return cache.emplace(name,std::move(data)).first->second;
    };
    std::vector<uint32_t> segments;uint32_t segment=0;const auto indexed=info.value("indexed",false),restart=info.value("primitive_restart",false);const auto indexType=Number(info,"index_type");
    const unsigned indexSize=indexType==0x1401?1:indexType==0x1403?2:indexType==0x1405?4:0;
    const std::vector<uint8_t>* indices=nullptr;if(indexed){if(!indexSize)throw std::runtime_error("Unknown GLES element index type");indices=&bytes(info.at("index_file").get<std::string>());if(indices->size()!=count*indexSize)throw std::runtime_error("GLES element range does not match its draw count");}
    for(uint64_t i=0;i<count;++i){
        uint64_t vertex=Number(info,"first")+i;
        if(indices){uint32_t id=0;std::memcpy(&id,indices->data()+i*indexSize,indexSize);const auto sentinel=info.value("primitive_restart_index",indexSize==4?UINT32_MAX:(uint32_t{1}<<(indexSize*8))-1);
            if(restart&&id==sentinel){segments.push_back(segment);segment=0;continue;}
            const auto adjusted=int64_t(id)+info.value("base_vertex",int64_t{0});if(adjusted<0||uint64_t(adjusted)>UINT32_MAX)throw std::runtime_error("GLES base vertex produces an unsupported vertex address");vertex=uint64_t(adjusted);
        }
        if(vertex>UINT32_MAX)throw std::runtime_error("GLES vertex ID exceeds its supported range");mesh.vertexIds.push_back(uint32_t(vertex));++segment;
    }segments.push_back(segment);
    const auto mode=Number(info,"mode");const uint32_t topology=mode==0?0:mode==1?1:mode==2||mode==3?2:mode==4?3:mode==5?4:mode==6?5:UINT32_MAX;
    if(topology==UINT32_MAX)throw std::runtime_error("This GLES adjacency/patch topology needs a separate mesh path");
    mesh.primitiveIndices=BuildMeshPrimitives(topology,segments,mesh.primitiveSize);
    if(mode==2){uint32_t first=0;for(const auto size:segments){if(size>1){mesh.primitiveIndices.push_back(first+size-1);mesh.primitiveIndices.push_back(first);}first+=size;}}
    const char* names[]{"GL_POINTS","GL_LINES","GL_LINE_LOOP","GL_LINE_STRIP","GL_TRIANGLES","GL_TRIANGLE_STRIP","GL_TRIANGLE_FAN"};mesh.topology=names[mode];
    uint64_t decoded=0;
    for(const auto& attribute:info.at("attributes"))try{
        MeshAttribute out;out.location=uint32_t(Number(attribute,"location"));out.binding=uint32_t(Number(attribute,"binding",out.location));out.integer=Number(attribute,"integer")!=0||attribute.value("constant_integer",false);
        const auto type=Number(attribute,"type"),components=Number(attribute,"components",4);if(components<1||components>4)throw std::runtime_error("Unknown GLES attribute component count");
        out.signedInteger=type==0x1400||type==0x1402||type==0x1404;if(attribute.value("constant_integer",false))out.signedInteger=!attribute.value("constant_unsigned",false);if(attribute.value("constant_integer",false))out.signedInteger=!attribute.value("constant_unsigned",false);out.format=attribute.value("storage_type",std::string("GLES attribute"))+" x"+std::to_string(components);
        const bool enabled=Number(attribute,"enabled")!=0,normalized=Number(attribute,"normalized")!=0;const auto stride=Number(attribute,"effective_stride"),base=Number(attribute,"attribute_offset"),source=Number(attribute,"source_offset"),divisor=Number(attribute,"effective_divisor");
        const auto scalar=type==0x1400||type==0x1401?1:type==0x1402||type==0x1403||type==0x140b?2:4;const bool packed=type==0x8d9f||type==0x8368;
        if(type!=0x1400&&type!=0x1401&&type!=0x1402&&type!=0x1403&&type!=0x1404&&type!=0x1405&&type!=0x1406&&type!=0x140b&&type!=0x140c&&!packed)throw std::runtime_error("This GLES attribute storage type is not decoded yet");
        const auto* data=enabled?&bytes(attribute.at("file").get<std::string>()):nullptr;
        if((decoded+=mesh.vertexIds.size())>8000000)throw std::runtime_error("Decoded GLES attributes exceed the preview budget");
        for(const auto vertex:mesh.vertexIds){
            MeshPosition position{0,0,0,1};std::array<uint32_t,4> rawValues{0,0,0,1};
            if(!enabled){const auto values=attribute.value("constant_value",Json::array({0,0,0,1}));for(size_t c=0;c<4;++c){position[c]=values.at(c).get<float>();if(out.integer)rawValues[c]=uint32_t(values.at(c).get<int64_t>());}}
            else{
                const auto element=divisor?Number(info,"base_instance")+instance/divisor:uint64_t(vertex);const auto width=packed?4:scalar*components;
                if(base>UINT64_MAX-width||element>(UINT64_MAX-base-width)/std::max<uint64_t>(stride,1))throw std::runtime_error("GLES attribute address overflow");
                const auto address=base+element*stride;if(address<source||address-source>data->size()||width>data->size()-(address-source))throw std::runtime_error("GLES attribute references bytes outside its readback");
                const auto offset=address-source;
                for(size_t c=0;c<components;++c){
                    uint32_t raw=0;const unsigned bits=packed?(c==3?2:10):scalar*8;
                    if(packed){uint32_t word=0;std::memcpy(&word,data->data()+offset,4);raw=(word>>(c==3?30:c*10))&((uint32_t{1}<<bits)-1);}
                    else std::memcpy(&raw,data->data()+offset+c*scalar,scalar);
                    const bool signedValue=out.signedInteger||type==0x8d9f;
                    const auto integer=signedValue?(bits==32?int64_t(int32_t(raw)):int64_t((int32_t(raw)^(1<<(bits-1)))-(1<<(bits-1)))):int64_t(raw);
                    rawValues[c]=uint32_t(integer);
                    if(type==0x1406)std::memcpy(&position[c],&raw,4);else if(type==0x140b)position[c]=Half(uint16_t(raw));else if(type==0x140c)position[c]=float(int32_t(raw))/65536.0f;
                    else if(normalized&&!out.integer)position[c]=signedValue?float(std::max(-1.0,double(integer)/double((uint64_t{1}<<(bits-1))-1))):float(double(raw)/double(bits==32?UINT32_MAX:(uint64_t{1}<<bits)-1));
                    else position[c]=float(integer);
                }
            }out.values.push_back(position);if(out.integer)out.integers.push_back(rawValues);
        }mesh.attributes.push_back(std::move(out));
    }catch(const std::exception& error){mesh.diagnostic+="Attribute "+std::to_string(Number(attribute,"location"))+": "+error.what()+"\n";}
    const auto post=info.value("post_vs",Json::object());
    if(post.value("available",false)){
        if(post.value("instance",UINT32_MAX)==instance){
            if(post.value("clip_depth",std::string{})!="negative_one_to_one")throw std::runtime_error("Unknown GLES post-VS clip convention");
            const auto& data=bytes(post.at("file").get<std::string>());
            if(post.at("vertices").get<uint64_t>()!=mesh.vertexIds.size()||data.size()!=mesh.vertexIds.size()*sizeof(MeshPosition))throw std::runtime_error("GLES post-VS output does not match the selected input vertex sequence");
            mesh.postPositions.resize(mesh.vertexIds.size());std::memcpy(mesh.postPositions.data(),data.data(),data.size());mesh.glesClipSpace=true;mesh.postDiagnostic.clear();
        }else mesh.postDiagnostic="The device post-VS snapshot belongs to another instance; replay this instance for transformed positions.";
    }else if(post.contains("unavailable"))mesh.postDiagnostic=post.at("unavailable").get<std::string>();
    if(mesh.attributes.empty()&&mesh.postPositions.empty())throw std::runtime_error("No readable GLES input attributes or transformed positions: "+mesh.postDiagnostic);
    mesh.diagnostic+="Input geometry from actual pre-draw GLES buffers; position attribute can be selected explicitly.";return mesh;
}
} // namespace gfx
