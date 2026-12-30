// D3D12 input-geometry preview: ReadD3D12MeshData against a real (short) JSONL
// fixture and fake post-draw buffer artifacts. No device, no replay, no GPU.
//
// Contract exercised here (declared in analysis/mesh.h):
//   MeshData ReadD3D12MeshData(const Capture&, size_t execution,
//                              const std::vector<ResourceArtifact>&, uint32_t instance,
//                              const std::atomic_bool* cancel);
// - An indexed draw resolves its vertices from the recorded StartIndexLocation and
//   BaseVertexLocation, reading only the vertex slots the indices select (sparse).
// - POSITION0 is the position attribute (location 0); other elements keep the input
//   layout order.
// - A per-instance element selects StartInstanceLocation + floor(instance / step);
//   a step rate of zero reuses the first selected element for every instance.
// - A layout without a readable POSITION0 reports inputPositionUnavailable and
//   never substitutes another attribute for it.
// - ExecuteIndirect reports that indirect arguments are required; nothing is invented.
#include "analysis/mesh.h"
#include "analysis/resources.h"

#include <atomic>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef REQUIRE
#define REQUIRE(x)                                                                                  \
    do {                                                                                            \
        if (!(x))                                                                                   \
            throw std::runtime_error(std::string("Check failed: " #x " at ") + __FILE__ + ":" +      \
                                     std::to_string(__LINE__));                                     \
    } while (false)
#endif

namespace gfx::tests {
namespace {
namespace fs = std::filesystem;

// The recorded identities shared by every fixture below.
constexpr uint64_t kDevice = 11, kPipeline = 77, kList = 500, kQueue = 33;
constexpr uint64_t kVertexAddress = 4096, kIndexAddress = 8192;
constexpr uint32_t kVertexSlots = 16, kVertexStride = 16;
constexpr uint32_t kInstanceSlots = 8, kInstanceStride = 8;
constexpr uint64_t kVertexBytes = uint64_t(kVertexSlots) * kVertexStride;
constexpr uint64_t kInstanceBytes = uint64_t(kInstanceSlots) * kInstanceStride;
constexpr uint64_t kIndexBytes = 8 * sizeof(uint16_t);
// A per-instance view whose address is recorded as text, to exercise both address forms.
constexpr uint64_t kInstanceAddress = 0x3000;

void Group(const char* name, const std::function<void()>& body) {
    std::cout << "  mesh: " << name << std::endl;
    body();
}
bool Contains(const std::string& text, const char* needle) { return text.find(needle) != std::string::npos; }

void WriteBytes(const fs::path& file, const std::vector<uint8_t>& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw std::runtime_error("Cannot write " + file.u8string());
}
void PutFloats(std::vector<uint8_t>& bytes, size_t offset, const std::vector<float>& values) {
    for (size_t i = 0; i < values.size(); ++i) std::memcpy(bytes.data() + offset + i * sizeof(float), &values[i], sizeof(float));
}

// Vertex slot s: POSITION0 = (s, 2s, -s) at byte 0, a per-vertex element = s/2 at byte 12.
// The four bytes after POSITION0 in every unused slot hold a pattern that no element
// declares, so a wrong stride or offset is visible in the decoded values.
std::vector<uint8_t> VertexBuffer() {
    std::vector<uint8_t> bytes(kVertexBytes, 0x7f);
    for (uint32_t slot = 0; slot < kVertexSlots; ++slot) {
        PutFloats(bytes, slot * kVertexStride, {float(slot), float(slot) * 2.0f, -float(slot)});
        PutFloats(bytes, slot * kVertexStride + 12, {float(slot) * 0.5f});
    }
    return bytes;
}
// Instance element e: (10e, 10e + 1).
std::vector<uint8_t> InstanceBuffer() {
    std::vector<uint8_t> bytes(kInstanceBytes, 0);
    for (uint32_t element = 0; element < kInstanceSlots; ++element)
        PutFloats(bytes, element * kInstanceStride, {float(element) * 10.0f, float(element) * 10.0f + 1.0f});
    return bytes;
}
// Eight R16_UINT indices; the draw starts at index 2 and reads six of them.
std::vector<uint8_t> IndexBuffer() {
    const uint16_t indices[] = {0, 1, 5, 2, 7, 3, 9, 1};
    std::vector<uint8_t> bytes(sizeof(indices));
    std::memcpy(bytes.data(), indices, sizeof(indices));
    return bytes;
}

ResourceArtifact Artifact(const fs::path& file, const char* role, uint64_t address, uint64_t size, Json metadata) {
    ResourceArtifact artifact;
    artifact.file = file;
    artifact.size = size;
    artifact.role = role;
    metadata["buffer_location"] = address;
    metadata["api"] = "d3d12";
    artifact.metadata = std::move(metadata);
    return artifact;
}
// The fake post-draw readback: one artifact per recorded view.
std::vector<ResourceArtifact> Artifacts(const fs::path& directory, bool vertices = true, bool indices = true,
                                        bool duplicateVertex = false) {
    WriteBytes(directory / "vertices0.bin", VertexBuffer());
    WriteBytes(directory / "vertices1.bin", InstanceBuffer());
    WriteBytes(directory / "indices.bin", IndexBuffer());
    std::vector<ResourceArtifact> resources;
    if (vertices) {
        resources.push_back(Artifact(directory / "vertices0.bin", "vertexBuffer", kVertexAddress, kVertexBytes,
                                     {{"vertexBufferBinding", 0}}));
        resources.push_back(Artifact(directory / "vertices1.bin", "vertexBuffer", kInstanceAddress, kInstanceBytes,
                                     {{"vertexBufferBinding", 1}}));
    }
    if (duplicateVertex) {
        WriteBytes(directory / "vertices0-copy.bin", VertexBuffer());
        resources.push_back(Artifact(directory / "vertices0-copy.bin", "vertexBuffer", kVertexAddress, kVertexBytes,
                                     {{"vertexBufferBinding", 0}}));
    }
    if (indices) resources.push_back(Artifact(directory / "indices.bin", "indexBuffer", kIndexAddress, kIndexBytes, {}));
    return resources;
}

Json Element(const char* semantic, uint32_t semanticIndex, const char* format, uint32_t slot, uint64_t offset,
             const char* classification, uint32_t step = 0) {
    return Json{{"SemanticName", semantic}, {"SemanticIndex", semanticIndex}, {"Format", format},
                {"InputSlot", slot},          {"AlignedByteOffset", offset}, {"InputSlotClass", classification},
                {"InstanceDataStepRate", step}};
}
Json View(uint64_t address, uint64_t size, uint64_t stride) {
    return Json{{"BufferLocation", address}, {"SizeInBytes", size}, {"StrideInBytes", stride}};
}
Json IndexView() {
    return Json{{"BufferLocation", kIndexAddress}, {"SizeInBytes", kIndexBytes}, {"Format", "DXGI_FORMAT_R16_UINT"}};
}
Json PipelineDescription(const Json& elements) {
    Json layout = Json::object();
    layout["pInputElementDescs"] = elements;
    Json description = Json::object();
    description["InputLayout"] = layout;
    description["IBStripCutValue"] = "D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF";
    return description;
}
Json IndexedArgs(uint64_t count, uint64_t instances, uint64_t startIndex, int64_t baseVertex, uint64_t startInstance) {
    return Json{{"IndexCountPerInstance", count}, {"InstanceCount", instances}, {"StartIndexLocation", startIndex},
                {"BaseVertexLocation", baseVertex}, {"StartInstanceLocation", startInstance}};
}

// One recorded command list: pipeline state, bindings, the draw, Close, then a submit.
struct Draw {
    std::string name = "DrawIndexedInstanced";
    std::string topology = "D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST";
    Json description = Json::object();
    Json vertexViews = Json::array();
    Json indexView;
    Json args = Json::object();
};
fs::path WriteCapture(const fs::path& directory, const Draw& draw) {
    fs::create_directories(directory);
    const auto file = directory / "capture.jsonl";
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    uint64_t block = 0;
    auto line = [&](const Json& record) { out << record.dump() << '\n'; };
    auto method = [&](const char* type, uint64_t handle, const std::string& name, const Json& args, bool succeeded) {
        Json call{{"object", {{"type", type}, {"handle", handle}}}, {"thread", 7}, {"name", name}, {"args", args}};
        if (succeeded) call["return"] = "S_OK";
        line({{"index", ++block}, {"method", call}});
    };
    auto list = [&](const std::string& name, const Json& args = Json::object(), bool succeeded = false) {
        method("ID3D12GraphicsCommandList", kList, name, args, succeeded);
    };
    line({{"header", {{"source-path", "fixture.gfxr"}}}});
    method("ID3D12Device", kDevice, "CreateGraphicsPipelineState",
           {{"ppPipelineState", kPipeline}, {"pDesc", draw.description}}, true);
    method("ID3D12Device", kDevice, "CreateCommandList", {{"ppCommandList", kList}, {"pInitialState", kPipeline}}, true);
    list("IASetPrimitiveTopology", {{"PrimitiveTopology", draw.topology}});
    if (!draw.vertexViews.empty())
        list("IASetVertexBuffers", {{"StartSlot", 0}, {"NumViews", draw.vertexViews.size()}, {"pViews", draw.vertexViews}});
    if (!draw.indexView.is_null()) list("IASetIndexBuffer", {{"pView", draw.indexView}});
    list(draw.name, draw.args);
    list("Close", Json::object(), true);
    method("ID3D12CommandQueue", kQueue, "ExecuteCommandLists",
           {{"NumCommandLists", 1}, {"ppCommandLists", Json::array({kList})}}, false);
    if (!out) throw std::runtime_error("Cannot write " + file.u8string());
    return file;
}

size_t FindExecution(const Capture& capture, const std::string& name) {
    for (size_t i = 0; i < capture.executions.size(); ++i)
        if (capture.events.at(capture.executions[i].event).name == name) return i;
    throw std::runtime_error("No execution was recorded for " + name);
}
const MeshAttribute& Attribute(const MeshData& mesh, uint32_t location) {
    for (const auto& attribute : mesh.attributes)
        if (attribute.location == location) return attribute;
    throw std::runtime_error("No attribute at location " + std::to_string(location));
}
bool HasLocation(const MeshData& mesh, uint32_t location) {
    for (const auto& attribute : mesh.attributes)
        if (attribute.location == location) return true;
    return false;
}
MeshPosition Position(uint32_t slot) { return MeshPosition{float(slot), float(slot) * 2.0f, -float(slot), 1.0f}; }
MeshPosition InstanceValue(uint32_t element) { return MeshPosition{float(element) * 10.0f, float(element) * 10.0f + 1.0f, 0.0f, 1.0f}; }

// The standard layout: POSITION0 and a per-vertex element in slot 0, a per-instance
// element in slot 1 with the given step rate.
Json StandardLayout(uint32_t step) {
    return Json::array({
        Element("POSITION", 0, "DXGI_FORMAT_R32G32B32_FLOAT", 0, 0, "D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA"),
        Element("TEXCOORD", 0, "DXGI_FORMAT_R32_FLOAT", 0, 12, "D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA"),
        Element("COLOR", 0, "DXGI_FORMAT_R32G32_FLOAT", 1, 0, "D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA", step),
    });
}
Json StandardViews() {
    return Json::array({View(kVertexAddress, kVertexBytes, kVertexStride),
                        Json{{"BufferLocation", "0x3000"}, {"SizeInBytes", kInstanceBytes}, {"StrideInBytes", kInstanceStride}}});
}
// Index-buffer entries 5,2,7,3,9,1 read from StartIndexLocation 2, each offset by the
// recorded BaseVertexLocation 4. Only those six vertex slots are ever read.
const std::vector<uint32_t> kExpectedVertices = {9, 6, 11, 7, 13, 5};

void CheckIndexedGeometry(const MeshData& mesh, uint32_t instance) {
    REQUIRE(mesh.diagnostic.empty());
    REQUIRE(mesh.vertexIds == kExpectedVertices);
    REQUIRE(mesh.primitiveIndices == std::vector<uint32_t>({0, 1, 2, 3, 4, 5}));
    REQUIRE(mesh.primitiveSize == 3);
    REQUIRE(mesh.topology == "D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST");
    REQUIRE(mesh.block != 0 && mesh.submit != 0 && mesh.pipeline == kPipeline);
    REQUIRE(mesh.firstInstance == 3 && mesh.instance == instance);
    REQUIRE(!mesh.inputPositionUnavailable);
    REQUIRE(Contains(mesh.postDiagnostic, "D3D12"));
    REQUIRE(mesh.provenance.find("D3D12") != std::string::npos);
    REQUIRE(mesh.attributes.size() == 3);
    REQUIRE(mesh.attributes[0].location == 0 && mesh.attributes[1].location == 1 && mesh.attributes[2].location == 2);

    // POSITION0 is the position attribute and only the selected vertex slots are read.
    const auto& position = Attribute(mesh, 0);
    REQUIRE(position.binding == 0 && position.format == "DXGI_FORMAT_R32G32B32_FLOAT");
    REQUIRE(position.values.size() == kExpectedVertices.size());
    for (size_t i = 0; i < kExpectedVertices.size(); ++i) REQUIRE(position.values[i] == Position(kExpectedVertices[i]));

    // The per-vertex element sits at its own offset inside the same stride.
    const auto& perVertex = Attribute(mesh, 1);
    REQUIRE(perVertex.binding == 0 && perVertex.format == "DXGI_FORMAT_R32_FLOAT");
    REQUIRE(perVertex.values.size() == kExpectedVertices.size());
    for (size_t i = 0; i < kExpectedVertices.size(); ++i)
        REQUIRE(perVertex.values[i][0] == float(kExpectedVertices[i]) * 0.5f);
}

// An indexed draw with a recorded start index and base vertex, sparse vertex slots,
// POSITION0 and a per-instance element advanced every second instance.
void IndexedDraw(const fs::path& base) {
    const auto directory = base / "indexed";
    Draw draw;
    draw.description = PipelineDescription(StandardLayout(2));
    draw.vertexViews = StandardViews();
    draw.indexView = IndexView();
    draw.args = IndexedArgs(6, 4, 2, 4, 3);
    const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
    REQUIRE(capture->IsD3D12());
    const auto execution = FindExecution(*capture, "DrawIndexedInstanced");
    const auto resources = Artifacts(directory);

    // instance 0 and 1 share element 3; instance 2 and 3 share element 4.
    const std::vector<uint32_t> expected = {3, 3, 4, 4};
    for (uint32_t instance = 0; instance < 4; ++instance) {
        const auto mesh = ReadD3D12MeshData(*capture, execution, resources, instance);
        CheckIndexedGeometry(mesh, instance);
        const auto& perInstance = Attribute(mesh, 2);
        REQUIRE(perInstance.binding == 1 && perInstance.format == "DXGI_FORMAT_R32G32_FLOAT");
        REQUIRE(perInstance.values.size() == kExpectedVertices.size());
        for (const auto& value : perInstance.values) REQUIRE(value == InstanceValue(expected[instance]));
        REQUIRE(mesh.parameters.at("submitted_triangles") == 8); // two triangles, four instances
    }
    // The recorded start index is honoured: reading from the buffer start would give
    // different vertex identities.
    REQUIRE(ReadD3D12MeshData(*capture, execution, resources, 0).vertexIds !=
            std::vector<uint32_t>({4, 5, 9, 6, 11, 7}));

    // An instance outside the recorded instance count yields a diagnostic, not geometry.
    const auto outside = ReadD3D12MeshData(*capture, execution, resources, 4);
    REQUIRE(Contains(outside.diagnostic, "outside the draw"));
    REQUIRE(outside.vertexIds.empty() && outside.attributes.empty());
}

// A zero step rate reuses the first selected element for every instance.
void ZeroStep(const fs::path& base) {
    const auto directory = base / "zero-step";
    Draw draw;
    draw.description = PipelineDescription(StandardLayout(0));
    draw.vertexViews = StandardViews();
    draw.indexView = IndexView();
    draw.args = IndexedArgs(6, 4, 2, 4, 3);
    const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
    const auto execution = FindExecution(*capture, "DrawIndexedInstanced");
    const auto resources = Artifacts(directory);
    for (uint32_t instance = 0; instance < 4; ++instance) {
        const auto mesh = ReadD3D12MeshData(*capture, execution, resources, instance);
        CheckIndexedGeometry(mesh, instance);
        const auto& perInstance = Attribute(mesh, 2);
        // Element 3 is the first selected element; element 4 is never reached.
        for (const auto& value : perInstance.values) REQUIRE(value == InstanceValue(3));
    }
    REQUIRE(InstanceValue(3) != InstanceValue(4));
}

// A non-indexed draw resolves its identities from StartVertexLocation.
void NonIndexed(const fs::path& base) {
    const auto directory = base / "non-indexed";
    Draw draw;
    draw.name = "DrawInstanced";
    draw.description = PipelineDescription(StandardLayout(1));
    draw.vertexViews = StandardViews();
    draw.args = Json{{"VertexCountPerInstance", 3}, {"InstanceCount", 2}, {"StartVertexLocation", 5},
                     {"StartInstanceLocation", 1}};
    const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
    const auto execution = FindExecution(*capture, "DrawInstanced");
    const auto mesh = ReadD3D12MeshData(*capture, execution, Artifacts(directory), 1);
    REQUIRE(mesh.diagnostic.empty());
    REQUIRE(mesh.vertexIds == std::vector<uint32_t>({5, 6, 7}));
    REQUIRE(mesh.primitiveIndices == std::vector<uint32_t>({0, 1, 2}));
    const auto& position = Attribute(mesh, 0);
    for (size_t i = 0; i < mesh.vertexIds.size(); ++i) REQUIRE(position.values[i] == Position(mesh.vertexIds[i]));
    // Instance 1 of a step rate of one selects StartInstanceLocation + 1.
    for (const auto& value : Attribute(mesh, 2).values) REQUIRE(value == InstanceValue(2));
}

// A POSITION0 that cannot be decoded never becomes a substitute position.
void UnsupportedPosition(const fs::path& base) {
    // No POSITION0 in the input layout at all.
    {
        const auto directory = base / "no-position";
        Draw draw;
        draw.description = PipelineDescription(Json::array({
            Element("TEXCOORD", 0, "DXGI_FORMAT_R32_FLOAT", 0, 12, "D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA"),
        }));
        draw.vertexViews = StandardViews();
        draw.indexView = IndexView();
        draw.args = IndexedArgs(6, 1, 2, 4, 0);
        const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
        const auto mesh = ReadD3D12MeshData(*capture, FindExecution(*capture, "DrawIndexedInstanced"), Artifacts(directory));
        REQUIRE(mesh.inputPositionUnavailable);
        REQUIRE(Contains(mesh.diagnostic, "No readable POSITION0 input"));
        REQUIRE(Contains(mesh.diagnostic, "no substitute position is used"));
        // The other element is still decoded, and nothing claims location 0.
        REQUIRE(mesh.attributes.size() == 1 && mesh.attributes[0].location == 1);
        REQUIRE(mesh.attributes[0].semantic == "TEXCOORD0");
        REQUIRE(!HasLocation(mesh, 0));
        REQUIRE(mesh.vertexIds == kExpectedVertices);
    }
    // A POSITION0 whose format cannot be decoded.
    {
        const auto directory = base / "undecodable-position";
        Draw draw;
        draw.description = PipelineDescription(Json::array({
            Element("POSITION", 0, "DXGI_FORMAT_R16G16B16A16_TYPELESS", 0, 0, "D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA"),
            Element("TEXCOORD", 0, "DXGI_FORMAT_R32_FLOAT", 0, 12, "D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA"),
        }));
        draw.vertexViews = StandardViews();
        draw.indexView = IndexView();
        draw.args = IndexedArgs(6, 1, 2, 4, 0);
        const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
        const auto mesh = ReadD3D12MeshData(*capture, FindExecution(*capture, "DrawIndexedInstanced"), Artifacts(directory));
        REQUIRE(mesh.inputPositionUnavailable);
        REQUIRE(Contains(mesh.diagnostic, "POSITION"));
        REQUIRE(Contains(mesh.diagnostic, "Unsupported vertex format"));
        REQUIRE(Contains(mesh.diagnostic, "no substitute position is used"));
        REQUIRE(mesh.attributes.size() == 1 && mesh.attributes[0].location == 1);
        REQUIRE(!HasLocation(mesh, 0));
    }
    // POSITION1 is not POSITION0.
    {
        const auto directory = base / "position1";
        Draw draw;
        draw.description = PipelineDescription(Json::array({
            Element("POSITION", 1, "DXGI_FORMAT_R32G32B32_FLOAT", 0, 0, "D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA"),
        }));
        draw.vertexViews = StandardViews();
        draw.indexView = IndexView();
        draw.args = IndexedArgs(6, 1, 2, 4, 0);
        const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
        const auto mesh = ReadD3D12MeshData(*capture, FindExecution(*capture, "DrawIndexedInstanced"), Artifacts(directory));
        REQUIRE(mesh.inputPositionUnavailable);
        REQUIRE(!HasLocation(mesh, 0));
        REQUIRE(mesh.attributes.size() == 1 && mesh.attributes[0].location == 1);
    }
}

// Missing and ambiguous readbacks are reported per element, never silently skipped.
void ReadbackFailures(const fs::path& base) {
    // No vertex-buffer artifact at all: the index geometry survives, positions do not.
    {
        const auto directory = base / "missing-readback";
        Draw draw;
        draw.description = PipelineDescription(StandardLayout(2));
        draw.vertexViews = StandardViews();
        draw.indexView = IndexView();
        draw.args = IndexedArgs(6, 1, 2, 4, 0);
        const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
        const auto mesh = ReadD3D12MeshData(*capture, FindExecution(*capture, "DrawIndexedInstanced"),
                                            Artifacts(directory, false, true));
        REQUIRE(mesh.vertexIds == kExpectedVertices);
        REQUIRE(mesh.attributes.empty());
        REQUIRE(mesh.inputPositionUnavailable);
        REQUIRE(Contains(mesh.diagnostic, "POSITION"));
        REQUIRE(Contains(mesh.diagnostic, "Missing or oversized readback"));
        REQUIRE(Contains(mesh.diagnostic, "no substitute position is used"));
    }
    // Two artifacts claim the same recorded view: the slot-0 elements are refused, the
    // slot-1 element still decodes, and no position is invented.
    {
        const auto directory = base / "ambiguous-readback";
        Draw draw;
        draw.description = PipelineDescription(StandardLayout(2));
        draw.vertexViews = StandardViews();
        draw.indexView = IndexView();
        draw.args = IndexedArgs(6, 1, 2, 4, 0);
        const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
        const auto mesh = ReadD3D12MeshData(*capture, FindExecution(*capture, "DrawIndexedInstanced"),
                                            Artifacts(directory, true, true, true));
        // Only the slot-1 per-instance element survives; no position is invented.
        REQUIRE(mesh.attributes.size() == 1 && mesh.attributes[0].binding == 1);
        REQUIRE(mesh.attributes[0].format == "DXGI_FORMAT_R32G32_FLOAT");
        REQUIRE(!HasLocation(mesh, 0));
        REQUIRE(mesh.inputPositionUnavailable);
        REQUIRE(Contains(mesh.diagnostic, "Ambiguous D3D12 buffer view"));
        REQUIRE(Contains(mesh.diagnostic, "no substitute position is used"));
    }
    // A readback that does not cover the selected vertex slots.
    {
        const auto directory = base / "short-readback";
        Draw draw;
        draw.description = PipelineDescription(StandardLayout(2));
        draw.vertexViews = StandardViews();
        draw.indexView = IndexView();
        draw.args = IndexedArgs(6, 1, 2, 4, 0);
        const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
        auto resources = Artifacts(directory);
        // The artifact still claims the recorded view size, but the file is short.
        WriteBytes(directory / "vertices0.bin", std::vector<uint8_t>(kVertexStride * 4, 0));
        const auto mesh = ReadD3D12MeshData(*capture, FindExecution(*capture, "DrawIndexedInstanced"), resources);
        REQUIRE(mesh.vertexIds == kExpectedVertices);
        REQUIRE(mesh.attributes.size() == 1 && mesh.attributes[0].location == 2);
        REQUIRE(!HasLocation(mesh, 0));
        REQUIRE(mesh.inputPositionUnavailable);
        REQUIRE(Contains(mesh.diagnostic, "Vertex dump does not cover the selected draw"));
    }
}

// ExecuteIndirect has no direct vertex input and says so.
void Indirect(const fs::path& base) {
    const auto directory = base / "indirect";
    Draw draw;
    draw.name = "ExecuteIndirect";
    draw.description = PipelineDescription(StandardLayout(2));
    draw.vertexViews = StandardViews();
    draw.indexView = IndexView();
    draw.args = Json{{"MaxCommandCount", 4}};
    const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
    const auto execution = FindExecution(*capture, "ExecuteIndirect");
    REQUIRE(execution < capture->executions.size());
    const auto mesh = ReadD3D12MeshData(*capture, execution, Artifacts(directory));
    REQUIRE(Contains(mesh.diagnostic, "Indirect geometry and counts require command argument readback."));
    REQUIRE(mesh.vertexIds.empty() && mesh.primitiveIndices.empty() && mesh.attributes.empty());
    REQUIRE(!mesh.diagnostic.empty());

    // A counted command with no vertex input at all is refused the same way.
    Draw dispatch;
    dispatch.name = "Dispatch";
    dispatch.description = PipelineDescription(StandardLayout(2));
    dispatch.args = Json{{"ThreadGroupCountX", 1}, {"ThreadGroupCountY", 1}, {"ThreadGroupCountZ", 1}};
    const auto other = base / "dispatch";
    const auto second = ReadCapture(WriteCapture(other, dispatch), nullptr, true);
    const auto refused = ReadD3D12MeshData(*second, FindExecution(*second, "Dispatch"), Artifacts(other));
    REQUIRE(Contains(refused.diagnostic, "no direct vertex input"));
    REQUIRE(refused.attributes.empty() && refused.vertexIds.empty());
}

// A cancelled readback propagates instead of returning partial geometry.
void Cancellation(const fs::path& base) {
    const auto directory = base / "cancelled";
    Draw draw;
    draw.description = PipelineDescription(StandardLayout(2));
    draw.vertexViews = StandardViews();
    draw.indexView = IndexView();
    draw.args = IndexedArgs(6, 1, 2, 4, 0);
    const auto capture = ReadCapture(WriteCapture(directory, draw), nullptr, true);
    const auto execution = FindExecution(*capture, "DrawIndexedInstanced");
    std::atomic_bool cancel{true};
    bool thrown = false;
    try {
        (void)ReadD3D12MeshData(*capture, execution, Artifacts(directory), 0, &cancel);
    } catch (const std::exception& error) {
        thrown = Contains(error.what(), "cancelled");
    }
    REQUIRE(thrown);
}
} // namespace

void RunD3D12MeshTests(const std::filesystem::path& root) {
    const auto base = root / "d3d12-mesh";
    std::error_code ignored;
    fs::remove_all(base, ignored);
    fs::create_directories(base);
    Group("indexed draw with recorded base/start and sparse vertex slots", [&] { IndexedDraw(base); });
    Group("zero per-instance step rate", [&] { ZeroStep(base); });
    Group("non-indexed start vertex", [&] { NonIndexed(base); });
    Group("unsupported POSITION0", [&] { UnsupportedPosition(base); });
    Group("missing, ambiguous and short readbacks", [&] { ReadbackFailures(base); });
    Group("ExecuteIndirect diagnostic", [&] { Indirect(base); });
    Group("cancellation", [&] { Cancellation(base); });
    fs::remove_all(base, ignored);
    std::cout << "D3D12 mesh checks passed\n";
}
} // namespace gfx::tests
