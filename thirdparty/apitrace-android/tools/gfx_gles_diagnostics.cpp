// Source-backed diagnostic rendering. Original resources are returned by the
// host alongside these real GPU masks; masks are never checkpoint state.
#include "gfx_gles_state.hpp"
#include "gfx_gles_clone.hpp"
#include "glproc.hpp"
#include "trace_model.hpp"
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
#include "gfx_gl_inspect.hpp"
#include "glstate.hpp"
#else
#include <EGL/egl.h>
#endif
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <set>
#include <vector>
namespace gfxgles {
namespace {
using Json=nlohmann::json;
uint64_t handled=UINT64_MAX;GLuint framebuffer=0,color=0,depth=0,program=0,wireBuffer=0;GLint sourceDraw=0,sourceRead=0;
void clear(){while(glGetError()!=GL_NO_ERROR){}}
uint64_t number(const Json& value,const char* key,uint64_t fallback=0){return value.contains(key)&&value.at(key).is_number_integer()&&value.at(key).get<int64_t>()>=0?value.at(key).get<uint64_t>():fallback;}
struct Token{std::string text;size_t start=0,end=0;int braces=0,parens=0;};
std::vector<Token> tokens(const std::string& source){
    std::vector<Token> result;int braces=0,parens=0;
    for(size_t i=0;i<source.size();){
        if(std::isspace(static_cast<unsigned char>(source[i]))){++i;continue;}
        if(source[i]=='#'){do{const auto end=source.find('\n',i);if(end==std::string::npos){i=source.size();break;}const bool more=end&&source[end-1]=='\\';i=end+1;if(!more)break;}while(i<source.size());continue;}
        if(i+1<source.size()&&source[i]=='/'&&source[i+1]=='/'){const auto end=source.find('\n',i+2);i=end==std::string::npos?source.size():end+1;continue;}
        if(i+1<source.size()&&source[i]=='/'&&source[i+1]=='*'){const auto end=source.find("*/",i+2);i=end==std::string::npos?source.size():end+2;continue;}
        const auto begin=i++;if(std::isalnum(static_cast<unsigned char>(source[begin]))||source[begin]=='_')while(i<source.size()&&(std::isalnum(static_cast<unsigned char>(source[i]))||source[i]=='_'))++i;
        const auto text=source.substr(begin,i-begin);result.push_back({text,begin,i,braces,parens});
        if(text=="{")++braces;if(text=="}")--braces;if(text=="(")++parens;if(text==")")--parens;
    }return result;
}
std::vector<std::string> uvCandidates(const std::vector<Token>& code){
    std::vector<std::string> result;
    for(size_t i=0;i<code.size();++i)if(code[i].braces==0&&code[i].parens==0&&(code[i].text=="in"||code[i].text=="varying")){
        size_t type=i+1;while(type<code.size()&&type<i+8&&code[type].text!=";"&&code[type].text!="{"&&code[type].text!="vec2"&&code[type].text!="vec3"&&code[type].text!="vec4")++type;
        if(type+1>=code.size()||(code[type].text!="vec2"&&code[type].text!="vec3"&&code[type].text!="vec4"))continue;
        auto expression=code[type+1].text;size_t next=type+2;while(next<code.size()&&code[next].text=="["){expression+="[0]";while(next<code.size()&&code[next].text!="]")++next;if(next<code.size())++next;}
        if(std::find(result.begin(),result.end(),expression)==result.end())result.push_back(expression);
    }return result;
}
bool replaceMain(std::string& source,const std::string& declarations,const std::string& body){
    const auto code=tokens(source);
    for(size_t i=0;i+3<code.size();++i)if(code[i].braces==0&&code[i].text=="void"&&code[i+1].text=="main"&&code[i+2].text=="("){
        size_t open=i+3;while(open<code.size()&&code[open].text!="{"&&code[open].text!=";")++open;
        if(open>=code.size()||code[open].text!="{")continue;size_t end=open+1;
        while(end<code.size()&&!(code[end].text=="}"&&code[end].braces==code[open].braces+1))++end;
        if(end==code.size())return false;source.replace(code[open].end,code[end].start-code[open].end,body);source.insert(code[i].start,declarations);return true;
    }return false;
}
struct ImageDescription{int width=0,height=0;GLenum format=0;};
ImageDescription attachment(GLenum point){
    ImageDescription result;GLint type=0,object=0,level=0;glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER,point,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&type);glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER,point,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&object);if(!object)return result;
    if(type==GL_RENDERBUFFER){GLint old=0;glGetIntegerv(GL_RENDERBUFFER_BINDING,&old);glBindRenderbuffer(GL_RENDERBUFFER,object);glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_WIDTH,&result.width);glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_HEIGHT,&result.height);GLint format=0;glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_INTERNAL_FORMAT,&format);result.format=GLenum(format);glBindRenderbuffer(GL_RENDERBUFFER,old);return result;}
    if(type!=GL_TEXTURE)return result;glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER,point,GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL,&level);GLint face=0;glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER,point,GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE,&face);
    GLint active=0;glGetIntegerv(GL_ACTIVE_TEXTURE,&active);glActiveTexture(GL_TEXTURE0);
    const GLenum targets[]{GL_TEXTURE_2D,GL_TEXTURE_2D_ARRAY,GL_TEXTURE_3D,GL_TEXTURE_CUBE_MAP};const GLenum bindings[]{GL_TEXTURE_BINDING_2D,GL_TEXTURE_BINDING_2D_ARRAY,GL_TEXTURE_BINDING_3D,GL_TEXTURE_BINDING_CUBE_MAP};
    for(int i=0;i<4;++i){GLint old=0;glGetIntegerv(bindings[i],&old);clear();glBindTexture(targets[i],object);const auto error=glGetError();
        if(error==GL_NO_ERROR){const auto target=targets[i]==GL_TEXTURE_CUBE_MAP?GLenum(face?face:GL_TEXTURE_CUBE_MAP_POSITIVE_X):targets[i];GLint format=0;glGetTexLevelParameteriv(target,level,GL_TEXTURE_WIDTH,&result.width);glGetTexLevelParameteriv(target,level,GL_TEXTURE_HEIGHT,&result.height);glGetTexLevelParameteriv(target,level,GL_TEXTURE_INTERNAL_FORMAT,&format);result.format=GLenum(format);}
        glBindTexture(targets[i],old);if(error==GL_NO_ERROR)break;
    }glActiveTexture(active);clear();return result;
}
bool execute(const Json& command,std::string& error,GLenum overrideMode=0,GLsizei overrideCount=0){
    const auto& p=command;const auto count=number(p,"count"),instances=number(p,"instancecount",number(p,"primcount",1));if(!count||!instances)return true;
    if(count>1000000||instances>4000000/count||number(p,"baseinstance")){error="Diagnostic draw exceeds bounded coverage or uses an unsupported base instance";return false;}
    const auto mode=overrideMode?overrideMode:GLenum(number(p,"mode"));const auto size=overrideCount?overrideCount:GLsizei(count);
    clear();if(p.contains("indices")){
        if(!p["indices"].is_string()){error="Client index arrays need bounded diagnostic allocation data";return false;}
        const auto address=std::strtoull(p["indices"].get<std::string>().c_str(),nullptr,16);const auto base=p.value("basevertex",GLint{0});
        if(base)glDrawElementsInstancedBaseVertex(mode,size,GLenum(number(p,"type")),reinterpret_cast<const void*>(uintptr_t(address)),GLsizei(instances),base);
        else glDrawElementsInstanced(mode,size,GLenum(number(p,"type")),reinterpret_cast<const void*>(uintptr_t(address)),GLsizei(instances));
    }else if(overrideCount)glDrawElementsInstanced(mode,size,GL_UNSIGNED_INT,nullptr,GLsizei(instances));
    else glDrawArraysInstanced(mode,GLint(number(p,"first")),size,GLsizei(instances));
    if(glGetError()!=GL_NO_ERROR){error="The actual selected geometry could not be issued by the diagnostic executor";return false;}return true;
}
GLenum inverse(GLenum function){switch(function){case GL_LESS:return GL_GEQUAL;case GL_LEQUAL:return GL_GREATER;case GL_GREATER:return GL_LEQUAL;case GL_GEQUAL:return GL_LESS;case GL_EQUAL:return GL_NOTEQUAL;case GL_NOTEQUAL:return GL_EQUAL;case GL_ALWAYS:return GL_NEVER;default:return GL_ALWAYS;}}
bool wireIndices(const Json& mesh,const char* directory,std::vector<uint32_t>& result,std::string& error){
    const auto count=number(mesh,"count"),mode=number(mesh,"mode");const auto indexed=mesh.value("indexed",false);const auto type=number(mesh,"index_type");const unsigned size=type==GL_UNSIGNED_BYTE?1:type==GL_UNSIGNED_SHORT?2:type==GL_UNSIGNED_INT?4:0;
    std::vector<uint8_t> bytes;if(indexed){if(!size||!mesh.contains("index_file")){error="Wireframe needs a readable element buffer";return false;}std::ifstream in(std::string(directory)+"/"+mesh.at("index_file").get<std::string>(),std::ios::binary);bytes.resize(count*size);in.read(reinterpret_cast<char*>(bytes.data()),bytes.size());if(!in){error="Wireframe element readback is truncated";return false;}}
    std::vector<std::vector<uint32_t>> segments(1);for(uint64_t i=0;i<count;++i){uint32_t vertex=uint32_t(number(mesh,"first")+i);if(indexed){vertex=0;memcpy(&vertex,bytes.data()+i*size,size);const auto stop=mesh.value("primitive_restart_index",size==4?UINT32_MAX:(uint32_t{1}<<(size*8))-1);if(mesh.value("primitive_restart",false)&&vertex==stop){segments.emplace_back();continue;}}segments.back().push_back(vertex);}
    auto edge=[&](uint32_t a,uint32_t b){result.push_back(a);result.push_back(b);};
    for(const auto& vertices:segments){const auto n=vertices.size();if(mode==GL_TRIANGLES)for(size_t i=0;i+2<n;i+=3){edge(vertices[i],vertices[i+1]);edge(vertices[i+1],vertices[i+2]);edge(vertices[i+2],vertices[i]);}
        else if(mode==GL_TRIANGLE_STRIP)for(size_t i=2;i<n;++i){edge(vertices[i-2],vertices[i-1]);edge(vertices[i-1],vertices[i]);edge(vertices[i],vertices[i-2]);}
        else if(mode==GL_TRIANGLE_FAN)for(size_t i=2;i<n;++i){edge(vertices[0],vertices[i-1]);edge(vertices[i-1],vertices[i]);edge(vertices[i],vertices[0]);}
        else if(mode==GL_LINES)for(size_t i=1;i<n;i+=2)edge(vertices[i-1],vertices[i]);
        else if(mode==GL_LINE_STRIP||mode==GL_LINE_LOOP){for(size_t i=1;i<n;++i)edge(vertices[i-1],vertices[i]);if(mode==GL_LINE_LOOP&&n>1)edge(vertices.back(),vertices.front());}
        else{error="Wireframe supports triangle and line assembly paths";return false;}}
    return !result.empty()&&result.size()<=6000000;
}
}
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
}
nlohmann::json gfxgl::fragmentOutputs(unsigned program, const std::string& source) {
    auto outputs = nlohmann::json::array();
    const auto append = [&](const std::string& name) {
        const GLint location = glGetFragDataLocation(program, name.c_str());
        if (location >= 0) outputs.push_back({{"name",name},{"location",location},
            {"index",glGetFragDataIndex(program,name.c_str())}});
    };
    if (versionAtLeast(4,3)) {
        GLint count = 0, length = 0;
        glGetProgramInterfaceiv(program, GL_PROGRAM_OUTPUT, GL_ACTIVE_RESOURCES, &count);
        glGetProgramInterfaceiv(program, GL_PROGRAM_OUTPUT, GL_MAX_NAME_LENGTH, &length);
        if (length <= 0 || length > 65536) return outputs;
        std::vector<char> name(length);
        for (GLint index = 0; index < count; ++index) {
            GLsizei written = 0;
            glGetProgramResourceName(program, GL_PROGRAM_OUTPUT, index, length, &written, name.data());
            append(std::string(name.data(), written));
        }
    } else {
        // GL 4.1 exposes locations by name. Ask the driver which source
        // identifiers are actual linked outputs, including preprocessed GLSL.
        std::set<std::string> seen;
        for (const auto& token : gfxgles::tokens(source)) {
            const auto& name = token.text;
            if ((std::isalpha(static_cast<unsigned char>(name.front())) || name.front() == '_') &&
                name.rfind("gl_",0) != 0 && seen.insert(name).second) append(name);
        }
    }
    return outputs;
}
namespace gfxgles {
#endif
bool handledCall(const trace::Call& call){return handled==call.no;}
Json diagnosticCapabilities(const Json& state){
    Json result{{"supported",false},{"modes",Json::array()},{"uv_candidates",Json::array()}};const auto info=state.value("effective_program",state["program"]);std::string vertex,fragment,reason;
    if(!info.value("replay_program",GLuint{0})||info.value("separable",false))reason="Separate executables require separate-pipeline diagnostic instrumentation";
    for(const auto& shader:info.at("stages")){const auto stage=shader.value("stage",std::string{});if(stage=="vertex")vertex=shader.value("source",std::string{});else if(stage=="fragment")fragment=shader.value("source",std::string{});else reason="Geometry/tessellation diagnostic instrumentation is not available";}
    if(reason.empty()&&(vertex.empty()||fragment.empty()))reason="Opaque monolithic program: complete retained vertex/fragment GLSL is required; public vertex-binary reuse did not validate on this driver";
    if(reason.empty()&&!info.value("storage_blocks",Json::array()).empty())reason="Storage-block shader side effects are not isolated for diagnostics";
    for(const auto& uniform:info.value("uniforms",Json::array())){const auto type=uniform.value("type",std::string{});if(type.find("IMAGE")!=std::string::npos||type.find("ATOMIC")!=std::string::npos)reason="Image/atomic shader side effects require isolated diagnostic resources";}
    if(reason.empty()&&number(state["multisample"],"samples")>1)reason="Multisample diagnostics require a per-sample path";
    if(reason.empty()&&state.contains("mesh")&&!state["mesh"].value("unavailable",std::string{}).empty())reason=state["mesh"]["unavailable"].get<std::string>();
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    const auto function=state.at("draw").value("function",std::string{});
    if(reason.empty()&&((function.rfind("glDrawArrays",0)!=0&&function.rfind("glDrawElements",0)!=0&&
       function.rfind("glDrawRangeElements",0)!=0)||function.find("Indirect")!=std::string::npos))
        reason="Desktop diagnostics currently need one direct draw command";
    if(reason.empty()&&number(state.value("mesh",Json::object()),"base_instance"))
        reason="Base-instance diagnostic execution requires its native extension";
#endif
    if(reason.empty()){
        result["supported"]=true;result["modes"]={1,2,3,5};const auto choices=uvCandidates(tokens(fragment));result["uv_candidates"]=choices;
        bool uv=false;for(auto name:choices){std::transform(name.begin(),name.end(),name.begin(),[](unsigned char c){return char(std::tolower(c));});uv|=name.find("uv")!=std::string::npos||name.find("texcoord")!=std::string::npos;}if(uv)result["modes"].push_back(4);
        if(!uv)result["uv_unavailable"]="No supported retained UV/texcoord fragment input was identified";
    }
    result["unavailable"]=reason;return result;
}
void finishDiagnostic(){
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,sourceDraw);glBindFramebuffer(GL_READ_FRAMEBUFFER,sourceRead);
    if(framebuffer)glDeleteFramebuffers(1,&framebuffer);if(color)glDeleteTextures(1,&color);if(depth)glDeleteRenderbuffers(1,&depth);if(wireBuffer)glDeleteBuffers(1,&wireBuffer);if(program)glDeleteProgram(program);
    framebuffer=color=depth=wireBuffer=program=0;handled=UINT64_MAX;clear();
}
bool renderDiagnostic(const trace::Call& call,Json& state,const char* directory,const char* requested){
    if(!requested)requested=std::getenv("GFX_GLES_DIAGNOSTIC");if(!requested||!strcmp(requested,"original"))return true;
    const std::string mode=requested;const auto started=std::chrono::steady_clock::now();Json report{{"mode",mode},{"available",false}};
    auto fail=[&](const std::string& error){report["unavailable"]=error;state["diagnostic"]=report;return false;};
    if(mode!="solid"&&mode!="wire"&&mode!="depth"&&mode!="uv"&&mode!="outline")return fail("Unknown GLES diagnostic mode");
    const auto info=state.value("effective_program",state["program"]);
    if(!info.value("replay_program",GLuint{0})||info.value("separable",false))return fail("This diagnostic requires retained monolithic vertex/fragment sources; separate executables need pipeline instrumentation");
    std::string vertex,fragment;for(const auto& shader:info.at("stages")){const auto stage=shader.value("stage",std::string{});if(stage=="vertex")vertex=shader.value("source",std::string{});else if(stage=="fragment")fragment=shader.value("source",std::string{});else return fail("Geometry/tessellation stages require a different diagnostic path");}
    if(vertex.empty()||fragment.empty())return fail("The captured monolithic binary has no complete retained GLSL pair; its vertex stage cannot be safely replaced/reused on this driver");
    if(!info.value("storage_blocks",Json::array()).empty())return fail("Diagnostic extra passes require isolated storage-block resources");
    for(const auto& uniform:info.value("uniforms",Json::array())){const auto type=uniform.value("type",std::string{});if(type.find("IMAGE")!=std::string::npos||type.find("ATOMIC")!=std::string::npos)return fail("Image/atomic shader side effects are not isolated for diagnostic passes");}
    GLboolean feedback=GL_FALSE;glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE,&feedback);if(feedback)return fail("Active transform feedback is not supported for diagnostic passes");
    if(number(state["multisample"],"samples")>1)return fail("Multisample diagnostics require a per-sample path");
    const auto mesh=state.value("mesh",Json::object());if(!mesh.value("unavailable",std::string{}).empty())return fail(mesh.at("unavailable").get<std::string>());if(mesh.empty())return fail("Diagnostic geometry metadata is missing");
    const auto command=state.contains("selected_draw")?state.at("selected_draw").at("parameters"):state.at("draw").at("parameters");std::string error;
    if(number(mesh,"base_instance"))return fail("Base-instance diagnostic execution requires its native extension");
    const auto subdraws=state.value("subdraws",Json::object());const auto selected=subdraws.value("selected",-1);
    if(subdraws.value("count",1)>1){if(selected<0)return fail("Choose one actual subdraw for diagnostic rendering");if(vertex.find("gl_DrawID")!=std::string::npos)return fail("This diagnostic needs draw-ID specialization for the selected multi-draw shader");}
    std::string output;for(const auto& item:info.value("outputs",Json::array()))if(item.value("location",-1)==0){if(item.value("type",std::string{})!="GL_FLOAT_VEC4")return fail("Diagnostic color output currently requires a floating vec4 output");output=item.at("name").get<std::string>();break;}
    std::string declaration="uniform highp vec4 gfxrecon_diag_color;\n";int version=100;const auto directive=fragment.find("#version");if(directive!=std::string::npos)version=std::atoi(fragment.c_str()+directive+8);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    declaration="uniform vec4 gfxrecon_diag_color;\n";
    // With no fragment varyings, a minimal color shader keeps the original
    // vertex executable and avoids conflicts with captured MRT declarations.
    if(mode!="uv"){
        fragment="#version "+std::to_string(version)+"\nvoid main() {}\n";
        output.clear();
    }else if(output.empty()&&version>=330){
        // GL 4.1 has no program-output interface query. Confirm declarations
        // against the original linked program before replacing the entry point.
        const auto code=tokens(fragment);
        const auto original=info.at("replay_program").get<GLuint>();
        for(size_t i=0;i+2<code.size();++i){
            if(code[i].braces||code[i].parens||code[i].text!="out"||code[i+1].text!="vec4")continue;
            const auto& candidate=code[i+2].text;
            if(glGetFragDataLocation(original,candidate.c_str())==0){output=candidate;break;}
        }
    }
    if(output.empty()){
        if(version>=330){output="gfxrecon_diag_target0";declaration+="layout(location=0) out vec4 gfxrecon_diag_target0;\n";}
        else if(version<=120)output="gl_FragColor";
        else return fail("This desktop GLSL version needs an explicit diagnostic output binding");
    }
#else
    if(output.empty()){if(version>=300){output="gfxrecon_diag_target0";declaration+="layout(location=0) out highp vec4 gfxrecon_diag_target0;\n";}else output="gl_FragColor";}
#endif
    std::string body=output+"=gfxrecon_diag_color;";
    if(mode=="uv"){
        const auto candidates=uvCandidates(tokens(fragment));
        const auto* explicitName=std::getenv("GFX_GLES_UV_VARYING");
        const auto rank=[](std::string name){
            std::transform(name.begin(),name.end(),name.begin(),[](unsigned char c){return char(std::tolower(c));});
            int result=100;
            for(const auto* prefix:{"uv","texcoord"}){
                const auto at=name.find(prefix);
                if(at==std::string::npos)continue;
                result=std::min(result,10);
                const auto next=at+strlen(prefix);
                if(next<name.size()&&name[next]=='0'&&(next+1==name.size()||!std::isdigit(static_cast<unsigned char>(name[next+1]))))
                    result=0;
            }
            return result;
        };
        std::vector<std::string> choices;
        for(const auto& choice:candidates)
            if(explicitName?choice==explicitName:rank(choice)<100)choices.push_back(choice);
        std::stable_sort(choices.begin(),choices.end(),[&](const auto& a,const auto& b){return rank(a)<rank(b);});
        if(choices.empty())return fail("No supported retained UV/texcoord fragment input was identified; interface blocks and opaque varying semantics need explicit instrumentation");
        int width=1,height=1,unit=-1,base=0;std::string uniform;
        for(const auto& texture:state.value("textures",Json::array()))if(texture.value("target",std::string{})=="GL_TEXTURE_2D"){
            GLint active=0,textureWidth=0,textureHeight=0,level=0;
            const auto candidate=texture.at("unit").get<int>();
            glGetIntegerv(GL_ACTIVE_TEXTURE,&active);
            glActiveTexture(GL_TEXTURE0+candidate);
            glGetTexParameteriv(GL_TEXTURE_2D,GL_TEXTURE_BASE_LEVEL,&level);
            glGetTexLevelParameteriv(GL_TEXTURE_2D,level,GL_TEXTURE_WIDTH,&textureWidth);
            glGetTexLevelParameteriv(GL_TEXTURE_2D,level,GL_TEXTURE_HEIGHT,&textureHeight);
            glActiveTexture(active);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
            if(textureWidth<=0||textureHeight<=0)continue;
            const bool hasExtent=width>1||height>1, candidateHasExtent=textureWidth>1||textureHeight>1;
            if(unit>=0&&(hasExtent!=candidateHasExtent?hasExtent:unit<=candidate))continue;
#endif
            unit=candidate;base=level;width=textureWidth;height=textureHeight;
            uniform=texture.value("uniform",std::string{});
#ifndef GFXRECON_DESKTOP_GL_INSPECTION
            break;
#endif
        }
        if(width<1||height<1)return fail("UV reference texture dimensions are unavailable");
        const auto uvBody=[&](const std::string& varying){
            return "vec2 uv=("+varying+").xy*vec2("+std::to_string(width)+".0,"+std::to_string(height)+
                ".0);float d=log2(max(max(length(dFdx(uv)),length(dFdy(uv))),1e-8));float t=clamp(d*.25,-1.0,1.0);"+
                output+"=vec4(max(t,0.0),1.0-abs(t),max(-t,0.0),1.0);";
        };
        auto chosen=choices.front();
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        // Source can contain both stage entry points under preprocessor guards.
        // Rename main before preprocessing, then let the native compiler resolve
        // which candidate variables exist in the actual fragment stage.
        const auto versionEnd=fragment.find('\n',directive);
        if(versionEnd==std::string::npos)return fail("The desktop fragment shader has no usable GLSL version line");
        fragment.insert(versionEnd+1,"#define main gfxrecon_original_main\n");
        fragment+="\n#undef main\n"+declaration;
        const auto attempts=std::min<size_t>(choices.size(),16);
        for(size_t i=0;i<attempts;++i){
            chosen=choices[i];
            error.clear();
            const auto instrumented=fragment+"\nvoid main() {"+uvBody(chosen)+"}\n";
            program=cloneProgram(info,{{"fragment",instrumented}},false,error,true,false);
            if(program)break;
        }
        if(!program)return fail("No retained UV input could be used by the desktop fragment shader. "+error);
#else
        body=uvBody(chosen);
        if(version<300){const auto line=fragment.find('\n');fragment.insert(directive==std::string::npos?0:line+1,"#extension GL_OES_standard_derivatives : enable\n");}
#endif
        report["uv_basis"]={{"varying",chosen+".xy"},{"texture_uniform",uniform},{"texture_unit",unit},{"base_mip",base},{"texel_extent",{width,height}},{"metric","log2 texels per pixel; blue magnified, green one-to-one, red minified"}};
    }
    if(!program){
        if(!replaceMain(fragment,declaration,body))return fail("The retained fragment entry point could not be instrumented without guessing its interface");
        program=cloneProgram(info,{{"fragment",fragment}},false,error,true,false);if(!program)return fail(error);
    }
    GLint originalProgram=0,oldElement=0,oldRenderbuffer=0,active=0,oldTexture=0,depthFunction=GL_LESS;GLboolean depthMask=GL_TRUE;GLfloat clearColor[4]{};
    glGetIntegerv(GL_CURRENT_PROGRAM,&originalProgram);glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&sourceDraw);glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&sourceRead);glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING,&oldElement);glGetIntegerv(GL_RENDERBUFFER_BINDING,&oldRenderbuffer);glGetIntegerv(GL_ACTIVE_TEXTURE,&active);glActiveTexture(GL_TEXTURE0);glGetIntegerv(GL_TEXTURE_BINDING_2D,&oldTexture);glGetIntegerv(GL_DEPTH_FUNC,&depthFunction);glGetBooleanv(GL_DEPTH_WRITEMASK,&depthMask);glGetFloatv(GL_COLOR_CLEAR_VALUE,clearColor);
    const bool depthEnabled=glIsEnabled(GL_DEPTH_TEST),stencil=glIsEnabled(GL_STENCIL_TEST),blend=glIsEnabled(GL_BLEND),scissor=glIsEnabled(GL_SCISSOR_TEST),cull=glIsEnabled(GL_CULL_FACE);GLboolean colorMask[4]{};glGetBooleanv(GL_COLOR_WRITEMASK,colorMask);
    if(subdraws.value("count",1)>1)for(int index=0;index<selected;++index)if(!execute(subdraws.at("parameters")[index].at("parameters"),error))return fail(error);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,sourceDraw);ImageDescription dimensions,sourceDepth;
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    if(sourceDraw){
        sourceDepth=attachment(GL_DEPTH_ATTACHMENT);
        const auto slots=glstate::getDrawBufferImageCount();
        for(int slot=0;slot<slots&&dimensions.width<=0;++slot){
            GLint target=GL_NONE;glGetIntegerv(GL_DRAW_BUFFER0+slot,&target);
            if(target!=GL_NONE)dimensions=attachment(GLenum(target));
        }
        if(dimensions.width<=0)dimensions=sourceDepth;
    }else{
        if(!glstate::getDrawableBounds(&dimensions.width,&dimensions.height))return fail("OpenGL drawable bounds are unavailable");
        GLint bits=0,stencilBits=0;
        glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER,GL_DEPTH,GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE,&bits);
        glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER,GL_STENCIL,GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE,&stencilBits);
        if(bits){
            sourceDepth=dimensions;
            sourceDepth.format=stencilBits?(bits==32?GL_DEPTH32F_STENCIL8:GL_DEPTH24_STENCIL8):
                bits==16?GL_DEPTH_COMPONENT16:bits==24?GL_DEPTH_COMPONENT24:GL_DEPTH_COMPONENT32F;
        }
    }
    if(mode=="depth"&&depthEnabled&&!sourceDepth.width&&sourceDraw&&
       std::any_of(state.at("framebuffer").at("attachments").begin(),state.at("framebuffer").at("attachments").end(),
           [](const auto& entry){return entry.value("aspect",std::string{})=="DEPTH";}))
        return fail("The pre-draw depth attachment could not be inspected");
    if(mode!="depth"||!depthEnabled)sourceDepth={};
#else
    if(sourceDraw){dimensions=attachment(GL_COLOR_ATTACHMENT0);sourceDepth=attachment(GL_DEPTH_ATTACHMENT);if(dimensions.width<=0)dimensions=sourceDepth;}
    else{EGLint width=0,height=0;eglQuerySurface(eglGetCurrentDisplay(),eglGetCurrentSurface(EGL_DRAW),EGL_WIDTH,&width);eglQuerySurface(eglGetCurrentDisplay(),eglGetCurrentSurface(EGL_DRAW),EGL_HEIGHT,&height);dimensions.width=width;dimensions.height=height;GLint bits=0,stencilBits=0;glGetIntegerv(GL_DEPTH_BITS,&bits);glGetIntegerv(GL_STENCIL_BITS,&stencilBits);if(bits){sourceDepth=dimensions;sourceDepth.format=stencilBits?GL_DEPTH24_STENCIL8:bits==16?GL_DEPTH_COMPONENT16:GL_DEPTH_COMPONENT24;}}
#endif
    if(dimensions.width<=0||dimensions.height<=0||uint64_t(dimensions.width)*dimensions.height>16*1024*1024)return fail("Diagnostic attachment size exceeds bounded coverage");
    if(sourceDepth.width&&(sourceDepth.width!=dimensions.width||sourceDepth.height!=dimensions.height))return fail("Diagnostic attachments need matching depth/color extents");
    glGenTextures(1,&color);glBindTexture(GL_TEXTURE_2D,color);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    GLint unpackBuffer=0;glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING,&unpackBuffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER,0);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,dimensions.width,dimensions.height,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER,unpackBuffer);
#else
    glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA8,dimensions.width,dimensions.height);
#endif
    glBindTexture(GL_TEXTURE_2D,oldTexture);glActiveTexture(active);
    glGenFramebuffers(1,&framebuffer);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,framebuffer);glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,color,0);const GLenum draw=GL_COLOR_ATTACHMENT0;glDrawBuffers(1,&draw);
    if(sourceDepth.width){glGenRenderbuffers(1,&depth);glBindRenderbuffer(GL_RENDERBUFFER,depth);glRenderbufferStorage(GL_RENDERBUFFER,sourceDepth.format,dimensions.width,dimensions.height);glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER,sourceDepth.format==GL_DEPTH24_STENCIL8||sourceDepth.format==GL_DEPTH32F_STENCIL8?GL_DEPTH_STENCIL_ATTACHMENT:GL_DEPTH_ATTACHMENT,GL_RENDERBUFFER,depth);glBindRenderbuffer(GL_RENDERBUFFER,oldRenderbuffer);}
    clear();if(glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)return fail("Diagnostic framebuffer is incomplete");
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    // A captured scissor would clip the depth copy before either comparison pass.
    glDisable(GL_SCISSOR_TEST);
#endif
    if(sourceDepth.width){glBlitFramebuffer(0,0,dimensions.width,dimensions.height,0,0,dimensions.width,dimensions.height,GL_DEPTH_BUFFER_BIT,GL_NEAREST);if(glGetError()!=GL_NO_ERROR)return fail("Exact pre-draw depth could not be copied to the diagnostic target");}
    glDisable(GL_SCISSOR_TEST);glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);glClearColor(0,0,0,0);glClear(GL_COLOR_BUFFER_BIT);if(scissor)glEnable(GL_SCISSOR_TEST);glDisable(GL_STENCIL_TEST);glDisable(GL_BLEND);glDepthMask(GL_FALSE);glUseProgram(program);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    glDisable(GL_FRAMEBUFFER_SRGB);
    glDisable(GL_COLOR_LOGIC_OP);
    glDisable(GL_DITHER);
    glPolygonMode(GL_FRONT_AND_BACK,GL_FILL);
#endif
    const auto rgba=glGetUniformLocation(program,"gfxrecon_diag_color");
    bool rendered=true;
    if(mode=="wire"){
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        glDisable(GL_PRIMITIVE_RESTART);
        if(gfxgl::versionAtLeast(4,3))glDisable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
#endif
        std::vector<uint32_t> edges;if(!wireIndices(mesh,directory,edges,error))rendered=false;
        else{glGenBuffers(1,&wireBuffer);glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,wireBuffer);glBufferData(GL_ELEMENT_ARRAY_BUFFER,GLsizeiptr(edges.size()*4),edges.data(),GL_STATIC_DRAW);glDisable(GL_DEPTH_TEST);glDisable(GL_CULL_FACE);glUniform4f(rgba,1,1,1,1);auto line=command;line["indices"]="0x0";line["type"]=GL_UNSIGNED_INT;rendered=execute(line,error,GL_LINES,GLsizei(edges.size()));}
    }else if(mode=="depth"){
        if(depthEnabled&&sourceDepth.width){glEnable(GL_DEPTH_TEST);glDepthFunc(inverse(GLenum(depthFunction)));glUniform4f(rgba,1,0,0,1);rendered=execute(command,error);glDepthFunc(GLenum(depthFunction));}
        else glDisable(GL_DEPTH_TEST);
        if(rendered){glUniform4f(rgba,0,1,0,1);rendered=execute(command,error);}
    }else{glDisable(GL_DEPTH_TEST);glUniform4f(rgba,1,1,1,1);rendered=execute(command,error);}
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER,oldElement);glUseProgram(originalProgram);glDepthFunc(GLenum(depthFunction));glDepthMask(depthMask);glColorMask(colorMask[0],colorMask[1],colorMask[2],colorMask[3]);glClearColor(clearColor[0],clearColor[1],clearColor[2],clearColor[3]);
    auto restore=[](GLenum cap,bool value){if(value)glEnable(cap);else glDisable(cap);};restore(GL_DEPTH_TEST,depthEnabled);restore(GL_STENCIL_TEST,stencil);restore(GL_BLEND,blend);restore(GL_CULL_FACE,cull);restore(GL_SCISSOR_TEST,scissor);
    glBindFramebuffer(GL_READ_FRAMEBUFFER,framebuffer);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,framebuffer);
    if(!rendered)return fail(error);handled=call.no;report["available"]=true;report["target_extent"]={dimensions.width,dimensions.height};report["method"]="Original vertex GLSL and actual VAO/instances; fragment body replaced; independent GPU target with exact pre-draw depth copy";
    report["limits"]="Fragment discard/custom depth/sample masks and source stencil are not emulated. Wireframe draws all assembled edges. Multisample, image/atomic/storage side effects and opaque monolithic vertices are unsupported.";
    report["elapsed_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();state["diagnostic"]=report;clear();return true;
}
}
