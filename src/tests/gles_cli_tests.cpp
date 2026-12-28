// Device-free contract tests for the bounded Android GLES backend and native JDWP wire codec.
#include "capture/gles_capture.h"
#include "replay/gles_replay.h"
#include "analysis/import.h"
#include "analysis/index.h"
#include "analysis/mesh.h"
#include "analysis/image_subresources.h"
#include "core/gles_capability.h"
#include "core/artifacts.h"
#include "core/image_io.h"
#include "platform/jdwp.h"
#include "shaders/gles_source_cache.h"
#include "../../thirdparty/apitrace-android/tools/gles_source_policy.hpp"
#include "../../thirdparty/apitrace-android/tools/gles_hook_profile.hpp"
#include "../../thirdparty/apitrace-android/tools/gles_live_rules.hpp"
#include "../../thirdparty/apitrace-android/tools/gles_shader_interface.hpp"
#include "platform/process.h"
#include "../../thirdparty/apitrace/lib/trace/gfx_value_pool.hpp"
#include <thread>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace gfx::tests {
namespace {
void Require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error("GLES check failed: " + message); }
template <class F> bool Rejects(F function, const std::string& code) {
    try { function(); } catch (const std::exception& error) { return std::string(error.what()).rfind(code + ":", 0) == 0; }
    return false;
}
Json Complete(uint64_t calls, uint64_t frames, uint64_t bytes, const std::string& sha) {
    return {{"schema", "gles-agent-status/1"}, {"complete", true}, {"backend", "apitrace"}, {"api", "gles"},
        {"serial", "phone-a"}, {"package", "test.gles"}, {"job_id", "job-1"}, {"pid", 42},
        {"agent_version", "1"}, {"serializer_version", "apitrace-14.0"}, {"frame_count", frames},
        {"call_count", calls}, {"bytes", bytes}, {"sha256", sha}, {"status_path", "/complete.json"},
        {"trace_path", "/capture.trace"}, {"limiting_reason", "frame_limit"}, {"error_code", ""}};
}
Json Validator(int version, uint64_t frames, uint64_t bytes) {
    return {{"ContainerVersion", version}, {"ContainerType", "Snappy"}, {"API", "OpenGL/GLES1/GLES2/VG + EGL"},
            {"FramesCount", frames}, {"ActualDataSize", bytes}};
}
struct MemoryChannel final : JdwpChannel {
    std::vector<std::vector<uint8_t>> chunks;
    std::vector<uint8_t> outgoing;
    size_t chunkIndex = 0, chunkOffset = 0;
    bool connected = false, closed = false;
    bool Connect(const std::string&, uint16_t, std::chrono::milliseconds, const std::atomic_bool*) override { connected = true; return true; }
    bool Send(const void* bytes, size_t length, const std::atomic_bool*) override {
        const auto* p = static_cast<const uint8_t*>(bytes);
        outgoing.insert(outgoing.end(), p, p + length); return true;
    }
    size_t Receive(void* bytes, size_t capacity, std::chrono::milliseconds, const std::atomic_bool*) override {
        while (chunkIndex < chunks.size() && chunkOffset >= chunks[chunkIndex].size()) { ++chunkIndex; chunkOffset = 0; }
        if (chunkIndex >= chunks.size()) return 0;
        const auto& chunk = chunks[chunkIndex];
        const auto n = std::min(capacity, chunk.size() - chunkOffset);
        std::memcpy(bytes, chunk.data() + chunkOffset, n); chunkOffset += n; return n;
    }
    void Close() override { closed = true; }
};
} // namespace
void RunGlesTests(const std::filesystem::path& root) {
    {
        Capture capture;
        unsigned probes = 0;
        const AdbConnection adb{"adb", "fixture", nullptr,
            [&](const ProcessRequest& request, const std::atomic_bool*) {
                ++probes;
                Require(request.arguments.size() == 4 && request.arguments[3].find("com.lunarg.gfxreconstruct.replay") != std::string::npos,
                        "Bare trace replay probes the bundled package on the selected device");
                return ProcessResult{1, "run-as: package not installed"};
            }};
        Require(Rejects([&] { ReplayGlesTraceAndroid(capture, {}, adb, std::nullopt, {}, root); }, "replay_package_unavailable"),
                "Bare trace replay reports how to install its missing Android package");
        Require(probes == 1, "The package check occurs exactly once");
        Require(Rejects([&] { ReplayGlesTraceAndroid(capture, {}, adb, std::string("custom.debug"), {}, root); }, "missing_initial_state"),
                "Explicit replay package takes precedence");
        capture.header["replay_package"] = "recorded.app";
        Require(Rejects([&] { ReplayGlesTraceAndroid(capture, {}, adb, std::nullopt, {}, root); }, "missing_initial_state"),
                "Recorded package takes precedence over the fallback");
        Require(probes == 1, "An explicit or manifest package skips the fallback probe");
    }
    {
        using namespace gfx::gles_agent::source_policy;
        const std::string raw="GL_EXT_a GL_OES_get_program_binary GL_EXT_b GL_ARB_get_program_binary";
        Require(Filter(raw)=="GL_EXT_a GL_EXT_b","Source-retention extension strings preserve all unrelated capabilities");
        const char* values[]={"GL_EXT_a","GL_OES_get_program_binary","GL_EXT_b","GL_ARB_get_program_binary"};auto get=[&](unsigned i){return reinterpret_cast<const unsigned char*>(values[i]);};
        Require(Count(4,get)==2&&Index(0,4,get)==0&&Index(1,4,get)==2&&Index(2,4,get)==4,"Indexed extension count/order and invalid-index mapping agree");
        const auto* first=Intern(reinterpret_cast<const unsigned char*>(raw.c_str()));Intern(reinterpret_cast<const unsigned char*>("GL_EXT_other"));
        Require(std::string(reinterpret_cast<const char*>(first))=="GL_EXT_a GL_EXT_b","Returned extension strings retain stable lifetime across contexts");
    }

    {
        const auto trace=root/"associated-source.trace";std::ofstream(trace)<<"immutable trace";const auto hash=Sha256File(trace);const std::string source="#version 310 es\nvoid main(){}\n";
        Json pack{{"schema","gfx-gles-program-sources/1"},{"trace_sha256",hash},{"programs",Json::array({{{"format",34624},{"binary_sha256",std::string(64,'a')},{"stages",Json::array({{{"stage","vertex"},{"source",source},{"source_sha256",Sha256Text(source)}}})}}})}};
        WriteGlesProgramSources(trace,hash,pack);Require(ReadGlesProgramSources(trace,hash)==pack,"Verified application source companion round trip");
        auto changed=pack;changed["programs"][0]["stages"][0]["source"]="different code";AtomicJson(GlesProgramSourcesPath(trace,hash),changed);
        Require(Rejects([&]{ReadGlesProgramSources(trace,hash);},"source_cache_invalid"),"Changed GLSL cannot retain its old source checksum");
        changed=pack;changed["trace_sha256"]=std::string(64,'f');AtomicJson(GlesProgramSourcesPath(trace,hash),changed);
        Require(Rejects([&]{ReadGlesProgramSources(trace,hash);},"source_cache_invalid"),"Source companions cannot cross capture identities");
        Require(Rejects([&]{WriteGlesProgramSources(trace,"../other",pack);},"source_cache_invalid"),"Source companion identity cannot escape its owned hash directory");
        AtomicJson(GlesProgramSourcesPath(trace,hash),pack);
        Capture capture;capture.source=trace;capture.fingerprint=hash;
        auto second = pack;
        second["programs"][0]["binary_sha256"] = std::string(64, 'b');
        const auto input = root / "imported-source-pack.json";
        AtomicJson(input, second);
        Require(ImportGlesProgramSources(capture, input) == 1, "Import reads a trace-bound companion");
        Require(ReadGlesProgramSources(trace,hash).at("programs").size()==2,"Bulk source publication preserves earlier exact associations");
    }

    {
        const auto directory=root/"gles-image-view";std::filesystem::create_directories(directory);
        WriteBmp(directory/"image-0.bmp",Image{2,1,{10,180,40,255,20,190,50,255}});
        const Json view{{"schema","gfx-gles-image-view/1"},{"call",77},{"category","input"},{"image_id",9},{"target",0x0de1},{"binding",2},{"uniform","u_mip"},{"mip",1},{"layer",0},{"face",0},{"slice",0}};
        const Json metadata{{"file","image-0.bmp"},{"api","gles"},{"category","input"},{"aspect","COLOR"},{"format","GL_RGBA8"},{"dimensions",{2,1}},
            {"imageId",9},{"textureTarget",0x0de1},{"binding",2},{"uniform","u_mip"},{"mipLevel",1},{"mipLevels",3},{"arrayLayer",0},{"cubeFace",0},{"depth",0},{"mipExtents",{{"0",{4,2,1}},{"1",{2,1,1}},{"2",{1,1,1}}}}};
        const Json manifest{{"schema","gfx-gles-inspection/1"},{"call",77},{"primary","image-0.bmp"},{"resources",Json::array({metadata})},{"image_view",view}};
        AtomicJson(directory/"inspection.json",manifest);Require(ReadGlesInspection(directory,77).imageView==view,"GLES subresource request identity is retained with actual image readback");
        auto wrong=manifest;wrong["resources"][0]["mipLevel"]=0;AtomicJson(directory/"inspection.json",wrong);
        Require(Rejects([&]{ReadGlesInspection(directory,77);},"invalid_readback"),"mip-zero data cannot claim a different requested GLES level");
        wrong=manifest;wrong["resources"][0]["mipExtents"]["1"]={4,2,1};AtomicJson(directory/"inspection.json",wrong);
        Require(Rejects([&]{ReadGlesInspection(directory,77);},"invalid_readback"),"GLES view extent must match the actual allocated mip metadata");
        wrong=manifest;wrong["image_view"]["call"]=78;AtomicJson(directory/"inspection.json",wrong);
        Require(Rejects([&]{ReadGlesInspection(directory,77);},"invalid_readback"),"GLES view request cannot cross native calls");
        auto face=metadata;face["cubeFace"]=1;Require(ImageBindingKey(face)!=ImageBindingKey(metadata),"cube face is part of GLES view identity");
        auto slice=metadata;slice["depth"]=1;Require(ImageBindingKey(slice)!=ImageBindingKey(metadata),"3D slice is part of GLES view identity");
    }
    {
        const auto directory=root/"gles-input-mesh";std::filesystem::create_directories(directory);
        const uint8_t indices[]{1,2,3,255,3,2,1};const int16_t positions[]{-32768,0,0,32767,32767,-32768};const uint8_t instances[]{11,29};
        std::ofstream(directory/"buffer-0.bin",std::ios::binary).write(reinterpret_cast<const char*>(indices),sizeof indices);
        std::ofstream(directory/"buffer-1.bin",std::ios::binary).write(reinterpret_cast<const char*>(positions),sizeof positions);
        std::ofstream(directory/"buffer-2.bin",std::ios::binary).write(reinterpret_cast<const char*>(instances),sizeof instances);
        Json mesh{{"schema","gfx-gles-input-mesh/1"},{"call",700},{"unavailable",""},{"indexed",true},{"index_type",0x1401},{"index_file","buffer-0.bin"},{"count",7},
            {"primitive_restart",true},{"base_vertex",-1},{"base_instance",1},{"instance_count",4},{"mode",5},{"attributes",Json::array({
                {{"location",0},{"enabled",1},{"type",0x1402},{"components",2},{"normalized",1},{"integer",0},{"file","buffer-1.bin"},{"attribute_offset",0},{"source_offset",0},{"effective_stride",4},{"effective_divisor",0}},
                {{"location",1},{"enabled",1},{"type",0x1401},{"components",1},{"normalized",0},{"integer",1},{"file","buffer-2.bin"},{"attribute_offset",0},{"source_offset",1},{"effective_stride",1},{"effective_divisor",2}}
            })}};
        Json state{{"schema","gfx-gles-state/1"},{"call",700},{"mesh",mesh},{"buffers",Json::array({{{"file","buffer-0.bin"},{"bytes",7}},{{"file","buffer-1.bin"},{"bytes",12}},{{"file","buffer-2.bin"},{"bytes",2}}})}};
        const auto first=ReadGlesMeshData(state,directory,0),last=ReadGlesMeshData(state,directory,3);
        Require(first.vertexIds==std::vector<uint32_t>({0,1,2,2,1,0})&&first.primitiveIndices.size()==6,"GLES base vertex and restart-separated strips preserve actual index order");
        Require(first.attributes[0].values[0][0]==-1.0f&&first.attributes[0].values[2][0]==1.0f,"GLES signed-normalized input decoding");
        Require(first.attributes[1].integers[0][0]==11&&last.attributes[1].integers[0][0]==29,"GLES base-instance and divisor address the actual instance bytes");
        Require(first.vertexSource.empty()&&!first.postDiagnostic.empty(),"input mesh is never relabelled as post-VS output");
        const MeshPosition clip{.25f,-.7f,-.3f,2.0f};std::vector<MeshPosition> transformed(6,clip);
        std::ofstream(directory/"buffer-postvs.bin",std::ios::binary).write(reinterpret_cast<const char*>(transformed.data()),transformed.size()*sizeof(MeshPosition));
        auto withPost=state;withPost["buffers"].push_back({{"file","buffer-postvs.bin"},{"bytes",96}});
        withPost["mesh"]["post_vs"]={{"available",true},{"file","buffer-postvs.bin"},{"vertices",6},{"instance",0},{"clip_depth","negative_one_to_one"}};
        const auto deviceMesh=ReadGlesMeshData(withPost,directory);Require(deviceMesh.glesClipSpace&&deviceMesh.postPositions.front()==clip&&deviceMesh.postDiagnostic.empty(),"GLES device post-VS retains actual homogeneous positions and clip convention");
        Require(ReadGlesMeshData(withPost,directory,3).postPositions.empty(),"post-VS samples cannot be borrowed from another instance");
        bool rejected=false;try{ReadGlesMeshData(state,directory,4);}catch(...){rejected=true;}Require(rejected,"invalid GLES mesh instance rejected");
        auto wrong=state;wrong["mesh"]["call"]=701;rejected=false;try{ReadGlesMeshData(wrong,directory);}catch(...){rejected=true;}Require(rejected,"mesh identity must match selected native call");
        wrong=state;wrong["mesh"]["attributes"][0]["attribute_offset"]=100;wrong["mesh"]["attributes"][1]["attribute_offset"]=100;
        rejected=false;try{ReadGlesMeshData(wrong,directory);}catch(...){rejected=true;}Require(rejected,"out-of-range GLES attribute data rejected");
    }
#ifdef _WIN32
    _putenv_s("GFX_GLES_VALUE_POOL","1");
#else
    setenv("GFX_GLES_VALUE_POOL","1",1);
#endif
    {
        std::vector<std::pair<void*,size_t>> live;
        for(size_t i=1;i<1024;++i){const auto size=i%384+1;auto* p=gfxpool::allocate(size);Require(reinterpret_cast<uintptr_t>(p)%16==0,"pooled trace allocations retain alignment");std::memset(p,int(i%251),size);live.push_back({p,size});}
        for(size_t i=1;i<live.size();i+=2)gfxpool::release(live[i].first);
        for(size_t i=0;i<live.size();i+=2){const auto* bytes=static_cast<const uint8_t*>(live[i].first);for(size_t j=0;j<live[i].second;++j)Require(bytes[j]==uint8_t((i+1)%251),"pool recycling never overwrites live trace values");}
        std::thread other([&]{for(size_t i=0;i<live.size();i+=2)gfxpool::release(live[i].first);});other.join();
        for(int round=0;round<8;++round){std::vector<uint64_t,gfxpool::Allocator<uint64_t>> values;for(uint64_t i=0;i<4096;++i)values.push_back(i*17);for(size_t i=0;i<values.size();++i)Require(values[i]==i*17,"pooled trace-array growth preserves values");}
    }
#ifdef _WIN32
    _putenv_s("GFX_GLES_VALUE_POOL","");
#else
    unsetenv("GFX_GLES_VALUE_POOL");
#endif
    {
        const auto directory=root/"gles-inspection";std::filesystem::create_directories(directory);
        WriteBmp(directory/"depth.bmp",Image{2,1,{0,0,0,255,255,255,255,255}});
        const Json resource{{"file","depth.bmp"},{"category","output"},{"aspect","DEPTH"},{"dimensions",{2,1}},{"format","D32_SFLOAT"}};
        const Json manifest{{"schema","gfx-gles-inspection/1"},{"call",431},{"primary","depth.bmp"},{"resources",Json::array({resource})}};
        AtomicJson(directory/"inspection.json",manifest);
        const auto inspected=ReadGlesInspection(directory,431);
        const Json state{{"schema","gfx-gles-state/1"},{"api","gles"},{"call",431},{"draw",{{"native_call",431}}},{"program",{{"trace_program",17},{"stages",Json::array()}}}};
        AtomicJson(directory/"pipeline.json",state);
        Require(ReadGlesInspection(directory,431).pipeline.at("program").at("trace_program")==17,"selected GLES pipeline metadata is exposed with native identity");
        auto subdrawState=state;subdrawState["subdraws"]={{"schema","gfx-gles-subdraws/1"},{"call",431},{"count",2},{"selected",1},{"known",true},{"parameters",Json::array({{{"index",0},{"parameters",{{"count",3},{"first",0}}}},{{"index",1},{"parameters",{{"count",3},{"first",3}}}}})}};
        AtomicJson(directory/"pipeline.json",subdrawState);Require(ReadGlesInspection(directory,431).subdraws.at("selected")==1,"GLES native call and selected command ordinal remain distinct");
        auto invalidSubdraw=subdrawState;invalidSubdraw["subdraws"]["selected"]=2;AtomicJson(directory/"pipeline.json",invalidSubdraw);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"GLES selected command must be inside its actual count");
        invalidSubdraw=subdrawState;invalidSubdraw["subdraws"]["parameters"].erase(1);AtomicJson(directory/"pipeline.json",invalidSubdraw);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"GLES command table cannot invent an unexported subdraw");
        auto appliedState=state;appliedState["program"]["share_group"]=1;appliedState["program"]["generation"]=7;appliedState["program"]["replay_program"]=3;
        appliedState["effective_program"]=appliedState["program"];appliedState["effective_program"]["replay_program"]=4;
        appliedState["shader_override"]={{"success",true},{"compile_only",false},{"replacement_replay_program",4}};
        AtomicJson(directory/"pipeline.json",appliedState);
        Require(ReadGlesInspection(directory,431).pipeline.at("effective_program").at("replay_program")==4,"applied GLES executable is distinct from retained captured provenance");
        auto wrongEffective=appliedState;wrongEffective["effective_program"]["share_group"]=2;AtomicJson(directory/"pipeline.json",wrongEffective);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"effective GLES interface cannot cross captured share groups");
        wrongEffective=appliedState;wrongEffective["effective_program"]["replay_program"]=5;AtomicJson(directory/"pipeline.json",wrongEffective);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"effective GLES interface must match the actual replacement executable");
        auto wrongState=state;wrongState["call"]=23501309;AtomicJson(directory/"pipeline.json",wrongState);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"pipeline state from a different call is rejected");
        AtomicJson(directory/"pipeline.json",state);
        Require(inspected.image==directory/"depth.bmp"&&inspected.resources.at(0).metadata.at("aspect")=="DEPTH","depth-only draw has a real output resource");
        Require(Rejects([&]{ReadGlesInspection(directory,23501309);},"invalid_readback"),"readback cannot be attributed to a different native call");
        auto precise=manifest;precise["resources"][0]["readback_format"]="float32 depth values";AtomicJson(directory/"inspection.json",precise);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"a full-precision depth claim requires actual depth samples");
        auto invalid=manifest;invalid["resources"][0]["file"]="../depth.bmp";AtomicJson(directory/"inspection.json",invalid);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"readback resource paths stay inside the selected run");
        invalid=manifest;invalid["resources"][0]["dimensions"]={9,9};AtomicJson(directory/"inspection.json",invalid);
        Require(Rejects([&]{ReadGlesInspection(directory,431);},"invalid_readback"),"readback metadata must match decoded dimensions");
    }
    Require(AndroidTransferTimeout(0) == std::chrono::seconds(30), "small transfer baseline deadline");
    Require(AndroidTransferTimeout(1302540905) > std::chrono::minutes(10), "large captures receive a byte-aware deadline");
    Require(AndroidTransferTimeout(UINT64_MAX) == std::chrono::minutes(30), "transfer deadline remains bounded without overflow");
    // JDWP framing accepts arbitrarily fragmented packets and buffers events.
    JdwpFramer framer; std::vector<JdwpPacket> packets;
    const auto encoded = EncodeJdwpPacket(7, 0x80, 1, 7, std::vector<uint8_t>{1, 2, 3, 4});
    // Supply the big-endian length header, then the remaining bytes in fragments.
    framer.Feed(encoded.data(), 4, packets);
    framer.Feed(encoded.data() + 4, 3, packets);
    framer.Feed(encoded.data() + 7, 4, packets);
    framer.Feed(encoded.data() + 11, encoded.size() - 11, packets);
    Require(packets.size() == 1 && packets[0].id == 7 && packets[0].data.size() == 4 && framer.Pending() == 0, "fragmented JDWP packet");
    bool rejected = false;
    try { DecodeJdwpPacket(nullptr, 10); } catch (...) { rejected = true; }
    Require(rejected, "invalid packet length");
    const auto handshake = [] {
        std::vector<uint8_t> value;
        for (char c : std::string("JDWP-Handshake")) value.push_back(static_cast<uint8_t>(c));
        return value;
    }();
    bool handshakeRejected = false;
    try { DecodeJdwpPacket(handshake.data(), handshake.size()); }
    catch (...) { handshakeRejected = true; }
    Require(handshakeRejected, "non-JDWP handshake bytes are not accepted as a packet");
    {
        auto slowChannel = std::make_unique<MemoryChannel>();
        slowChannel->chunks = {{}, {}, handshake};
        JdwpClient slowClient(std::move(slowChannel), nullptr, std::chrono::milliseconds(500));
        slowClient.Connect("127.0.0.1", 39000);
        slowClient.Close();
    }
    for(bool singleThreaded:{true,false}){
        auto channel=std::make_unique<MemoryChannel>();auto* wire=channel.get();std::vector<uint8_t> reply;
        AppendU8(reply,'L');AppendU64(reply,0x123456789abcdef0ull);AppendU8(reply,'L');AppendU64(reply,0);
        wire->chunks.push_back(EncodeJdwpPacket(3,0x80,0,0,reply));JdwpClient client(std::move(channel));client.SetSingleThreadedInvocations(singleThreaded);
        Require(client.NewInstance(7,8,9,{{'L',10,0}})==0x123456789abcdef0ull,"JDWP constructors retain tagged 64-bit object identity");
        const auto request=DecodeJdwpPacket(wire->outgoing.data(),wire->outgoing.size());Require(request.command==0x0304,"JDWP object construction uses ClassType.NewInstance");size_t offset=0;
        Require(ReadU64(request.data,offset)==7&&ReadU64(request.data,offset)==8&&ReadU32(request.data,offset)==9&&ReadU32(request.data,offset)==1&&ReadU8(request.data,offset)=='L'&&ReadU64(request.data,offset)==10&&ReadU32(request.data,offset)==(singleThreaded?1u:0u),"JDWP constructor IDs, arguments and invocation suspension mode are encoded exactly");
    }
    Require(DefaultGlesBreakpoints(false).size() == 1 && DefaultGlesBreakpoints(true).size() == 2,
        "early lifecycle and fallback");

    // Capability, completion evidence and validator contracts.
    const auto sha = std::string(64, 'a');
    GlesCaptureOptions options; options.serial = "phone-a"; options.package = "test.gles"; options.jobId = "job-1"; options.frames = 30;
    const auto verified = ValidateGlesComplete(Complete(5, 2, 1024, sha), sha, 1024, Validator(6, 2, 1024));
    Require(verified.at("calls") == 5 && verified.at("frames") == 2, "validated call and frame counts");
    Require(Rejects([&] { ValidateGlesComplete(Complete(0, 2, 1024, sha), sha, 1024, Validator(6, 2, 1024)); }, "trace_incomplete"), "zero calls rejected");
    Require(Rejects([&] { ValidateGlesComplete(Complete(5, 0, 1024, sha), sha, 1024, Validator(6, 2, 1024)); }, "trace_incomplete"), "zero frames rejected");
    Require(Rejects([&] { ValidateGlesComplete(Complete(5, 2, 2, sha), sha, 2, Validator(6, 2, 1024)); }, "trace_incomplete"), "header-only trace rejected");
    auto missing = Complete(5, 2, 1024, sha); missing.erase("serial");
    Require(Rejects([&] { ValidateGlesComplete(missing, sha, 1024, Validator(6, 2, 1024)); }, "invalid_manifest"), "missing identity rejected");
    Require(Rejects([&] { ValidateGlesComplete(Complete(5, 2, 1024, sha), std::string(64, 'b'), 1024, Validator(6, 2, 1024)); }, "invalid_manifest"), "hash mismatch rejected");
    Require(Rejects([&] { ValidateGlesComplete(Complete(5, 2, 1024, sha), sha, 1024, Validator(7, 2, 1024)); }, "validator_failed"), "unsupported trace schema rejected");
    Require(Rejects([&] { ValidateGlesComplete(Complete(5, 2, 1024, sha), sha, 1024, Validator(6, 0, 1024)); }, "trace_incomplete"), "validator zero frames rejected");
    {
        GlesValidatorResult validatorInfo;
        validatorInfo.info = Validator(6, 2, 1024);
        validatorInfo.frames = 2;
        const auto manifest = GlesManifest(options, Complete(5, 2, 1024, sha), validatorInfo,
            Json{{"agent_version", "1"}, {"binary_sha256", sha}}, sha, root / "capture.trace",
            root / "diagnostics.log", root / "device-journal.json", true);
        Require(manifest.at("schema") == kGlesManifestSchema && manifest.at("backend") == "apitrace" &&
                manifest.at("api") == "gles" && manifest.at("device_state_restored") == true &&
                manifest.at("trace").at("sha256") == sha && manifest.at("capabilities").at("backend") == "apitrace",
            "published manifest identity and capabilities");
        Require(manifest.at("capabilities").at("conditional_operations").contains("draw_diagnostics") && manifest.at("capabilities").at("conditional_operations").contains("frame_replay"),
            "published manifest distinguishes conditional replay from unsupported resource readback");
    }
    const auto parsed = ParseGlesValidatorInfo("{\"ContainerVersion\":6,\"FramesCount\":2,\"ActualDataSize\":1024}");
    Require(parsed.frames == 2 && parsed.info.at("ContainerVersion") == 6, "pinned validator JSON parse");
    Require(Rejects([&] { ParseGlesValidatorInfo("truncated Snappy stream"); }, "validator_failed"), "truncated validator output rejected");
    const auto fixtureRoot = std::filesystem::path(GFXRECON_GLES_FIXTURES);
    if (std::filesystem::is_directory(fixtureRoot)) {
        Require(std::filesystem::is_regular_file(fixtureRoot / "valid-gles.trace"), "pinned valid GLES fixture");
        Require(std::filesystem::is_regular_file(fixtureRoot / "truncated-snappy.trace"), "truncated Snappy fixture");
        Require(std::filesystem::is_regular_file(fixtureRoot / "unsupported-schema.trace"), "unsupported schema fixture");
        Require(std::filesystem::is_regular_file(fixtureRoot / "header-only.trace"), "header-only fixture");
        const auto validator = std::filesystem::path(GFXRECON_GLES_VALIDATOR);
        if (std::filesystem::is_regular_file(validator)) {
            auto run = [&](const char* fixture, const char* name) {
                ProcessRequest request{validator.u8string(), {"info", "--dump-frames", (fixtureRoot / fixture).u8string()}};
                const auto result = RunProcess(request, nullptr);
                std::ofstream(root / "validator-fixtures.log", std::ios::app) << name << " exit=" << result.exitCode << "\n" << result.output << "\n";
                if (!result.Success() || result.output.find('{') == std::string::npos) return GlesValidatorResult{};
                try { return ParseGlesValidatorInfo(result.output); } catch (...) { return GlesValidatorResult{}; }
            };
            const auto valid = run("valid-gles.trace", "generated valid GLES");
            Require(valid.frames > 0, "pinned validator accepts a nonzero-frame trace");
            Require(run("unsupported-schema.trace", "unsupported schema").frames == 0, "pinned validator rejects unsupported schema");
            Require(run("truncated-snappy.trace", "truncated").frames == 0, "pinned validator rejects truncated Snappy frames");
        }
    }

    // Versioned restore planning, owned artifacts and bounded configuration.
    Require(PlanGlesRestoreDecision("null", "test.gles", "null").at("decision") == "already_restored", "already restored");
    Require(PlanGlesRestoreDecision("null", "test.gles", "test.gles").at("decision") == "restore", "owned state restore");
    Require(PlanGlesRestoreDecision("null", "test.gles", "outside.app").at("decision") == "conflict", "external debug-app conflict");
    const auto config = GlesAgentConfig(options, "/data/data/test.gles/files/gles-job-1", sha);
    Require(config.at("schema") == "gles-agent-config/1" && config.at("frame_limit") == 30 && config.at("sha256") == sha,
        "versioned agent configuration");
    Require(config.at("hook_profile") == "full" && config.at("hook_draws") == false && config.at("live_diagnostics") == false,
        "a capture session keeps full hook coverage and no live diagnostics");
    {
        // Host-side checks of the agent's own pure modules: no device is involved.
        using namespace gfx::gles_agent::hook_profile;
        Profile full, live, none, prefix;
        live.name = "live"; none.name = "none"; prefix.name = "live"; prefix.symbolPrefixes = "glGet,glUseProgram";
        Require(Selects(full, "glDrawElements") && Selects(full, "eglSwapBuffers") && Selects(full, "glGetString"),
            "the default profile registers every generated entry point");
        Require(Selects(live, "glGetString") && Selects(live, "glUseProgram") && Selects(live, "glUniform4fv") &&
                !Selects(live, "glDrawElements") && !Selects(live, "eglSwapBuffers") && !Selects(live, "glClear"),
            "the live profile selects glGet*, glUseProgram and glUniform* only");
        Require(FirstMissing(live, Requirements(true, false)) == "eglSwapBuffers", "the bind-only live profile cannot record");
        live.draws = true;
        Require(Selects(live, "glDrawElements") && Selects(live, "glDrawElementsInstanced") &&
                Selects(live, "glMultiDrawElementsIndirectEXT") && Selects(live, "eglSwapBuffersWithDamageKHR") &&
                !Selects(live, "glDrawPixels"),
            "coverage registers draw variants and frame boundaries without unrelated entry points");
        Require(!Selects(none, "glGetString") && !Selects(none, "glUseProgram"), "the none profile selects no GL entry point");
        Require(Selects(prefix, "glGetIntegerv") && !Selects(prefix, "glUniform1f") && !Selects(prefix, "glDrawElements"),
            "a diagnostic prefix list overrides the profile selection");
        Require(FirstMissing(full, Requirements(true, false)).empty(), "full coverage satisfies a recording session");
        Require(FirstMissing(live, Requirements(true, false)) == "eglMakeCurrent", "draw coverage does not enable recording in the live profile");
        Require(FirstMissing(live, Requirements(false, false)).empty(), "the live profile satisfies live diagnostics");
        live.draws = false;
        Require(FirstMissing(live, Requirements(false, true)) == "glDrawArrays", "a missing draw entry point is named");
        Require(FirstMissing(none, Requirements(false, false)) == "glUseProgram", "the first missing entry point is reported");
        Require(Known("full") && Known("live") && Known("none") && !Known("narrow"), "unknown profile names are rejected");
    }
    {
        using namespace gfx::gles_live::rules;
        const std::string head = "{\"schema\":\"gles-live-diagnostics/1\",\"protocol_version\":2,\"request_id\":\"abc-1\",\"action\":\"";
        const auto apply = Parse(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"uv\",\"identity\":\"12ffdf:17:0123456789ABCDEF\",\"varying\":\"in_TEXCOORD0\",\"scale\":4.5}]}", kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(apply.valid && apply.rules.size() == 1 && !apply.clear && apply.rules[0].hasIdentity &&
                apply.rules[0].identityProgram == 17 && apply.rules[0].identityContext == 0x12ffdf &&
                apply.rules[0].identityDigest == "0123456789abcdef" && apply.rules[0].scaleGiven && apply.rules[0].scale == 4.5,
            "a versioned apply request is parsed with its identity, varying and scale");
        const auto applyHead = head + "apply\",\"rules\":";
        const auto parseRules = [&](const std::string& array) {
            return Parse(applyHead + array + "}", kGlesLiveControlSchema, kGlesLiveProtocol);
        };
        const auto empty = parseRules("[ \t\n]");
        Require(empty.valid && empty.rules.empty() && empty.clear, "an empty rule set clears without adding a rule");
        Require(Parse(head + "apply\",\"rules\":[{\"enabled\":false,\"view\":\"tint\"}]}", kGlesLiveControlSchema, kGlesLiveProtocol).clear, "a disabled rule set clears");
        const auto multiple = parseRules(R"([{"enabled":false,"view":"solid"},{"enabled":true,"view":"tint","match":"middle"},{"enabled":true,"view":"uv","match":"brackets [ ], braces { }, quote \" and slash \\"}])");
        Require(multiple.valid && !multiple.clear && multiple.rules.size() == 3 &&
                multiple.rules[0].view == "solid" && !multiple.rules[0].enabled &&
                multiple.rules[1].view == "tint" && multiple.rules[1].match == "middle" &&
                multiple.rules[2].view == "uv" && multiple.rules[2].match == "brackets [ ], braces { }, quote \" and slash \\",
            "compact apply requests keep every rule in order, including escaped delimiters in the last rule");
        std::string atLimit = "[";
        for (size_t i = 0; i < kMaxRules; ++i) {
            if (i != 0) atLimit += ',';
            atLimit += "{\"enabled\":true,\"view\":\"solid\",\"match\":\"rule-" + std::to_string(i) + "\"}";
        }
        const auto limit = parseRules(atLimit + "]");
        Require(limit.valid && limit.rules.size() == kMaxRules && limit.rules.back().match == "rule-31", "the agent accepts exactly 32 rules");
        const auto overLimit = parseRules(atLimit + R"(,{"enabled":false,"view":"tint"}])");
        Require(!overLimit.valid && overLimit.errorCode == "invalid_rules" && overLimit.error == "a rule set is limited to 32 rules",
            "the agent rejects a 33rd rule even when disabled");
        Require(Parse(head + "clear\"}", kGlesLiveControlSchema, kGlesLiveProtocol).valid && Parse(head + "list\"}", kGlesLiveControlSchema, kGlesLiveProtocol).valid, "clear and list are accepted");
        const auto reject = [&](const std::string& json, const char* code) {
            const auto request = Parse(json, kGlesLiveControlSchema, kGlesLiveProtocol);
            Require(!request.valid && request.errorCode == code, std::string("expected ") + code + ", got " + request.errorCode);
        };
        reject("{\"schema\":\"gles-live-diagnostics/2\",\"protocol_version\":2,\"request_id\":\"x\",\"action\":\"list\"}", "unsupported_schema");
        reject("{\"schema\":\"gles-live-diagnostics/1\",\"protocol_version\":1,\"request_id\":\"x\",\"action\":\"list\"}", "unsupported_protocol_version");
        reject("{\"schema\":\"gles-live-diagnostics/1\",\"protocol_version\":2,\"action\":\"list\"}", "invalid_request");
        reject(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"rainbow\",\"match\":\"x\"}]}", "unknown_view");
        reject(head + "apply\",\"rules\":[{\"enabled\":true,\"match\":\"x\"}]}", "invalid_rules");
        reject(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"solid\"}]}", "invalid_rules");
        reject(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"solid\",\"match\":\"x\",\"source\":\"void main(){}\"}]}", "shader_source_not_supported");
        reject(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"solid\",\"match\":\"x\",\"glsl\":\"void main(){}\"}]}", "shader_source_not_supported");
        reject(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"uv\",\"match\":\"x\",\"scale\":0}]}", "invalid_rules");
        reject(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"solid\",\"identity\":\"nope\"}]}", "invalid_rules");
        reject(applyHead + R"({"view":"solid"}})", "invalid_rules");
        reject(applyHead + R"([{"view":"solid"},null]})", "invalid_rules");
        reject(applyHead + R"([{"view":"solid"},]})", "invalid_rules");
        reject(applyHead + R"([{"view":"solid"},,{"view":"tint"}]})", "invalid_rules");
        reject(applyHead + R"([{"view":"solid"} {"view":"tint"}]})", "invalid_rules");
        reject(applyHead + R"([{"view":"solid"},{"view":"tint"]})", "invalid_rules");
        reject(applyHead + R"([{"view":"solid"},{}]})", "invalid_rules");
        reject(applyHead + R"([{"view":"solid"},{"view":"rainbow"}]})", "unknown_view");
        uint64_t context = 0, program = 0;
        std::string digest;
        Require(ParseIdentity("4294967295:0123456789abcdef", context, program, digest) && context == 0 && program == 4294967295ULL &&
                !ParseIdentity("4294967296:0123456789abcdef", context, program, digest) &&
                !ParseIdentity("1a:0123456789abcdef", context, program, digest),
                "program IDs are decimal GLuints, including when the context is omitted");
        const auto quoted = Parse(head + "apply\",\"rules\":[{\"enabled\":true,\"view\":\"solid\",\"match\":\"\\\"source\\\"\"}]}", kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(quoted.valid && quoted.rules.size() == 1 && quoted.rules[0].match == "\"source\"", "a key name inside a string value is not a field");
        const auto inspect = Parse(head + R"(inspect","identity":"12ffdf:17:0123456789abcdef"})", kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(inspect.valid && inspect.programTarget.identityContext == 0x12ffdf && inspect.programTarget.identityProgram == 17,
                "inspect requires and parses the full live program identity");
        reject(head + R"(inspect","identity":"17:0123456789abcdef"})", "invalid_request");
        const auto tint = parseRules(R"([{"enabled":true,"view":"tint","all":true,"color":"#Ff9900","strength":0}])");
        Require(tint.valid && tint.rules[0].color == 0xff9900 && tint.rules[0].strength == 0 &&
                FormatColor(tint.rules[0].color) == "#ff9900", "numeric tint values are normalized");
        reject(applyHead + R"([{"view":"tint","all":true,"strength":"0.5"}]})", "invalid_rules");
        reject(applyHead + R"json([{"view":"solid","all":true,"color":"vec3(1)"}]})json", "invalid_rules");
        reject(applyHead + R"([{"view":"solid","all":true,"fragment_source":"void main(){}"}]})", "shader_source_not_supported");
        reject(applyHead + R"([{"view":"custom","all":true,"fragment_source":"void main(){}"}]})", "invalid_rules");
    }
    {
        // Host validation of a rule-set file, before anything contacts the device.
        const auto views = GlesLiveViews();
        Require(views.size() == 5 && GlesLiveViewKnown("program_id") && GlesLiveViewKnown("uv_density") &&
                !GlesLiveViewKnown("screen_size") && !GlesLiveViewKnown("triangle_density") && !GlesLiveViewKnown("rainbow"),
                "the built-in views exclude unavailable projected-primitive measurements");
        const auto parsed = ParseGlesLiveRules("{\"schema\":\"gles-live-rules/1\",\"rules\":[{\"view\":\"solid\",\"match\":\"out_Target0\"},{\"view\":\"tint\",\"enabled\":false}]}");
        Require(parsed.size() == 2 && parsed[0].enabled && parsed[0].view == "solid" && parsed[0].match == "out_Target0" && !parsed[1].enabled,
            "a versioned rule-set file is parsed");
        Require(ParseGlesLiveRules("[{\"view\":\"uv\",\"identity\":\"17:0123456789abcdef\"}]").size() == 1, "a bare rule array is accepted");
        const auto rejects = [&](const std::string& text) { return Rejects([&] { ParseGlesLiveRules(text); }, "usage"); };
        Require(rejects("{not json"), "an unreadable rule-set file is a usage error");
        Require(rejects("{\"rules\":{}}"), "a rule set must be an array");
        Require(rejects("{\"rules\":[{\"view\":\"rainbow\",\"match\":\"x\"}]}"), "an unknown view is a usage error");
        Require(rejects("{\"rules\":[{\"view\":\"solid\"}]}"), "an enabled rule must select programs");
        Require(rejects("{\"rules\":[{\"view\":\"solid\",\"match\":\"x\",\"source\":\"void main(){}\"}]}"), "shader source text is a usage error");
        Require(rejects("{\"schema\":\"gles-live-rules/2\",\"rules\":[]}"), "an unknown rule-set schema is a usage error");
        Require(rejects("{\"schema\":2,\"rules\":[]}"), "a rule-set schema of the wrong type is a usage error");
        Require(rejects("{\"rules\":[{\"view\":\"solid\",\"identity\":\"nope\"}]}"), "a malformed identity is a usage error");
        Require(rejects("{\"rules\":[{\"view\":\"uv\",\"match\":\"x\",\"scale\":0}]}"), "an out-of-range scale is a usage error");
        const std::string blue = R"({"view":"program_id","identity":"12ffdf:17:0123456789abcdef","color_slot":1})";
        const std::string orange = R"({"view":"program_id","identity":"12ffdf:18:0123456789abcdef","color_slot":2})";
        const auto palette = ParseGlesLiveRules("[" + blue + "," + orange + "]");
        const auto paletteRequest = gfx::gles_live::rules::Parse(GlesLiveRequestJson("palette", "apply", palette).dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(paletteRequest.valid && paletteRequest.rules.size() == 2 && paletteRequest.rules[0].colorSlot == 1 && paletteRequest.rules[1].colorSlot == 2,
                "selected identities and palette slots survive the full host-agent round trip");
        Require(rejects("[" + blue + "," + blue + "]") &&
                rejects(R"([{"view":"program_id","all":true,"color_slot":1}])") &&
                rejects(R"([{"view":"program_id","identity":"17:0123456789abcdef","color_slot":1}])"),
                "palette attribution requires full identities and distinct slots, never all programs");
        Json batch = Json::array();
        for (size_t slot = 1; slot <= gfx::gles_live::rules::kProgramIdColors; ++slot)
            batch.push_back({{"view", "program_id"}, {"identity", "12ffdf:" + std::to_string(slot) + ":0123456789abcdef"}, {"color_slot", slot}});
        const auto wide = gfx::gles_live::rules::Parse(GlesLiveRequestJson("wide", "apply", ParseGlesLiveRules(batch.dump())).dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(wide.valid && wide.rules.size() == 32 && wide.rules.back().colorSlot == 32, "all 32 palette slots round-trip in order");
        batch.back()["color_slot"] = 33;
        Require(rejects(batch.dump()) && rejects(R"([{"view":"uv","all":true,"color":"#ff0000"}])") &&
                rejects(R"([{"view":"tint","all":true,"strength":1.25}])"), "invalid palette, color and strength are rejected on the host");
        const std::string glsl = "#version 310 es\n// {, \"source\": \"example\" }\nvoid main() {}\n";
        Json custom = {{"view", "custom"}, {"identity", "12ffdf:17:0123456789abcdef"}, {"fragment_source", glsl}};
        const auto customRequest = GlesLiveRequestJson("custom", "apply", ParseGlesLiveRules(Json::array({custom}).dump()));
        const auto customRule = gfx::gles_live::rules::Parse(customRequest.dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(customRule.valid && *customRule.rules[0].fragmentSource == glsl, "GLSL escapes and property names survive a custom stage round trip");
        custom["inherit_inputs"] = true;
        const auto inherited = GlesLiveRequestJson("inherit", "apply", ParseGlesLiveRules(Json::array({custom}).dump()));
        const auto inheritance = gfx::gles_live::rules::Parse(inherited.dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(inheritance.valid && inheritance.rules[0].inheritInputs, "Fragment input inheritance round-trips");
        Json invalid = inherited;
        invalid["rules"][0]["inherit_inputs"] = "true";
        Require(rejects(invalid["rules"].dump()) &&
                !gfx::gles_live::rules::Parse(invalid.dump(), kGlesLiveControlSchema, kGlesLiveProtocol).valid,
                "Both peers reject a string used as the inheritance flag");
        invalid = inherited;
        invalid["rules"][0].erase("fragment_source");
        invalid["rules"][0]["vertex_source"] = glsl;
        Require(rejects(invalid["rules"].dump()) &&
                !gfx::gles_live::rules::Parse(invalid.dump(), kGlesLiveControlSchema, kGlesLiveProtocol).valid,
                "Both peers reject inheritance on a vertex override");
        const auto uvRules = ParseGlesLiveRules(R"([{"view":"uv_density","all":true},{"view":"uv_density","all":true,"scale":128}])");
        const auto checker = GlesLiveRequestJson("checker", "apply", uvRules);
        const auto checkerRequest = gfx::gles_live::rules::Parse(checker.dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        const auto scoped = ParseGlesLiveRules(R"([{"view":"uv_density","all":true,"draw_fbo":0},{"view":"uv_density","all":true,"draw_fbo":52}])");
        auto scopeRequest = GlesLiveRequestJson("draw-framebuffer", "apply", scoped);
        const auto scopeRules = gfx::gles_live::rules::Parse(scopeRequest.dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(scopeRules.valid && scopeRules.rules[0].drawFbo == 0 && scopeRules.rules[1].drawFbo == 52,
                "Default framebuffer zero and nonzero draw scope survive the wire round trip");
        for (const Json& invalidFbo : {Json(-1), Json(4294967296ull), Json("52"), Json(2.5), Json()}) {
            scopeRequest["rules"][0]["draw_fbo"] = invalidFbo;
            Require(rejects(scopeRequest["rules"].dump()) &&
                    !gfx::gles_live::rules::Parse(scopeRequest.dump(), kGlesLiveControlSchema, kGlesLiveProtocol).valid,
                    "Both peers reject an invalid framebuffer selector");
        }
        auto inventory = GlesLiveRequestJson("inventory", "list", {});
        inventory["inventory_drawn"] = true;
        inventory["inventory_unlisted"] = true;
        inventory["inventory_frames"] = 60;
        inventory["inventory_limit"] = 128;
        const auto query = gfx::gles_live::rules::Parse(inventory.dump(), kGlesLiveControlSchema, kGlesLiveProtocol);
        Require(query.valid && query.inventoryDrawn && query.inventoryUnlisted &&
                query.inventoryFrames == 60 && query.inventoryLimit == 128, "Inventory filters survive the wire round trip");
        inventory["inventory_cursor"] = "previous.128";
        Require(!gfx::gles_live::rules::Parse(inventory.dump(), kGlesLiveControlSchema, kGlesLiveProtocol).valid,
                "A page cursor cannot be combined with a new sample");
        Require(checkerRequest.valid && checkerRequest.rules[0].autoScale && !checkerRequest.rules[1].autoScale &&
                checkerRequest.rules[1].scale == 128, "Only a checker rule without an explicit scale requests adaptation");
        using gfx::gles_live::shader_interface::Parse;
        const auto outputs = Parse(R"(#version 320 es
            /* out vec4 ignored; */ layout(location = 2) centroid out highp vec2 tex[3];
            flat out int instance_id; out vec2 a, b[4];
            void fn(out vec3 arg) { arg = vec3(0); }
            #if FEATURE
            out vec4 color;
            #endif
        )", "out");
        Require(outputs.varyings.size() == 5 && outputs.varyings[0].location == 2 &&
                outputs.varyings[0].arraySize == 3 && outputs.varyings[0].centroid &&
                outputs.varyings[1].interpolation == "flat" && outputs.varyings[3].arraySize == 4 &&
                outputs.varyings[4].conditional, "Retained varying declarations report types and qualifiers without guessing locations");
        custom["vertex_source"] = glsl;
        Require(rejects(Json::array({custom}).dump()), "a custom rule may replace exactly one stage");
        const auto request = GlesLiveRequestJson("r1", "apply", parsed);
        Require(request.at("schema") == kGlesLiveControlSchema && request.at("protocol_version") == kGlesLiveProtocol &&
                request.at("request_id") == "r1" && request.at("action") == "apply" && request.at("rules").size() == 2,
            "the host builds a versioned request without shader text");
        Require(GlesLiveAgentProtocol(Json{{"live_shader_diagnostics_protocol", 1}}) == 1 &&
                GlesLiveAgentProtocol(Json::object()) == 0 && GlesLiveAgentProtocol(Json()) == 0,
            "an agent without the protocol is reported as not supporting live diagnostics");
    }
    const auto capability = GlesCapabilities({}, {}, false);
    Require(capability.at("enabled") == false && capability.at("backend") == "apitrace" && capability.at("api") == "gles",
        "capability gate stays disabled until acceptance");
    Require(capability.at("conditional_operations").contains("draw_diagnostics") && capability.at("conditional_operations").contains("draw_replay"), "advanced readback unsupported; draw replay requires complete history");

    // A failed job leaves a journal and preserves prior completed artifacts.
    const auto directory = root / "gles-contract"; std::filesystem::create_directories(directory);
    const auto prior = directory / "job-previous" / "prior.trace"; std::filesystem::create_directories(prior.parent_path());
    std::ofstream(prior) << "previous validated artifact";
    const auto journalPath = directory / "job-new" / "device-journal.json"; std::filesystem::create_directories(journalPath.parent_path());
    AtomicJson(journalPath, {{"schema", kGlesJournalSchema}, {"serial", "phone-a"}, {"package", "test.gles"},
        {"job_id", "job-new"}, {"previous_debug_app", "null"}, {"owned_paths", Json::array()},
        {"forward_port", 0}, {"restored", false}, {"cleanup_state", "created"}});
    Require(std::filesystem::is_regular_file(prior), "prior completed artifact preserved");
    std::ifstream journalInput(journalPath); const auto journal = Json::parse(journalInput);
    Require(journal.at("schema") == kGlesJournalSchema, "versioned recovery journal");
    // GLES selectors must preserve native apitrace call IDs (not synthetic block IDs),
    // distinguish non-drawing glMultiDrawBuffersEXT, and refuse screenshot-backed replay.
    const auto selectionFile = root / "gles-replay-selection.jsonl";
    {
        std::ofstream out(selectionFile);
        out << Json{{"header", {{"api", "gles"}}}}.dump() << '\n';
        auto call = [&](uint64_t block, uint64_t native, const char* name, Json args, Json result = nullptr) {
            out << Json{{"index", block}, {"function", {{"name", name}, {"call_no", native}, {"args", args}, {"return", result}}}}.dump() << '\n';
        };
        call(1, 0, "eglCreateContext", Json::object(), "0x1234");
        call(2, 1, "eglMakeCurrent", Json::object(), true);
        call(10, 9, "glUseProgram", {{"program", 40}});
        call(11, 10, "glMultiDrawBuffersEXT", Json::object());
        call(20, 19, "glDrawElements", Json::object());
        call(21, 20, "eglSwapBuffers", Json::object(), true);
        call(40, 39, "glDrawArrays", Json::object());
        call(41, 40, "eglSwapBuffers", Json::object(), true);
    }
    const auto selections = ReadCapture(selectionFile);
    Require(selections->executions.size() == 2, "glMultiDrawBuffersEXT is not a draw");
    Require(selections->pipelines.at(40).empty(), "unknown program stages are not fabricated");
    Require(SelectGlesReplay(*selections, 1).call == 20, "frame uses its native swap call number");
    const auto selectedDraw = SelectGlesReplay(*selections, 1, 1);
    Require(selectedDraw.draw && selectedDraw.call == 39 && selectedDraw.frame == 2, "draw selects exact native call in its own frame");
    auto incomplete = *selections;
    incomplete.events.erase(incomplete.events.begin(), incomplete.events.begin() + 2);
    Require(Rejects([&] { ReplayGlesTrace(incomplete, {39, 2, true}, {}, root / "gles-replay-cache"); }, "missing_initial_state"),
            "a mid-session slice cannot replay from a screenshot or an arbitrary current context");
    // Warmup calls remain replay payload, but capture-relative frames and draw
    // execution indices refer only to the requested window, with native ID gaps.
    const auto historyFile = root / "gles-history-selection.jsonl";
    {
        std::ifstream in(selectionFile); std::ofstream out(historyFile); std::string line; std::getline(in,line);
        out << Json{{"header",{{"api","gles"},{"replay",{{"warmup_frames",1},{"window_frames",1}}}}}}.dump() << '\n';
        out << in.rdbuf();
    }
    const auto history=ReadCapture(historyFile);
    Require(history->frames==1 && history->events.front().frame==0 && history->executions.size()==1,"warmup frames excluded from requested executions");
    Require(SelectGlesReplay(*history,1).call==40 && SelectGlesReplay(*history,1,0).call==39,"window selections preserve non-contiguous native IDs");
    const auto countsFile = root / "gles-draw-counts.jsonl";
    {
        std::ofstream out(countsFile);
        out << Json{{"header", {{"api", "gles"}}}}.dump() << '\n';
        uint64_t block = 0;
        const auto call = [&](const char* name, Json args) {
            out << Json{{"index", ++block}, {"function", {{"name", name}, {"args", args}, {"call_no", block}}}}.dump() << '\n';
        };
        call("glDrawElementsInstanced", {{"mode", "GL_TRIANGLES"}, {"count", 7}, {"instancecount", 3}});
        call("glDrawArrays", {{"mode", "0x0005"}, {"count", 7}});
        call("glMultiDrawElementsEXT", {{"mode", 4}, {"count", "{5, 5}"}, {"drawcount", 2}});
        call("glMultiDrawArraysEXT", {{"mode", "GL_TRIANGLE_FAN"}, {"count", "&5"}, {"drawcount", 1}});
        call("glDrawElements", {{"mode", "GL_LINES"}, {"count", 6}});
        call("glDrawElementsIndirect", {{"mode", "GL_TRIANGLES"}, {"indirect", "0x0"}});
        call("glDrawArrays", {{"mode", "GL_TRIANGLES"}, {"count", -3}});
    }
    const auto frameCounts = ReadCapture(countsFile);
    const auto& draws = frameCounts->events;
    Require(draws[0].drawCounts && draws[0].drawCounts->indexed && draws[0].drawCounts->elements == 7 &&
            draws[0].drawCounts->instances == 3 && draws[0].drawCounts->triangles == 6,
            "GLES indexed draw counts include instances and only complete triangles");
    Require(draws[1].drawCounts && draws[1].drawCounts->triangles == 5, "GLES triangle strip counts");
    Require(draws[2].drawCounts && draws[2].drawCounts->elements == 10 && draws[2].drawCounts->triangles == 2,
            "GLES multi-draw counts round each subdraw independently");
    Require(draws[3].drawCounts && draws[3].drawCounts->triangles == 3, "GLES single-record multi-draw fan count");
    Require(draws[4].drawCounts && !draws[4].drawCounts->triangles && draws[4].drawCounts->elements == 6,
            "GLES line draws expose element counts");
    Require(!draws[5].drawCounts && !draws[6].drawCounts, "Unknown and invalid draw counts remain unavailable");
    const auto countsIndex = root / "gles-draw-counts.bin";
    WriteCaptureIndex(*frameCounts, countsIndex);
    const auto cachedCounts = ReadCaptureIndex(countsFile, countsIndex);
    const auto& cachedDraw = cachedCounts->events[0].drawCounts;
    Require(cachedDraw && cachedDraw->elements == 7 && cachedDraw->triangles == 6,
            "GLES draw counts load from an existing binary index");
    for (const char* swap : {"CGLFlushDrawable", "wglSwapBuffers"}) {
        const auto desktopFile = root / (std::string(swap) + ".jsonl");
        {
            std::ofstream out(desktopFile);
            out << Json{{"header", {{"api", "opengl"}, {"backend", "apitrace"}}}}.dump() << '\n';
            uint64_t block = 0;
            auto call = [&](const char* name, Json arguments = Json::object()) {
                ++block;
                out << Json{{"index", block}, {"function", {{"name", name}, {"args", arguments}, {"call_no", block * 3}}}}.dump() << '\n';
            };
            call("glDrawArrays", {{"mode", "GL_TRIANGLES"}, {"count", 6}});
            call(swap);
            call("glDrawElements", {{"mode", "GL_TRIANGLES"}, {"count", 9}});
            call(swap);
            call("glDeleteProgram");
        }
        const auto desktop = ReadCapture(desktopFile);
        Require(desktop->IsDesktopGl() && !desktop->android && desktop->frames == 2 &&
                desktop->events.back().frame == 2 && desktop->executions.size() == 2,
                "Desktop OpenGL swaps and teardown map to completed frames");
        Require(SelectGlesReplay(*desktop, 2).call == 12 && SelectGlesReplay(*desktop, 1, 1).call == 9,
                "Desktop OpenGL frame and draw use native call IDs");
        Require(desktop->events[2].drawCounts && desktop->events[2].drawCounts->triangles == 3,
                "Desktop OpenGL uses native draw counts");
    }
    const auto contextsFile=root/"gles-context-bindings.jsonl";
    {
        std::ofstream out(contextsFile);out<<Json{{"header",{{"api","gles"}}}}.dump()<<'\n';uint64_t block=0;
        auto call=[&](uint64_t thread,const char* name,Json args,Json result=nullptr){out<<Json{{"index",++block},{"function",{{"name",name},{"thread",thread},{"args",args},{"return",result},{"call_no",block*3}}}}.dump()<<'\n';};
        call(1,"eglMakeCurrent",{{"ctx","0x123456789abcdef0"}},true);
        call(1,"glBindFramebuffer",{{"target","GL_FRAMEBUFFER"},{"framebuffer",11}});call(1,"glUseProgram",{{"program",41}});
        call(2,"eglMakeCurrent",{{"ctx","0x2222"}},true);
        call(2,"glBindFramebuffer",{{"target","GL_FRAMEBUFFER"},{"framebuffer",22}});call(2,"glUseProgram",{{"program",42}});
        call(1,"glDrawArrays",Json::object());call(2,"glDrawArrays",Json::object());
        call(1,"glBindFramebuffer",{{"target","GL_READ_FRAMEBUFFER"},{"framebuffer",99}});call(1,"glDrawArrays",Json::object());
        call(1,"eglMakeCurrent",{{"ctx","0x2222"}},true);call(1,"glDrawArrays",Json::object());
        call(1,"eglMakeCurrent",{{"ctx","0x123456789abcdef0"}},true);call(1,"glDrawArrays",Json::object());
        call(1,"eglSwapBuffers",Json::object(),true);
    }
    const auto contexts=ReadCapture(contextsFile);
    const std::vector<uint64_t> expectedFbos{11,22,11,22,11},expectedPrograms{41,42,41,42,41};
    Require(contexts->executions.size()==5,"all context draws indexed");
    for(size_t i=0;i<5;++i){const auto& event=contexts->events.at(contexts->executions[i].event);Require(event.commandBuffer==expectedFbos[i]&&event.pipeline==expectedPrograms[i],"draw bindings follow EGL context, not last global bind or read FBO");}
    std::cout << "GLES finite-capture contract checks passed\n";
}
} // namespace gfx::tests
