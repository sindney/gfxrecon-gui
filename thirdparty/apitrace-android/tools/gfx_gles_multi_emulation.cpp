// Explicit artifact opt-in only. Used for portable/coalesced fixtures on GLES
// drivers that expose non-null but unadvertised/no-op multi-draw entry points.
// Rendering uses real public single-draw commands; no source/image substitution.
#include "gfx_gles_state.hpp"
#include "glproc.hpp"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <string>
namespace gfxgles {
namespace {
bool permitted=false;
[[noreturn]] void failed(const char* reason){fprintf(stderr,"multi_draw_emulation_failed: %s\n",reason);std::exit(2);}
void validate(GLsizei count){if(!permitted)failed("Retained vertex GLSL without draw-ID extension access is required for explicit multi-draw emulation");if(count<0||count>65536)failed("Command count exceeds bounded emulation coverage");}
void arrays(GLenum mode,const GLint* first,const GLsizei* counts,GLsizei count){validate(count);if(count&&(!first||!counts))failed("Missing direct command arrays");for(GLsizei i=0;i<count;++i)glDrawArrays(mode,first[i],counts[i]);}
void elements(GLenum mode,const GLsizei* counts,GLenum type,const void*const* indices,GLsizei count){validate(count);if(count&&(!counts||!indices))failed("Missing element command arrays");for(GLsizei i=0;i<count;++i)glDrawElements(mode,counts[i],type,indices[i]);}
void elementsBase(GLenum mode,const GLsizei* counts,GLenum type,const void*const* indices,GLsizei count,const GLint* bases){validate(count);if(count&&(!counts||!indices||!bases))failed("Missing base-vertex command arrays");for(GLsizei i=0;i<count;++i)glDrawElementsBaseVertex(mode,counts[i],type,indices[i],bases[i]);}
void indirect(GLenum mode,GLenum type,const void* address,GLsizei count,GLsizei stride,bool indexed){
    validate(count);const size_t bytes=indexed?20:16;if(stride<0||(stride&&(stride%4||size_t(stride)<bytes)))failed("Invalid indirect stride");
    GLint buffer=0;glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING,&buffer);if(count&&!buffer)failed("A GPU indirect buffer is required");const auto offset=reinterpret_cast<uintptr_t>(address),step=stride?size_t(stride):bytes;
    for(GLsizei i=0;i<count;++i){if(uintptr_t(i)>(UINTPTR_MAX-offset)/step)failed("Indirect address overflow");const auto* command=reinterpret_cast<const void*>(offset+size_t(i)*step);
        if(indexed)glDrawElementsIndirect(mode,type,command);else glDrawArraysIndirect(mode,command);}
}
void arraysIndirect(GLenum mode,const void* commands,GLsizei count,GLsizei stride){indirect(mode,0,commands,count,stride,false);}
void elementsIndirect(GLenum mode,GLenum type,const void* commands,GLsizei count,GLsizei stride){indirect(mode,type,commands,count,stride,true);}
}
void configureMultiDrawEmulation(unsigned thread,const nlohmann::json& supplied){
    const auto info=supplied.empty()?recordedProgram(thread):supplied;permitted=false;
    GLint live=info.value("replay_program",GLint{0});if(!live)glGetIntegerv(GL_CURRENT_PROGRAM,&live);if(!live)return;GLint linked=0;glGetProgramiv(GLuint(live),GL_LINK_STATUS,&linked);if(!linked)return;
    for(const auto& shader:info.value("stages",nlohmann::json::array()))if(shader.value("stage",std::string{})=="vertex"){
        const auto text=shader.value("source",std::string{});permitted=!text.empty()&&text.find("gl_DrawID")==std::string::npos&&text.find("GL_ANGLE_multi_draw")==std::string::npos&&text.find("GL_EXT_shader_draw_parameters")==std::string::npos&&text.find("GL_ARB_shader_draw_parameters")==std::string::npos;
    }
}
void* multiDrawEmulationProc(const char* name){
    static const bool enabled=std::getenv("GFX_GLES_EMULATE_MULTI_DRAW")!=nullptr;if(!enabled)return nullptr;
    if(!strcmp(name,"glMultiDrawArrays")||!strcmp(name,"glMultiDrawArraysEXT"))return reinterpret_cast<void*>(&arrays);
    if(!strcmp(name,"glMultiDrawElements")||!strcmp(name,"glMultiDrawElementsEXT"))return reinterpret_cast<void*>(&elements);
    if(!strcmp(name,"glMultiDrawElementsBaseVertex")||!strcmp(name,"glMultiDrawElementsBaseVertexEXT"))return reinterpret_cast<void*>(&elementsBase);
    if(!strcmp(name,"glMultiDrawArraysIndirect")||!strcmp(name,"glMultiDrawArraysIndirectEXT"))return reinterpret_cast<void*>(&arraysIndirect);
    if(!strcmp(name,"glMultiDrawElementsIndirect")||!strcmp(name,"glMultiDrawElementsIndirectEXT"))return reinterpret_cast<void*>(&elementsIndirect);
    return nullptr;
}
}
