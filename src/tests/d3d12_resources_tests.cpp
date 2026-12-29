// D3D12 dump translation: `analysis/d3d12_resources.h` against synthetic upstream
// `--dump-resources` output. No device, no replay backend and no capture library:
// every fixture is written here and read back through the public entry points.
//
// Contract exercised here (declared in analysis/d3d12_resources.h):
//   std::vector<ResourceArtifact> ReadD3D12Resources(const std::filesystem::path& report,
//                                                   const Json& selector,
//                                                   const std::atomic_bool* cancel = nullptr);
//   DxgiElement DescribeDxgiElement(std::string_view format);
//   std::array<float, 4> DecodeDxgiElement(const uint8_t* bytes, std::string_view format, bool display = false);
//
// The upstream writer emits a JSON *array* of records: one `{ "header": ... }` block
// whose `dumpResourcesOptions` echoes the requested submit/command/draw triple, and
// one `{ "draw_call": ... }` block carrying `block_index`, `execute_block_index` and
// every binding. Raw payloads are sibling `.bin` files named by `subs[].file`.
#include "analysis/d3d12_resources.h"
#include "core/image_io.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef CHECK
#define CHECK(x)                                                                                   \
    do {                                                                                          \
        if (!(x))                                                                                 \
            throw std::runtime_error(std::string("Check failed: " #x " at ") + __FILE__ + ":" +    \
                                     std::to_string(__LINE__));                                   \
    } while (false)
#endif

namespace gfx::tests {
namespace {
namespace fs = std::filesystem;

void Group(const char* name, const std::function<void()>& body) {
    std::cout << "  resources: " << name << std::endl;
    body();
}

// ---------------------------------------------------------------------------------------
// Fixture helpers
// ---------------------------------------------------------------------------------------
void WriteBytes(const fs::path& file, const std::vector<uint8_t>& bytes) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw std::runtime_error("Could not write " + file.u8string());
}

std::vector<uint8_t> ReadBytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("Could not read " + file.u8string());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<uint8_t> FloatBytes(std::initializer_list<float> values) {
    std::vector<uint8_t> bytes;
    for (const float value : values) {
        uint8_t raw[sizeof(float)];
        std::memcpy(raw, &value, sizeof(float));
        bytes.insert(bytes.end(), raw, raw + sizeof(float));
    }
    return bytes;
}

std::vector<std::string> Listing(const fs::path& directory) {
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(directory)) names.push_back(entry.path().filename().u8string());
    std::sort(names.begin(), names.end());
    return names;
}

std::string Failure(const std::function<void()>& body) {
    try {
        body();
    } catch (const std::exception& e) {
        return e.what();
    }
    return {};
}

void ExpectFailure(const std::function<void()>& body, const char* what) {
    const auto message = Failure(body);
    if (message.empty()) throw std::runtime_error(std::string("Expected a failure: ") + what);
}

void ExpectDiagnostic(const std::function<void()>& body, const char* fragment, const char* what) {
    const auto message = Failure(body);
    if (message.empty()) throw std::runtime_error(std::string("Expected a failure: ") + what);
    if (message.find(fragment) == std::string::npos)
        throw std::runtime_error(std::string("Unexpected diagnostic for ") + what + ": " + message);
}

void ExpectImage(const fs::path& png, const std::vector<uint8_t>& rgba, uint32_t width, uint32_t height,
                 const char* what) {
    if (!fs::is_regular_file(png)) throw std::runtime_error(std::string("Missing display image for ") + what);
    const auto image = LoadImage(png);
    if (image.width != width || image.height != height)
        throw std::runtime_error(std::string("Unexpected display extent for ") + what + ": " +
                                 std::to_string(image.width) + "x" + std::to_string(image.height));
    if (image.rgba != rgba) throw std::runtime_error(std::string("Unexpected display pixels for ") + what);
}

void ExpectRgba(const std::array<float, 4>& actual, float r, float g, float b, float a, const char* what) {
    const float expected[4]{r, g, b, a};
    for (size_t i = 0; i < 4; ++i) {
        const auto tolerance = 1e-5f * std::max(1.0f, std::abs(expected[i]));
        if (!(std::abs(actual[i] - expected[i]) <= tolerance)) {
            std::ostringstream message;
            message << what << ": component " << i << " decoded to " << actual[i] << ", expected " << expected[i];
            throw std::runtime_error(message.str());
        }
    }
}

uint64_t U64(const Json& metadata, const char* key) { return metadata.at(key).get<uint64_t>(); }
std::string Str(const Json& metadata, const char* key) { return metadata.at(key).get<std::string>(); }
std::vector<uint64_t> Dimensions(const Json& metadata) {
    std::vector<uint64_t> values;
    for (const auto& value : metadata.at("dimensions")) values.push_back(value.get<uint64_t>());
    return values;
}

// The pinned writer names payloads `<capture>_dr_<type>_res_id_<id>_sub_<index>.bin`.
Json Sub(uint64_t index, uint64_t offset, uint64_t size, const std::string& file) {
    return Json{{"index", index}, {"offset", offset}, {"size", size}, {"modifiable", false}, {"file", file}};
}

Json BufferResource(uint64_t resId, uint64_t allocation, uint64_t offset, uint64_t size, const std::string& file) {
    return Json{{"heap_id", 0},
                {"heap_index", 0},
                {"res_id", resId},
                {"dimension", "D3D12_RESOURCE_DIMENSION_BUFFER"},
                {"format", "DXGI_FORMAT_UNKNOWN"},
                {"width", allocation},
                {"height", 1},
                {"depth", 1},
                {"mip_levels", 1},
                {"array_size", 1},
                {"sample_count", 1},
                {"size_in_bytes", allocation},
                {"row_pitch", allocation},
                {"subs", Json::array({Sub(0, offset, size, file)})}};
}

// A subresource footprint: the copy format, extent and row pitch belong to the
// subresource, not to the resource.
Json ImageSub(uint64_t index, uint64_t offset, uint64_t size, const std::string& file, const std::string& format,
              uint64_t width, uint64_t height, uint64_t rowPitch) {
    auto sub = Sub(index, offset, size, file);
    sub["format"] = format;
    sub["width"] = width;
    sub["height"] = height;
    sub["depth"] = 1;
    sub["row_pitch"] = rowPitch;
    return sub;
}

Json ImageResource(uint64_t resId, uint64_t heapId, const std::string& format, uint64_t width, uint64_t height,
                   uint64_t mipLevels, uint64_t rowPitch, Json subs) {
    return Json{{"heap_id", heapId},
                {"heap_index", 0},
                {"res_id", resId},
                {"dimension", "D3D12_RESOURCE_DIMENSION_TEXTURE2D"},
                {"format", format},
                {"width", width},
                {"height", height},
                {"depth", 1},
                {"mip_levels", mipLevels},
                {"array_size", 1},
                {"sample_count", 1},
                {"row_pitch", rowPitch},
                {"subs", std::move(subs)}};
}

// The header echoes the requested triple as decimal strings, exactly as upstream writes it.
Json Header(uint64_t submit, uint64_t command, uint64_t draw) {
    return Json{{"D3D12SDKVersion", "619"},
                {"gfxreconversion", "1.0.5-dev (dev:a20d3db+dx12) Release"},
                {"captureFile", "capture.gfxr"},
                {"dumpResourcesOptions",
                 {{"submit", std::to_string(submit)}, {"command", std::to_string(command)},
                  {"draw_call", std::to_string(draw)}}}};
}

// The selector a D3D12 execution produces (see Capture::DumpRequest).
Json Selector(uint64_t submit, uint64_t command, uint64_t draw, uint64_t block, uint64_t execute) {
    return Json{{"api", "d3d12"},     {"submit", submit},          {"command", command},
                {"draw_call", draw},  {"block_index", block},      {"execute_block_index", execute},
                {"recorded_block_index", block}};
}

void WriteReport(const fs::path& report, const Json& header, const Json& call) {
    Json document = Json::array();
    document.push_back(Json{{"header", header}});
    document.push_back(Json{{"draw_call", call}});
    std::ofstream out(report, std::ios::binary | std::ios::trunc);
    out << document.dump(2);
    if (!out) throw std::runtime_error("Could not write " + report.u8string());
}

std::vector<uint8_t> Rgba(std::initializer_list<int> values) {
    std::vector<uint8_t> bytes;
    for (const int value : values) bytes.push_back(static_cast<uint8_t>(value));
    return bytes;
}

// ---------------------------------------------------------------------------------------
// The full upstream record set: outputs, mesh and root parameters in one draw_call.
// ---------------------------------------------------------------------------------------
struct FullDump {
    fs::path directory, report;
    Json selector;
};

FullDump WriteFullDump(const fs::path& directory) {
    fs::create_directories(directory);
    const std::string kRgba = "DXGI_FORMAT_R8G8B8A8_UNORM";

    // Render target 0: two mips, each with its own copy footprint. The resource-level
    // extent and pitch describe mip 0 only, so a reader that ignores the per-subresource
    // footprint mislabels mip 1.
    const auto rtv0File0 = "capture_dr_rtv_res_id_1603_sub_0.bin", rtv0File1 = "capture_dr_rtv_res_id_1603_sub_1.bin";
    auto rtv0 = ImageResource(1603, 1669, kRgba, 2, 2, 2, 8,
                              Json::array({ImageSub(0, 0, 16, rtv0File0, kRgba, 2, 2, 8),
                                           ImageSub(1, 0, 4, rtv0File1, kRgba, 1, 1, 4)}));
    rtv0["attachment_slot"] = 0;
    WriteBytes(directory / rtv0File0, Rgba({16, 32, 48, 255, 0, 255, 0, 128, 255, 255, 255, 255, 1, 2, 3, 4}));
    WriteBytes(directory / rtv0File1, Rgba({10, 20, 30, 40}));

    // Render target 1 sits at array position 1 but binds attachment slot 3.
    const auto rtv1File = "capture_dr_rtv_res_id_1606_sub_0.bin";
    auto rtv1 = ImageResource(1606, 1670, kRgba, 2, 2, 1, 8, Json::array({ImageSub(0, 0, 16, rtv1File, kRgba, 2, 2, 8)}));
    rtv1["attachment_slot"] = 3;
    WriteBytes(directory / rtv1File, Rgba({9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 255, 254, 128, 64, 32, 16}));

    // Depth: a typed D32_FLOAT target with padded rows.
    const auto depthFile = "capture_dr_dsv_res_id_1600_sub_0.bin";
    auto depth = ImageResource(1600, 1671, "DXGI_FORMAT_D32_FLOAT", 2, 2, 1, 16,
                               Json::array({ImageSub(0, 0, 24, depthFile, "DXGI_FORMAT_D32_FLOAT", 2, 2, 16)}));
    {
        auto bytes = FloatBytes({0.0f, 0.5f});
        bytes.insert(bytes.end(), 8, 0xAA); // row padding must never reach the sidecar or the image
        const auto second = FloatBytes({1.0f, -1.0f});
        bytes.insert(bytes.end(), second.begin(), second.end());
        WriteBytes(directory / depthFile, bytes);
    }

    // Vertex buffers: the compacted `vertices[]` position is not the input slot.
    const auto vbSlot3File = "capture_dr_vertex_res_id_1683_sub_0.bin";
    auto vbSlot3 = BufferResource(1683, 256, 64, 96, vbSlot3File);
    vbSlot3["input_slot"] = 3;
    vbSlot3["stride_in_bytes"] = 16;
    vbSlot3["buffer_location"] = 1000;
    vbSlot3["view_size"] = 96;
    WriteBytes(directory / vbSlot3File, std::vector<uint8_t>(96, 0x11));

    const auto vbSlot0File = "capture_dr_vertex_res_id_1684_sub_0.bin";
    auto vbSlot0 = BufferResource(1684, 128, 0, 64, vbSlot0File);
    vbSlot0["input_slot"] = 0;
    vbSlot0["stride_in_bytes"] = 12;
    vbSlot0["buffer_location"] = 1100;
    vbSlot0["view_size"] = 64;
    WriteBytes(directory / vbSlot0File, std::vector<uint8_t>(64, 0x22));

    const auto indexFile = "capture_dr_index_res_id_1689_sub_0.bin";
    auto index = BufferResource(1689, 4096, 8, 24, indexFile);
    index["index_format"] = "DXGI_FORMAT_R32_UINT";
    index["stride_in_bytes"] = 4;
    index["buffer_location"] = 2000;
    index["view_size"] = 24;
    WriteBytes(directory / indexFile, std::vector<uint8_t>(24, 0x33));

    // Root CBV: the dumped range is a nonzero window into a larger allocation.
    const auto cbvFile = "capture_dr_cbv_res_id_1667_sub_0.bin";
    auto cbv = BufferResource(1667, 4096, 256, 1024, cbvFile);
    cbv["buffer_location"] = 166592512;
    WriteBytes(directory / cbvFile, std::vector<uint8_t>(1024, 0x44));
    auto rootCbv = cbv;
    rootCbv["root_parameter_index"] = 0;
    rootCbv["root_signature_type"] = "D3D12_ROOT_PARAMETER_TYPE_CBV";
    rootCbv["cmd_bind_type"] = "D3D12_ROOT_PARAMETER_TYPE_CBV";

    // Descriptor table: the compacted `descs[]` index is not the descriptor position.
    const auto srvFile = "capture_dr_srv_res_id_5934_sub_0.bin";
    auto srv = BufferResource(5934, 512, 48, 96, srvFile);
    srv["descriptor_index"] = 0;
    srv["stride_in_bytes"] = 12;
    srv["buffer_location"] = 3000;
    WriteBytes(directory / srvFile, std::vector<uint8_t>(96, 0x55));

    const auto srvOverrideFile = "capture_dr_srv_res_id_5935_sub_0.bin";
    auto srvOverride = BufferResource(5935, 256, 0, 48, srvOverrideFile);
    srvOverride["descriptor_index"] = 4;
    srvOverride["descriptor_type"] = "D3D12_DESCRIPTOR_RANGE_TYPE_UAV"; // wins over the range fallback
    WriteBytes(directory / srvOverrideFile, std::vector<uint8_t>(48, 0x66));

    const auto uavFile = "capture_dr_uav_res_id_5940_sub_0.bin";
    auto uav = BufferResource(5940, 128, 16, 32, uavFile);
    uav["descriptor_index"] = 5;
    WriteBytes(directory / uavFile, std::vector<uint8_t>(32, 0x77));

    const Json table0{{"range_index", 0},
                      {"range_type", "D3D12_DESCRIPTOR_RANGE_TYPE_SRV"},
                      {"num_descriptors", 2},
                      {"descs", Json::array({srv, srvOverride})}};
    const Json table1{{"range_index", 1},
                      {"range_type", "D3D12_DESCRIPTOR_RANGE_TYPE_UAV"},
                      {"num_descriptors", 1},
                      {"descs", Json::array({uav})}};
    const Json rootTable{{"root_parameter_index", 2},
                         {"root_signature_type", "D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE"},
                         {"cmd_bind_type", "D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE"},
                         {"descriptor_heap_type", "D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV"},
                         {"tables", Json::array({table0, table1})}};
    // A sampler table carries no resource and must not produce an artifact.
    const Json rootSampler{{"root_parameter_index", 3},
                           {"root_signature_type", "D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE"},
                           {"cmd_bind_type", "D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE"},
                           {"descriptor_heap_type", "D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER"},
                           {"tables", Json::array({Json{{"range_type", "D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER"},
                                                        {"num_descriptors", 1}}})}};

    const auto computeFile = "capture_dr_uav_res_id_5950_sub_0.bin";
    auto computeUav = BufferResource(5950, 64, 0, 16, computeFile);
    computeUav["buffer_location"] = 4000;
    WriteBytes(directory / computeFile, std::vector<uint8_t>(16, 0x88));
    auto computeRoot = computeUav;
    computeRoot["root_parameter_index"] = 0;
    computeRoot["root_signature_type"] = "D3D12_ROOT_PARAMETER_TYPE_UAV";
    computeRoot["cmd_bind_type"] = "D3D12_ROOT_PARAMETER_TYPE_UAV";

    const Json call{{"block_index", 133721},
                    {"execute_block_index", 225908},
                    {"drawcall_type", "draw"},
                    {"vertices", Json::array({vbSlot3, vbSlot0})},
                    {"index", index},
                    {"graphics_root_parameters", Json::array({rootCbv, rootTable, rootSampler})},
                    {"compute_root_parameters", Json::array({computeRoot})},
                    {"render_target_views", Json::array({rtv0, rtv1})},
                    {"depth_stencil_view", depth},
                    // Both indirect entries exist but hold no subresource: no artifact.
                    {"execute_indirect_arguments", Json{{"heap_id", 0}, {"heap_index", 0}, {"res_id", 0}}},
                    {"execute_indirect_counts", Json{{"heap_id", 0}, {"heap_index", 0}, {"res_id", 0}}}};

    FullDump dump;
    dump.directory = directory;
    dump.report = directory / "capture_dr.json";
    dump.selector = Selector(0, 1, 2, 133721, 225908);
    WriteReport(dump.report, Header(0, 1, 2), call);
    return dump;
}

// A minimal dump with a single displayable attachment, used by the identity and
// malformed-dump groups.
struct SmallDump {
    fs::path directory, report, raw, png;
    Json header, call, selector;
};

SmallDump WriteSmallDump(const fs::path& directory, const std::string& format = "DXGI_FORMAT_R8G8B8A8_UNORM") {
    fs::create_directories(directory);
    const std::string file = "capture_dr_rtv_res_id_1603_sub_0.bin";
    auto rtv = ImageResource(1603, 1669, format, 2, 2, 1, 8, Json::array({ImageSub(0, 0, 16, file, format, 2, 2, 8)}));
    rtv["attachment_slot"] = 0;

    SmallDump dump;
    dump.directory = directory;
    dump.report = directory / "capture_dr.json";
    dump.raw = directory / file;
    dump.png = dump.raw;
    dump.png.replace_extension(".png");
    dump.header = Header(0, 1, 2);
    dump.call = Json{{"block_index", 133721},
                     {"execute_block_index", 225908},
                     {"drawcall_type", "draw"},
                     {"render_target_views", Json::array({rtv})}};
    dump.selector = Selector(0, 1, 2, 133721, 225908);
    WriteBytes(dump.raw, Rgba({16, 32, 48, 255, 0, 255, 0, 128, 255, 255, 255, 255, 1, 2, 3, 4}));
    WriteReport(dump.report, dump.header, dump.call);
    return dump;
}

// ---------------------------------------------------------------------------------------
// Per-format element decoding
// ---------------------------------------------------------------------------------------
std::array<float, 4> Decode(std::initializer_list<int> values, const char* format, bool display = false) {
    std::vector<uint8_t> bytes;
    for (const int value : values) bytes.push_back(static_cast<uint8_t>(value));
    bytes.resize(std::max<size_t>(bytes.size(), 8), 0); // padded so no read crosses the element
    return DecodeDxgiElement(bytes.data(), format, display);
}

void ElementDecoding() {
    // Byte sizes and component counts come from the layout, never from a guess.
    const auto rgba = DescribeDxgiElement("DXGI_FORMAT_R8G8B8A8_UNORM");
    CHECK(rgba.bytes == 4 && rgba.components == 4);
    const auto bgrx = DescribeDxgiElement("DXGI_FORMAT_B8G8R8X8_UNORM");
    CHECK(bgrx.bytes == 4 && bgrx.components == 4);
    const auto packed = DescribeDxgiElement("DXGI_FORMAT_R11G11B10_FLOAT");
    CHECK(packed.bytes == 4 && packed.components == 3);
    const auto packed565 = DescribeDxgiElement("DXGI_FORMAT_R5G6B5_UNORM");
    CHECK(packed565.bytes == 2 && packed565.components == 3);
    CHECK(DescribeDxgiElement("DXGI_FORMAT_R8_UNORM").bytes == 1);
    const auto unsupported = DescribeDxgiElement("DXGI_FORMAT_BC1_UNORM");
    CHECK(unsupported.bytes == 0 && unsupported.components == 0);

    // UNORM normalizes; the sRGB variant keeps the same linear byte mapping here.
    ExpectRgba(Decode({0x10, 0x20, 0x30, 0xFF}, "DXGI_FORMAT_R8G8B8A8_UNORM"), 16 / 255.0f, 32 / 255.0f, 48 / 255.0f,
               1.0f, "R8G8B8A8_UNORM");
    ExpectRgba(Decode({0x10, 0x20, 0x30, 0xFF}, "DXGI_FORMAT_R8G8B8A8_UNORM_SRGB"), 16 / 255.0f, 32 / 255.0f,
               48 / 255.0f, 1.0f, "R8G8B8A8_UNORM_SRGB");
    // Missing channels decode to opaque black, not to garbage.
    ExpectRgba(Decode({0xFF}, "DXGI_FORMAT_R8_UNORM"), 1.0f, 0.0f, 0.0f, 1.0f, "R8_UNORM");
    ExpectRgba(Decode({0xFF, 0x80}, "DXGI_FORMAT_R8G8_UNORM"), 1.0f, 128 / 255.0f, 0.0f, 1.0f, "R8G8_UNORM");
    // The DXGI prefix is optional.
    ExpectRgba(Decode({0xFF}, "R8_UNORM"), 1.0f, 0.0f, 0.0f, 1.0f, "unprefixed R8_UNORM");
    // 16-bit UNORM reads little-endian channel pairs.
    ExpectRgba(Decode({0x00, 0x00, 0xFF, 0xFF, 0x00, 0x80, 0x00, 0x00}, "DXGI_FORMAT_R16G16B16A16_UNORM"), 0.0f, 1.0f,
               32768 / 65535.0f, 0.0f, "R16G16B16A16_UNORM");

    // BGRA remaps into RGBA; the X8 variant is opaque whatever the ignored byte holds.
    ExpectRgba(Decode({0x10, 0x20, 0x30, 0xFF}, "DXGI_FORMAT_B8G8R8A8_UNORM"), 48 / 255.0f, 32 / 255.0f, 16 / 255.0f,
               1.0f, "B8G8R8A8_UNORM");
    ExpectRgba(Decode({0x10, 0x20, 0x30, 0x00}, "DXGI_FORMAT_B8G8R8X8_UNORM"), 48 / 255.0f, 32 / 255.0f,
               16 / 255.0f, 1.0f, "B8G8R8X8_UNORM");

    // Channels that straddle byte boundaries.
    ExpectRgba(Decode({0xFF, 0xFF}, "DXGI_FORMAT_R5G6B5_UNORM"), 1.0f, 1.0f, 1.0f, 1.0f, "R5G6B5_UNORM");
    // R=0x3FF, G=0, B=0x3FF, A=2 packed as R|G<<10|B<<20|A<<30 = 0xBFF003FF.
    ExpectRgba(Decode({0xFF, 0x03, 0xF0, 0xBF}, "DXGI_FORMAT_R10G10B10A2_UNORM"), 1.0f, 0.0f, 1.0f, 2 / 3.0f,
               "R10G10B10A2_UNORM");

    // SNORM clamps the most negative code to -1 and maps to 0..1 for display.
    ExpectRgba(Decode({0x00, 0x80, 0xFF, 0x7F}, "DXGI_FORMAT_R16G16_SNORM"), -1.0f, 1.0f, 0.0f, 1.0f,
               "R16G16_SNORM");
    ExpectRgba(Decode({0x00, 0x80, 0xFF, 0x7F}, "DXGI_FORMAT_R16G16_SNORM", true), 0.0f, 1.0f, 0.0f, 1.0f,
               "R16G16_SNORM display");
    ExpectRgba(Decode({0x80}, "DXGI_FORMAT_R8_SNORM"), -1.0f, 0.0f, 0.0f, 1.0f, "R8_SNORM");
    ExpectRgba(Decode({0x80}, "DXGI_FORMAT_R8_SNORM", true), 0.0f, 0.0f, 0.0f, 1.0f, "R8_SNORM display");

    // Integer formats keep native values, and only normalize for display.
    ExpectRgba(Decode({0x2A}, "DXGI_FORMAT_R8_UINT"), 42.0f, 0.0f, 0.0f, 1.0f, "R8_UINT");
    ExpectRgba(Decode({0x2A}, "DXGI_FORMAT_R8_UINT", true), 42 / 255.0f, 0.0f, 0.0f, 1.0f, "R8_UINT display");
    ExpectRgba(Decode({0xFF}, "DXGI_FORMAT_R8_SINT"), -1.0f, 0.0f, 0.0f, 1.0f, "R8_SINT");
    ExpectRgba(Decode({0xFF}, "DXGI_FORMAT_R8_SINT", true), 0.5f - 1 / 254.0f, 0.0f, 0.0f, 1.0f,
               "R8_SINT display");

    // 32-bit floats are copied bit-exactly; 16-bit floats go through the half decoder.
    ExpectRgba(Decode({0x00, 0x00, 0xC0, 0x3F}, "DXGI_FORMAT_R32_FLOAT"), 1.5f, 0.0f, 0.0f, 1.0f, "R32_FLOAT");
    ExpectRgba(Decode({0x00, 0x00, 0xC0, 0x3F}, "DXGI_FORMAT_R32_FLOAT", true), 1.5f, 0.0f, 0.0f, 1.0f,
               "R32_FLOAT display");
    ExpectRgba(Decode({0x00, 0x3C}, "DXGI_FORMAT_R16_FLOAT"), 1.0f, 0.0f, 0.0f, 1.0f, "R16_FLOAT 1.0");
    ExpectRgba(Decode({0x00, 0xC0}, "DXGI_FORMAT_R16_FLOAT"), -2.0f, 0.0f, 0.0f, 1.0f, "R16_FLOAT -2.0");
    ExpectRgba(Decode({0x01, 0x00}, "DXGI_FORMAT_R16_FLOAT"), std::ldexp(1.0f, -24), 0.0f, 0.0f, 1.0f,
               "R16_FLOAT subnormal");
    CHECK(std::isinf(Decode({0x00, 0x7C}, "DXGI_FORMAT_R16_FLOAT")[0]));
    CHECK(std::isnan(Decode({0x00, 0x7E}, "DXGI_FORMAT_R16_FLOAT")[0]));
    // R11G11B10 is an unsigned packed float: R=1.0 occupies the low 11 bits.
    ExpectRgba(Decode({0xC0, 0x03, 0x00, 0x00}, "DXGI_FORMAT_R11G11B10_FLOAT"), 1.0f, 0.0f, 0.0f, 1.0f,
               "R11G11B10_FLOAT");

    // Anything this reader cannot decode must be refused rather than guessed.
    for (const char* format : {"DXGI_FORMAT_UNKNOWN", "DXGI_FORMAT_R32_TYPELESS", "DXGI_FORMAT_BC1_UNORM",
                               "DXGI_FORMAT_R8G8B8A8_USCALED", "DXGI_FORMAT_R8G8B8A8", "DXGI_FORMAT_R1_UNORM",
                               "DXGI_FORMAT_R9G9B9E5_SHAREDEXP", "DXGI_FORMAT_R64_FLOAT",
                               "DXGI_FORMAT_R8G8B8A8_UNORM_EXTRA", "DXGI_FORMAT_D32_FLOAT"}) {
        const std::string what = std::string("unsupported element ") + format;
        ExpectDiagnostic([&] { Decode({0, 0, 0, 0}, format); }, "Unsupported DXGI element format", what.c_str());
    }
}

// ---------------------------------------------------------------------------------------
// The whole upstream record set
// ---------------------------------------------------------------------------------------
void UpstreamArrayRecords(const fs::path& directory) {
    const auto dump = WriteFullDump(directory);
    const auto assets = ReadD3D12Resources(dump.report, dump.selector);

    // Outputs first (colour, then depth), then mesh, then graphics and compute root
    // parameters. The sampler table and both indirect entries carry no subresource.
    const std::vector<std::string> roles{"colorAttachment", "colorAttachment", "colorAttachment", "depthAttachment",
                                         "vertexBuffer",   "vertexBuffer",   "indexBuffer",    "rootParameter",
                                         "rootParameter",  "rootParameter",  "rootParameter",  "rootParameter"};
    CHECK(assets.size() == roles.size());
    for (size_t i = 0; i < roles.size(); ++i) CHECK(assets[i].role == roles[i]);
    // Colour attachment 0, mip 0.
    const auto& color0 = assets[0].metadata;
    CHECK(assets[0].role == "colorAttachment" && Str(color0, "category") == "output" && Str(color0, "aspect") == "COLOR");
    CHECK(U64(color0, "location") == 0 && U64(color0, "imageId") == 1603 && U64(color0, "resource_id") == 1603);
    CHECK(U64(color0, "heap_id") == 1669 && U64(color0, "heap_index") == 0 && !color0.contains("bufferId"));
    CHECK(Str(color0, "api") == "d3d12" && Str(color0, "dump_position") == "post_draw");
    CHECK(U64(color0, "subresource_index") == 0 && U64(color0, "size") == 16 && U64(color0, "offset") == 0);
    CHECK(Str(color0, "resource_format") == "DXGI_FORMAT_R8G8B8A8_UNORM");
    CHECK(Str(color0, "copy_format") == "DXGI_FORMAT_R8G8B8A8_UNORM" &&
          Str(color0, "format") == "DXGI_FORMAT_R8G8B8A8_UNORM");
    CHECK(Dimensions(color0) == std::vector<uint64_t>({2, 2, 1}));
    CHECK(U64(color0, "mipLevel") == 0 && U64(color0, "arrayLayer") == 0);
    CHECK(U64(color0, "mipLevels") == 2 && U64(color0, "arrayLayers") == 1);
    CHECK(Str(color0, "display_status") == "available" && !color0.contains("display_reason"));
    CHECK(!color0.contains("allocation_bytes")); // an image has no allocation size claim
    const auto color0Png = dump.directory / "capture_dr_rtv_res_id_1603_sub_0.png";
    CHECK(assets[0].file == color0Png && assets[0].size == 16);
    // The raw bytes stay reachable behind the display image.
    CHECK(Str(color0, "raw_file") == (dump.directory / "capture_dr_rtv_res_id_1603_sub_0.bin").u8string());
    CHECK(ReadBytes(dump.directory / "capture_dr_rtv_res_id_1603_sub_0.bin") ==
          Rgba({16, 32, 48, 255, 0, 255, 0, 128, 255, 255, 255, 255, 1, 2, 3, 4}));
    ExpectImage(color0Png, Rgba({16, 32, 48, 255, 0, 255, 0, 128, 255, 255, 255, 255, 1, 2, 3, 4}), 2, 2,
                "colour attachment 0 mip 0");

    // Colour attachment 0, mip 1: the per-subresource footprint wins over the resource extent.
    const auto& color0Mip1 = assets[1].metadata;
    CHECK(U64(color0Mip1, "subresource_index") == 1 && U64(color0Mip1, "mipLevel") == 1);
    CHECK(U64(color0Mip1, "arrayLayer") == 0 && U64(color0Mip1, "row_pitch") == 4);
    CHECK(Dimensions(color0Mip1) == std::vector<uint64_t>({1, 1, 1}));
    CHECK(Str(color0Mip1, "display_status") == "available");
    const auto color0Mip1Png = dump.directory / "capture_dr_rtv_res_id_1603_sub_1.png";
    CHECK(assets[1].file == color0Mip1Png && assets[1].size == 4);
    ExpectImage(color0Mip1Png, Rgba({10, 20, 30, 40}), 1, 1, "colour attachment 0 mip 1");

    // Colour attachment 1: array position 1, attachment slot 3.
    const auto& color1 = assets[2].metadata;
    CHECK(U64(color1, "location") == 3 && U64(color1, "imageId") == 1606);
    CHECK(Str(color1, "display_status") == "available");
    ExpectImage(dump.directory / "capture_dr_rtv_res_id_1606_sub_0.png",
                Rgba({9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 255, 254, 128, 64, 32, 16}), 2, 2, "colour attachment 1");

    // Depth attachment.
    const auto& depthMeta = assets[3].metadata;
    CHECK(assets[3].role == "depthAttachment" && Str(depthMeta, "aspect") == "DEPTH");
    CHECK(Str(depthMeta, "category") == "output" && U64(depthMeta, "imageId") == 1600);
    CHECK(Str(depthMeta, "format") == "DXGI_FORMAT_D32_FLOAT" && Str(depthMeta, "display_status") == "available");
    CHECK(U64(depthMeta, "row_pitch") == 16 && Dimensions(depthMeta) == std::vector<uint64_t>({2, 2, 1}));
    const auto depthPng = dump.directory / "capture_dr_dsv_res_id_1600_sub_0.png";
    CHECK(assets[3].file == depthPng);
    ExpectImage(depthPng, Rgba({0, 0, 0, 255, 128, 128, 128, 255, 255, 255, 255, 255, 0, 0, 0, 255}), 2, 2,
                "depth attachment");

    // Buffers stay raw: no display image, no display status, allocation kept separately.
    const auto& vertex3 = assets[4].metadata;
    CHECK(assets[4].role == "vertexBuffer" && Str(vertex3, "category") == "mesh");
    CHECK(U64(vertex3, "vertexBufferBinding") == 3 && U64(vertex3, "bufferId") == 1683);
    CHECK(!vertex3.contains("imageId") && !vertex3.contains("display_status") && !vertex3.contains("dimensions"));
    CHECK(U64(vertex3, "allocation_bytes") == 256 && U64(vertex3, "view_size") == 96);
    CHECK(U64(vertex3, "stride") == 16 && U64(vertex3, "buffer_location") == 1000);
    CHECK(U64(vertex3, "offset") == 64 && U64(vertex3, "size") == 96 && assets[4].size == 96);
    CHECK(Str(vertex3, "resource_format") == "DXGI_FORMAT_UNKNOWN");
    CHECK(assets[4].file == dump.directory / "capture_dr_vertex_res_id_1683_sub_0.bin");

    const auto& vertex0 = assets[5].metadata;
    CHECK(U64(vertex0, "vertexBufferBinding") == 0 && U64(vertex0, "bufferId") == 1684);
    CHECK(U64(vertex0, "stride") == 12 && U64(vertex0, "offset") == 0 && U64(vertex0, "size") == 64);

    const auto& indexMeta = assets[6].metadata;
    CHECK(assets[6].role == "indexBuffer" && Str(indexMeta, "category") == "mesh");
    CHECK(Str(indexMeta, "index_format") == "DXGI_FORMAT_R32_UINT" && U64(indexMeta, "stride") == 4);
    CHECK(U64(indexMeta, "offset") == 8 && U64(indexMeta, "size") == 24 && U64(indexMeta, "allocation_bytes") == 4096);
    CHECK(U64(indexMeta, "view_size") == 24 && U64(indexMeta, "buffer_location") == 2000);
    CHECK(assets[6].file == dump.directory / "capture_dr_index_res_id_1689_sub_0.bin");

    // Root CBV: allocation 4096, dumped window at offset 256 of 1024 bytes.
    const auto& cbvMeta = assets[7].metadata;
    CHECK(assets[7].role == "rootParameter" && Str(cbvMeta, "category") == "input");
    CHECK(Str(cbvMeta, "stage") == "graphics" && U64(cbvMeta, "root_parameter") == 0);
    CHECK(Str(cbvMeta, "type") == "D3D12_ROOT_PARAMETER_TYPE_CBV" && Str(cbvMeta, "access") == "read");
    CHECK(!cbvMeta.contains("descriptor_range") && !cbvMeta.contains("descriptor_index"));
    CHECK(U64(cbvMeta, "allocation_bytes") == 4096 && U64(cbvMeta, "offset") == 256 && U64(cbvMeta, "size") == 1024);
    CHECK(U64(cbvMeta, "buffer_location") == 166592512 && U64(cbvMeta, "bufferId") == 1667);

    // Descriptor table: range ordinal and descriptor position, not the compacted index.
    const auto& srvMeta = assets[8].metadata;
    CHECK(U64(srvMeta, "root_parameter") == 2 && U64(srvMeta, "descriptor_range") == 0);
    CHECK(U64(srvMeta, "descriptor_index") == 0 && U64(srvMeta, "bufferId") == 5934);
    CHECK(Str(srvMeta, "type") == "D3D12_DESCRIPTOR_RANGE_TYPE_SRV" && Str(srvMeta, "access") == "read");
    CHECK(U64(srvMeta, "stride") == 12 && U64(srvMeta, "offset") == 48 && U64(srvMeta, "size") == 96);
    CHECK(U64(srvMeta, "allocation_bytes") == 512);

    // A descriptor that carries its own type overrides the range fallback.
    const auto& overrideMeta = assets[9].metadata;
    CHECK(U64(overrideMeta, "descriptor_range") == 0 && U64(overrideMeta, "descriptor_index") == 4);
    CHECK(Str(overrideMeta, "type") == "D3D12_DESCRIPTOR_RANGE_TYPE_UAV" && Str(overrideMeta, "access") == "read_write");
    CHECK(U64(overrideMeta, "bufferId") == 5935);

    const auto& uavMeta = assets[10].metadata;
    CHECK(U64(uavMeta, "descriptor_range") == 1 && U64(uavMeta, "descriptor_index") == 5);
    CHECK(Str(uavMeta, "type") == "D3D12_DESCRIPTOR_RANGE_TYPE_UAV" && Str(uavMeta, "access") == "read_write");
    CHECK(U64(uavMeta, "offset") == 16 && U64(uavMeta, "size") == 32);

    const auto& computeMeta = assets[11].metadata;
    CHECK(Str(computeMeta, "stage") == "compute" && U64(computeMeta, "root_parameter") == 0);
    CHECK(Str(computeMeta, "type") == "D3D12_ROOT_PARAMETER_TYPE_UAV" && Str(computeMeta, "access") == "read_write");
    CHECK(U64(computeMeta, "bufferId") == 5950);

    // Only the four image bindings may produce a display artifact.
    size_t pngs = 0;
    for (const auto& entry : fs::directory_iterator(dump.directory))
        if (entry.path().extension() == ".png") ++pngs;
    CHECK(pngs == 4);
}

// ---------------------------------------------------------------------------------------
// Selector echo and block identity
// ---------------------------------------------------------------------------------------
void EchoAndBlockIdentity(const fs::path& directory) {
    const auto dump = WriteSmallDump(directory);
    // Control: the matching selector translates.
    CHECK(ReadD3D12Resources(dump.report, dump.selector).size() == 1);
    const auto before = Listing(dump.directory);

    // The echoed triple identifies the draw. A dump for another draw in the same
    // submit and command list, with both block values identical, must be refused.
    auto otherDraw = dump.selector;
    otherDraw["draw_call"] = 3;
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, otherDraw); },
                     "D3D12 dump selector did not match the selected execution", "a different draw in the same bundle");
    auto otherCommand = dump.selector;
    otherCommand["command"] = 0;
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, otherCommand); },
                     "D3D12 dump selector did not match the selected execution", "a different command list");
    auto otherSubmit = dump.selector;
    otherSubmit["submit"] = 1;
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, otherSubmit); },
                     "D3D12 dump selector did not match the selected execution", "a different submit");

    // A selector that does not state the triple at all is not a match either.
    auto incomplete = dump.selector;
    incomplete.erase("draw_call");
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, incomplete); },
                     "D3D12 dump selector did not match the selected execution", "a selector without a draw ordinal");

    // The backend blocks identify the execution and must match exactly.
    auto otherBlock = dump.selector;
    otherBlock["block_index"] = 133722;
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, otherBlock); },
                     "D3D12 dump block identities did not match the selected execution", "a different draw block");
    auto otherExecute = dump.selector;
    otherExecute["execute_block_index"] = 225909;
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, otherExecute); },
                     "D3D12 dump block identities did not match the selected execution", "a different execute block");
    auto missingBlock = dump.selector;
    missingBlock.erase("execute_block_index");
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, missingBlock); },
                     "D3D12 dump block identities did not match the selected execution",
                     "a selector without an execute block");

    // A non-decimal echo is a malformed dump, not a silent zero.
    auto hexEcho = dump.header;
    hexEcho["dumpResourcesOptions"]["submit"] = "0x0";
    WriteReport(dump.report, hexEcho, dump.call);
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); }, "Invalid D3D12 dump field: submit",
                     "a non-decimal echoed submit");
    WriteReport(dump.report, dump.header, dump.call);

    // No rejected selector may publish a translated artifact.
    CHECK(Listing(dump.directory) == before);
}

// ---------------------------------------------------------------------------------------
// Padded rows and the short final row
// ---------------------------------------------------------------------------------------
void PaddedRows(const fs::path& directory) {
    fs::create_directories(directory);
    const std::string format = "DXGI_FORMAT_R8G8B8A8_UNORM";
    const std::string file = "capture_dr_rtv_res_id_1603_sub_0.bin";

    // 2x2 RGBA8 with a 256-byte row pitch: the payload holds one padded row plus an
    // unpadded final row, so the file is (2-1)*256 + 8 = 264 bytes.
    std::vector<uint8_t> bytes = Rgba({16, 32, 48, 255, 0, 255, 0, 128});
    bytes.insert(bytes.end(), 248, 0xEE); // padding must never reach a decoded pixel
    const auto finalRow = Rgba({255, 255, 255, 255, 1, 2, 3, 4});
    bytes.insert(bytes.end(), finalRow.begin(), finalRow.end());
    CHECK(bytes.size() == 264);
    WriteBytes(directory / file, bytes);

    auto rtv = ImageResource(1603, 1669, format, 2, 2, 1, 256,
                             Json::array({ImageSub(0, 0, 264, file, format, 2, 2, 256)}));
    rtv["attachment_slot"] = 0;
    const Json call{{"block_index", 133721},
                    {"execute_block_index", 225908},
                    {"drawcall_type", "draw"},
                    {"render_target_views", Json::array({rtv})}};
    const auto selector = Selector(0, 1, 2, 133721, 225908);
    const auto report = directory / "capture_dr.json";
    WriteReport(report, Header(0, 1, 2), call);

    const auto assets = ReadD3D12Resources(report, selector);
    CHECK(assets.size() == 1);
    CHECK(assets[0].size == 264);
    CHECK(U64(assets[0].metadata, "row_pitch") == 256);
    CHECK(Dimensions(assets[0].metadata) == std::vector<uint64_t>({2, 2, 1}));
    CHECK(Str(assets[0].metadata, "display_status") == "available");
    const auto png = directory / "capture_dr_rtv_res_id_1603_sub_0.png";
    CHECK(assets[0].file == png);
    ExpectImage(png, Rgba({16, 32, 48, 255, 0, 255, 0, 128, 255, 255, 255, 255, 1, 2, 3, 4}), 2, 2,
                "padded 2x2 RGBA8");
    // The payload behind the display image is untouched.
    CHECK(ReadBytes(directory / file) == bytes);

    // A payload whose length disagrees with its pitch and extent is reported, not decoded.
    const std::string shortFile = "capture_dr_rtv_res_id_1606_sub_0.bin";
    WriteBytes(directory / shortFile, Rgba({1, 2, 3, 4, 5, 6, 7, 8}));
    auto truncated = ImageResource(1606, 1670, format, 2, 2, 1, 256,
                                   Json::array({ImageSub(0, 0, 8, shortFile, format, 2, 2, 256)}));
    truncated["attachment_slot"] = 1;
    const Json shortCall{{"block_index", 133721},
                         {"execute_block_index", 225908},
                         {"drawcall_type", "draw"},
                         {"render_target_views", Json::array({rtv, truncated})}};
    WriteReport(report, Header(0, 1, 2), shortCall);
    const auto shortAssets = ReadD3D12Resources(report, selector);
    CHECK(shortAssets.size() == 2);
    CHECK(Str(shortAssets[1].metadata, "display_status") == "unavailable");
    CHECK(Str(shortAssets[1].metadata, "display_reason") ==
          "The subresource byte length does not match its row pitch and extent");
    CHECK(shortAssets[1].file == directory / shortFile);
    CHECK(!fs::exists(directory / "capture_dr_rtv_res_id_1606_sub_0.png"));
}

// ---------------------------------------------------------------------------------------
// Typed depth with a native sidecar
// ---------------------------------------------------------------------------------------
void TypedDepth(const fs::path& directory) {
    fs::create_directories(directory);
    const std::string format = "DXGI_FORMAT_D32_FLOAT";
    const std::string file = "capture_dr_dsv_res_id_1600_sub_0.bin";

    // 2x2 D32_FLOAT with a 16-byte row pitch over an 8-byte row: the payload is
    // (2-1)*16 + 8 = 24 bytes and the final row is short.
    auto bytes = FloatBytes({0.0f, 0.5f});
    bytes.insert(bytes.end(), 8, 0xAA);
    const auto second = FloatBytes({1.0f, -1.0f});
    bytes.insert(bytes.end(), second.begin(), second.end());
    CHECK(bytes.size() == 24);
    WriteBytes(directory / file, bytes);

    const auto depth = ImageResource(1600, 1671, format, 2, 2, 1, 16,
                                     Json::array({ImageSub(0, 0, 24, file, format, 2, 2, 16)}));
    const Json call{{"block_index", 133721},
                    {"execute_block_index", 225908},
                    {"drawcall_type", "draw"},
                    {"depth_stencil_view", depth}};
    const auto report = directory / "capture_dr.json";
    WriteReport(report, Header(0, 1, 2), call);

    const auto assets = ReadD3D12Resources(report, Selector(0, 1, 2, 133721, 225908));
    CHECK(assets.size() == 1);
    CHECK(assets[0].role == "depthAttachment" && Str(assets[0].metadata, "aspect") == "DEPTH");
    CHECK(Str(assets[0].metadata, "display_status") == "available");
    const auto png = directory / "capture_dr_dsv_res_id_1600_sub_0.png";
    CHECK(assets[0].file == png);
    // Depth is displayed as clamped grey with an opaque alpha.
    ExpectImage(png, Rgba({0, 0, 0, 255, 128, 128, 128, 255, 255, 255, 255, 255, 0, 0, 0, 255}), 2, 2,
                "typed D32 depth");
    // The native samples survive unpadded, in row order, beside the display image.
    const auto sidecar = fs::u8path(png.u8string() + ".depth.bin");
    CHECK(fs::is_regular_file(sidecar));
    CHECK(ReadBytes(sidecar) == FloatBytes({0.0f, 0.5f, 1.0f, -1.0f}));
}

// ---------------------------------------------------------------------------------------
// Typeless resources interpreted through the view format
// ---------------------------------------------------------------------------------------
void TypelessViews(const fs::path& directory) {
    fs::create_directories(directory);
    const std::string typeless = "DXGI_FORMAT_R32_TYPELESS";
    const std::string typed = "DXGI_FORMAT_D32_FLOAT";
    const std::string depthFile = "capture_dr_dsv_res_id_1600_sub_0.bin";
    const std::string colorFile = "capture_dr_rtv_res_id_1603_sub_0.bin";

    auto bytes = FloatBytes({0.25f, 1.0f});
    bytes.insert(bytes.end(), 8, 0xAA);
    const auto second = FloatBytes({0.0f, 2.0f});
    bytes.insert(bytes.end(), second.begin(), second.end());
    WriteBytes(directory / depthFile, bytes);
    WriteBytes(directory / colorFile, std::vector<uint8_t>(16, 0x5A));

    // The copy footprint is typeless; the bound view resolves it.
    auto depth = ImageResource(1600, 1671, typeless, 2, 2, 1, 16,
                               Json::array({ImageSub(0, 0, 24, depthFile, typeless, 2, 2, 16)}));
    depth["view_format"] = typed;
    // An unresolved typeless colour view cannot be interpreted and must stay raw.
    auto color = ImageResource(1603, 1669, typeless, 2, 2, 1, 8,
                               Json::array({ImageSub(0, 0, 16, colorFile, typeless, 2, 2, 8)}));
    color["attachment_slot"] = 0;

    const Json call{{"block_index", 133721},
                    {"execute_block_index", 225908},
                    {"drawcall_type", "draw"},
                    {"render_target_views", Json::array({color})},
                    {"depth_stencil_view", depth}};
    const auto report = directory / "capture_dr.json";
    WriteReport(report, Header(0, 1, 2), call);

    const auto assets = ReadD3D12Resources(report, Selector(0, 1, 2, 133721, 225908));
    CHECK(assets.size() == 2);

    const auto& colorMeta = assets[0].metadata;
    CHECK(Str(colorMeta, "aspect") == "COLOR" && Str(colorMeta, "display_status") == "unavailable");
    CHECK(Str(colorMeta, "display_reason") == "DXGI format or copy footprint is not supported for display");
    CHECK(Str(colorMeta, "format") == typeless && Str(colorMeta, "copy_format") == typeless);
    CHECK(assets[0].file == directory / colorFile);
    CHECK(!fs::exists(directory / "capture_dr_rtv_res_id_1603_sub_0.png"));

    const auto& depthMeta = assets[1].metadata;
    CHECK(Str(depthMeta, "aspect") == "DEPTH" && Str(depthMeta, "display_status") == "available");
    CHECK(Str(depthMeta, "copy_format") == typeless && Str(depthMeta, "format") == typed);
    CHECK(Str(depthMeta, "resource_format") == typeless);
    const auto png = directory / "capture_dr_dsv_res_id_1600_sub_0.png";
    CHECK(assets[1].file == png);
    ExpectImage(png, Rgba({64, 64, 64, 255, 255, 255, 255, 255, 0, 0, 0, 255, 255, 255, 255, 255}), 2, 2,
                "typeless depth through the view format");
    CHECK(ReadBytes(fs::u8path(png.u8string() + ".depth.bin")) == FloatBytes({0.25f, 1.0f, 0.0f, 2.0f}));
}

// ---------------------------------------------------------------------------------------
// Layouts that must stay raw
// ---------------------------------------------------------------------------------------
void UnsupportedLayouts(const fs::path& directory) {
    fs::create_directories(directory);
    const std::string rgba = "DXGI_FORMAT_R8G8B8A8_UNORM";
    const std::string bcFile = "capture_dr_rtv_res_id_1601_sub_0.bin";
    const std::string viewFile = "capture_dr_rtv_res_id_1602_sub_0.bin";
    const std::string sampleFile = "capture_dr_rtv_res_id_1603_sub_0.bin";
    const std::string planeFile = "capture_dr_rtv_res_id_1604_sub_1.bin";
    const auto payload = std::vector<uint8_t>(16, 0x3C);
    for (const auto& file : {bcFile, viewFile, sampleFile, planeFile}) WriteBytes(directory / file, payload);

    // BC1: 4x4 in one 8-byte block. Nothing here may infer a format from bytes per pixel.
    auto bc = ImageResource(1601, 1669, "DXGI_FORMAT_BC1_UNORM", 4, 4, 1, 8,
                            Json::array({ImageSub(0, 0, 16, bcFile, "DXGI_FORMAT_BC1_UNORM", 4, 4, 8)}));
    bc["attachment_slot"] = 0;
    // A view whose layout disagrees with the copy footprint.
    auto mismatched = ImageResource(1602, 1670, rgba, 2, 2, 1, 8, Json::array({ImageSub(0, 0, 16, viewFile, rgba, 2, 2, 8)}));
    mismatched["attachment_slot"] = 1;
    mismatched["view_format"] = "DXGI_FORMAT_R16G16B16A16_UNORM";
    // A multisampled resource has no single-sample copy footprint.
    auto sampled = ImageResource(1603, 1671, rgba, 2, 2, 1, 8, Json::array({ImageSub(0, 0, 16, sampleFile, rgba, 2, 2, 8)}));
    sampled["attachment_slot"] = 2;
    sampled["sample_count"] = 4;
    // A plane beyond the resource's mips and array layers.
    auto plane = ImageResource(1604, 1672, rgba, 2, 2, 1, 8, Json::array({ImageSub(1, 0, 16, planeFile, rgba, 2, 2, 8)}));
    plane["attachment_slot"] = 3;

    const Json call{{"block_index", 133721},
                    {"execute_block_index", 225908},
                    {"drawcall_type", "draw"},
                    {"render_target_views", Json::array({bc, mismatched, sampled, plane})}};
    const auto report = directory / "capture_dr.json";
    WriteReport(report, Header(0, 1, 2), call);

    const auto assets = ReadD3D12Resources(report, Selector(0, 1, 2, 133721, 225908));
    CHECK(assets.size() == 4);
    const std::vector<std::string> files{bcFile, viewFile, sampleFile, planeFile};
    for (size_t i = 0; i < assets.size(); ++i) {
        CHECK(U64(assets[i].metadata, "location") == i);
        CHECK(Str(assets[i].metadata, "display_status") == "unavailable");
        CHECK(!assets[i].metadata.at("display_reason").get<std::string>().empty());
        // The raw payload is what the inspectors get.
        CHECK(assets[i].file == directory / files[i] && assets[i].size == 16);
        CHECK(ReadBytes(assets[i].file) == payload);
        auto png = directory / files[i];
        png.replace_extension(".png");
        CHECK(!fs::exists(png));
    }
    CHECK(Str(assets[0].metadata, "display_reason") == "DXGI format or copy footprint is not supported for display");
    CHECK(Str(assets[0].metadata, "copy_format") == "DXGI_FORMAT_BC1_UNORM");
    for (size_t i = 1; i < assets.size(); ++i)
        CHECK(Str(assets[i].metadata, "display_reason") ==
              "Unsupported plane, samples, or incompatible view and copy formats");
}

// ---------------------------------------------------------------------------------------
// Vertex slots, root ranges and byte ranges
// ---------------------------------------------------------------------------------------
void Bindings(const fs::path& directory) {
    const auto dump = WriteFullDump(directory);
    const auto assets = ReadD3D12Resources(dump.report, dump.selector);
    CHECK(assets.size() == 12);

    // The compacted `vertices[]` position is not the input slot: position 0 binds slot 3.
    CHECK(Str(assets[4].metadata, "category") == "mesh" && U64(assets[4].metadata, "vertexBufferBinding") == 3);
    CHECK(Str(assets[5].metadata, "category") == "mesh" && U64(assets[5].metadata, "vertexBufferBinding") == 0);
    // The compacted `descs[]` position is not the descriptor position either.
    CHECK(U64(assets[8].metadata, "descriptor_range") == 0 && U64(assets[8].metadata, "descriptor_index") == 0);
    CHECK(U64(assets[9].metadata, "descriptor_range") == 0 && U64(assets[9].metadata, "descriptor_index") == 4);
    CHECK(U64(assets[10].metadata, "descriptor_range") == 1 && U64(assets[10].metadata, "descriptor_index") == 5);
    // Byte ranges are the dumped window, never the allocation.
    CHECK(U64(assets[7].metadata, "allocation_bytes") == 4096 && U64(assets[7].metadata, "offset") == 256);
    CHECK(U64(assets[7].metadata, "size") == 1024 && assets[7].size == 1024);
    CHECK(U64(assets[4].metadata, "allocation_bytes") == 256 && U64(assets[4].metadata, "offset") == 64);
    CHECK(U64(assets[8].metadata, "allocation_bytes") == 512 && U64(assets[8].metadata, "offset") == 48);
    // A UAV is read/write, an SRV or CBV is read.
    CHECK(Str(assets[8].metadata, "access") == "read" && Str(assets[7].metadata, "access") == "read");
    CHECK(Str(assets[10].metadata, "access") == "read_write" && Str(assets[11].metadata, "access") == "read_write");

    // A second translation of the same dump is stable.
    const auto again = ReadD3D12Resources(dump.report, dump.selector);
    CHECK(again.size() == assets.size());
    for (size_t i = 0; i < assets.size(); ++i) CHECK(again[i].file == assets[i].file && again[i].role == assets[i].role);
}

// ---------------------------------------------------------------------------------------
// Malformed dumps
// ---------------------------------------------------------------------------------------
void Malformed(const fs::path& directory) {
    const auto dump = WriteSmallDump(directory);

    // A missing report is a failed replay, not an empty result.
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.directory / "absent_dr.json", dump.selector); },
                     "D3D12 replay returned no resource dump", "a missing dump report");

    // The record set is an array of blocks; each named record may appear only once.
    {
        Json document = Json::array();
        document.push_back(Json{{"header", dump.header}});
        document.push_back(Json{{"header", dump.header}});
        document.push_back(Json{{"draw_call", dump.call}});
        std::ofstream out(dump.report, std::ios::binary | std::ios::trunc);
        out << document.dump(2);
    }
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); }, "Duplicate D3D12 dump record: header",
                     "two header records");
    {
        Json document = Json::array();
        document.push_back(Json{{"header", dump.header}});
        document.push_back(Json{{"draw_call", dump.call}});
        document.push_back(Json{{"draw_call", dump.call}});
        std::ofstream out(dump.report, std::ios::binary | std::ios::trunc);
        out << document.dump(2);
    }
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); }, "Duplicate D3D12 dump record: draw_call",
                     "two draw_call records");
    {
        Json document = Json::array();
        document.push_back(Json{{"header", dump.header}});
        std::ofstream out(dump.report, std::ios::binary | std::ios::trunc);
        out << document.dump(2);
    }
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); }, "Missing D3D12 dump record: draw_call",
                     "a dump without a draw_call record");
    {
        Json document = Json::array();
        document.push_back(Json{{"header", "not-an-object"}});
        document.push_back(Json{{"draw_call", dump.call}});
        std::ofstream out(dump.report, std::ios::binary | std::ios::trunc);
        out << document.dump(2);
    }
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); }, "Missing D3D12 dump record: header",
                     "a header record that is not an object");
    {
        auto header = dump.header;
        header.erase("dumpResourcesOptions");
        WriteReport(dump.report, header, dump.call);
    }
    ExpectFailure([&] { ReadD3D12Resources(dump.report, dump.selector); }, "a header without dumpResourcesOptions");
    WriteReport(dump.report, dump.header, dump.call);
    CHECK(ReadD3D12Resources(dump.report, dump.selector).size() == 1);

    // Data paths: a bare `.bin` name that resolves to a regular file, nothing else.
    for (const auto& [file, what] : std::vector<std::pair<std::string, const char*>>{
             {"nested/capture_dr_rtv_res_id_1603_sub_0.bin", "a payload path with a directory"},
             {"capture_dr_rtv_res_id_1603_sub_0.dat", "a payload that is not a .bin"},
             {"capture_dr_rtv_res_id_1603_sub_9.bin", "a payload that does not exist"},
             {"", "an empty payload path"}}) {
        auto call = dump.call;
        call["render_target_views"][0]["subs"][0]["file"] = file;
        WriteReport(dump.report, dump.header, call);
        ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); }, "Invalid D3D12 resource data path",
                         what);
    }

    // The payload length must equal the descriptor.
    {
        auto call = dump.call;
        call["render_target_views"][0]["subs"][0]["size"] = 15;
        WriteReport(dump.report, dump.header, call);
        ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); },
                         "D3D12 resource file length differs from the dump descriptor", "a descriptor longer than the file");
        call["render_target_views"][0]["subs"][0]["size"] = 0;
        WriteReport(dump.report, dump.header, call);
        ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); },
                         "D3D12 resource file length differs from the dump descriptor", "a zero-length descriptor");
    }

    // Two bindings may never name the same payload: a compacted array cannot be trusted.
    {
        auto call = dump.call;
        auto second = call["render_target_views"][0];
        second["res_id"] = 1606;
        second["heap_id"] = 1670;
        second["attachment_slot"] = 1;
        call["render_target_views"].push_back(second);
        WriteReport(dump.report, dump.header, call);
        ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector); },
                         "Two D3D12 bindings name the same resource data file", "a payload named by two bindings");
    }

    WriteReport(dump.report, dump.header, dump.call);
    CHECK(ReadD3D12Resources(dump.report, dump.selector).size() == 1);
}

// ---------------------------------------------------------------------------------------
// Cancellation
// ---------------------------------------------------------------------------------------
void Cancellation(const fs::path& directory) {
    const auto dump = WriteSmallDump(directory);
    std::atomic_bool cancelled{false};
    // The cancel pointer is optional.
    CHECK(ReadD3D12Resources(dump.report, dump.selector).size() == 1);
    CHECK(ReadD3D12Resources(dump.report, dump.selector, nullptr).size() == 1);
    CHECK(ReadD3D12Resources(dump.report, dump.selector, &cancelled).size() == 1);
    CHECK(fs::remove(dump.png));
    cancelled = true;
    ExpectDiagnostic([&] { ReadD3D12Resources(dump.report, dump.selector, &cancelled); },
                     "D3D12 resource translation cancelled", "an already-cancelled translation");
    CHECK(!fs::exists(dump.png));
}
} // namespace

void RunD3D12ResourceTests(const std::filesystem::path& root) {
    const auto base = root / "d3d12-resources";
    fs::create_directories(base);
    Group("element decoding", [&] { ElementDecoding(); });
    Group("upstream array records", [&] { UpstreamArrayRecords(base / "records"); });
    Group("echo and block identity", [&] { EchoAndBlockIdentity(base / "identity"); });
    Group("padded rows and the short final row", [&] { PaddedRows(base / "padded"); });
    Group("typed depth with a native sidecar", [&] { TypedDepth(base / "depth"); });
    Group("typeless resources through the view format", [&] { TypelessViews(base / "typeless"); });
    Group("unsupported layouts stay raw", [&] { UnsupportedLayouts(base / "raw"); });
    Group("vertex slots, root ranges and byte ranges", [&] { Bindings(base / "bindings"); });
    Group("malformed dumps", [&] { Malformed(base / "malformed"); });
    Group("cancellation", [&] { Cancellation(base / "cancel"); });
    fs::remove_all(base);
    std::cout << "D3D12 resource translation checks passed\n";
}
} // namespace gfx::tests
