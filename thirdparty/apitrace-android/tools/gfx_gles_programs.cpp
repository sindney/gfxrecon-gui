// Recorded shader provenance survives startup/window indexing and GL deletion.
// This observer never substitutes inferred source for an opaque program binary.
#include "gfx_gles_state.hpp"
#include "gfx_gles_compiler.hpp"
#include "trace_model.hpp"
#include "sha256.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace gfxgles {
namespace {
using Json=nlohmann::json;
std::string hex(uint64_t value){char text[24];snprintf(text,sizeof(text),"0x%llx",static_cast<unsigned long long>(value));return text;}
std::string stage(uint64_t type){switch(type){case 0x8B31:return "vertex";case 0x8B30:return "fragment";case 0x91B9:return "compute";case 0x8DD9:return "geometry";case 0x8E88:return "tessellationControl";case 0x8E87:return "tessellationEvaluation";default:return "unknown";}}
struct Source {std::string text,reason,packaged;uint64_t call=0;Json provenance;bool adapted=false;};
struct Shader {std::string stage;std::shared_ptr<Source> source;uint64_t generation=0;};
struct LinkedStage {uint64_t shader=0,generation=0;std::string stage;std::shared_ptr<Source> source;};
struct Program {uint64_t generation=0,linkCall=0;std::set<uint64_t> attached;std::vector<LinkedStage> linked;Json binary;std::string origin="recorded shader linkage";};
struct Group {std::map<uint64_t,Shader> shaders;std::map<uint64_t,Program> programs;std::map<std::string,std::vector<LinkedStage>> binaries;};
struct Context {uint64_t group=0,program=0,pipeline=0;bool known=false;std::map<uint64_t,std::map<std::string,uint64_t>> pipelines;};
std::map<uint64_t,Context> contexts;
std::map<unsigned,uint64_t> threads;
std::map<uint64_t,Group> groups;
uint64_t generation=0,nextGroup=0,retainedBytes=0;
std::map<std::string,Json> binaryInventory;bool binaryInventoryTruncated=false;
constexpr uint64_t sourceBudget=32ull*1024*1024;
uint64_t number(const trace::Value& value){return value.toUInt();}
uint64_t arg(const trace::Call& call,size_t index){return index<call.args.size()&&call.args[index].value?number(call.arg(unsigned(index))):0;}
uint64_t element(const trace::Call& call,size_t index){
    if(index>=call.args.size())return 0;
    const auto& value=call.arg(unsigned(index));const auto* array=value.toArray();
    return array&&!array->values.empty()?number(*array->values[0]):0;
}
std::shared_ptr<Source> source(const trace::Value& value,uint64_t call,int count=-1,const trace::Value* lengths=nullptr){
    auto result=std::make_shared<Source>();result->call=call;
    const auto* sizes=lengths?lengths->toArray():nullptr;
    const auto append=[&](const trace::Value& part,size_t index){
        const auto* text=part.toString();if(!text)return;size_t bytes=strlen(text);
        if(sizes&&index<sizes->values.size()){const auto explicitSize=(*sizes)[index].toSInt();if(explicitSize>=0)bytes=std::min<uint64_t>(bytes,uint64_t(explicitSize));}
        if(bytes>sourceBudget-retainedBytes-result->text.size()){result->reason="Recorded GLSL exceeds the bounded source-retention budget";return;}
        if(result->reason.empty())result->text.append(text,bytes);
    };
    if(const auto* array=value.toArray()){
        const size_t size=count<0?array->values.size():std::min<size_t>(array->values.size(),size_t(count));
        for(size_t i=0;i<size;++i)append(*array->values[i],i);
    }else append(value,0);
    if(!result->reason.empty())result->text.clear();
    if(result->text.size()>sourceBudget-retainedBytes){result->text.clear();result->reason="Recorded GLSL exceeds the bounded source-retention budget";}
    else retainedBytes+=result->text.size();
    return result;
}
Json binary(const trace::Call& call,size_t bytes,size_t format,size_t length,bool output){
    Json result{{"call",call.no},{"origin",output?"recorded glGetProgramBinary":"recorded glProgramBinary"}};
    result["format"]=hex(output?element(call,format):arg(call,format));
    const auto count=output?element(call,length):arg(call,length);result["bytes"]=count;
    const auto* blob=bytes<call.args.size()?call.arg(unsigned(bytes)).toBlob():nullptr;
    if(blob&&count&&count<=blob->size){
        gles_sha256_ctx hash;uint8_t digest[32];gles_sha256_init(&hash);gles_sha256_update(&hash,blob->buf,size_t(count));gles_sha256_final(&hash,digest);
        char text[65];for(size_t i=0;i<32;++i)snprintf(text+2*i,3,"%02x",digest[i]);result["sha256"]=text;
    }else result["content_reason"]="No complete binary blob was recorded for this call";
    return result;
}

const Json& applicationSources(){
    static const Json pack=[](){
        const auto* path=std::getenv("GFX_GLES_PROGRAM_SOURCES");if(!path)return Json::object();
        std::ifstream input(path,std::ios::binary|std::ios::ate);if(!input||input.tellg()>16*1024*1024){fprintf(stderr,"source_pack_invalid: source companion exceeds its bound\n");std::exit(2);}input.seekg(0);const auto value=Json::parse(input,nullptr,false);
        if(value.is_discarded()||value.value("schema",std::string{})!="gfx-gles-program-sources/1"||!value.contains("programs")||!value.at("programs").is_array()){fprintf(stderr,"source_pack_invalid: invalid source companion\n");std::exit(2);}return value;
    }();return pack;
}
std::vector<LinkedStage> associatedStages(const Json& binary){
    std::vector<LinkedStage> result;const auto& pack=applicationSources();if(pack.empty()||!binary.contains("sha256"))return result;
    for(const auto& program:pack.at("programs"))if(program.value("binary_sha256",std::string{})==binary.at("sha256").get<std::string>()&&hex(program.value("format",uint64_t{0}))==binary.value("format",std::string{})){
        for(const auto& shader:program.at("stages")){
            auto source=std::make_shared<Source>();source->packaged=shader.at("source").get<std::string>();
            if(source->packaged.size()>sourceBudget-retainedBytes){source->reason="Application shader source exceeds the bounded retention budget";continue;}retainedBytes+=source->packaged.size();
            source->provenance=shader;source->provenance.erase("source");source->provenance["binary_sha256"]=program.at("binary_sha256");source->provenance["format"]=program.at("format");
            for(const auto* key:{"association","program_cache_offset","program_cache_sha256","shader_database_sha256"})if(program.contains(key))source->provenance[key]=program.at(key);
            result.push_back({0,0,shader.at("stage").get<std::string>(),source});
        }break;
    }return result;
}
void adaptApplicationSource(Source& source,const std::string& stage,const Group& group){
    if(source.packaged.empty()||source.adapted)return;source.adapted=true;
    const auto endVersion=source.packaged.find('\n');if(endVersion==std::string::npos){source.reason="Application GLSL has no version line";return;}
    const auto version=source.packaged.substr(0,endVersion);std::map<std::string,std::string> selected;Json calls=Json::array();bool found=false;
    for(const auto& entry:group.shaders){const auto& shader=entry.second;if(shader.stage!=stage||!shader.source||!shader.source->provenance.is_null()||shader.source->text.empty())continue;
        const auto& text=shader.source->text;const auto line=text.find('\n');if(line==std::string::npos||text.substr(0,line)!=version)continue;
        const auto marker=text.find("// end extensions");if(marker==std::string::npos)continue;
        std::map<std::string,std::string> definitions;std::istringstream lines(text.substr(0,marker));std::string value;
        while(std::getline(lines,value))for(const auto* name:{"INTERFACE_LOCATION","INTERFACE_BLOCK","HLSLCC_DX11ClipSpace","UE_EXT_shader_framebuffer_fetch"}){
            const auto prefix=std::string("#define ")+name;if(value.rfind(prefix,0)==0&&(value.size()==prefix.size()||value[prefix.size()]==' '||value[prefix.size()]=='(')){if(!value.empty()&&value.back()=='\r')value.pop_back();definitions[name]=value;}
        }
        if(!definitions.count("HLSLCC_DX11ClipSpace")&&stage!="compute")continue;
        if(found&&selected!=definitions){source.reason="Captured runtime GLSL preprocessing differs within this share group";return;}
        selected=std::move(definitions);found=true;calls.push_back(shader.source->call);
    }
    if(!found){source.reason="Application GLSL is available, but this trace has no matching recorded device-preprocessing profile";return;}
    // Only consume definitions actually observed in this trace. Other external
    // feature switches need their own proven adaptation rather than guessed defaults.
    std::istringstream lines(source.packaged);std::string line;
    while(std::getline(lines,line))if(line.rfind("#if ",0)==0||line.rfind("#ifdef ",0)==0||line.rfind("#ifndef ",0)==0){
        const auto nameAt=line.find(' ');const auto expression=line.substr(nameAt+1);bool known=expression.rfind("GL_",0)==0;
        for(const auto& definition:selected)known|=expression==definition.first;
        if(!known){source.reason="Application GLSL uses an unverified runtime feature expression: "+expression;return;}
    }
    std::string prefix;for(const auto& definition:selected)prefix+=definition.second+"\n";
    const auto prepared=source.packaged.substr(0,endVersion+1)+prefix+source.packaged.substr(endVersion+1);
    if(prepared.size()>sourceBudget-retainedBytes){source.reason="Prepared application GLSL exceeds the source budget";return;}
    source.text=prepared;retainedBytes+=prepared.size();source.provenance["runtime_profile_calls"]=calls;source.provenance["runtime_definitions"]=prefix;source.provenance["preprocessing"]="Application source with device definitions observed in recorded glShaderSource calls in the same share group";
}
enum Op {Unknown,Ignore,CreateContext,MakeCurrent,CreateShader,ShaderSource,CreateProgram,Attach,Detach,Link,Binary,GetBinary,UseProgram,CreateShaderProgram,BindPipeline,UseStages,GenPipelines,DeletePipelines};
Op operation(const trace::Call& call){
    static std::vector<Op> cache;
    const auto id=call.sig->id;if(id<65536){if(id>=cache.size())cache.resize(id+1,Unknown);if(cache[id]!=Unknown)return cache[id];}
    const auto* name=call.name();Op op=Ignore;
    const std::pair<const char*,Op> names[]={{"eglCreateContext",CreateContext},{"eglMakeCurrent",MakeCurrent},{"glCreateShader",CreateShader},{"glShaderSource",ShaderSource},
        {"glCreateProgram",CreateProgram},{"glAttachShader",Attach},{"glDetachShader",Detach},{"glLinkProgram",Link},{"glProgramBinary",Binary},{"glProgramBinaryOES",Binary},
        {"glGetProgramBinary",GetBinary},{"glGetProgramBinaryOES",GetBinary},{"glUseProgram",UseProgram},{"glCreateShaderProgramv",CreateShaderProgram},{"glCreateShaderProgramvEXT",CreateShaderProgram},
        {"glBindProgramPipeline",BindPipeline},{"glBindProgramPipelineEXT",BindPipeline},{"glUseProgramStages",UseStages},{"glUseProgramStagesEXT",UseStages},
        {"glGenProgramPipelines",GenPipelines},{"glGenProgramPipelinesEXT",GenPipelines},{"glDeleteProgramPipelines",DeletePipelines},{"glDeleteProgramPipelinesEXT",DeletePipelines}};
    for(const auto& entry:names)if(!strcmp(name,entry.first)){op=entry.second;break;}
    if(id<65536)cache[id]=op;return op;
}
}
void observe(const trace::Call& call){
    static const bool enabled=std::getenv("GFX_GLES_OUTPUT")!=nullptr;if(!enabled)return;
    const auto op=operation(call);if(op==Ignore)return;
    if(op==CreateContext&&call.ret&&call.ret->toBool()){
        const auto share=contexts.find(arg(call,2));Context ctx;ctx.known=true;ctx.group=share!=contexts.end()?share->second.group:++nextGroup;contexts[number(*call.ret)]=ctx;return;
    }
    if(op==MakeCurrent){if(call.ret&&call.ret->toBool())threads[call.thread_id]=arg(call,3);return;}
    const auto current=threads.find(call.thread_id);if(current==threads.end())return;
    auto context=contexts.find(current->second);if(context==contexts.end()||!context->second.known)return;
    auto& ctx=context->second;auto& group=groups[ctx.group];
    if(op==BindPipeline){ctx.pipeline=arg(call,0);return;}
    if(op==GenPipelines||op==DeletePipelines){const auto* names=call.arg(1).toArray();if(names)for(size_t i=0;i<std::min<size_t>(arg(call,0),names->values.size());++i){const auto id=number((*names)[i]);ctx.pipelines.erase(id);if(op==DeletePipelines&&ctx.pipeline==id)ctx.pipeline=0;}return;}
    if(op==UseStages){
        const auto mask=arg(call,1);auto& pipeline=ctx.pipelines[arg(call,0)];
        const std::pair<uint64_t,const char*> stages[]={{1,"vertex"},{2,"fragment"},{4,"geometry"},{8,"tessellationControl"},{16,"tessellationEvaluation"},{32,"compute"}};
        for(const auto& entry:stages)if(mask&entry.first)pipeline[entry.second]=arg(call,2);return;
    }
    if(op==UseProgram){ctx.program=arg(call,0);return;}
    if(op==CreateShader&&call.ret){auto& shader=group.shaders[number(*call.ret)];shader={stage(arg(call,0)),{},++generation};return;}
    if(op==ShaderSource){auto& shader=group.shaders[arg(call,0)];shader.source=source(call.arg(2),call.no,int(arg(call,1)),call.args.size()>3?&call.arg(3):nullptr);return;}
    if(op==CreateProgram&&call.ret){auto& program=group.programs[number(*call.ret)];program=Program{};program.generation=++generation;return;}
    if(op==CreateShaderProgram&&call.ret){
        Program program;program.generation=++generation;program.linkCall=call.no;
        program.linked.push_back({0,0,stage(arg(call,0)),source(call.arg(2),call.no,int(arg(call,1)))});group.programs[number(*call.ret)]=program;return;
    }
    auto& program=group.programs[arg(call,0)];
    if(op==Attach)program.attached.insert(arg(call,1));
    if(op==Detach)program.attached.erase(arg(call,1));
    if(op==Link){
        program.linkCall=call.no;program.binary=nullptr;program.linked.clear();program.origin="recorded glShaderSource / glLinkProgram";
        for(const auto id:program.attached){const auto shader=group.shaders.find(id);if(shader!=group.shaders.end())program.linked.push_back({id,shader->second.generation,shader->second.stage,shader->second.source});}
    }
    if(op==GetBinary){
        const auto data=binary(call,4,3,2,true);if(!program.linked.empty()&&data.contains("sha256")&&group.binaries.size()<4096)group.binaries[data.at("format").get<std::string>()+":"+data.at("sha256").get<std::string>()]=program.linked;
    }
    if(op==Binary){
        program.linkCall=call.no;program.binary=binary(call,2,1,3,false);program.linked.clear();program.origin="recorded glProgramBinary";
        if(program.binary.contains("sha256")){const auto found=group.binaries.find(program.binary.at("format").get<std::string>()+":"+program.binary.at("sha256").get<std::string>());if(found!=group.binaries.end()){program.linked=found->second;program.origin="GLSL associated with an identical recorded program binary";}}
        if(program.binary.contains("sha256")){
            const auto key=program.binary.at("format").get<std::string>()+":"+program.binary.at("sha256").get<std::string>();
            if(binaryInventory.size()<4096||binaryInventory.count(key)){auto value=program.binary;value["trace_program"]=arg(call,0);value["share_group"]=ctx.group;binaryInventory[key]=std::move(value);}else binaryInventoryTruncated=true;
        }
        if(program.linked.empty()){program.linked=associatedStages(program.binary);if(!program.linked.empty())program.origin="Verified application shader-cache source association for this exact driver binary";}
    }
}
Json recordedProgram(unsigned thread,unsigned long long requested){
    Json result{{"stages",Json::array()},{"context_known",false},{"source_reason","No recorded EGL context/program provenance for this thread"}};
    const auto found=threads.find(thread);if(found==threads.end())return result;
    result["trace_context"]=hex(found->second);const auto ctx=contexts.find(found->second);if(ctx==contexts.end())return result;
    const auto target=requested==~0ull?ctx->second.program:uint64_t(requested);
    result["context_known"]=ctx->second.known;result["share_group"]=ctx->second.group;result["trace_program"]=target;
    result["source_reason"]="No recorded linked-program source association for this captured target";
    const auto group=groups.find(ctx->second.group);if(group==groups.end())return result;
    const auto entry=group->second.programs.find(target);if(entry==group->second.programs.end())return result;
    const auto& program=entry->second;result["generation"]=program.generation;result["link_call"]=program.linkCall;result["origin"]=program.origin;result["binary"]=program.binary;
    bool available=false;
    for(const auto& stage:program.linked){
        Json shader{{"stage",stage.stage},{"trace_shader",stage.shader?Json(stage.shader):Json(nullptr)},{"generation",stage.generation},{"source",""}};
        if(stage.source){
            if(!stage.source->packaged.empty())adaptApplicationSource(*stage.source,stage.stage,group->second);
            shader["source"]=stage.source->text;shader["source_reason"]=stage.source->reason;
            if(stage.source->provenance.is_null())shader["source_call"]=stage.source->call;
            else{shader["source_origin"]="verified_application_cache";shader["source_provenance"]=stage.source->provenance;shader["packaged_source"]=stage.source->packaged;}
#ifndef GFX_GLES_NO_COMPILER_CACHE
            if(stage.source->text.empty()&&stage.source->reason.find("budget")!=std::string::npos){std::string retained;unsigned long long compiled=0;
                if(compilerRecordedSource(program.linkCall,stage.shader,retained,compiled)){shader["source"]=std::move(retained);shader["source_reason"]="";shader.erase("source_call");shader["source_origin"]="recorded_compile_snapshot";shader["compile_call"]=compiled;shader["retained_by"]="Checksum-verified full-trace compiler source files";}
            }
#endif
            available|=!shader.at("source").get_ref<const std::string&>().empty();
        }
        result["stages"].push_back(shader);
    }
    result["source_available"]=available;
    result["source_reason"]=available?"":"No retained GLSL source association is available for this linked executable";
    return result;
}
Json recordedProgramBinaries(){Json values=Json::array();for(const auto& entry:binaryInventory)values.push_back(entry.second);return {{"schema","gfx-gles-program-binaries/1"},{"complete",!binaryInventoryTruncated},{"programs",values}};}
unsigned long long recordedShareGroup(unsigned thread){
    const auto current=threads.find(thread);if(current==threads.end())return 0;
    const auto context=contexts.find(current->second);return context==contexts.end()?0:context->second.group;
}
void restoreRecordedProgramBinding(unsigned thread,unsigned long long program){const auto found=threads.find(thread);if(found!=threads.end())contexts.at(found->second).program=program;}
Json recordedPipeline(unsigned thread){
    Json result{{"trace_pipeline",0},{"stages",Json::object()}};
    const auto current=threads.find(thread);if(current==threads.end())return result;const auto context=contexts.find(current->second);if(context==contexts.end())return result;
    result["trace_pipeline"]=context->second.pipeline;const auto pipeline=context->second.pipelines.find(context->second.pipeline);if(pipeline==context->second.pipelines.end())return result;
    for(const auto& [stage,program]:pipeline->second)if(program)result["stages"][stage]=recordedProgram(thread,program);return result;
}
}
