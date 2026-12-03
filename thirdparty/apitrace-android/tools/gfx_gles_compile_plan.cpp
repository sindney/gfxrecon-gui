// Exact source/link input collection. No application caches or GPU state change.
#include "gfx_gles_compiler.hpp"
#include <nlohmann/json.hpp>
#include "trace_parser.hpp"
#include "sha256.h"
#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <cstring>
namespace gfxgles {
namespace {
using Json=nlohmann::json;
std::string digest(const std::string& text){gles_sha256_ctx context;gles_sha256_init(&context);gles_sha256_update(&context,reinterpret_cast<const uint8_t*>(text.data()),text.size());uint8_t value[32];gles_sha256_final(&context,value);char result[65];for(unsigned i=0;i<32;++i)snprintf(result+2*i,3,"%02x",value[i]);return result;}
uint64_t arg(const trace::Call& call,unsigned index){return index<call.args.size()&&call.args[index].value?call.arg(index).toUInt():0;}
bool strings(const trace::Call& call,unsigned count,unsigned texts,unsigned lengths,std::string& result){
    const auto n=arg(call,count);if(!n||n>4096||texts>=call.args.size())return false;
    const auto* values=call.arg(texts).toArray();if(!values||values->values.size()<n)return false;
    const auto* sizes=lengths<call.args.size()?call.arg(lengths).toArray():nullptr;
    for(size_t i=0;i<n;++i){const auto* text=(*values)[i].toString();if(!text)return false;size_t size=strlen(text);
        if(sizes&&i<sizes->values.size()){const auto length=(*sizes)[i].toSInt();if(length>=0){if(uint64_t(length)>size)return false;size=size_t(length);}}
        if(size>2*1024*1024-result.size())return false;result.append(text,size);
    }return !result.empty();
}
struct Shader {uint64_t name=0,type=0,compiled=0;std::string source,key;bool valid=false;};
struct Program {std::vector<std::shared_ptr<Shader>> attached;Json attributes=Json::object(),fragments=Json::object(),feedback=Json::array();uint64_t feedbackMode=0x8c8c;bool separable=false,valid=true;};
struct Group {std::map<uint64_t,std::shared_ptr<Shader>> shaders;std::map<uint64_t,Program> programs;};
struct Context {std::shared_ptr<Group> group;Json profile;bool valid=false;};
}
Json compilerPlan(const char* file){
    trace::Parser parser;if(!parser.open(file))throw std::runtime_error("Cannot read program-preparation trace");
    Json plan{{"schema","gfx-gles-compile-plan/1"},{"shaders",Json::object()},{"jobs",Json::object()},{"links",Json::object()},{"compile_calls",Json::object()}};
    std::map<uint64_t,std::shared_ptr<Context>> contexts;std::map<unsigned,std::shared_ptr<Context>> threads;uint64_t sourceBytes=0,calls=0,unsupported=0;
    for(;;){std::unique_ptr<trace::Call> call(parser.parse_call());if(!call)break;++calls;const std::string name=call->name();const auto& c=*call;
        if(name=="eglCreateContext"&&c.ret&&c.ret->toUInt()){
            auto context=std::make_shared<Context>();const auto shared=contexts.find(arg(c,2));context->group=shared==contexts.end()?std::make_shared<Group>():shared->second->group;
            int major=1,minor=0;bool valid=true;const auto* attrs=c.arg(3).toArray();
            if(attrs)for(size_t i=0;i<attrs->values.size();i+=2){const auto key=(*attrs)[i].toUInt();if(key==0x3038)break;if(i+1>=attrs->values.size()){valid=false;break;}const auto value=(*attrs)[i+1].toSInt();
                if(key==0x3098)major=int(value);else if(key==0x30fb)minor=int(value);else if(key==0x30fc&&value==0){}else valid=false;
            }
            context->valid=valid&&major==3&&minor>=0&&minor<=2;context->profile={{"major",major},{"minor",minor}};contexts[c.ret->toUInt()]=context;continue;
        }
        if(name=="eglMakeCurrent"){if(c.ret&&c.ret->toBool()){const auto found=contexts.find(arg(c,3));threads[c.thread_id]=found==contexts.end()?nullptr:found->second;}continue;}
        if(name=="eglDestroyContext"){if(c.ret&&c.ret->toBool())contexts.erase(arg(c,1));continue;}
        const auto current=threads.find(c.thread_id);if(current==threads.end()||!current->second)continue;auto& context=*current->second;auto& group=*context.group;
        if(name=="glCreateShader"&&c.ret){auto shader=std::make_shared<Shader>();shader->name=c.ret->toUInt();shader->type=arg(c,0);group.shaders[shader->name]=shader;continue;}
        if(name=="glCreateProgram"&&c.ret){group.programs[c.ret->toUInt()]=Program{};continue;}
        if(name=="glCreateShaderProgramv"||name=="glCreateShaderProgramvEXT"||name=="glCreateShaderProgramEXT"){++unsupported;continue;}
        const auto shader=group.shaders.find(arg(c,0));
        if(name=="glShaderSource"&&shader!=group.shaders.end()){shader->second->source.clear();shader->second->valid=strings(c,1,2,3,shader->second->source);continue;}
        if(name=="glCompileShader"&&shader!=group.shaders.end()){
            auto& value=*shader->second;value.compiled=c.no;value.key.clear();
            if(value.valid){const Json code{{"type",value.type},{"source",value.source}};const auto key=digest(code.dump());
                if(!plan["shaders"].contains(key)){sourceBytes+=value.source.size();if(sourceBytes>512ull*1024*1024||plan["shaders"].size()>=65536)throw std::runtime_error("Program plan source quota exceeded (512 MiB / 65,536 sources)");plan["shaders"][key]=code;}
                value.key=key;plan["compile_calls"][std::to_string(c.no)]=key;
            }continue;
        }
        // Unhandled binary/specialization paths cannot borrow an earlier source compile.
        if(name=="glShaderBinary"){const auto* names=c.arg(1).toArray();if(names)for(const auto* value:names->values){const auto found=group.shaders.find(value->toUInt());if(found!=group.shaders.end()){found->second->key.clear();found->second->compiled=0;}}continue;}
        if(name=="glDeleteProgram"){group.programs.erase(arg(c,0));continue;}
        const auto program=group.programs.find(arg(c,0));if(program==group.programs.end())continue;auto& value=program->second;
        if(name=="glAttachShader"){const auto found=group.shaders.find(arg(c,1));if(found!=group.shaders.end()&&std::find(value.attached.begin(),value.attached.end(),found->second)==value.attached.end())value.attached.push_back(found->second);}
        else if(name=="glDetachShader")value.attached.erase(std::remove_if(value.attached.begin(),value.attached.end(),[&](const auto& item){return item->name==arg(c,1);}),value.attached.end());
        else if(name=="glBindAttribLocation"){const auto* text=c.arg(2).toString();if(text)value.attributes[text]=arg(c,1);else value.valid=false;}
        else if(name=="glBindFragDataLocation"||name=="glBindFragDataLocationEXT"){const auto* text=c.arg(2).toString();if(text)value.fragments[text]=Json::array({arg(c,1),0});else value.valid=false;}
        else if(name=="glBindFragDataLocationIndexed"||name=="glBindFragDataLocationIndexedEXT"){const auto* text=c.arg(3).toString();if(text)value.fragments[text]=Json::array({arg(c,1),arg(c,2)});else value.valid=false;}
        else if(name=="glProgramParameteri"||name=="glProgramParameteriEXT"){
            if(arg(c,1)==0x8258)value.separable=arg(c,2)!=0;else if(arg(c,1)!=0x8257)value.valid=false;
        }
        else if(name=="glTransformFeedbackVaryings"||name=="glTransformFeedbackVaryingsEXT"){
            value.feedback=Json::array();value.feedbackMode=arg(c,3);const auto* names=c.arg(2).toArray();const auto n=arg(c,1);
            if(n>1024||(n&&(!names||names->values.size()<n)))value.valid=false;
            else for(size_t i=0;i<n;++i){const auto* text=(*names)[i].toString();if(text)value.feedback.push_back(text);else value.valid=false;}
        }
        else if(name=="glLinkProgram"){
            Json stages=Json::array(),uses=Json::array();bool supported=context.valid&&value.valid&&!value.attached.empty();
            for(const auto& attached:value.attached){stages.push_back(attached->key);uses.push_back({{"shader",attached->name},{"compile",attached->compiled},{"key",attached->key}});supported&=!attached->key.empty()&&attached->compiled!=0;}
            std::string key;if(supported){std::sort(stages.begin(),stages.end());const Json job{{"profile",context.profile},{"stages",stages},{"attributes",value.attributes},{"fragments",value.fragments},{"feedback",value.feedback},{"feedback_mode",value.feedbackMode},{"separable",value.separable}};
                key=digest(job.dump());plan["jobs"][key]=job;
            }else ++unsupported;
            plan["links"][std::to_string(c.no)]={{"key",key},{"stages",uses}};
            if(plan["jobs"].size()>32768||plan["links"].size()>100000)throw std::runtime_error("Program plan link quota exceeded (32,768 unique / 100,000 recorded links)");
        }else if(name.rfind("glProgramParameter",0)==0)value.valid=false;
    }
    plan["calls_scanned"]=calls;plan["unsupported_links"]=unsupported;plan["source_bytes"]=sourceBytes;return plan;
}
}
