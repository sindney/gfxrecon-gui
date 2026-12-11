#include "gfx_gles_clone.hpp"
#include "glproc.hpp"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <vector>
#include <chrono>

namespace gfxgles {
namespace {
using Json=nlohmann::json;
#ifndef GFXRECON_DESKTOP_GL_INSPECTION
GLuint retainedOverride=0;
#endif
void clear(){while(glGetError()!=GL_NO_ERROR){}}
GLenum stage(const std::string& name){return name=="vertex"?GL_VERTEX_SHADER:name=="fragment"?GL_FRAGMENT_SHADER:0;}
bool copyUniform(GLuint original,GLint from,GLint to,GLenum type){
    GLfloat f[16]{};GLint i[16]{};GLuint u[4]{};
    switch(type){
    case GL_FLOAT:case GL_FLOAT_VEC2:case GL_FLOAT_VEC3:case GL_FLOAT_VEC4:
    case GL_FLOAT_MAT2:case GL_FLOAT_MAT3:case GL_FLOAT_MAT4:
    case GL_FLOAT_MAT2x3:case GL_FLOAT_MAT2x4:case GL_FLOAT_MAT3x2:case GL_FLOAT_MAT3x4:case GL_FLOAT_MAT4x2:case GL_FLOAT_MAT4x3:
        glGetUniformfv(original,from,f);break;
    case GL_UNSIGNED_INT:case GL_UNSIGNED_INT_VEC2:case GL_UNSIGNED_INT_VEC3:case GL_UNSIGNED_INT_VEC4:glGetUniformuiv(original,from,u);break;
    default:glGetUniformiv(original,from,i);break;
    }
    switch(type){
    case GL_FLOAT:glUniform1fv(to,1,f);break;case GL_FLOAT_VEC2:glUniform2fv(to,1,f);break;case GL_FLOAT_VEC3:glUniform3fv(to,1,f);break;case GL_FLOAT_VEC4:glUniform4fv(to,1,f);break;
    case GL_FLOAT_MAT2:glUniformMatrix2fv(to,1,GL_FALSE,f);break;case GL_FLOAT_MAT3:glUniformMatrix3fv(to,1,GL_FALSE,f);break;case GL_FLOAT_MAT4:glUniformMatrix4fv(to,1,GL_FALSE,f);break;
    case GL_FLOAT_MAT2x3:glUniformMatrix2x3fv(to,1,GL_FALSE,f);break;case GL_FLOAT_MAT2x4:glUniformMatrix2x4fv(to,1,GL_FALSE,f);break;
    case GL_FLOAT_MAT3x2:glUniformMatrix3x2fv(to,1,GL_FALSE,f);break;case GL_FLOAT_MAT3x4:glUniformMatrix3x4fv(to,1,GL_FALSE,f);break;
    case GL_FLOAT_MAT4x2:glUniformMatrix4x2fv(to,1,GL_FALSE,f);break;case GL_FLOAT_MAT4x3:glUniformMatrix4x3fv(to,1,GL_FALSE,f);break;
    case GL_INT_VEC2:case GL_BOOL_VEC2:glUniform2iv(to,1,i);break;case GL_INT_VEC3:case GL_BOOL_VEC3:glUniform3iv(to,1,i);break;case GL_INT_VEC4:case GL_BOOL_VEC4:glUniform4iv(to,1,i);break;
    case GL_UNSIGNED_INT:glUniform1uiv(to,1,u);break;case GL_UNSIGNED_INT_VEC2:glUniform2uiv(to,1,u);break;case GL_UNSIGNED_INT_VEC3:glUniform3uiv(to,1,u);break;case GL_UNSIGNED_INT_VEC4:glUniform4uiv(to,1,u);break;
    default:glUniform1iv(to,1,i);break; // integers, booleans, samplers and image units
    }return glGetError()==GL_NO_ERROR;
}
bool copyState(GLuint original,GLuint result,std::string& error){
    GLint count=0,maximum=0;glGetProgramiv(original,GL_ACTIVE_UNIFORMS,&count);glGetProgramiv(original,GL_ACTIVE_UNIFORM_MAX_LENGTH,&maximum);
    std::vector<char> name(std::max(maximum,1));
    for(GLint index=0;index<count;++index){
        GLsizei length=0;GLint elements=0;GLenum type=0;glGetActiveUniform(original,index,maximum,&length,&elements,&type,name.data());
        std::string base(name.data(),length);
        for(GLint element=0;element<elements;++element){auto label=base;const auto bracket=label.find("[0]");if(bracket!=std::string::npos)label.replace(bracket,3,"["+std::to_string(element)+"]");
            const auto from=glGetUniformLocation(original,label.c_str()),to=glGetUniformLocation(result,label.c_str());if(from<0||to<0)continue;
            // Reflection names the active array as a whole. Some GLES drivers
            // reject nonzero element names here despite valid element locations.
            const char* uniformName=base.c_str();GLuint newIndex=GL_INVALID_INDEX;glGetUniformIndices(result,1,&uniformName,&newIndex);GLint newType=0;
            if(newIndex==GL_INVALID_INDEX){error="Cannot identify replacement uniform "+label;return false;}glGetActiveUniformsiv(result,1,&newIndex,GL_UNIFORM_TYPE,&newType);
            if(GLenum(newType)!=type){error="Edited uniform changes the captured type: "+label;return false;}
            clear();if(!copyUniform(original,from,to,type)){error="Cannot preserve captured uniform "+label;return false;}
        }
    }
    glGetProgramiv(original,GL_ACTIVE_UNIFORM_BLOCKS,&count);
    for(GLint index=0;index<count;++index){GLint length=0,binding=0;glGetActiveUniformBlockiv(original,index,GL_UNIFORM_BLOCK_NAME_LENGTH,&length);
        std::vector<char> label(std::max(length,1));glGetActiveUniformBlockName(original,index,length,nullptr,label.data());const auto other=glGetUniformBlockIndex(result,label.data());if(other==GL_INVALID_INDEX)continue;
        glGetActiveUniformBlockiv(original,index,GL_UNIFORM_BLOCK_BINDING,&binding);glUniformBlockBinding(result,other,binding);
    }return glGetError()==GL_NO_ERROR;
}
}
unsigned cloneProgram(const Json& info,const Json& edits,bool positions,std::string& error,bool copyBindings,bool validateOutputs){
    const auto original=info.value("replay_program",GLuint{0});
    if(!original||!info.value("linked",false)){error="The selected executable is not a linked monolithic program";return 0;}
    if(info.value("separable",false)){error="Separable-stage overrides require stage-pipeline preservation";return 0;}
    for(auto it=edits.begin();it!=edits.end();++it){
        const auto& stages=info.at("stages");
        if(!it.value().is_string()||it.value().get_ref<const std::string&>().empty()||std::none_of(stages.begin(),stages.end(),[&](const auto& shader){return shader.value("stage",std::string{})==it.key()&&!shader.value("source",std::string{}).empty();})){
            error="Edited stage has no retained source association: "+it.key();return 0;
        }
    }
    if(!info.value("storage_blocks",Json::array()).empty()){error="Storage-block programs require explicit replacement binding/layout validation";return 0;}
    GLint old=0;glGetIntegerv(GL_CURRENT_PROGRAM,&old);GLuint result=glCreateProgram();bool vertex=false,fragment=false;
    for(const auto& shader:info.at("stages")){
        const auto name=shader.value("stage",std::string{});const auto kind=stage(name);auto source=shader.value("source",std::string{});
        if(edits.contains(name))source=edits.at(name).get<std::string>();
        if(!kind||source.empty()){error="Complete retained vertex/fragment GLSL is required; missing source for "+name;break;}
        vertex|=kind==GL_VERTEX_SHADER;fragment|=kind==GL_FRAGMENT_SHADER;
        const auto object=glCreateShader(kind);const auto* text=source.c_str();const GLint bytes=GLint(source.size());glShaderSource(object,1,&text,&bytes);glCompileShader(object);
        GLint okay=0;glGetShaderiv(object,GL_COMPILE_STATUS,&okay);
        if(!okay){char log[16384]{};glGetShaderInfoLog(object,sizeof(log),nullptr,log);error=name+" compiler:\n"+log;glDeleteShader(object);break;}
        glAttachShader(result,object);glDeleteShader(object);
    }
    if(error.empty()&&(!vertex||!fragment))error="The complete linked vertex and fragment source pair was not retained";
    if(error.empty()){
        for(const auto& attribute:info.value("attributes",Json::array()))if(attribute.value("array_element",0)==0&&attribute.value("matrix_column",0)==0&&attribute.value("location",-1)>=0)
            glBindAttribLocation(result,attribute.at("location").get<GLuint>(),attribute.at("name").get<std::string>().c_str());
        GLint count=0,maximum=0,mode=GL_INTERLEAVED_ATTRIBS;glGetProgramiv(original,GL_TRANSFORM_FEEDBACK_VARYINGS,&count);glGetProgramiv(original,GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH,&maximum);glGetProgramiv(original,GL_TRANSFORM_FEEDBACK_BUFFER_MODE,&mode);
        std::vector<std::string> names;std::vector<const char*> pointers;
        if(positions)names.push_back("gl_Position");
        else for(int index=0;index<count;++index){std::vector<char> text(std::max(maximum,1));GLsizei length=0;GLsizei size=0;GLenum type=0;glGetTransformFeedbackVarying(original,index,maximum,&length,&size,&type,text.data());names.emplace_back(text.data(),length);}
        for(const auto& name:names)pointers.push_back(name.c_str());if(!pointers.empty())glTransformFeedbackVaryings(result,GLsizei(pointers.size()),pointers.data(),positions?GL_INTERLEAVED_ATTRIBS:mode);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        if (validateOutputs) for (const auto& output : info.value("outputs", Json::array()))
            glBindFragDataLocationIndexed(result, output.at("location").get<GLuint>(),
                output.at("index").get<GLuint>(), output.at("name").get_ref<const std::string&>().c_str());
#endif
        glLinkProgram(result);GLint okay=0;glGetProgramiv(result,GL_LINK_STATUS,&okay);
        if(!okay){char log[16384]{};glGetProgramInfoLog(result,sizeof(log),nullptr,log);error=std::string("Program linker:\n")+log;}
        if(error.empty()){
            // Fragment outputs can be assigned at link; reject layout drift.
            if(validateOutputs)for(const auto& output:info.value("outputs",Json::array()))if(output.value("location",-1)>=0&&glGetFragDataLocation(result,output.at("name").get<std::string>().c_str())!=output.at("location").get<GLint>())error="Edited program changed a captured fragment output location";
            if(copyBindings){clear();glUseProgram(result);if(glGetError()!=GL_NO_ERROR)error="Replacement program cannot be bound while the captured transform feedback is active";
            else if(error.empty()&&!copyState(original,result,error)&&error.empty())error="Cannot preserve all native program bindings";}
        }
    }
    glUseProgram(old);clear();if(!error.empty()){glDeleteProgram(result);return 0;}return result;
}
#ifndef GFXRECON_DESKTOP_GL_INSPECTION
void finishShaderOverride(){if(retainedOverride){glUseProgram(0);glDeleteProgram(retainedOverride);retainedOverride=0;}}
void applyShaderOverride(Json& state){
    const auto* file=std::getenv("GFX_GLES_SHADER_OVERRIDE");if(!file)return;
    std::ifstream input(file);Json request=Json::parse(input,nullptr,false);Json report{{"success",false},{"scope","selected native draw"}};
    auto& info=state["program"];
    if(request.is_discarded()||!request.is_object()||request.value("schema",std::string{})!="gfx-gles-shader-override/1")report["error"]="Invalid GLES shader override request";
    else if(request.value("call",uint64_t{0})!=state.at("call").get<uint64_t>()||request.value("trace_program",uint64_t{0})!=info.value("trace_program",uint64_t{0})||request.value("share_group",uint64_t{0})!=info.value("share_group",uint64_t{0})||request.value("generation",uint64_t{0})!=info.value("generation",uint64_t{0}))report["error"]="Shader override belongs to another native call/program/share-group generation";
    else if(!request.contains("stages")||!request["stages"].is_object()||request["stages"].empty())report["error"]="No edited stage source supplied";
    else{
        std::string error;const auto program=cloneProgram(info,request.at("stages"),false,error,!request.value("compile_only",false));
        report["success"]=program!=0;report["compile_only"]=request.value("compile_only",false);report["error"]=error;
        if(program){if(request.value("compile_only",false))glDeleteProgram(program);else{glUseProgram(program);retainedOverride=program;report["replacement_replay_program"]=program;report["stages"]=request.at("stages");}}
    }state["shader_override"]=report;
}
void probeBinaryVertexStage(Json& state){
    const auto started=std::chrono::steady_clock::now();
    const auto info=state.value("effective_program",state["program"]);const auto original=info.value("replay_program",GLuint{0});
    Json report{{"supported",false},{"method","Public program-binary clone and separate vertex-stage validation"}};
    GLint oldProgram=0,oldPipeline=0;glGetIntegerv(GL_CURRENT_PROGRAM,&oldProgram);glGetIntegerv(GL_PROGRAM_PIPELINE_BINDING,&oldPipeline);
    GLuint vertex=0,fragment=0,pipeline=0,control=0;std::string error;
    GLint size=0;if(original)glGetProgramiv(original,GL_PROGRAM_BINARY_LENGTH,&size);
    if(!original||size<=0||size>32*1024*1024)error="No bounded retrievable program binary";
    if(error.empty()){
        std::vector<uint8_t> binary(size);GLsizei bytes=0;GLenum format=0;clear();glGetProgramBinary(original,size,&bytes,&format,binary.data());
        report["binary_bytes"]=bytes;report["binary_format"]=format;
        if(glGetError()!=GL_NO_ERROR||bytes<=0)error="Native program binary retrieval failed";
        else{
            vertex=glCreateProgram();glProgramParameteri(vertex,GL_PROGRAM_SEPARABLE,GL_TRUE);glProgramBinary(vertex,format,binary.data(),bytes);
            GLint linked=0,separable=0;glGetProgramiv(vertex,GL_LINK_STATUS,&linked);glGetProgramiv(vertex,GL_PROGRAM_SEPARABLE,&separable);report["separable_after_load"]=separable;
            if(!linked)error="The current driver rejected its own retrievable binary clone";
            else{
                if(!separable)glProgramParameteri(vertex,GL_PROGRAM_SEPARABLE,GL_TRUE);
                glGetProgramiv(vertex,GL_PROGRAM_SEPARABLE,&separable);report["separable_after_parameter"]=separable;
                clear();glUseProgram(vertex);if(glGetError()!=GL_NO_ERROR||!copyState(original,vertex,error)){if(error.empty())error="Cannot preserve binary-clone uniforms";}
                glUseProgram(oldProgram);
            }
        }
    }
    if(error.empty()){
        const char* source="#version 310 es\nprecision highp float;layout(location=0) out vec4 color;void main(){color=vec4(1,0,1,1);}";
        fragment=glCreateShaderProgramv(GL_FRAGMENT_SHADER,1,&source);GLint linked=0;glGetProgramiv(fragment,GL_LINK_STATUS,&linked);
        if(!linked)error="Separate debug fragment program did not link";
        else{
            glGenProgramPipelines(1,&pipeline);glBindProgramPipeline(pipeline);glUseProgram(0);clear();
            glUseProgramStages(pipeline,GL_VERTEX_SHADER_BIT,vertex);report["vertex_bind_error"]=glGetError();
            glUseProgramStages(pipeline,GL_FRAGMENT_SHADER_BIT,fragment);report["fragment_bind_error"]=glGetError();
            glValidateProgramPipeline(pipeline);GLint valid=0;glGetProgramPipelineiv(pipeline,GL_VALIDATE_STATUS,&valid);report["pipeline_valid"]=valid;
            report["pipeline_name"]=pipeline;report["vertex_program"]=vertex;report["fragment_program"]=fragment;report["validate_error"]=glGetError();
            char log[4096]{};glGetProgramPipelineInfoLog(pipeline,sizeof(log),nullptr,log);report["pipeline_log"]=log;
            report["supported"]=valid&&report.at("vertex_bind_error")==0&&report.at("fragment_bind_error")==0;
            const char* simple="#version 310 es\nvoid main(){gl_Position=vec4(0,0,0,1);}";control=glCreateShaderProgramv(GL_VERTEX_SHADER,1,&simple);
            GLint controlLinked=0;glGetProgramiv(control,GL_LINK_STATUS,&controlLinked);report["control_linked"]=controlLinked;
            clear();glUseProgramStages(pipeline,GL_VERTEX_SHADER_BIT,control);report["control_bind_error"]=glGetError();glValidateProgramPipeline(pipeline);valid=0;glGetProgramPipelineiv(pipeline,GL_VALIDATE_STATUS,&valid);report["source_control_valid"]=valid;report["control_validate_error"]=glGetError();
        }
    }
    report["error"]=error;glBindProgramPipeline(oldPipeline);glUseProgram(oldProgram);if(pipeline)glDeleteProgramPipelines(1,&pipeline);if(fragment)glDeleteProgram(fragment);if(control)glDeleteProgram(control);if(vertex)glDeleteProgram(vertex);clear();report["elapsed_ms"]=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();state["binary_stage_probe"]=report;
}
#endif
}
