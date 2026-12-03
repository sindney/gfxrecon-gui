// Owned finite replay instrumentation and selected-call inspection.
#include "gfx_gles_replay.hpp"
#include "gfx_gles_compiler.hpp"
#include "gfx_gles_session.hpp"
#include "trace_parser.hpp"
#include "gfx_gles_state.hpp"
#include "gfx_gles_clone.hpp"
#include "gfx_gles_checkpoint_audit.hpp"
#include "gfx_gles_checkpoint.hpp"
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>

namespace gfxgles {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
uint64_t now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
struct Stats { uint64_t calls=0,ns=0,maxNs=0; };
struct Profile {
    const char* file=std::getenv("GFX_GLES_PROFILE");
    uint64_t start=now(),parseNs=0,parseCalls=0,callbacksNs=0,windowAt=0,windowCall=0,selectedCall=0;
    std::map<std::string,Stats> functions;
    Profile() { if(const auto* value=std::getenv("GFX_GLES_WINDOW_CALL"))windowCall=std::strtoull(value,nullptr,10); }
};
Profile& profile() { static Profile value; return value; }
struct RequestConfig {
    const char* directory=std::getenv("GFX_GLES_OUTPUT");
    uint64_t selection=std::getenv("GFX_GLES_SELECT_CALL")?std::strtoull(std::getenv("GFX_GLES_SELECT_CALL"),nullptr,10):UINT64_MAX;
    bool resources=!std::getenv("GFX_GLES_RESOURCES")||std::string(std::getenv("GFX_GLES_RESOURCES"))!="0";
};
RequestConfig& requestConfig(){static RequestConfig value;return value;}
CheckpointAudit& checkpointAudit(){static CheckpointAudit value;return value;}
bool auditEnabled(){static const bool enabled=std::getenv("GFX_GLES_CHECKPOINT_AUDIT")!=nullptr;return enabled;}
}
bool checkpointWindowInput(const trace::AbstractParser& parser) {
    if (!parser.getProperties().count("gfxrecon.checkpoint_component")) return false;
    std::fprintf(stderr, "missing_initial_state: Checkpoint window component requires reconstructed initial state\n");
    return true;
}

trace::Call* parse(trace::AbstractParser* parser) {
    checkpointParser(parser);
    sessionParser(parser);
    auto& p=profile(); if(!p.file){auto* call=parser->parse_call();sessionHandoff(call);return call;}
    const auto start=now();auto* call=parser->parse_call();p.parseNs+=now()-start;++p.parseCalls;sessionHandoff(call);return call;
}
uint64_t beginCall(trace::Call& call) {
    checkpointBoundary(call);
    sessionBoundary(call);
    if(auditEnabled()){
        static const auto boundary=[](){const char* value=std::getenv("GFX_GLES_CHECKPOINT_BEFORE");char* end=nullptr;
            if(!value||!*value||*value=='-'){fprintf(stderr,"checkpoint_audit_failed: Missing pre-call boundary\n");std::exit(2);}
            const auto number=std::strtoull(value,&end,10);if(!end||*end){fprintf(stderr,"checkpoint_audit_failed: Invalid pre-call boundary\n");std::exit(2);}return number;}();
        if(call.no==boundary){
            const auto path=std::string(std::getenv("GFX_GLES_CHECKPOINT_AUDIT"));
            const auto temporary=path+".partial";auto audit=checkpointAudit().before(call.no,call.thread_id);
            audit["selected_context_provenance"]=recordedProgram(call.thread_id);
            std::ofstream out(temporary);out<<audit.dump(2);out.close();
            if(!out||std::rename(temporary.c_str(),path.c_str())){fprintf(stderr,"checkpoint_audit_failed: Could not publish boundary inventory\n");std::exit(2);}
        }
    }
    static const bool emulation=std::getenv("GFX_GLES_EMULATE_MULTI_DRAW")!=nullptr;
    const bool emulatedCall=emulation&&(call.flags&trace::CALL_FLAG_RENDER)&&std::string(call.name()).find("MultiDraw")!=std::string::npos;
    if(emulatedCall){if(!multiDrawEmulationProc(call.name())){fprintf(stderr,"multi_draw_emulation_failed: unsupported multi-draw variant %s\n",call.name());std::exit(2);}configureMultiDrawEmulation(call.thread_id);}
    const auto& request=requestConfig();const auto directory=request.directory;const auto selection=request.selection;const auto resources=request.resources;
    if(directory&&resources&&call.no==selection){
        const bool imageOnly=std::getenv("GFX_GLES_IMAGE_VIEW")!=nullptr;
        auto state=pipelineState(call);
        state["program_binaries"]=recordedProgramBinaries();
        if(!prepareSubdraw(call,state)){fprintf(stderr,"subdraw_failed: %s\n",state["subdraws"].value("unavailable",std::string("Invalid subdraw selection")).c_str());std::exit(2);}
        applyShaderOverride(state);
        const auto replacement=state.value("shader_override",Json::object());
        if(replacement.value("success",false)&&!replacement.value("compile_only",false)){
            // Keep captured source/target identity for Reset, and inspect the
            // executable, interfaces and inputs that will actually draw.
            auto effective=pipelineState(call);auto& program=effective["program"];
            effective["subdraws"]=state["subdraws"];if(state.contains("selected_draw"))effective["selected_draw"]=state["selected_draw"];
            program["origin"]="Source override for the selected native draw";program["binary"]=nullptr;
            for(auto& stage:program["stages"]){const auto name=stage.value("stage",std::string{});
                if(replacement.at("stages").contains(name)){stage["source"]=replacement.at("stages").at(name);stage["source_origin"]="user override";stage.erase("source_call");}}
            state["effective_program"]=program;state["textures"]=effective["textures"];
            if(!imageOnly){captureBuffers(call,effective,directory);
                for(const auto* key:{"mesh","buffers","buffer_readback_bytes"})state[key]=std::move(effective[key]);}
        }else if(!imageOnly)captureBuffers(call,state,directory);
        if(emulatedCall)configureMultiDrawEmulation(call.thread_id,state.value("effective_program",state["program"]));
        if(!imageOnly)capturePostVs(state,directory);
        if(!imageOnly)state["diagnostic_capabilities"]=diagnosticCapabilities(state);
        if(std::getenv("GFX_GLES_STAGE_PROBE"))probeBinaryVertexStage(state);
        if(!imageOnly&&!renderDiagnostic(call,state,directory)){fprintf(stderr,"diagnostic_unavailable: %s\n",state["diagnostic"].value("unavailable",std::string("No safe diagnostic path")).c_str());std::exit(2);}
        std::ofstream out(std::string(directory)+"/pipeline.json");out<<state.dump(2);out.close();
    }
    return profile().file?now():0;
}
void endCall(const trace::Call& call,uint64_t start) {
    sessionExecuted(call);
    checkpointObserve(call);
    if(auditEnabled())checkpointAudit().observe(call.name(),call.no,call.thread_id);
    observe(call);
    observeTextureAllocation(call);
    auto& p=profile();if(!start)return;
    const auto elapsed=now()-start;auto& stats=p.functions[call.name()];++stats.calls;stats.ns+=elapsed;
    if(elapsed>stats.maxNs)stats.maxNs=elapsed;p.callbacksNs+=elapsed;p.selectedCall=call.no;
    if(p.windowCall&&!p.windowAt&&call.no>=p.windowCall)p.windowAt=now()-p.start;
}
void finish() {
    checkpointFinish();
    finishCompiler();
    auto& p=profile();if(!p.file)return;
    Json report{{"schema",1},{"wall_ms",(now()-p.start)/1e6},{"parse_ms",p.parseNs/1e6},{"parse_calls",p.parseCalls},
        {"callback_ms",p.callbacksNs/1e6},{"window_reached_ms",p.windowAt/1e6},{"last_call",p.selectedCall},{"functions",Json::object()}};
    for(const auto& item:p.functions)report["functions"][item.first]={{"calls",item.second.calls},{"total_ms",item.second.ns/1e6},{"max_ms",item.second.maxNs/1e6}};
    std::ofstream out(p.file);out<<report.dump(2);out.close();
}
bool selected(const trace::Call& call) {
    const auto& request=requestConfig();const auto directory=request.directory;const auto selection=request.selection;
    if(!directory||call.no!=selection)return false;
    inspect(call,directory);if(handledCall(call))finishDiagnostic();return true;
}
void resetRequest(){finishDiagnostic();finishShaderOverride();requestConfig()=RequestConfig{};profile()=Profile{};if(const auto* output=std::getenv("GFX_GLES_OUTPUT"))compilerRequest(output);}
}
