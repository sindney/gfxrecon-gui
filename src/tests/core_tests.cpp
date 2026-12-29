#include "analysis/capture.h"
#include "analysis/import.h"
#include "analysis/index.h"
#include "analysis/mesh.h"
#include "analysis/image_orientation.h"
#include "analysis/image_display.h"
#include "analysis/image_details.h"
#include "analysis/image_readback_layout.h"
#include "analysis/image_subresources.h"
#include "analysis/depth_sample.h"
#include "platform/jdwp.h"
#include "platform/process.h"
#include "shaders/syntax.h"
#include "shaders/interface.h"
#include "shaders/metadata.h"
#include "shaders/diagnostics.h"
#include "shaders/decode.h"
#include "replay/replay.h"
#include "platform/android_display.h"
#include "capture/gles_capture.h"
#include "capture/capture.h"
#include "cli/cli.h"
#include "core/artifacts.h"
#include "core/image_io.h"
#include "core/tools.h"
#include "core/d3d12_capability.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <sstream>
#include <thread>
#include <cstring>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#undef LoadImage
#include <shellapi.h>
#include <io.h>
#include <fcntl.h>
#endif

#define CHECK(x) do { if (!(x)) throw std::runtime_error("Check failed: " #x); } while (false)
namespace gfx::tests {
void ProfileReplay(const std::filesystem::path&,const std::filesystem::path&,const std::string&,const std::filesystem::path&,const std::filesystem::path&,bool);
void DumpFeasibility(const std::filesystem::path&,const std::filesystem::path&,const std::string&,const std::filesystem::path&,const std::filesystem::path&,uint32_t,const std::string&);
void RunAnalysisTests(const std::filesystem::path& root);
void RunCacheTests(const std::filesystem::path& root);
void RunPipelineCacheTests(const std::filesystem::path& root);
void RunOptimizerTests(const std::filesystem::path& root);
void RunCaptureSaveTests(const std::filesystem::path& root);
void RunDeviceTests(const std::filesystem::path& root);
void RunAndroidCaptureTests(const std::filesystem::path& root);
void RunMeshTests(const std::filesystem::path& root);
void RunLiveCaptureTests(const std::string&,const std::string&,const std::string&,const std::string&,const std::filesystem::path&);
void RunD3D12ValidationTests();
void RunD3D12ResourceTests(const std::filesystem::path& root);
void RunD3D12MeshTests(const std::filesystem::path& root);
void RunD3D12CaptureTests(const std::filesystem::path& root);
void RunD3D12SessionTests(const std::filesystem::path& root);
void RunD3D12DesktopCliTests(const std::filesystem::path& root, const std::string& self);
void BenchmarkIndex(const std::filesystem::path& root);
void RunExportTests(const std::filesystem::path& root);
void RunImageDecodeTests(const std::filesystem::path& root);
void RunCliTests(const std::filesystem::path& root);
void RunGlesTests(const std::filesystem::path& root);
#ifdef GFXRECON_RDC_CONVERTER
std::optional<int> RunRdcTestWorker(int argc, char** argv);
void RunRdcConversionTests(const std::filesystem::path& root);
#endif
void RunGlesFakeDeviceTests(const std::filesystem::path& root);
void RunGlesLiveDiagnosticsTests(const std::filesystem::path& root);
void RunGlesLiveSessionTests(const std::filesystem::path& root);
void RunReplayCliTests(const std::filesystem::path& root);
void GpuMeasurementTests(const std::filesystem::path& root);
void MeasurementTelemetryTests();
void PerfSessionTests(const std::filesystem::path& root);
void GpuCounterTests(const std::filesystem::path& root);
void PerformanceSeriesTests();
void ImageDisplayTests(const std::filesystem::path& root);
void ImageDisplayOutlineTests(const std::filesystem::path& root);
void RelationStorageTests(const std::filesystem::path& root);
void RelationCacheTests(const std::filesystem::path& root);
void RelationQueryTests(const std::filesystem::path& root);
void RelationCliTests(const std::filesystem::path& root);
gfx::Json RelationBenchmark(const std::filesystem::path& root, size_t executionCount = 100000);
}
namespace {
using Color = TextEditor::PaletteIndex;
void CheckToken(const std::string& s, bool spirv, Color expected, size_t length = 0) {
    const char* first = nullptr; const char* last = nullptr; Color c{};
    CHECK((spirv ? gfx::TokenizeSpirv : gfx::TokenizeGlsl)(s.data(), s.data() + s.size(), first, last, c));
    CHECK(first == s.data()); CHECK(last > first); CHECK(last <= s.data() + s.size()); CHECK(c == expected);
    if (length) CHECK(static_cast<size_t>(last - first) == length);
}
void SyntaxTests() {
    CHECK(gfx::GlslLanguage().mTokenRegexStrings.empty());
    CHECK(gfx::SpirvLanguage().mTokenRegexStrings.empty());
    CHECK(gfx::SpirvLanguage().mSingleLineComment == ";");
    CHECK(gfx::GlslLanguage().mCommentStart == "/*");
    CheckToken("layout", false, Color::Keyword);
    CheckToken("vec4", false, Color::Keyword);
    CheckToken("mat3x4", false, Color::Keyword);
    CheckToken("material", false, Color::Identifier);
    CheckToken("vec4offset", false, Color::Identifier);
    CheckToken("gl_Position", false, Color::KnownIdentifier);
    CheckToken("texture", false, Color::KnownIdentifier);
    CheckToken("1e-3+2", false, Color::Number, 4);
    CheckToken("0x1.fp+3", false, Color::Number, 8);
    CheckToken("# version 460", false, Color::Preprocessor, 9);
    CheckToken("// comment", false, Color::Comment);
    CheckToken("/* comment */ int", false, Color::MultiLineComment, 13);
    CheckToken("; OpName %id", true, Color::Comment);
    CheckToken("%1000 =", true, Color::Identifier, 5);
    CheckToken("OpEntryPoint", true, Color::Keyword);
    CheckToken("Fragment", true, Color::KnownIdentifier);
    CheckToken("\"name\\\"quoted\" tail", true, Color::String, 14);
    CheckToken("-0x1p+0", true, Color::Number);
    const auto start = std::chrono::steady_clock::now();
    size_t tokens = 0;
    std::string document;
    for (int i = 0; i < 10000; ++i) document += "layout(location = 0) out vec4 color; color = vec4(1.0e-3) + gl_FragCoord; // test\n";
    size_t offset = 0;
    while (offset < document.size()) {
        const auto newline = document.find('\n', offset);
        const char* cursor = document.data() + offset;
        const char* lineEnd = document.data() + newline;
        while (cursor != lineEnd) {
            const char *first, *last; Color c;
            if (!gfx::TokenizeGlsl(cursor, lineEnd, first, last, c)) break;
            CHECK(last > cursor); cursor = last; ++tokens;
        }
        offset = newline + 1;
    }
    auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::cout << "GLSL: 10000 lines, " << document.size() << " bytes, " << tokens << " tokens, " << ms << " ms\n";
    CHECK(tokens > 100000);
}
void MetadataTests(const std::filesystem::path& dir) {
    const auto binary=dir/"draw-index.spv";
    auto writeWords=[&](std::initializer_list<uint32_t> code){std::ofstream out(binary,std::ios::binary);for(const auto word:code)out.write(reinterpret_cast<const char*>(&word),4);};
    writeWords({0x07230203,0x00010300,0,20,0,(4u<<16)|71,10,11,4426});CHECK(gfx::ShaderUsesDrawIndex(binary));
    writeWords({0x07230203,0x00010300,0,20,0,(5u<<16)|72,10,0,11,4426});CHECK(gfx::ShaderUsesDrawIndex(binary));
    writeWords({0x07230203,0x00010300,0,20,0,(4u<<16)|71,10,11,42});CHECK(!gfx::ShaderUsesDrawIndex(binary));
    writeWords({0x07230203,0x00010300,0,20,0,(4u<<16)|71,10});bool malformed=false;
    try{gfx::ShaderUsesDrawIndex(binary);}catch(...){malformed=true;}CHECK(malformed);std::filesystem::remove(binary);
    std::vector<uint32_t> words{0x07230203, 0x00010300, 0, 100, 0};
    auto append = [&](uint32_t op, std::vector<uint32_t> operands, const std::string& text) {
        auto count = (text.size() + 1 + 3) / 4; const auto first = operands.size(); operands.resize(first + count, 0);
        for (size_t i = 0; i < text.size(); ++i) operands[first + i / 4] |= uint32_t(static_cast<unsigned char>(text[i])) << ((i % 4) * 8);
        words.push_back((static_cast<uint32_t>(operands.size() + 1) << 16) | op); words.insert(words.end(), operands.begin(), operands.end());
    };
    append(7, {10}, "shader.frag");
    append(3, {2, 450, 10}, "#version 450\nvoid main()");
    append(2, {}, "{}\n");
    words.insert(words.end(), {(4u << 16) | 8, 10, 2, 5});
    append(11, {11}, "NonSemantic.Shader.DebugInfo.100");
    auto result = gfx::ReadShaderMetadata(words);
    CHECK(result.capturedSource.find("void main(){}") != std::string::npos);
    CHECK(result.debug["sources"][0]["file"] == "shader.frag");
    CHECK(result.debug["line_mappings"][0]["line"] == 2);
    CHECK(!result.debug["source_stepping_available"].get<bool>());
    const auto stripped = gfx::ReadShaderMetadata({0x07230203, 0x00010300, 0, 1, 0});
    CHECK(stripped.capturedSource.empty() && !stripped.debug["has_embedded_source"].get<bool>());
    words.push_back(0); bool rejected = false;
    try { gfx::ReadShaderMetadata(words); } catch (...) { rejected = true; }
    CHECK(rejected); words.back() = (50u << 16) | 3; rejected = false;
    try { gfx::ReadShaderMetadata(words); } catch (...) { rejected = true; }
    CHECK(rejected);
}
void D3D12IndexTests(const std::filesystem::path& dir, const std::string& self) {
    namespace fs = std::filesystem;
    using gfx::Json;
    const auto root = dir / "d3d12-index";
    fs::create_directories(root);
    const auto fixture = root / "fixture.gfxr";
    const auto put = [](std::ostream& out, uint64_t value, unsigned count) {
        for (unsigned i = 0; i < count; ++i) out.put(static_cast<char>(value >> (8 * i)));
    };
    const auto raw = [&](uint32_t type, uint32_t family, uint64_t size, uint64_t actual = 0) {
        std::ofstream out(fixture, std::ios::binary);
        out.write("GFXR", 4); put(out, 0, 4); put(out, 1, 4); put(out, 1, 4); put(out, 1, 4); put(out, 1, 4);
        put(out, 0, 8); put(out, 5, 4);
        put(out, size, 8); put(out, type, 4); put(out, (family << 16) | 0x1000, 4);
        for (uint64_t n = 4; n < (actual ? actual : size); ++n) out.put(0);
    };
    raw(4, 3, 12); CHECK(gfx::DetectD3D12Capture(fixture));
    raw(0x80000004, 2, 20); CHECK(gfx::DetectD3D12Capture(fixture));
    raw(0x80000006, 3, 28); CHECK(gfx::DetectD3D12Capture(fixture));
    raw(4, 1, 12); CHECK(!gfx::DetectD3D12Capture(fixture));
    raw(0x80000006, 3, 12);
    try { (void)gfx::DetectD3D12Capture(fixture); CHECK(false); }
    catch (const std::exception& e) { CHECK(std::string(e.what()).find("truncated API call header") != std::string::npos); }
    raw(4, 3, UINT64_MAX, 12);
    try { (void)gfx::DetectD3D12Capture(fixture); CHECK(false); }
    catch (const std::exception& e) { CHECK(std::string(e.what()).find("beyond the input file") != std::string::npos); }
    raw(0x80000006, 2, 28);
    std::atomic_bool cancel{true};
    try { (void)gfx::DetectD3D12Capture(fixture, &cancel); CHECK(false); }
    catch (const std::exception& e) { CHECK(std::string(e.what()).find("cancelled") != std::string::npos); }

    constexpr uint64_t main = 9007199254740993ull, bundle = 22, queue = 33;
    const auto jsonl = root / "fixture.jsonl";
    {
        std::ofstream out(jsonl);
        auto line = [&](const Json& j) { out << j.dump() << '\n'; };
        uint64_t block = 0;
        auto method = [&](const char* type, uint64_t handle, const char* name, const Json& args = Json::object(), bool success = false) {
            Json call{{"object", {{"type", type}, {"handle", handle}}}, {"thread", 7}, {"name", name}, {"args", args}};
            if (success) call["return"] = "S_OK";
            line({{"index", ++block}, {"method", call}});
        };
        auto list = [&](uint64_t id, const char* name, const Json& args = Json::object()) { method("ID3D12GraphicsCommandList", id, name, args); };
        auto start = [&](uint64_t id, uint64_t pso) { method("ID3D12Device", 11, "CreateCommandList", {{"ppCommandList", id}, {"pInitialState", pso}}, true); };
        const Json draw{{"VertexCountPerInstance", 6}, {"InstanceCount", 2}, {"StartVertexLocation", 1}};
        line({{"header", {{"source-path", "fixture.gfxr"}}}});
        line({{"state", {{"marker_type", "BeginMarker"}, {"frame_number", 42}}}});
        method("ID3D12Device", 11, "CreateGraphicsPipelineState", {{"ppPipelineState", 77}, {"pDesc", {{"VS", {{"BytecodeLength", 128}}}, {"PS", {{"BytecodeLength", 256}}}}}}, true);
        start(bundle, 77); list(bundle, "DrawInstanced", draw); list(bundle, "DrawInstanced", draw); list(bundle, "Close");
        start(main, 77);
        method("ID3D12Object", main, "SetName", {{"Name", "main list"}}, true);
        list(main, "IASetPrimitiveTopology", {{"PrimitiveTopology", "D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST"}});
        list(main, "OMSetRenderTargets", {{"pRenderTargetDescriptors", {{{"heap_id", 19}, {"index", 5}}}}});
        list(main, "ExecuteBundle", {{"pCommandList", bundle}});
        list(main, "DispatchMesh", {{"ThreadGroupCountX", 1}});
        list(main, "OMSetRenderTargets", {{"pRenderTargetDescriptors", {{{"heap_id", 19}, {"index", 6}}}}});
        list(main, "DrawInstanced", draw); list(main, "Close");
        line({{"state", {{"marker_type", "EndMarker"}, {"frame_number", 42}}}});
        method("ID3D12CommandQueue", queue, "ExecuteCommandLists", {{"NumCommandLists", 2}, {"ppCommandLists", {main, main}}});
        method("ID3D12CommandQueue", queue, "ExecuteCommandLists", {{"NumCommandLists", 1}, {"ppCommandLists", {main}}});
        method("ID3D12GraphicsCommandList", main, "Reset", {{"pInitialState", 88}}, true);
        list(main, "DrawInstanced", draw); list(main, "Close");
        method("ID3D12CommandQueue", queue, "ExecuteCommandLists", {{"NumCommandLists", 1}, {"ppCommandLists", {main}}});
        line({{"frame", {{"marker_type", "EndMarker"}, {"frame_number", 42}}}});
        method("ID3D12GraphicsCommandList", main, "Reset", {{"pInitialState", 99}}, true);
        list(main, "DrawInstanced", draw);
    }
    const auto verify = [&](const gfx::Capture& c) {
        CHECK(c.IsD3D12() && c.frames == 1 && c.executions.size() == 13);
        CHECK(c.objects.at(main).name == "main list");
        CHECK(c.pipelines.at(77).size() == 2);
        CHECK(c.ModuleEditLimitation(0).find("D3D12") != std::string::npos);
        const auto first = c.DumpRequest(0), sibling = c.DumpRequest(1), later = c.DumpRequest(3);
        CHECK(first.at("draw_call") == 0 && sibling.at("draw_call") == 1 && later.at("draw_call") == 2);
        CHECK(first.at("block_index") == sibling.at("block_index") && first.at("recorded_block_index") != sibling.at("recorded_block_index"));
        CHECK(c.executions[0].invocationPath == std::vector<uint64_t>({main, bundle}));
        CHECK(c.executions[2].unavailable.find("does not count") != std::string::npos);
        CHECK(c.DumpRequest(4).at("command") == 1 && c.DumpRequest(8).at("submit") == 1);
        CHECK(c.DumpRequest(12).at("submit") == 2 && c.executions[12].generation == 2);
        CHECK(c.executions.front().d3d12State->at("render_targets")[0]["index"] == 5);
        CHECK(c.executions[3].d3d12State->at("render_targets")[0]["index"] == 6);
        CHECK(c.executions.back().d3d12State->at("pipeline") == 88 && !c.executions.back().d3d12State->contains("render_targets"));
        CHECK(c.events.at(c.executions[3].event).receiver == main && c.events.at(c.executions[3].event).drawCounts->triangles == 4);
        CHECK(c.events.back().draw && std::none_of(c.executions.begin(), c.executions.end(), [&](const auto& e) { return e.event == c.events.size() - 1; }));
    };
    const auto capture = gfx::ReadCapture(jsonl, nullptr, true);
    CHECK(capture->IsD3D12());
    CHECK(gfx::D3D12ShaderExtension("VS") == ".vso" && gfx::D3D12ShaderExtension("PS") == ".pso" &&
          gfx::D3D12ShaderExtension("CS") == ".cso" && gfx::D3D12ShaderExtension("unknown").empty());
    verify(*capture);
    const auto bin = root / "index.bin";
    gfx::WriteCaptureIndex(*capture, bin);
    verify(*gfx::ReadCaptureIndex(jsonl, bin));
    { std::fstream old(bin, std::ios::binary | std::ios::out | std::ios::in); old.seekp(8); put(old, gfx::kIndexSchema - 1, 4); }
    try { (void)gfx::ReadCaptureIndex(jsonl, bin); CHECK(false); }
    catch (const std::exception& e) { CHECK(std::string(e.what()).find("Unsupported index schema") != std::string::npos); }
#ifdef _WIN32
    const auto tools = root / "tools";
    fs::create_directories(tools);
    const auto converter = tools / "gfxrecon-convert.exe";
    fs::copy_file(fs::u8path(self), converter);
    fs::copy_file(jsonl, root / "converter-fixture.jsonl");
    const gfx::ToolMap configured{{"d3d12_tools", tools.u8string()}};
    auto opened = gfx::ImportCapture(fixture, root / "cache", configured);
    CHECK(!opened.cacheHit); verify(*opened.capture);
    CHECK(gfx::ImportCapture(fixture, root / "cache", configured).cacheHit);
    { std::ofstream mod(converter, std::ios::binary | std::ios::app); mod << "changed tool identity"; }
    const auto changed = gfx::ImportCapture(fixture, root / "cache", configured);
    CHECK(!changed.cacheHit && changed.directory != opened.directory); verify(*changed.capture);
    const auto replay = tools / "gfxrecon-replay.exe";
    fs::copy_file(fs::u8path(self), replay);
    fs::create_directories(tools / "D3D12");
    { std::ofstream out(tools / "D3D12" / "D3D12Core.dll"); out << "test runtime"; }
    const auto toolConfig = root / "tools.json";
    { std::ofstream out(toolConfig); out << Json(configured).dump(); }
    const auto settings = root / "settings";
    const auto invoke = [&](std::vector<std::string> args) {
        args.insert(args.end(), {"--capture", fixture.u8string(), "--settings-dir", settings.u8string(), "--tools", toolConfig.u8string(), "--quiet"});
        std::ostringstream out;
        std::atomic_bool stopped{false};
        const auto exit = gfx::cli::Main(args, out, stopped);
        return std::make_pair(exit, Json::parse(out.str()));
    };
    const auto [frameExit, frame] = invoke({"replay", "frame", "--frame", "1"});
    CHECK(frameExit == 0 && frame.at("result").contains("image_png") && frame.at("result")["cache_hit"] == false);
    const auto manifestPath = fs::u8path(frame.at("result").at("manifest").get<std::string>());
    std::ifstream manifestInput(manifestPath);
    const auto manifest = Json::parse(manifestInput);
    CHECK(manifest["api"] == "d3d12" && manifest["agility_runtime_present"] == true && manifest["validation_requested"] == false);
    CHECK(manifest["artifacts"].size() >= 2 && manifest["backend_sha256"] == gfx::Sha256File(replay));
    const auto [repeatExit, repeat] = invoke({"replay", "frame", "--frame", "1"});
    CHECK(repeatExit == 0 && repeat.at("result")["manifest"] != frame.at("result")["manifest"] && !repeat.at("result")["cache_hit"].get<bool>());
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"replay", "frame", "--frame", "1", "--target", "android"},
             {"replay", "frame", "--frame", "1", "--memory-translation", "default"},
             {"replay", "frame", "--frame", "1", "--swapchain", "virtual"},
             {"replay", "frame", "--frame", "1", "--override", "77=missing.spv"},
             {"perf", "--frames", "1"}, {"index", "build"}, {"dump", "--out", (root / "dump").u8string()},
             {"shader", "export", "77", "--out", (root / "shader").u8string()}}) {
        const auto [exit, error] = invoke(args);
        if (exit != 4 || error.at("error").value("code", "") != "unsupported_capability")
            throw std::runtime_error("Unexpected D3D12 rejection: " + error.dump());
    }
    const auto [vizExit, viz] = invoke({"replay", "draw", "--execution", "0", "--visualize", "wireframe"});
    CHECK(vizExit == 4 && viz.at("error")["code"] == "visualization_unsupported");
    const auto [drawExit, draw] = invoke({"draw", "--execution", "1"});
    CHECK(drawExit == 0 && draw.at("result").at("selector")["draw_call"] == 1);
    const auto [readExit, read] = invoke({"replay", "draw", "--execution", "0", "--full"});
    if(readExit)throw std::runtime_error("D3D12 fixture replay failed: "+read.dump());
    CHECK(read.at("result").at("outputs").size()==1 && read.at("result").contains("image_png"));
    const auto [badExit,bad]=invoke({"replay","draw","--execution","1"});
    CHECK(badExit!=0 && bad.at("error").at("message").get<std::string>().find("selector did not match")!=std::string::npos);
    CHECK(!fs::exists(root / "dump") && !fs::exists(root / "shader"));
#else
    (void)self;
#endif
    std::cout << "D3D12 import, indexing and selector checks passed\n";
}

void CaptureTests(const std::filesystem::path& dir) {
    const auto file = dir / "fixture.jsonl";
    {
        std::ofstream f(file);
        f << R"({"header":{"gfxrecon-version":"fixture"}})" << '\n';
        f << R"({"index":4294967297,"function":{"name":"vkBeginCommandBuffer","args":{"commandBuffer":42}}})" << '\n';
        f << R"({"index":4294967298,"function":{"name":"vkCmdBindPipeline","args":{"commandBuffer":42,"pipelineBindPoint":"VK_PIPELINE_BIND_POINT_GRAPHICS","pipeline":9007199254740993}}})" << '\n';
        f << R"({"index":4294967299,"function":{"name":"vkCmdDraw","args":{"commandBuffer":42,"vertexCount":3}}})" << '\n';
        f << R"({"index":4294967300,"function":{"name":"vkBeginCommandBuffer","args":{"commandBuffer":42}}})" << '\n';
        f << R"({"index":4294967301,"function":{"name":"vkCmdDraw","args":{"commandBuffer":42}}})" << '\n';
    }
    auto capture = gfx::ReadCapture(file);
    CHECK(capture->events.size() == 5);
    CHECK(capture->events[2].pipeline == 9007199254740993ull);
    CHECK(capture->events[4].pipeline == 0);
    CHECK(capture->ReadEvent(2)["function"]["args"]["vertexCount"] == 3);
    {
        std::ofstream f(file, std::ios::trunc);
        f << R"({"index":1,"function":{"name":"vkBeginCommandBuffer","args":{"commandBuffer":10}}})" << '\n';
        f << R"({"index":2,"function":{"name":"vkCmdBeginRendering","args":{"commandBuffer":10}}})" << '\n';
        f << R"({"index":3,"function":{"name":"vkCmdDraw","args":{"commandBuffer":10}}})" << '\n';
        f << R"({"index":4,"function":{"name":"vkCmdEndRendering","args":{"commandBuffer":10}}})" << '\n';
        f << R"({"index":5,"function":{"name":"vkQueueSubmit","args":{"pSubmits":[{"pCommandBuffers":[10]}]}}})" << '\n';
        f << R"({"index":6,"function":{"name":"vkQueuePresentKHR","args":{}}})" << '\n';
        f << R"({"frame":{"marker_type":"EndMarker","frame_number":1}})" << '\n';
        f << R"({"index":7,"function":{"name":"vkQueueSubmit2","args":{"pSubmits":[{"pCommandBufferInfos":[{"commandBuffer":10}]}]}}})" << '\n';
        f << R"({"index":8,"function":{"name":"vkBeginCommandBuffer","args":{"commandBuffer":10}}})" << '\n';
        f << R"({"index":9,"function":{"name":"vkCmdDispatch","args":{"commandBuffer":10}}})" << '\n';
        f << R"({"index":10,"function":{"name":"vkQueueSubmit","args":{"pSubmits":[{"pCommandBuffers":[10]}]}}})" << '\n';
    }
    capture = gfx::ReadCapture(file);
    CHECK(capture->executions.size() == 3);
    CHECK(capture->executions[0].event == capture->executions[1].event);
    CHECK(capture->executions[0].submit == 5 && capture->executions[1].submit == 7);
    CHECK(capture->executions[1].frame == 2 && capture->executions[1].begin == 1);
    CHECK(capture->executions[2].begin == 8 && capture->executions[2].generation == 2);
    CHECK(capture->DumpRequest(0)["RenderPass"] == gfx::Json::array({gfx::Json::array({gfx::Json::array({2,4})})}));
    CHECK(capture->DumpRequest(2)["Dispatch"] == gfx::Json::array({gfx::Json::array({9})}));
    { std::ofstream f(file, std::ios::app); f << "{truncated"; }
    bool rejected = false;
    try { gfx::ReadCapture(file); } catch (...) { rejected = true; }
    CHECK(rejected);
    {
        std::ofstream f(file, std::ios::trunc);
        f << R"({"index":1,"function":{"name":"vkCreateDevice","args":{"pCreateInfo":{"ppEnabledExtensionNames":["VK_ANDROID_external_memory_android_hardware_buffer"]}}}})" << '\n';
    }
    CHECK(gfx::ReadCapture(file)->android);
    {
        std::ofstream f(file, std::ios::trunc);
        f << R"({"index":1,"function":{"name":"vkCreateAndroidSurfaceKHR","args":{}}})" << '\n';
    }
    CHECK(gfx::ReadCapture(file)->android);
    {
        std::ofstream f(file, std::ios::trunc);
        f << R"({"index":1,"function":{"name":"vkCreateWin32SurfaceKHR","args":{}}})" << '\n';
    }
    CHECK(!gfx::ReadCapture(file)->android);
    for (const auto length : {4094, 4095, 4096, 8190}) for (bool newline : {false, true}) {
        const auto record = gfx::Json{{"index", 1}, {"function", {{"name", "vkFixture"}, {"args", {{"text", std::string(length, 'x')}}}}}};
        { std::ofstream out(file, std::ios::binary | std::ios::trunc); out << record.dump(); if (newline) out << '\n'; }
        const auto bounded = gfx::ReadCapture(file);
        CHECK(bounded->events.size() == 1 && bounded->ReadEvent(0) == record);
    }
    { std::ofstream out(file, std::ios::binary | std::ios::trunc); out << std::string(64 * 1024 * 1024 + 1, ' '); }
    rejected = false; try { gfx::ReadCapture(file); } catch (const std::exception& error) { rejected = std::string(error.what()).find("64 MiB") != std::string::npos; }
    CHECK(rejected);
}
void ReplayIdentityTests(const std::filesystem::path& root) {
    const auto source = root / "replay.gfxr", output = root / "replay-output";
    { std::ofstream file(source); file << "original"; }
    gfx::ReplayRequest request; request.capture = source; request.output = output;
    request.expectedCaptureHash = gfx::Sha256File(source);
    { std::ofstream file(source); file << "modified"; }
    bool rejected = false;
    try { gfx::ReplayCapture(request, {}, {}); } catch (const std::exception& error) { rejected = std::string(error.what()).find("changed after import") != std::string::npos; }
    CHECK(rejected && !std::filesystem::exists(output));
    request.expectedCaptureHash = gfx::Sha256File(source);
    try { gfx::ReplayCapture(request, {}, {}); } catch (...) {}
    CHECK(std::filesystem::is_regular_file(output / "failure.json"));
    CHECK(!std::filesystem::exists(output / "manifest.json"));
    { std::ifstream in(output / "failure.json"); const auto failure = gfx::Json::parse(in); CHECK(!failure.at("complete").get<bool>()); CHECK(failure.at("capture_sha256") == request.expectedCaptureHash); }
    rejected = false;
    try { gfx::ReplayCapture(request, {}, {}); } catch (const std::exception& error) { rejected = std::string(error.what()).find("new, empty") != std::string::npos; }
    CHECK(rejected);
    std::filesystem::remove_all(output); std::filesystem::remove(source);
}
void ReplayTargetTests() {
    const auto devices = gfx::ParseAdbDevices("* daemon started successfully *\r\nList of devices attached\r\nphone-a device product:art model:Art\r\nphone-b unauthorized\r\nphone-c offline\r\n");
    CHECK(devices.size() == 3 && devices[0].serial == "phone-a");
    CHECK(!gfx::SelectReplayTarget(gfx::ReplayMode::Automatic, false, "", devices).android);
    CHECK(!gfx::SelectReplayTarget(gfx::ReplayMode::Local, true, "", {}).android);
    CHECK(gfx::SelectReplayTarget(gfx::ReplayMode::Automatic, true, "", devices).serial == "phone-a");
    CHECK(gfx::SelectReplayTarget(gfx::ReplayMode::Android, false, "phone-a", devices).android);
    auto rejects = [&](const std::string& serial, const std::vector<gfx::AndroidDevice>& list) {
        try { gfx::SelectReplayTarget(gfx::ReplayMode::Automatic, true, serial, list); return false; }
        catch (const std::runtime_error&) { return true; }
    };
    CHECK(rejects("", {}));
    CHECK(rejects("phone-b", devices));
    CHECK(rejects("missing-device", devices));
    CHECK(rejects("", {{"one", "device", ""}, {"two", "device", ""}}));
    CHECK(gfx::QuoteAndroidArgument("one' two;$()") == "'one'\"'\"' two;$()'");
}
void CaptureControlTests() {
    for (const auto& valid : {"1-3", "1", "10,20-25", "1-3,5,7-9"}) gfx::ValidateCaptureFrames(valid);
    for (const auto& invalid : {"", "0", "4-2", "1-3,3-4", "2,1", "1,", "1;echo", "-1", "1-2-3"}) {
        bool rejected = false; try { gfx::ValidateCaptureFrames(invalid); } catch (...) { rejected = true; }
        CHECK(rejected);
    }
    CHECK(gfx::PlanRestore("null", "target", "target") == gfx::RestoreDecision::Restore);
    CHECK(gfx::PlanRestore("old", "target", "old") == gfx::RestoreDecision::AlreadyRestored);
    CHECK(gfx::PlanRestore("old", "target", "another-session") == gfx::RestoreDecision::Conflict);
    CHECK(gfx::PlanRestore("", "1-3", "1-3") == gfx::RestoreDecision::Restore);
    CHECK(gfx::SplitProcessArguments("triangle --name \"a b\" \"$(x);&\"") == std::vector<std::string>({"triangle", "--name", "a b", "$(x);&"}));
}
void ToolResolutionTests(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    const auto root = dir / "tool-resolution", settings = root / "settings", exeDir = root / "app", bundle = exeDir / "tools";
    fs::remove_all(root);
    fs::create_directories(settings);
    fs::create_directories(exeDir);
    // ResolveTools reads local-tools.json from the working directory first. The
    // scope ends before the scratch directory is removed.
    struct WorkingDirectory {
        fs::path previous;
        explicit WorkingDirectory(const fs::path& next) : previous(fs::current_path()) { fs::current_path(next); }
        ~WorkingDirectory() { std::error_code ignored; fs::current_path(previous, ignored); }
    };
    gfx::ToolMap tools;
    {
        WorkingDirectory working(root);
#ifdef _WIN32
        const std::string suffix = ".exe";
#else
        const std::string suffix;
#endif
        auto save = [](const fs::path& file, const std::string& text) { std::ofstream out(file, std::ios::binary); out << text; };

        // Absent: nothing configured anywhere, and nothing on PATH is substituted.
        tools = gfx::ResolveTools(settings, exeDir);
        CHECK(tools.at("d3d12_tools").empty() && tools.at("d3d12_capture").empty());
        auto ready = gfx::ToolAvailability(tools);
        CHECK(!ready.at("d3d12_tools") && !ready.at("d3d12_capture"));

        // Local: local-tools.json in the working directory.
        save(root / "local-tools.json", R"({"d3d12_tools":"C:/local/tools","d3d12_capture":"C:/local/capture"})");
        tools = gfx::ResolveTools(settings, exeDir);
        CHECK(tools.at("d3d12_tools") == "C:/local/tools" && tools.at("d3d12_capture") == "C:/local/capture");

        // Settings: <settings>/gfxrecon_tools.json takes precedence over local-tools.json.
        save(settings / "gfxrecon_tools.json", R"({"d3d12_tools":"C:/settings/tools","d3d12_capture":"C:/settings/capture"})");
        tools = gfx::ResolveTools(settings, exeDir);
        CHECK(tools.at("d3d12_tools") == "C:/settings/tools" && tools.at("d3d12_capture") == "C:/settings/capture");

        // An empty saved value means not configured; it does not fall back to local-tools.json.
        save(settings / "gfxrecon_tools.json", R"({"d3d12_tools":"","d3d12_capture":""})");
        tools = gfx::ResolveTools(settings, exeDir);
        CHECK(tools.at("d3d12_tools").empty() && tools.at("d3d12_capture").empty());
        // Only the two keys are probed; every other entry would launch a real tool.
        std::map<std::string, bool> probed;
        gfx::ToolMap d3d12Only{{"d3d12_tools", tools.at("d3d12_tools")}, {"d3d12_capture", tools.at("d3d12_capture")}};
        const auto versions = gfx::ProbeToolVersions(d3d12Only, probed);
        CHECK(versions.at("d3d12_tools") == "Not configured" && versions.at("d3d12_capture") == "Not configured");
        CHECK(!probed.at("d3d12_tools") && !probed.at("d3d12_capture"));

        // Bundled: tools/d3d12 and tools/d3d12/capture beside the executable, with no
        // saved value to override them.
        fs::remove(settings / "gfxrecon_tools.json");
        fs::create_directories(bundle / "d3d12" / "capture");
        save(bundle / ("gfxrecon-convert" + suffix), "bundle");
        tools = gfx::ResolveTools(settings, exeDir);
        CHECK(tools.at("d3d12_tools") == (bundle / "d3d12").u8string());
        CHECK(tools.at("d3d12_capture") == (bundle / "d3d12" / "capture").u8string());

        // Settings still override a bundled directory, and a missing bundled directory stays empty.
        save(settings / "gfxrecon_tools.json", R"({"d3d12_tools":"C:/settings/tools"})");
        tools = gfx::ResolveTools(settings, exeDir);
        CHECK(tools.at("d3d12_tools") == "C:/settings/tools");
        CHECK(tools.at("d3d12_capture") == (bundle / "d3d12" / "capture").u8string());
        fs::remove_all(bundle / "d3d12");
        save(settings / "gfxrecon_tools.json", "{}");
        tools = gfx::ResolveTools(settings, exeDir);
        CHECK(tools.at("d3d12_tools").empty() && tools.at("d3d12_capture").empty());

        // Availability is a directory check: the tool directory needs its replay binary and
        // the capture directory needs the three libraries; a directory is never executed.
        const auto toolDirectory = root / "configured-tools", captureDirectory = root / "configured-capture";
        fs::create_directories(toolDirectory / "D3D12");
        fs::create_directories(captureDirectory);
        d3d12Only["d3d12_tools"] = toolDirectory.u8string();
        d3d12Only["d3d12_capture"] = captureDirectory.u8string();
        ready = gfx::ToolAvailability(d3d12Only);
        CHECK(!ready.at("d3d12_tools") && !ready.at("d3d12_capture"));
        save(toolDirectory / ("gfxrecon-replay" + suffix), "replay");
        for (const auto* library : {"d3d12.dll", "dxgi.dll", "d3d12_capture.dll"}) save(captureDirectory / library, "library");
        ready = gfx::ToolAvailability(d3d12Only);
        CHECK(ready.at("d3d12_tools") && ready.at("d3d12_capture"));
        probed.clear();
        gfx::ProbeToolVersions(d3d12Only, probed);
        CHECK(probed.at("d3d12_tools") && probed.at("d3d12_capture"));
        fs::remove(captureDirectory / "dxgi.dll");
        ready = gfx::ToolAvailability(d3d12Only);
        CHECK(ready.at("d3d12_tools") && !ready.at("d3d12_capture"));
        d3d12Only["d3d12_tools"] = (root / "missing").u8string();
        CHECK(!gfx::ToolAvailability(d3d12Only).at("d3d12_tools"));
    }
    fs::remove_all(root);
}
void D3D12CapabilityTests(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    const auto root = dir / "d3d12-capability";
    fs::remove_all(root);
    const auto tools = root / "tools", capture = root / "capture";
    fs::create_directories(tools / "D3D12");
    fs::create_directories(capture);
    auto save = [](const fs::path& file, const std::string& text) { std::ofstream out(file, std::ios::binary); out << text; };
    // A minimal PE header whose machine type is x64 (0x8664) or x86 (0x014c).
    auto library = [&](const fs::path& file, uint16_t machine) {
        std::string bytes(0x86, '\0');
        bytes[0] = 'M'; bytes[1] = 'Z'; bytes[0x3c] = 0x80;
        bytes.replace(0x80, 4, std::string("PE\0\0", 4));
        bytes[0x84] = static_cast<char>(machine & 0xff); bytes[0x85] = static_cast<char>(machine >> 8);
        save(file, bytes);
    };
#ifdef _WIN32
    const std::string replayName = "gfxrecon-replay.exe";
#else
    const std::string replayName = "gfxrecon-replay";
#endif
    const std::string d3d12Version = "gfxrecon-replay version info:\n  GFXReconstruct Version 1.0.5-dev Release\n  D3D12 SDK Version 619\n  Vulkan Header Version 1.4.363\n";
    const std::string vulkanVersion = "gfxrecon-replay version info:\n  GFXReconstruct Version 1.0.5-dev Release\n  Vulkan Header Version 1.4.363\n";

    gfx::D3D12ProbeInput input;
    input.windowsX64 = true;
    input.toolsDirectory = tools.u8string();
    input.captureDirectory = capture.u8string();
    input.replayVersionKnown = true;
    input.replayVersion = d3d12Version;

    // Not configured at all.
    gfx::D3D12ProbeInput bare;
    bare.windowsX64 = true;
    auto capability = gfx::EvaluateD3D12Capability(bare);
    CHECK(capability.supported && !capability.available && capability.code == "missing_tool" && !capability.reason.empty());

    // Non-Windows host.
    bare.windowsX64 = false;
    capability = gfx::EvaluateD3D12Capability(bare);
    CHECK(!capability.supported && !capability.available && capability.code == "unsupported_platform" && !capability.reason.empty());
    auto json = gfx::D3D12CapabilityJson(capability);
    CHECK(json["supported"] == false && json["code"] == "unsupported_platform" && json.contains("reason") && !json.contains("tools"));

    // Configured directories, but nothing built yet.
    capability = gfx::EvaluateD3D12Capability(input);
    CHECK(capability.supported && !capability.available && capability.code == "missing_tool" &&
          capability.reason.find(replayName) != std::string::npos);
    save(tools / replayName, "placeholder");

    // Replay binary present but unable to report its features.
    auto silent = input;
    silent.replayVersionKnown = false;
    silent.replayVersionError = "exited 1";
    capability = gfx::EvaluateD3D12Capability(silent);
    CHECK(!capability.available && capability.code == "missing_tool" && capability.reason.find("exited 1") != std::string::npos);

    // The Vulkan build in the D3D12 slot: it lists no D3D12 feature line.
    auto vulkan = input;
    vulkan.replayVersion = vulkanVersion;
    capability = gfx::EvaluateD3D12Capability(vulkan);
    CHECK(capability.supported && !capability.available && capability.code == "missing_tool" &&
          capability.reason.find("D3D12") != std::string::npos);

    // Agility SDK runtime missing beside the replay binary.
    capability = gfx::EvaluateD3D12Capability(input);
    CHECK(!capability.available && capability.code == "missing_tool" && capability.reason.find("D3D12Core.dll") != std::string::npos);
    save(tools / "D3D12" / "D3D12Core.dll", "runtime");

    // Capture libraries missing.
    capability = gfx::EvaluateD3D12Capability(input);
    CHECK(!capability.available && capability.code == "missing_tool" && capability.reason.find("d3d12.dll") != std::string::npos);
    for (const auto* name : {"d3d12.dll", "dxgi.dll", "d3d12_capture.dll"}) library(capture / name, 0x8664);

    // Available: paths are reported.
    capability = gfx::EvaluateD3D12Capability(input);
    CHECK(capability.supported && capability.available && capability.code == "available" && capability.reason.empty());
    CHECK(capability.replay == tools / replayName && capability.agilityRuntime == tools / "D3D12" / "D3D12Core.dll");
    json = gfx::D3D12CapabilityJson(capability);
    CHECK(json["supported"] == true && json["available"] == true && json["code"] == "available" && !json.contains("reason"));
    CHECK(json["tools"] == tools.u8string() && json["capture"] == capture.u8string());

    // A capture library that is not x64.
    library(capture / "dxgi.dll", 0x014c);
    capability = gfx::EvaluateD3D12Capability(input);
    CHECK(!capability.available && capability.code == "missing_tool" && capability.reason.find("not x64") != std::string::npos);
    library(capture / "dxgi.dll", 0x8664);

    // A file that is not a PE image at all is not x64 either.
    save(capture / "d3d12_capture.dll", "not a library");
    capability = gfx::EvaluateD3D12Capability(input);
    CHECK(!capability.available && capability.reason.find("not x64") != std::string::npos);
    library(capture / "d3d12_capture.dll", 0x8664);

    // The real probe: unconfigured keys report missing_tool without launching anything.
    capability = gfx::ProbeD3D12Capability(gfx::ToolMap{});
    CHECK(!capability.available && capability.code == "missing_tool");
#if defined(_WIN32) && defined(_WIN64)
    CHECK(capability.supported);
    // The placeholder binary cannot report features, so the probe reports that instead of throwing.
    gfx::ToolMap configured{{"d3d12_tools", tools.u8string()}, {"d3d12_capture", capture.u8string()}};
    capability = gfx::ProbeD3D12Capability(configured);
    CHECK(capability.supported && !capability.available && capability.code == "missing_tool" && !capability.reason.empty());
#else
    CHECK(!capability.supported && capability.code == "unsupported_platform");
#endif
    fs::remove_all(root);
}
void BinaryTransferTest(const std::string& self, const std::filesystem::path& dir) {
    const std::string bytes(9 * 1024 * 1024 + 7, '\xA5');
    const auto input = dir / "input.bin", output = dir / "output.bin";
    { std::ofstream f(input, std::ios::binary); f.write(bytes.data(), static_cast<std::streamsize>(bytes.size())); }
    gfx::ProcessRequest request{self, {"--copy-stream"}};
    request.stdinFile = input; request.stdoutFile = output;
    auto result = gfx::RunProcess(request);
    CHECK(result.Success()); CHECK(result.output == "copy-ok");
    CHECK(std::filesystem::file_size(output) == bytes.size());
    std::ifstream file(output, std::ios::binary);
    CHECK(std::string(std::istreambuf_iterator<char>(file), {}) == bytes);
    file.close(); std::filesystem::remove(input); std::filesystem::remove(output);
}
void ResourceTests(const std::filesystem::path& dir) {
    std::vector<gfx::ResourceArtifact> orderedImages{
        {"00-input.png",0,"",{{"category","input"},{"aspect","COLOR"},{"location",0}}},
        {"01-stencil.bmp",0,"",{{"category","output"},{"aspect","STENCIL"}}},
        {"02-depth.bmp",0,"",{{"category","output"},{"aspect","DEPTH"}}},
        {"03-color1.bmp",0,"",{{"category","output"},{"aspect","COLOR"},{"location",1}}},
        {"04-color0-mip1.bmp",0,"",{{"category","output"},{"aspect","COLOR"},{"location",0},{"mipLevel",1}}},
        {"99-color0.bmp",0,"",{{"category","output"},{"aspect","COLOR"},{"location",0},{"mipLevel",0}}}};
    CHECK(gfx::PrimaryOutputImage(orderedImages)==std::filesystem::path("99-color0.bmp"));
    gfx::OutputSelection output; output.aspect="COLOR"; output.location=1;
    CHECK(gfx::SelectOutputImage(orderedImages,output)==std::filesystem::path("03-color1.bmp"));
    output.location=0; output.mip=1;
    CHECK(gfx::SelectOutputImage(orderedImages,output)==std::filesystem::path("04-color0-mip1.bmp"));
    output.layer=9; CHECK(gfx::SelectOutputImage(orderedImages,output).empty());
    orderedImages.resize(3);CHECK(gfx::PrimaryOutputImage(orderedImages)==std::filesystem::path("02-depth.bmp"));
    orderedImages.resize(1);CHECK(gfx::PrimaryOutputImage(orderedImages).empty());
    CHECK(gfx::DescriptorUsesSampler(0));CHECK(gfx::DescriptorUsesSampler(1));CHECK(!gfx::DescriptorUsesSampler(2));
    CHECK(!gfx::DescriptorUsesSampler("VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE"));CHECK(gfx::DescriptorUsesSampler("VK_DESCRIPTOR_TYPE_SAMPLER"));
    gfx::Capture capture;gfx::Execution execution;
    capture.objects[1]={"DescriptorSetLayout","",0,0,gfx::Json::parse(R"({"pBindings":[{"binding":0,"descriptorType":2,"stageFlags":16},{"binding":1,"descriptorType":1,"stageFlags":16},{"binding":2,"descriptorType":0,"stageFlags":16,"pImmutableSamplers":[7]},{"binding":3,"descriptorType":0,"stageFlags":1}]})")};
    execution.descriptorValues=gfx::Json::parse(R"({"0":{"layout":1,"bindings":{"0":{"0":{"type":2,"value":{"sampler":999}}},"1":{"0":{"type":1,"value":{"sampler":8}}},"2":{"0":{"type":0,"value":{"sampler":999}}},"3":{"0":{"type":0,"value":{"sampler":9}}}}}})");
    const auto fragment=gfx::CollectStageSamplers(capture,execution,{0,"VK_SHADER_STAGE_FRAGMENT_BIT","main"});
    CHECK(fragment.size()==2);CHECK(fragment[0].sampler==8&&!fragment[0].immutable);CHECK(fragment[1].sampler==7&&fragment[1].immutable);
    const auto vertex=gfx::CollectStageSamplers(capture,execution,{0,"VK_SHADER_STAGE_VERTEX_BIT","main"});CHECK(vertex.size()==1&&vertex[0].sampler==9);
    gfx::Capture mipCapture;gfx::Event mipEvent;mipEvent.block=18;mipEvent.name="vkCmdDraw";mipEvent.commandBuffer=5;mipCapture.events.push_back(mipEvent);
    gfx::Execution mipExecution;mipExecution.valid=mipExecution.primary=true;mipExecution.begin=10;mipExecution.submit=20;mipExecution.renderScope={11,30};mipCapture.executions.push_back(mipExecution);
    mipCapture.objects[70]={"Image","",1,0,{{"mipLevels",5},{"arrayLayers",2}}};
    gfx::Json mipMeta={{"category","input"},{"imageId",70},{"mipLevel",0},{"set",1},{"binding",4},{"arrayIndex",2},{"arrayLayer",1}};
    gfx::EnrichImageMetadata(mipCapture,mipMeta);CHECK(mipMeta.at("mipLevels")==5);
    const auto selector=gfx::InputMipDumpRequest(mipCapture,0,mipMeta,3);
    const auto& descriptor=selector.at("Draw").back()[0].at("Descriptors")[0];
    CHECK(descriptor.at("Set")==1&&descriptor.at("Binding")==4&&descriptor.at("ArrayIndex")==2);
    CHECK(descriptor.at("SubresourceRange").at("BaseMipLevel")==3&&descriptor.at("SubresourceRange").at("LevelCount")==1&&descriptor.at("SubresourceRange").at("BaseArrayLayer")==1);
    auto another=mipMeta;another["mipLevel"]=3;CHECK(gfx::ImageBindingKey(mipMeta)==gfx::ImageBindingKey(another));
    another["binding"]=5;CHECK(gfx::ImageBindingKey(mipMeta)!=gfx::ImageBindingKey(another));
    const auto folder = dir / "resources"; std::filesystem::create_directory(folder);
    std::vector<uint8_t> data(8); const float f = 1.5f; const uint32_t u = 0xaabbccddu;
    std::memcpy(data.data(), &f, 4); std::memcpy(data.data() + 4, &u, 4);
    { std::ofstream out(folder / "buffer.bin", std::ios::binary); out.write(reinterpret_cast<const char*>(data.data()), data.size()); }
    CHECK(gfx::DecodeResourceValue(data, 0, 4) == "1.5");
    CHECK(gfx::DecodeResourceValue(data, 4, 2) == "2864434397");
    CHECK(gfx::DecodeResourceValue(data, 4, 5) == "-");
    const auto page = gfx::ReadResourcePage(folder / "buffer.bin", 4, 4);
    CHECK(page.bytes.size() == 4 && page.totalSize == 8 && gfx::DecodeResourceValue(page.bytes, 0, 2) == "2864434397");
    bool rejected = false; try { gfx::ReadResourcePage(folder / "buffer.bin", 9); } catch (...) { rejected = true; }
    CHECK(rejected);
    { std::ofstream image(folder / "image.bmp", std::ios::binary); image << "fixture"; }
    { std::ofstream meta(folder / "fixture_dr.json"); meta << R"([{"drawCallCommands":[{"drawIndex":143,"colorAttachments":[{"imageId":16,"levels":5,"layers":2,"format":"VK_FORMAT_R8G8B8A8_SRGB","subresources":[{"file":"/remote/image.bmp","mipLevel":0}]}]}]}])"; }
    const auto resources = gfx::CollectResources(folder);
    CHECK(resources.size() == 2);
    const auto found = std::find_if(resources.begin(), resources.end(), [](const auto& artifact) { return artifact.file.filename() == "image.bmp"; });
    CHECK(found != resources.end() && found->metadata.at("drawIndex") == 143 && found->metadata.at("imageId") == 16);
    CHECK(found->metadata.at("format") == "VK_FORMAT_R8G8B8A8_SRGB");
    CHECK(found->metadata.at("category")=="output");
    CHECK(found->metadata.at("mipLevel")==0&&found->metadata.at("mipLevels")==5&&found->metadata.at("arrayLayers")==2);
    {std::ofstream meta(folder/"inputs_dr.json");meta<<R"([{"drawCallCommands":[{"drawIndex":143,"descriptors":{"fragment":[{"set":1,"binding":2,"arrayIndex":0,"imageId":16,"file":"/remote/image.bmp"},{"set":1,"binding":3,"arrayIndex":0,"imageId":16,"file":"/remote/image.bmp"}]}}]}])";}
    const auto slots=gfx::CollectResources(folder);CHECK(slots.size()==4);
    CHECK(std::count_if(slots.begin(),slots.end(),[](const auto& x){return x.metadata.value("category","")=="input"&&x.metadata.value("stage","")=="fragment";})==2);
    for (const auto& name : {"buffer.bin", "image.bmp", "fixture_dr.json", "inputs_dr.json"}) std::filesystem::remove(folder / name);
    std::filesystem::remove(folder);
}
int ProcessServiceFixture(int argc, char** argv) {
#ifdef _WIN32
    if (argc == 4 && std::string(argv[1]) == "--process-service-child") {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::stoul(argv[3])));
        const auto file = std::filesystem::u8path(argv[2]); auto temporary = file; temporary += ".partial";
        { std::ofstream output(temporary, std::ios::binary); output << GetCurrentProcessId() << '\n'; if (!output) return 1; }
        std::filesystem::rename(temporary, file); return 0;
    }
    if (argc == 6 && std::string(argv[1]) == "--process-service-client") {
        const auto flag = std::filesystem::u8path(argv[3]);
        const bool inheritedWriter = std::string(argv[5]) == "inherit-writer";
        if (inheritedWriter) {
            // Deliberately retain the client's output pipe in a finite child to
            // verify the explicit service policy cannot hang waiting for EOF.
            const auto exe = std::filesystem::u8path(argv[2]).wstring();
            std::wstring command = L"\"" + exe + L"\" --process-service-child \"" + flag.wstring() + L"\" ";
            command += std::filesystem::u8path(argv[4]).wstring();
            STARTUPINFOW startup{}; startup.cb = sizeof(startup); startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE); startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
            PROCESS_INFORMATION process{};
            if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return 2;
            CloseHandle(process.hThread); CloseHandle(process.hProcess);
        } else {
            gfx::ProcessRequest child{argv[2], {"--process-service-child", argv[3], argv[4]}};
            child.stdoutFile = flag; child.stdoutFile += ".log";
            gfx::GameProcess service(child); // Its private job deliberately has no kill-on-close policy.
        }
        { auto started = flag; started += ".started"; std::ofstream signal(started); signal << "started"; }
        std::cout << "client-output\n" << std::flush;
        if (std::string(argv[5]) == "wait") std::this_thread::sleep_for(std::chrono::seconds(10));
        return 0;
    }
#else
    (void)argc; (void)argv;
#endif
    return -1;
}
void ProcessServiceTests(const std::string& self, const std::filesystem::path& dir) {
#ifdef _WIN32
    auto waitFor = [](const std::filesystem::path& file) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!std::filesystem::exists(file) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(std::filesystem::exists(file));
    };
    auto waitForService = [&](const std::filesystem::path& file) {
        waitFor(file); DWORD pid = 0; { std::ifstream input(file); input >> pid; } CHECK(pid);
        const auto process = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (process) { const auto state = WaitForSingleObject(process, 2000); CloseHandle(process); CHECK(state == WAIT_OBJECT_0); }
    };
    auto client = [&](const char* name, const char* delay, const char* mode, bool services) {
        gfx::ProcessRequest request{self, {"--process-service-client", self, (dir / name).u8string(), delay, mode}};
        request.allowChildServices = services; request.timeout = std::chrono::seconds(3); return request;
    };
    const auto ordinary = dir / "owned-service-child";
    CHECK(gfx::RunProcess(client("owned-service-child", "500", "exit", false)).Success());
    std::this_thread::sleep_for(std::chrono::milliseconds(650));
    CHECK(!std::filesystem::exists(ordinary)); // Default policy still kills descendant workloads.
    const auto service = dir / "allowed-service-child";
    const auto allowed = gfx::RunProcess(client("allowed-service-child", "250", "exit", true));
    CHECK(allowed.Success() && (allowed.output == "client-output\n" || allowed.output == "client-output\r\n")); waitForService(service);
    const auto writer = dir / "allowed-inherited-writer";
    CHECK(gfx::RunProcess(client("allowed-inherited-writer", "1000", "inherit-writer", true)).Success());
    CHECK(!std::filesystem::exists(writer)); // It returned before the service closed its inherited writer.
    waitForService(writer);
    const auto cancellation = dir / "allowed-cancelled-client";
    auto request = client("allowed-cancelled-client", "500", "wait", true);
    std::atomic_bool cancel{false};
    auto pending = std::async(std::launch::async, [&] { return gfx::RunProcess(request, &cancel); });
    auto started = cancellation; started += ".started"; waitFor(started); cancel = true;
    CHECK(pending.get().cancelled); waitForService(cancellation); // The client is owned; the child service remains independent.
    for (const auto* name : {"owned-service-child", "allowed-service-child", "allowed-inherited-writer", "allowed-cancelled-client"}) {
        const auto file = dir / name; std::filesystem::remove(file);
        auto extra = file; extra += ".started"; std::filesystem::remove(extra);
        extra = file; extra += ".log"; std::filesystem::remove(extra);
    }
#else
    (void)self; (void)dir;
#endif
}

void ProcessTests(const std::string& self, const std::filesystem::path& dir) {
    const std::vector<std::string> args = {"--echo", "", "white space", "quote\"slash\\", "trailing\\", "$(not-a-command);&", u8"着色器"};
    gfx::ProcessRequest r{self, args};
    r.environment["GFX_GUI_TEST_VALUE"] = u8"shader path 着色器";
    const auto output = gfx::RunProcess(r);
    if (!output.Success()) std::cerr << "Child exit " << output.exitCode << ": " << output.output << '\n';
    CHECK(output.Success());
    const auto result = gfx::Json::parse(output.output);
    CHECK(result["args"] == gfx::Json(std::vector<std::string>(args.begin() + 1, args.end())));
    CHECK(result["env"] == r.environment.at("GFX_GUI_TEST_VALUE"));
    CHECK(std::getenv("GFX_GUI_TEST_VALUE") == nullptr);
    const auto working = dir / u8"child working directory 着色器";
    std::filesystem::create_directory(working);
    r.workingDirectory = working.u8string();
    CHECK(std::filesystem::equivalent(std::filesystem::u8path(gfx::Json::parse(gfx::RunProcess(r).output).at("cwd").get<std::string>()), working));
    r.workingDirectory.clear();
    std::filesystem::remove(working);
    bool missing = false;
    try { gfx::RunProcess({(dir / "no-such-executable").u8string(), {}}); }
    catch (const std::runtime_error&) { missing = true; }
    CHECK(missing);
    for (int i = 0; i < 10; ++i) {
        gfx::ProcessRequest fast{self, {"--echo", std::to_string(i)}};
        const auto completed = gfx::RunProcess(fast);
        CHECK(completed.Success());
        if (completed.output.empty()) throw std::runtime_error("Missing output from rapid child " + std::to_string(i));
        CHECK(gfx::Json::parse(completed.output)["args"][0] == std::to_string(i));
    }
    r.arguments = {"--sleep"}; r.timeout = std::chrono::milliseconds(100);
    CHECK(gfx::RunProcess(r).timedOut);
    r.timeout = std::chrono::seconds(10);
    std::atomic_bool activeCancel{false};
    auto running = std::async(std::launch::async, [&] { return gfx::RunProcess(r, &activeCancel); });
    std::this_thread::sleep_for(std::chrono::milliseconds(40)); activeCancel = true;
    CHECK(running.get().cancelled);
    std::atomic_bool cancel{true};
    CHECK(gfx::RunProcess(r, &cancel).cancelled);
    r.arguments = {"--echo", std::string(10000, 'a')}; r.outputLimit = 100;
    CHECK(gfx::RunProcess(r).outputTruncated);
    ProcessServiceTests(self, dir);
}
}
int main(int argc, char** argv) {
#ifdef GFXRECON_RDC_CONVERTER
    if (const auto result = gfx::tests::RunRdcTestWorker(argc, argv)) return *result;
#endif
#ifdef _WIN32
    // The Windows CRT narrow argv uses the local code page; process APIs and
    // the application's path contract use UTF-8 instead.
    int wideCount = 0;
    auto wide = CommandLineToArgvW(GetCommandLineW(), &wideCount);
    std::vector<std::string> utf8;
    std::vector<char*> pointers;
    for (int i = 0; i < wideCount; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide[i], -1, s.data(), n, nullptr, nullptr);
        s.pop_back(); utf8.push_back(std::move(s));
    }
    LocalFree(wide);
    for (auto& s : utf8) pointers.push_back(s.data());
    argc = wideCount; argv = pointers.data();
#endif
    if (const auto fixture = ProcessServiceFixture(argc, argv); fixture >= 0) return fixture;
    // Stands in for `gfxrecon-replay --version` in the D3D12 tool fixtures.
    if (argc == 2 && std::string(argv[1]) == "--version") {
        std::puts("gfxrecon-replay version info:\n  GFXReconstruct Version 1.0.5-dev (fixture) Release\n"
                  "  D3D12 SDK Version 619\n  Vulkan Header Version 1.4.363");
        return 0;
    }
    if(argc==3 && std::getenv("GFXRECON_GUI_TEST_OPTIMIZER") && std::filesystem::is_regular_file(std::filesystem::u8path(argv[1]))) {
        const std::string mode=std::getenv("GFXRECON_GUI_TEST_OPTIMIZER");
        if(const auto count=std::getenv("GFXRECON_GUI_TEST_OPTIMIZER_COUNTER")){std::ofstream out(std::filesystem::u8path(count),std::ios::app);out<<'x';}
        if(mode=="sleep")std::this_thread::sleep_for(std::chrono::seconds(8));
        if(mode=="copy")std::filesystem::copy_file(std::filesystem::u8path(argv[1]),std::filesystem::u8path(argv[2]));
        return mode=="fail"?1:0;
    }
    if(argc==6&&std::string(argv[1])=="--compose-outline"){
        try{gfx::WriteBmp(std::filesystem::u8path(argv[5]),gfx::ComposeDrawOutline(gfx::LoadImage(std::filesystem::u8path(argv[2])),gfx::LoadImage(std::filesystem::u8path(argv[3])),gfx::LoadImage(std::filesystem::u8path(argv[4]))));return 0;}
        catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
    }
    if (argc > 1 && (std::string(argv[1]) == "--screenshots" || std::string(argv[1]) == "--quit-after-frame") && std::getenv("GFXRECON_GUI_TEST_SLOW_REPLAY")) {
        std::this_thread::sleep_for(std::chrono::seconds(8)); return 1;
    }
    // Optional trailing arguments: --gles-acceptance-capture SERIAL PKG LAUNCH OUT TOOLS [key=value...]
    // keys: frames, timeout_s, duration_ms, max_bytes, cancel_after_ms, agent (override path)
    if (argc >= 7 && std::string(argv[1]) == "--gles-acceptance-capture") {
        try {
            std::ifstream input(std::filesystem::u8path(argv[6]));
            const auto tools = gfx::Json::parse(input).get<std::map<std::string, std::string>>();
            gfx::GlesCaptureOptions options;
            options.enabled = true; // Explicit local acceptance harness, not the public CLI gate.
            options.serial = argv[2]; options.package = argv[3];
            if (std::string(argv[4]) == "preconfigured-launcher") {
                // The test operator has already configured the target app's launch options.
                options.launchHook = "monkey -p " + options.package + " -c android.intent.category.LAUNCHER 1";
                options.launchHookReplacesStart = true;
            } else {
                options.launchHook = argv[4];
            }
            options.agent = std::filesystem::u8path(tools.at("gles_agent"));
            options.validator = std::filesystem::u8path(tools.at("apitrace"));
            options.output = std::filesystem::u8path(argv[5]);
            options.progress = [](const std::string& text) { std::cerr << text << '\n'; };
            std::atomic_bool cancel{false};
            std::thread canceller;
            for (int i = 7; i < argc; ++i) {
                const std::string item = argv[i];
                const auto eq = item.find('=');
                if (eq == std::string::npos) throw std::runtime_error("Expected key=value, got " + item);
                const auto key = item.substr(0, eq), value = item.substr(eq + 1);
                if (key == "frames") options.frames = std::stoull(value);
                else if (key == "timeout_s") options.timeout = std::chrono::seconds(std::stoul(value));
                else if (key == "duration_ms") options.durationMs = std::stoull(value);
                else if (key == "max_bytes") options.byteLimit = std::stoull(value);
                else if (key == "agent") options.agent = std::filesystem::u8path(value);
                else if (key == "cancel_after_ms") {
                    canceller = std::thread([&cancel, ms = std::stoul(value)] {
                        std::this_thread::sleep_for(std::chrono::milliseconds(ms)); cancel = true; });
                } else throw std::runtime_error("Unknown acceptance option " + key);
            }
            struct Join { std::thread& t; ~Join() { if (t.joinable()) t.join(); } } join{canceller};
            const auto result = gfx::CaptureAndroidGles({tools.at("adb"), options.serial, &cancel}, options);
            std::cout << gfx::Json{{"job_id", result.jobId}, {"trace", result.trace.u8string()},
                {"manifest", result.manifest.u8string()}, {"diagnostics", result.diagnostics.u8string()},
                {"bytes", result.bytes}, {"calls", result.calls}, {"frames", result.frames},
                {"restored", result.restored}}.dump(2) << '\n';
            return 0;
        } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    }
    if(argc==9&&std::string(argv[1])=="--inspect-draw"){
        try{
            const auto capture=gfx::ReadCapture(std::filesystem::u8path(argv[3]));const auto block=std::stoull(argv[7]);size_t selected=0;bool found=false;
            for(size_t i=0;i<capture->executions.size();++i)if(capture->events[capture->executions[i].event].block==block){selected=i;found=true;break;}if(!found)throw std::runtime_error("Draw unavailable");
            std::ifstream config(std::filesystem::u8path(argv[6]));const auto tools=gfx::Json::parse(config).get<std::map<std::string,std::string>>();
            gfx::ReplayRequest request;request.capture=std::filesystem::u8path(argv[2]);request.output=std::filesystem::u8path(argv[5]);request.cacheDirectory=request.output.parent_path()/"probe-cache";
            request.frame=capture->executions[selected].frame;request.dump=capture->DumpRequest(selected);request.outputsOnly=true;request.reuseArtifacts=false;request.timeout=std::chrono::seconds(30);
            std::string variant=argv[8];if(variant.rfind("validate:",0)==0){request.validation=true;variant.erase(0,9);}request.drawInspection=variant=="full";request.descriptorImages=variant=="textures";
            if(variant=="solid"||variant=="wireframe"||variant=="depth"||variant=="silhouette"||variant=="uv")request.visualization=variant;
            if(variant.rfind("subdraw",0)==0){const auto colon=variant.find(':');request.indirectSubdraw=std::stoi(variant.substr(7,colon==std::string::npos?colon:colon-7));if(colon!=std::string::npos)request.visualization=variant.substr(colon+1);}
            request.visualizationPipeline=capture->events[capture->executions[selected].event].pipeline;
            if(variant=="uv"){
                const auto shaders=capture->jsonl.parent_path()/"shaders";
                const auto work=request.output.parent_path()/(request.output.filename().u8string()+"-shader");std::filesystem::create_directories(work);
                const auto& stages=capture->pipelines.at(request.visualizationPipeline);const auto stage=std::find_if(stages.begin(),stages.end(),[](const auto& s){return s.stage.find("FRAGMENT")!=std::string::npos;});
                if(stage==stages.end())throw std::runtime_error("Missing fragment stage");std::string detail;
                const auto source=work/"checker.frag";{std::ofstream out(source);out<<gfx::UvCheckerboardSource(shaders/("sh"+std::to_string(stage->module)),stage->entry,detail);}
                request.uvShader=work/"checker.spv";gfx::CompileShader(source,{0,"VK_SHADER_STAGE_FRAGMENT_BIT","main"},request.uvShader,tools);std::cout<<detail<<'\n';
            }
            if(request.indirectSubdraw>=0){for(const auto& stage:capture->pipelines.at(request.visualizationPipeline))if(gfx::ShaderUsesDrawIndex(capture->jsonl.parent_path()/"shaders"/("sh"+std::to_string(stage.module))))throw std::runtime_error("gl_DrawID not supported");request.indirectDrawIdSafe=true;}
            if(request.visualization=="silhouette"){
                auto context=request;context.visualization="original";context.output=request.output.parent_path()/(request.output.filename().u8string()+"-original");
                const gfx::ReplayTarget target{std::string(argv[4])!="local",std::string(argv[4])=="local"?"":argv[4]};
                auto color=[](const auto& assets){for(const auto& asset:assets)if(asset.metadata.value("category","")=="output"&&asset.metadata.value("aspect","")=="COLOR"&&asset.metadata.value("location",0u)==0)return asset.file;throw std::runtime_error("No COLOR 0 for outline probe");};
                request.outlineBaseImage=color(gfx::ReplayCapture(context,target,tools).resources);
                context.visualization="solid";context.output=request.output.parent_path()/(request.output.filename().u8string()+"-solid");
                request.outlineCoverageImage=color(gfx::ReplayCapture(context,target,tools).resources);
            }
            const auto result=gfx::ReplayCapture(request,{std::string(argv[4])!="local",std::string(argv[4])=="local"?"":argv[4]},tools);std::cout<<result.timings.dump(2)<<"\nResources: "<<result.resources.size()<<'\n';return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc==7&&std::string(argv[1])=="--screen-off-replay"){
        try{
            const auto source=std::filesystem::u8path(argv[2]),jsonl=std::filesystem::u8path(argv[3]),root=std::filesystem::u8path(argv[5]);
            std::ifstream toolFile(std::filesystem::u8path(argv[6]));const auto tools=gfx::Json::parse(toolFile).get<std::map<std::string,std::string>>();const auto capture=gfx::ReadCapture(jsonl);
            gfx::AdbConnection adb{tools.at("adb"),argv[4]};gfx::EnsureAndroidReplayReady(adb);const auto initial=gfx::ReadAndroidPanelState(adb);
            const auto hash=gfx::Sha256File(source);gfx::Json report=gfx::Json::array();std::map<std::string,std::string> normal;
            for(bool draw:{false,true})for(bool off:{false,true}){
                gfx::ReplayRequest request;request.capture=source;request.output=root/(std::string(draw?"draw":"frame")+(off?"-off":"-on"));request.cacheDirectory=root/"cache";
                request.frame=1;request.screenOff=off;request.reuseArtifacts=false;request.expectedCaptureHash=hash;
                if(draw){size_t selected=0;bool found=false;for(size_t i=0;i<capture->executions.size();++i)if(capture->executions[i].frame==1&&capture->events[capture->executions[i].event].name.rfind("vkCmdDraw",0)==0){selected=i;found=true;break;}if(!found)throw std::runtime_error("No graphics draw in the requested frame");request.dump=capture->DumpRequest(selected);request.outputsOnly=true;request.drawInspection=true;}
                const auto result=gfx::ReplayCapture(request,{true,argv[4]},tools);
                std::map<std::string,std::string> images;
                if(!draw)images["frame"]=gfx::Sha256File(result.image);
                else for(const auto& asset:result.resources)if(asset.file.extension()==".bmp")images[asset.metadata.dump()]=gfx::Sha256File(asset.file);
                if(images.empty())throw std::runtime_error("Replay returned no images");
                if(!off)normal=images;else{
                    if(images!=normal)throw std::runtime_error("Screen-off pixels differ from normal replay");
                    std::ifstream file(request.output/"display-journal.json");const auto journal=gfx::Json::parse(file);
                    if(!journal.value("restored",false)||journal.value("off_observations",0)<2)throw std::runtime_error("Missing physical display-off/restoration proof");
                }
                if(gfx::ReadAndroidPanelState(adb).off!=initial.off)throw std::runtime_error("Replay changed the initial physical panel state");
                report.push_back({{"draw",draw},{"screen_off",off},{"images",images.size()},{"timing",result.timings}});gfx::AtomicJson(root/"result.json",report);
                std::cout<<request.output.filename().u8string()<<": "<<images.size()<<" images, "<<result.timings.value("elapsed_seconds",0.0)<<" s\n"<<std::flush;
            }
            if(gfx::Sha256File(source)!=hash)throw std::runtime_error("Original capture was modified");return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc==6&&std::string(argv[1])=="--validate-replay") {
        try{
            std::ifstream input(std::filesystem::u8path(argv[5]));const auto tools=gfx::Json::parse(input).get<std::map<std::string,std::string>>();
            gfx::ReplayRequest request;request.capture=std::filesystem::u8path(argv[2]);request.output=std::filesystem::u8path(argv[4]);request.cacheDirectory=request.output.parent_path()/"validation-cache";request.validation=true;request.timeout=std::chrono::seconds(600);
            const auto result=gfx::ReplayCapture(request,{std::string(argv[3])!="local",std::string(argv[3])=="local"?"":argv[3]},tools);
            std::cout<<result.validationReport.dump(2)<<'\n';return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc==7&&std::string(argv[1])=="--inspect-mesh") {
        try {
            const auto capture=gfx::ReadCapture(std::filesystem::u8path(argv[2]));const auto block=std::stoull(argv[5]);
            for(size_t i=0;i<capture->executions.size();++i)if(capture->events[capture->executions[i].event].block==block){
                const auto& stage=capture->pipelines.at(capture->events[capture->executions[i].event].pipeline).front();
                const auto data=gfx::ReadMeshData(*capture,i,std::filesystem::u8path(argv[3]),std::filesystem::u8path(argv[4])/("sh"+std::to_string(stage.module)));
                gfx::Json result{{"block",block},{"vertices",data.vertexIds.size()},{"diagnostic",data.diagnostic},{"post_diagnostic",data.postDiagnostic},{"post_source",!data.vertexSource.empty()},{"attributes",gfx::Json::array()}};
                for(const auto& a:data.attributes)result["attributes"].push_back({{"location",a.location},{"count",a.values.size()},{"first",a.values.front()}});
                std::ofstream out(std::filesystem::u8path(argv[6]));out<<result.dump(2);std::cout<<result.dump(2)<<'\n';return 0;
            }throw std::runtime_error("Draw not found");
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if (argc == 7 && (std::string(argv[1]) == "--profile-replay" || std::string(argv[1]) == "--profile-replay-auto")) {
        try { gfx::tests::ProfileReplay(std::filesystem::u8path(argv[2]),std::filesystem::u8path(argv[3]),argv[4],std::filesystem::u8path(argv[5]),std::filesystem::u8path(argv[6]),std::string(argv[1])=="--profile-replay-auto"); return 0; }
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if (argc == 9 && std::string(argv[1]) == "--dump-feasibility") {
        try { gfx::tests::DumpFeasibility(std::filesystem::u8path(argv[2]),std::filesystem::u8path(argv[3]),argv[4],std::filesystem::u8path(argv[5]),std::filesystem::u8path(argv[6]),static_cast<uint32_t>(std::stoul(argv[7])),argv[8]); return 0; }
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if (argc == 7 && std::string(argv[1]) == "--live-capture") {
        try { gfx::tests::RunLiveCaptureTests(argv[2],argv[3],argv[4],argv[5],std::filesystem::u8path(argv[6])); return 0; }
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc==5&&std::string(argv[1])=="--describe-interface"){
        try{std::ofstream out(std::filesystem::u8path(argv[4]));out<<gfx::DescribeShaderInterface(std::filesystem::u8path(argv[2]),argv[3]);return 0;}catch(const std::exception& e){std::cerr<<e.what();return 1;}
    }
    if (argc == 5 && std::string(argv[1]) == "--interface") {
        try {
            gfx::CheckShaderInterface(std::filesystem::u8path(argv[2]), std::filesystem::u8path(argv[3]), argv[4]);
            std::cout << "Interfaces compatible\n"; return 0;
        } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    }
    if (argc == 4 && std::string(argv[1]) == "--shader-metadata") {
        try {
            const auto metadata = gfx::ReadShaderMetadata(gfx::ReadSpirvBinary(std::filesystem::u8path(argv[2])));
            std::ofstream out(std::filesystem::u8path(argv[3])); out << metadata.debug.dump(2);
            return out ? 0 : 1;
        } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    }
    if (argc == 5 && std::string(argv[1]) == "--dump-request") {
        try {
            const auto capture = gfx::ReadCapture(std::filesystem::u8path(argv[2]));
            const auto request = capture->DumpRequest(std::stoull(argv[3]));
            std::ofstream out(std::filesystem::u8path(argv[4])); out << request.dump(2);
            return out ? 0 : 1;
        } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    }
    if (argc == 3 && std::string(argv[1]) == "--benchmark-index") {
        try {
            const auto directory = std::filesystem::u8path(argv[2]); std::filesystem::create_directories(directory);
            gfx::tests::BenchmarkIndex(directory); return 0;
        } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    }
    if (argc >= 3 && std::string(argv[1]) == "--run") {
        gfx::ProcessRequest request{argv[2], std::vector<std::string>(argv + 3, argv + argc)};
        request.timeout = std::chrono::seconds(15);
        try {
            const auto result = gfx::RunProcess(request);
            std::cout << result.output << "\nexit=" << result.exitCode << " timeout=" << result.timedOut << '\n';
            return result.Success() ? 0 : 1;
        } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    }
    if (argc >= 2 && std::filesystem::path(argv[0]).filename() == "gfxrecon-replay.exe" &&
        std::string(argv[1]) == "--no-debug-popup") {
        try {
            const std::vector<std::string> args(argv + 1, argv + argc);
            if(args.size()==9 && args[4]=="--dump-resources" && args[6]=="--dump-resources-dir"){
                const auto dir=std::filesystem::u8path(args[7]);
                const bool sibling=args[5]=="0,0,1";
                CHECK(sibling||args[5]=="0,0,0");
                // Deliberately echo the first child's triple for both requests.
                const auto draw=std::filesystem::u8path(args.back()).stem().u8string();
                std::ofstream raw(dir/"color.bin",std::ios::binary);const unsigned char pixel[]{100,20,30,255};
                raw.write(reinterpret_cast<const char*>(pixel),sizeof(pixel));raw.close();
                gfx::Json resource{{"res_id",1},{"format","DXGI_FORMAT_R8G8B8A8_UNORM"},{"width",1},{"height",1},{"depth",1},{"row_pitch",4},{"attachment_slot",0},
                    {"subs",gfx::Json::array({{{"file","color.bin"},{"index",0},{"size",4},{"offset",0}}})}};
                gfx::Json doc=gfx::Json::array({{{"header",{{"dumpResourcesOptions",{{"submit","0"},{"command","0"},{"draw_call","0"}}}}}},
                    {{"draw_call",{{"block_index",10},{"execute_block_index",15},{"render_target_views",gfx::Json::array({resource})}}}}});
                std::ofstream out(dir/(draw+"_dr.json"));out<<doc.dump();return out?0:1;
            }
            CHECK(args.size() == 13 && args[1] == "--sync" && args[2] == "--quit-after-frame" && args[4] == "--screenshots" &&
                  args[6] == "--screenshot-format" && args[7] == "bmp" && args[8] == "--screenshot-dir" && args[10] == "--screenshot-prefix");
            gfx::WriteBmp(std::filesystem::u8path(args[9]) / (args[11] + "_frame_" + args[5] + ".bmp"), {1, 1, {10, 20, 30, 255}});
            return 0;
        } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    }
    if (argc == 6 && std::string(argv[1]) == "--format" && std::string(argv[2]) == "jsonl" &&
        std::string(argv[3]) == "--output" && std::filesystem::path(argv[0]).filename() == "gfxrecon-convert.exe") {
        try {
            std::filesystem::copy_file(std::filesystem::u8path(argv[5]).parent_path() / "converter-fixture.jsonl",
                                       std::filesystem::u8path(argv[4]));
            return 0;
        } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    }
    if (argc > 1 && std::string(argv[1]) == "--echo") {
        const auto env = std::getenv("GFX_GUI_TEST_VALUE");
        std::string value = env ? env : "";
#ifdef _WIN32
        const auto wideEnv = _wgetenv(L"GFX_GUI_TEST_VALUE");
        if (wideEnv) {
            int n = WideCharToMultiByte(CP_UTF8, 0, wideEnv, -1, nullptr, 0, nullptr, nullptr);
            value.resize(n);
            WideCharToMultiByte(CP_UTF8, 0, wideEnv, -1, value.data(), n, nullptr, nullptr);
            value.pop_back();
        }
#endif
        std::cout << gfx::Json{{"args", std::vector<std::string>(argv + 2, argv + argc)}, {"env", value}, {"cwd", std::filesystem::current_path().u8string()}}.dump() << std::flush;
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--sleep") { std::this_thread::sleep_for(std::chrono::seconds(10)); return 0; }
    if (argc > 1 && std::string(argv[1]) == "--copy-stream") {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY); _setmode(_fileno(stdout), _O_BINARY);
#endif
        char buffer[8192];
        while (std::cin.read(buffer, sizeof(buffer)) || std::cin.gcount()) std::cout.write(buffer, std::cin.gcount());
        std::cerr << "copy-ok"; return 0;
    }
    const auto dir = std::filesystem::temp_directory_path() / ("gfx-gui-tests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        std::filesystem::create_directories(dir);
#ifdef GFXRECON_RDC_CONVERTER
        if (argc == 2 && std::string(argv[1]) == "--rdc-conversion-tests") {
            gfx::tests::RunRdcConversionTests(dir);
            std::filesystem::remove_all(dir);
            std::cout << "RDC decoder and publication contract checks passed\n";
            return 0;
        }
#endif
        if (argc == 2 && std::string(argv[1]) == "--image-display-tests") {
            gfx::tests::ImageDisplayTests(dir);
            gfx::tests::ImageDisplayOutlineTests(dir);
            std::filesystem::remove(dir); std::cout << "Image display and outline checks passed\n"; return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--gles-tests") {
            gfx::tests::RunGlesTests(dir);
            gfx::tests::RunGlesFakeDeviceTests(dir);
            gfx::tests::RunGlesLiveDiagnosticsTests(dir);
            gfx::tests::RunGlesLiveSessionTests(dir);
            std::filesystem::remove_all(dir); std::cout << "GLES finite-capture checks passed\n"; return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--replay-cli-tests") {
            gfx::tests::RunCliTests(dir);
            gfx::tests::RunGlesTests(dir);
            gfx::tests::RunReplayCliTests(dir);
            std::filesystem::remove_all(dir); std::cout << "CLI and replay CLI checks passed\n"; return 0;
        }
        if (argc >= 2 && std::string(argv[1]) == "--relation-benchmark") {
            std::cout << gfx::tests::RelationBenchmark(dir, argc > 2 ? std::stoull(argv[2]) : 100000).dump(2) << '\n';
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--relation-tests") {
            gfx::tests::RelationStorageTests(dir);
            gfx::tests::RelationCacheTests(dir);
            gfx::tests::RelationQueryTests(dir);
            gfx::tests::RelationCliTests(dir);
            std::filesystem::remove(dir); std::cout << "Capture relation checks passed\n"; return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--d3d12-resource-tests") {
            gfx::tests::RunD3D12ResourceTests(dir);
            gfx::tests::RunD3D12MeshTests(dir);
            std::filesystem::remove_all(dir);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--d3d12-index-tests") {
            D3D12IndexTests(dir, std::filesystem::absolute(argv[0]).u8string());
            std::filesystem::remove_all(dir);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--d3d12-tests") {
            gfx::tests::RunD3D12ValidationTests();
            gfx::tests::RunD3D12CaptureTests(dir);
            gfx::tests::RunD3D12SessionTests(dir);
            gfx::tests::RunD3D12DesktopCliTests(dir, std::filesystem::absolute(argv[0]).u8string());
            std::filesystem::remove_all(dir);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--process-service-tests") {
            ProcessServiceTests(std::filesystem::absolute(argv[0]).u8string(), dir);
            std::filesystem::remove(dir); std::cout << "Process child-service policy checks passed\n"; return 0;
        }
        if (argc == 2 && (std::string(argv[1]) == "--gpu-measurement-tests" || std::string(argv[1]) == "--perf-session-tests")) {
            gfx::tests::GpuMeasurementTests(dir);
            gfx::tests::MeasurementTelemetryTests();
            gfx::tests::PerfSessionTests(dir);
            gfx::tests::GpuCounterTests(dir);
            gfx::tests::PerformanceSeriesTests();
            std::filesystem::remove(dir);
            std::cout << "GPU measurement and telemetry checks passed\n";
            return 0;
        }
        const auto validation=gfx::ParseValidationLog("[gfxrecon] INFO - Replay has added the following required layers to VkInstanceCreateInfo:\n[gfxrecon] INFO - \tVK_LAYER_KHRONOS_validation\n[gfxrecon] ERROR - VUID-VkGraphicsPipelineCreateInfo-test-00001 wrong pipeline\n[gfxrecon] WARNING - VUID-vkCmdDraw-test-00002 warning\n");
        CHECK(validation["enabled"]==true&&validation["errors"]==1&&validation["warnings"]==1);
        CHECK(!gfx::ParseValidationLog("Replay has removed layers:\n\tVK_LAYER_KHRONOS_validation")["enabled"].get<bool>());
        CHECK(!gfx::ParseValidationLog("Failed to enable validation layer VK_LAYER_KHRONOS_validation")["enabled"].get<bool>());
        for(unsigned turn=0;turn<4;++turn)for(int flips=0;flips<4;++flips){
            gfx::ImageOrientation view;view.turns=turn;view.horizontal=flips&1;view.vertical=flips&2;
            for(int y=0;y<view.Height(2,3);++y)for(int x=0;x<view.Width(2,3);++x){
                const auto pixel=view.SourcePixel(x,y,2,3);const auto uv=view.Uv((x+.5f)/view.Width(2,3),(y+.5f)/view.Height(2,3));
                CHECK(pixel[0]==static_cast<int>(uv[0]*2)&&pixel[1]==static_cast<int>(uv[1]*3));
            }
        }
        gfx::ImageOrientation clockwise;clockwise.Rotate();CHECK((clockwise.SourcePixel(0,0,2,3)==std::array<int,2>({0,2})));
        clockwise.Rotate();clockwise.Rotate();clockwise.Rotate();CHECK(clockwise.turns==0);
        gfx::ImageDisplayRange range;CHECK(range.Map(123)==123);range.maximum=2.0f/255;CHECK(range.Map(1)==128);CHECK(range.Map(3)==255);
        range.minimum=1.0f/255;CHECK(range.Map(1)==0);CHECK(range.Map(2)==255);range={.00001f,.00003f};CHECK(range.MapValue(.00002f)==128);
        uint32_t packed=0xff123456u;const auto depth=gfx::DecodeDepthSample(reinterpret_cast<uint8_t*>(&packed),"VK_FORMAT_D24_UNORM_S8_UINT");CHECK(std::abs(depth-0x123456/16777215.0f)<1e-7);
        const auto plan=gfx::PlanImageReadback(false,11,16,0,1,0,1);CHECK(plan.levels==1&&plan.layers==1&&plan.Index(0,0)==0);
        const auto offset=gfx::PlanImageReadback(false,11,16,3,2,7,2);CHECK(offset.levels==5&&offset.layers==2&&offset.baseLayer==7&&offset.Index(3,8)==7);
        CHECK(gfx::PlanImageReadback(false,11,16,20,1,0,1).levels==0);
        const auto details=gfx::ImageDetails({{"imageId",7},{"format","VK_FORMAT_D24_UNORM_S8_UINT"},{"aspect","DEPTH"},{"dimensions",{64,32,1}},{"mipLevel",2},{"drawIndex",20}});
        CHECK(details.find("64 x 32")!=std::string::npos&&details.find("Mip 2")!=std::string::npos&&details.find("drawIndex")==std::string::npos&&details.find('{')==std::string::npos);
        clockwise.Rotate(-1);CHECK(clockwise.turns==3);clockwise.Rotate();CHECK(clockwise.turns==0);
        CHECK(gfx::DescribeAndroidReplayExit("ApplicationExitInfo #0: reason=3 (LOW_MEMORY)").find("memory")!=std::string::npos);
        CHECK(gfx::DescribeAndroidReplayExit("ApplicationExitInfo #0: reason=2 (SIGNALED) ApplicationExitInfo #1: reason=3 (LOW_MEMORY)").find("memory")==std::string::npos);
        SyntaxTests(); MetadataTests(dir); CaptureTests(dir); ReplayTargetTests(); CaptureControlTests(); ToolResolutionTests(dir); D3D12CapabilityTests(dir); ProcessTests(std::filesystem::absolute(argv[0]).u8string(), dir);
        BinaryTransferTest(std::filesystem::absolute(argv[0]).u8string(), dir);
        ResourceTests(dir); ReplayIdentityTests(dir);
        gfx::tests::RunAnalysisTests(dir);
        gfx::tests::RunCacheTests(dir);
        gfx::tests::RunPipelineCacheTests(dir);
        gfx::tests::RunOptimizerTests(dir);
        gfx::tests::RunCaptureSaveTests(dir);
        gfx::tests::RunDeviceTests(dir);
        gfx::tests::RunAndroidCaptureTests(dir);
        gfx::tests::RunMeshTests(dir);
        gfx::tests::RunExportTests(dir);
        gfx::tests::RunImageDecodeTests(dir);
        gfx::tests::ImageDisplayTests(dir);
        gfx::tests::ImageDisplayOutlineTests(dir);
        gfx::tests::RunCliTests(dir);
        gfx::tests::RunGlesTests(dir);
        gfx::tests::RunGlesFakeDeviceTests(dir);
        gfx::tests::RunGlesLiveDiagnosticsTests(dir);
        gfx::tests::RunGlesLiveSessionTests(dir);
        gfx::tests::GpuMeasurementTests(dir);
        gfx::tests::MeasurementTelemetryTests();
        gfx::tests::PerfSessionTests(dir);
        gfx::tests::GpuCounterTests(dir);
        gfx::tests::PerformanceSeriesTests();
        gfx::tests::RelationStorageTests(dir);
        gfx::tests::RelationCacheTests(dir);
        gfx::tests::RelationQueryTests(dir);
        gfx::tests::RelationCliTests(dir);
        D3D12IndexTests(dir, std::filesystem::absolute(argv[0]).u8string());
        gfx::tests::RunReplayCliTests(dir);
        gfx::tests::RunD3D12ResourceTests(dir);
        gfx::tests::RunD3D12MeshTests(dir);
        gfx::tests::RunD3D12ValidationTests();
        gfx::tests::RunD3D12CaptureTests(dir);
        gfx::tests::RunD3D12SessionTests(dir);
        gfx::tests::RunD3D12DesktopCliTests(dir, std::filesystem::absolute(argv[0]).u8string());
        std::filesystem::remove(dir / "fixture.jsonl"); std::filesystem::remove_all(dir);
        std::cout << "Core checks passed\n"; return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
