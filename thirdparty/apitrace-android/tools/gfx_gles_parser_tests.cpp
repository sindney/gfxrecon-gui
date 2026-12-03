// Pure native contracts for the optimized trace model; no GL/device lifecycle.
#include "trace_model.hpp"
#include "trace_writer.hpp"
#include "trace_format.hpp"
#include "gfx_float_array.hpp"
#include "gfx_gles_state.hpp"
#include "gfx_gles_checkpoint_audit.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unistd.h>
namespace gfxgles { nlohmann::json compilerPlan(const char* file); }
void require(bool value,const char* text){if(!value){fprintf(stderr,"parser contract failed: %s\n",text);std::exit(1);}}
namespace {
trace::Array* array(std::initializer_list<trace::Value*> values);
trace::String* str(const char* value);
void compilerContracts(){
    using trace::UInt;using trace::SInt;using trace::Pointer;using trace::Bool;
    char path[]="gles-compiler-contract-XXXXXX";const auto fd=mkstemp(path);require(fd>=0,"create owned compiler contract file");close(fd);
    struct Remove{const char* path;~Remove(){unlink(path);}} remove{path};trace::Writer writer;require(writer.open(path,TRACE_VERSION,{}),"open compiler contract writer");
    std::map<std::string,trace::FunctionSig> signatures;unsigned next=0,number=0;static const char* argumentNames[]{"a","b","c","d","e","f","g","h"};
    auto emit=[&](const char* name,unsigned thread,std::initializer_list<trace::Value*> args,trace::Value* result=nullptr){
        auto& signature=signatures[name];if(!signature.name){signature.id=next++;signature.name=name;signature.num_args=unsigned(args.size());signature.arg_names=argumentNames;}
        trace::Call call(&signature,0,thread);call.no=number++;size_t i=0;for(auto* value:args)call.args[i++].value=value;call.ret=result;writer.writeCall(&call);
    };
    auto context=[&](unsigned thread,uint64_t id,uint64_t share){emit("eglCreateContext",thread,{new Pointer(1),new Pointer(2),new Pointer(share),array({new UInt(0x3098),new UInt(3),new UInt(0x30fb),new UInt(2),new UInt(0x3038)})},new Pointer(id));emit("eglMakeCurrent",thread,{new Pointer(1),new Pointer(3),new Pointer(3),new Pointer(id)},new Bool(true));};
    context(1,100,0);emit("glCreateShader",1,{new UInt(0x8b31)},new UInt(1));emit("glShaderSource",1,{new UInt(1),new UInt(2),array({str("abcEXTRA"),str("tail")}),array({new SInt(3),new SInt(-1)})});emit("glCompileShader",1,{new UInt(1)});
    emit("glShaderSource",1,{new UInt(1),new UInt(1),array({str("later uncompiled text")}),new trace::Null});
    auto program=[&](unsigned thread,unsigned name){emit("glCreateProgram",thread,{},new UInt(name));emit("glAttachShader",thread,{new UInt(name),new UInt(1)});emit("glLinkProgram",thread,{new UInt(name)});};
    program(1,5);emit("glBindAttribLocation",1,{new UInt(5),new UInt(2),str("position")});emit("glTransformFeedbackVaryings",1,{new UInt(5),new UInt(1),array({str("out_position")}),new UInt(0x8c8d)});emit("glProgramParameteri",1,{new UInt(5),new UInt(0x8258),new UInt(1)});emit("glLinkProgram",1,{new UInt(5)});
    context(2,200,100);program(2,6);context(3,300,0);emit("glCreateShader",3,{new UInt(0x8b31)},new UInt(1));emit("glShaderSource",3,{new UInt(1),new UInt(1),array({str("isolated")}),new trace::Null});emit("glCompileShader",3,{new UInt(1)});program(3,7);
    emit("glDeleteShader",3,{new UInt(1)});emit("glCreateShader",3,{new UInt(0x8b31)},new UInt(1));emit("glShaderSource",3,{new UInt(1),new UInt(1),array({str("reused name")}),new trace::Null});emit("glCompileShader",3,{new UInt(1)});emit("glLinkProgram",3,{new UInt(7)});program(3,8);
    emit("glProgramParameteri",3,{new UInt(8),new UInt(0xdead),new UInt(1)});emit("glLinkProgram",3,{new UInt(8)});writer.close();
    const auto plan=gfxgles::compilerPlan(path);require(plan.at("jobs").size()==4&&plan.at("links").size()==7,"link settings distinguish jobs while identical shared-context inputs deduplicate");
    require(plan.at("shaders").size()==3,"uncompiled source mutations do not replace compiled snapshots");bool exact=false,changed=false,feedback=false;
    for(const auto& code:plan.at("shaders")){exact|=code.at("source")=="abctail";changed|=code.at("source")=="later uncompiled text";}require(exact&&!changed,"explicit source lengths and last compiled source are preserved");
    for(const auto& job:plan.at("jobs"))feedback|=job.at("separable")==true&&job.at("feedback_mode")==0x8c8d&&job.at("attributes").at("position")==2;require(feedback,"separable, feedback mode/varyings and attribute bindings survive planning");
    require(plan.at("unsupported_links")==1,"unrepresented link parameters keep the source fallback");
}
trace::Array* array(std::initializer_list<trace::Value*> values){auto* result=new trace::Array(values.size());size_t i=0;for(auto* value:values)result->values[i++]=value;return result;}
trace::String* str(const char* value){const auto size=strlen(value)+1;auto* text=new char[size];memcpy(text,value,size);return new trace::String(text);}
trace::Blob* blob(unsigned char first){auto* result=new trace::Blob(4);for(int i=0;i<4;++i)result->buf[i]=char(first+i);return result;}
void record(const char* name,unsigned thread,std::initializer_list<trace::Value*> args,trace::Value* result=nullptr){
    static std::map<std::string,trace::FunctionSig> signatures;static unsigned next=100,number=0;
    auto& signature=signatures[name];if(!signature.name){signature.id=next++;signature.name=name;signature.num_args=unsigned(args.size());signature.arg_names=nullptr;}
    trace::Call call(&signature,0,thread);call.no=++number;size_t i=0;for(auto* value:args)call.args[i++].value=value;call.ret=result;gfxgles::observe(call);
}
void programs(){
    using trace::UInt;using trace::SInt;using trace::Pointer;using trace::Bool;using trace::String;
    setenv("GFX_GLES_OUTPUT","unit-contract-no-files",1);
    const uint64_t context=0xfedcba9876543000ull;
    record("eglCreateContext",9,{new Pointer(1),new Pointer(2),new Pointer(0),new Pointer(0)},new Pointer(context));
    record("eglMakeCurrent",9,{new Pointer(1),new Pointer(3),new Pointer(3),new Pointer(context)},new Bool(true));
    record("glCreateShader",9,{new UInt(0x8b31)},new UInt(1));
    record("glShaderSource",9,{new UInt(1),new UInt(2),array({str("abcIGNORED"),str("tail")}),array({new SInt(3),new SInt(-1)})});
    record("glCreateProgram",9,{},new UInt(5));record("glAttachShader",9,{new UInt(5),new UInt(1)});record("glLinkProgram",9,{new UInt(5)});record("glUseProgram",9,{new UInt(5)});
    auto info=gfxgles::recordedProgram(9);require(info.at("trace_context")=="0xfedcba9876543000","original EGL handles retain 64-bit precision");
    require(info.at("stages").at(0).at("source")=="abctail","GLSL source arrays respect explicit lengths");
    record("glShaderSource",9,{new UInt(1),new UInt(1),array({str("changed")}),new trace::Null});
    record("glDetachShader",9,{new UInt(5),new UInt(1)});
    require(gfxgles::recordedProgram(9).at("stages").at(0).at("source")=="abctail","linked sources survive source mutation and detachment");
    record("glGetProgramBinary",9,{new UInt(5),new UInt(4),array({new UInt(4)}),array({new UInt(0x8740)}),blob(1)});
    record("glCreateProgram",9,{},new UInt(7));record("glProgramBinary",9,{new UInt(7),new UInt(0x8740),blob(1),new UInt(4)});record("glUseProgram",9,{new UInt(7)});
    require(gfxgles::recordedProgram(9).at("stages").at(0).at("source")=="abctail","only a matching recorded binary restores genuine source provenance");
    record("glProgramBinary",9,{new UInt(7),new UInt(0x8741),blob(1),new UInt(4)});
    require(gfxgles::recordedProgram(9).at("stages").empty(),"binary format is part of the source association identity");
    record("glProgramBinary",9,{new UInt(7),new UInt(0x8740),blob(1),new UInt(4)});
    record("eglCreateContext",10,{new Pointer(1),new Pointer(2),new Pointer(context),new Pointer(0)},new Pointer(0x1234));
    record("eglMakeCurrent",10,{new Pointer(1),new Pointer(3),new Pointer(3),new Pointer(0x1234)},new Bool(true));record("glUseProgram",10,{new UInt(7)});
    require(gfxgles::recordedProgram(10).at("share_group")==gfxgles::recordedProgram(9).at("share_group"),"shared context shader provenance");
    record("eglCreateContext",11,{new Pointer(1),new Pointer(2),new Pointer(0),new Pointer(0)},new Pointer(0x5678));
    record("eglMakeCurrent",11,{new Pointer(1),new Pointer(3),new Pointer(3),new Pointer(0x5678)},new Bool(true));record("glCreateProgram",11,{},new UInt(7));
    record("glProgramBinary",11,{new UInt(7),new UInt(0x8740),blob(1),new UInt(4)});record("glUseProgram",11,{new UInt(7)});
    require(gfxgles::recordedProgram(11).at("stages").empty(),"unrelated share groups cannot borrow source associations");
    record("glCreateProgram",9,{},new UInt(7));require(gfxgles::recordedProgram(9).at("stages").empty(),"reused program names start a new generation");
    record("glCreateShaderProgramv",9,{new UInt(0x8b31),new UInt(1),array({str("vertex source")})},new UInt(17));
    record("glCreateShaderProgramv",9,{new UInt(0x8b30),new UInt(1),array({str("fragment source")})},new UInt(18));
    record("glGenProgramPipelines",9,{new UInt(1),array({new UInt(5)})});record("glBindProgramPipeline",9,{new UInt(5)});
    record("glUseProgramStages",9,{new UInt(5),new UInt(1),new UInt(17)});record("glUseProgramStages",9,{new UInt(5),new UInt(2),new UInt(18)});record("glUseProgram",9,{new UInt(0)});
    auto pipeline=gfxgles::recordedPipeline(9);require(pipeline.at("stages").at("vertex").at("stages").at(0).at("source")=="vertex source","separate vertex executable retains its own source provenance");
    require(pipeline.at("stages").at("fragment").at("trace_program")==18,"separate fragment program identity");
    record("glBindProgramPipeline",10,{new UInt(5)});require(gfxgles::recordedPipeline(10).at("stages").empty(),"program pipeline objects are context-local even when programs share objects");
    record("glUseProgramStages",9,{new UInt(5),new UInt(1),new UInt(0)});require(!gfxgles::recordedPipeline(9).at("stages").contains("vertex"),"partial pipeline stage clear does not retain stale source");
    record("glDeleteProgramPipelines",9,{new UInt(1),array({new UInt(5)})});record("glGenProgramPipelines",9,{new UInt(1),array({new UInt(5)})});record("glBindProgramPipeline",9,{new UInt(5)});
    require(gfxgles::recordedPipeline(9).at("stages").empty(),"reused context-local pipeline names do not inherit old assignments");
}
}
int main(){
    gfxgles::CheckpointAudit audit;audit.observe("eglMakeCurrent",10,2);audit.observe("glDispatchCompute",11,2);audit.observe("glDispatchCompute",12,2);
    const auto boundary=audit.before(13,2);require(boundary.at("restorable")==false&&boundary.at("fallback")=="full_history","an inventory must never claim restorable state");
    require(boundary.at("prefix_calls")==3&&boundary.at("last_observed_call")==12&&boundary.at("boundary").at("before_call")==13,"checkpoint boundary excludes the selected call");
    require(boundary.at("functions").at("glDispatchCompute").at("calls")==2,"GPU-writing history remains in the audit");
    for(const auto& entry:boundary.at("coverage"))require(entry.at("complete")==false,"unserialized state is explicitly incomplete");
    require(!audit.before(12,2).at("inventory_complete").get<bool>(),"an audit cannot include or pass its pre-call boundary");
    gfxgles::CheckpointAudit bounded;for(unsigned i=0;i<2100;++i)bounded.observe(("extension"+std::to_string(i)).c_str(),i,0);
    require(!bounded.before(2101,0).at("inventory_complete").get<bool>()&&bounded.before(2101,0).at("unlisted_calls")==52,"inventory bounds must not silently imply complete coverage");
    setenv("GFX_GLES_VALUE_POOL","1",1);
    const trace::FunctionSig signature{1,"unit",4,nullptr};
    for(unsigned round=0;round<10000;++round){
        trace::Call call(&signature,0,0);
        call.args[0].value=new trace::UInt(0xfedcba9876543210ull);
        call.args[1].value=new trace::Float(1.25f);
        call.args[2].value=new trace::Pointer(0x123456789abcdef0ull);
        call.args[3].value=new trace::SInt(-123456789ll);
        call.args.resize(40);
        require(call.arg(0).toUInt()==0xfedcba9876543210ull,"uint64 precision after argument relocation");
        require(call.arg(1).toFloat()==1.25f,"float value after argument relocation");
        require(call.arg(2).toUIntPtr()==0x123456789abcdef0ull,"pointer precision after argument relocation");
        require(call.arg(3).toSInt()==-123456789ll,"signed value after argument relocation");
        delete call.args[1].value;call.args[1].value=new trace::Bool(true);require(call.arg(1).toBool(),"replacing a pooled value");
        auto* array=new trace::GfxFloatArray(8);for(size_t i=0;i<8;++i)array->scalars[i].value=float(i)*0.5f;
        array->values[3]=new trace::UInt(777); // Mixed arrays must retain ordinary nodes.
        require((*array)[2].toFloat()==1.0f&&(*array)[3].toUInt()==777,"mixed packed float array");
        call.args[7].value=array;
    }
    programs();compilerContracts();puts("Optimized GLES parser, shader provenance and program planning contracts passed");return 0;
}
