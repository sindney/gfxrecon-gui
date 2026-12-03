// Capture actual vertex executable output in the replay context. This path is
// deliberately separate from host-side input decoding and never guesses GLSL.
#include "gfx_gles_clone.hpp"
#include "glproc.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>
namespace gfxgles {
void capturePostVs(nlohmann::json& state,const char* directory){
    using Json=nlohmann::json;auto& mesh=state["mesh"];Json result{{"available",false},{"clip_depth","negative_one_to_one"},{"origin","GLES device transform feedback"}};
    const auto stop=[&](const std::string& reason){result["unavailable"]=reason;mesh["post_vs"]=result;};
    if(!std::getenv("GFX_GLES_POSTVS")){result["requested"]=false;stop("Fetch post-VS to execute a bounded transform-feedback probe on the device.");return;}
    result["requested"]=true;
    if(!mesh.value("unavailable",std::string{}).empty()){stop(mesh.at("unavailable").get<std::string>());return;}
    auto info=state.value("effective_program",state["program"]);
    if(mesh.value("draw_id",0)>0)for(const auto& shader:info.at("stages"))if(shader.value("stage",std::string{})=="vertex"&&shader.value("source",std::string{}).find("gl_DrawID")!=std::string::npos){
        stop("This post-VS path requires explicit draw-ID specialization; the original multi-draw output and input buffers remain available.");return;
    }
    if(!info.value("source_available",false)){stop("The captured program binary has no retained vertex GLSL; input buffers remain available.");return;}
    for(const auto& shader:info.at("stages"))if(shader.value("stage",std::string{})!="vertex"&&shader.value("stage",std::string{})!="fragment"){
        stop("Geometry/tessellation/compute pipelines need a separate post-stage capture path");return;
    }
    for(const auto& uniform:info.value("uniforms",Json::array())){const auto type=uniform.value("type",std::string{});if(type.find("IMAGE")!=std::string::npos||type.find("ATOMIC")!=std::string::npos){stop("Image/atomic programs need isolated side-effect resources before vertex re-execution");return;}}
    if(!info.value("storage_blocks",Json::array()).empty()){stop("Storage-block programs need isolated side-effect resources before vertex re-execution");return;}
    GLboolean active=GL_FALSE;glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE,&active);if(active){stop("The captured draw already has active transform feedback");return;}
    GLint currentQuery=0;glGetQueryiv(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN,GL_CURRENT_QUERY,&currentQuery);if(currentQuery){stop("The captured draw already has an active transform-feedback query");return;}
    const auto count=mesh.value("count",uint64_t{0}),instances=mesh.value("instance_count",uint64_t{1});
    const auto* chosen=std::getenv("GFX_GLES_MESH_INSTANCE");const uint64_t instance=chosen?std::strtoull(chosen,nullptr,10):0;
    if(instance>=instances){stop("Requested post-VS instance is outside the actual draw");return;}
    constexpr uint64_t quota=32ull*1024*1024;
    const auto used=state.value("buffer_readback_bytes",uint64_t{0});const uint64_t remaining=used>=64ull*1024*1024?0:64ull*1024*1024-used;
    const auto budget=std::min<uint64_t>(quota,remaining);
    if(!count||count>budget/16||instance+1>budget/(count*16)){stop("Selected post-VS instance exceeds the bounded transform-feedback budget");return;}
    if(mesh.value("base_instance",uint64_t{0})!=0){stop("Base-instance post-VS needs the matching native draw extension");return;}
    const auto base=mesh.value("base_vertex",int64_t{0});GLint major=0,minor=0;glGetIntegerv(GL_MAJOR_VERSION,&major);glGetIntegerv(GL_MINOR_VERSION,&minor);
    if(base&&(major<3||(major==3&&minor<2))){stop("Base-vertex post-VS requires GLES 3.2 on this runner");return;}
    std::string error;Json edits=state.value("shader_override",Json::object()).value("stages",Json::object());
    const auto program=cloneProgram(info,edits,true,error);if(!program){stop(error);return;}
    GLint oldProgram=0,oldFeedback=0,oldBuffer=0;glGetIntegerv(GL_CURRENT_PROGRAM,&oldProgram);glGetIntegerv(GL_TRANSFORM_FEEDBACK_BINDING,&oldFeedback);glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING,&oldBuffer);
    const bool discard=glIsEnabled(GL_RASTERIZER_DISCARD)==GL_TRUE;GLuint feedback=0,buffer=0,query=0;
    while(glGetError()!=GL_NO_ERROR){}
    glGenTransformFeedbacks(1,&feedback);glBindTransformFeedback(GL_TRANSFORM_FEEDBACK,feedback);glGenBuffers(1,&buffer);glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER,buffer);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER,GLsizeiptr(count*(instance+1)*16),nullptr,GL_STREAM_READ);glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER,0,buffer);
    glGenQueries(1,&query);glUseProgram(program);glEnable(GL_RASTERIZER_DISCARD);
    if(glGetError()!=GL_NO_ERROR)error="Could not allocate/bind the isolated post-VS transform feedback";
    if(error.empty()){
        glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN,query);glBeginTransformFeedback(GL_POINTS);
        if(mesh.value("indexed",false)){
            const auto type=mesh.at("index_type").get<GLenum>();const auto* offset=reinterpret_cast<const void*>(uintptr_t(mesh.at("index_offset").get<uint64_t>()));
            if(base)glDrawElementsInstancedBaseVertex(GL_POINTS,GLsizei(count),type,offset,GLsizei(instance+1),GLint(base));
            else glDrawElementsInstanced(GL_POINTS,GLsizei(count),type,offset,GLsizei(instance+1));
        }else glDrawArraysInstanced(GL_POINTS,mesh.value("first",GLint{0}),GLsizei(count),GLsizei(instance+1));
        glEndTransformFeedback();glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
        if(glGetError()!=GL_NO_ERROR)error="The original vertex executable could not be captured with transform feedback";
        else{
            glFinish();GLuint written=0;glGetQueryObjectuiv(query,GL_QUERY_RESULT,&written);
            result["written_vertices"]=written;result["requested_vertices"]=count;result["query_error"]=glGetError();
            GLint varyings=0;glGetProgramiv(program,GL_TRANSFORM_FEEDBACK_VARYINGS,&varyings);result["linked_feedback_varyings"]=varyings;
            if(varyings){char label[256]{};GLsizei size=0;GLenum type=0;glGetTransformFeedbackVarying(program,0,sizeof(label),nullptr,&size,&type,label);result["feedback_varying"]={{"name",label},{"size",size},{"type",type}};}
            if(!written||written%(instance+1)||written>count*(instance+1))error="Post-VS output count is inconsistent with the selected input draw";
            else{
                const auto vertices=written/(instance+1),bytes=uint64_t(vertices)*16;const auto* data=static_cast<const uint8_t*>(glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER,GLintptr(bytes*instance),GLsizeiptr(bytes),GL_MAP_READ_BIT));
                if(!data)error="Cannot read the actual post-VS feedback buffer";
                else{
                    const std::string file="buffer-postvs.bin";std::ofstream output(std::string(directory)+"/"+file,std::ios::binary);output.write(reinterpret_cast<const char*>(data),bytes);output.close();
                    if(glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER)!=GL_TRUE||!output)error="Cannot publish a complete post-VS readback";
                    else{result["available"]=true;result["file"]=file;result["vertices"]=vertices;result["instance"]=instance;result["bytes"]=bytes;
                        state["buffers"].push_back({{"file",file},{"bytes",bytes},{"role","postVS"},{"category","mesh"},{"api","gles"}});}
                }
            }
        }
    }
    glUseProgram(oldProgram);if(!discard)glDisable(GL_RASTERIZER_DISCARD);glBindTransformFeedback(GL_TRANSFORM_FEEDBACK,oldFeedback);glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER,oldBuffer);
    glDeleteQueries(1,&query);glDeleteBuffers(1,&buffer);glDeleteTransformFeedbacks(1,&feedback);glDeleteProgram(program);while(glGetError()!=GL_NO_ERROR){}
    if(!error.empty())stop(error);else mesh["post_vs"]=result;
}
}
