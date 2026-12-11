// Query before any terminal readback changes GL bindings. All object handles in
// queried state are replay handles, scoped by the native GL context.
#include "gfx_gles_state.hpp"
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
#include "gfx_gl_inspect.hpp"
#else
#include <EGL/egl.h>
#endif
#include "glproc.hpp"
#include "glstate.hpp"
#include "trace_model.hpp"
#include <algorithm>
#include <cstdio>
#include <set>
#include <map>
#include <string>
#include <vector>

unsigned gfxGlesMappedProgram(unsigned original);
namespace gfxgles {
namespace {
using Json=nlohmann::json;
std::string hex(uint64_t value){char text[24];snprintf(text,sizeof(text),"0x%llx",static_cast<unsigned long long>(value));return text;}
void clear(){while(glGetError()!=GL_NO_ERROR){}}
std::string name(GLenum value){return value<2?std::to_string(value):glstate::enumToString(value);}
Json integers(GLenum key,unsigned count=1){
    std::vector<GLint> values(count);clear();glGetIntegerv(key,values.data());if(glGetError()!=GL_NO_ERROR)return nullptr;
    if(count==1)return values[0];return values;
}
Json floats(GLenum key,unsigned count=1){
    std::vector<GLfloat> values(count);clear();glGetFloatv(key,values.data());if(glGetError()!=GL_NO_ERROR)return nullptr;
    if(count==1)return values[0];return values;
}
Json enabled(GLenum key){clear();const auto result=glIsEnabled(key);return glGetError()==GL_NO_ERROR?Json(result==GL_TRUE):Json(nullptr);}
Json enumeration(GLenum key){const auto value=integers(key);return value.is_number_integer()?Json(name(GLenum(value.get<int>()))):Json(nullptr);}
GLint integer(GLenum key){const auto value=integers(key);return value.is_number_integer()?value.get<GLint>():0;}
GLint programInt(GLuint program,GLenum key){GLint value=0;clear();glGetProgramiv(program,key,&value);return glGetError()==GL_NO_ERROR?value:0;}
std::vector<std::string> references(GLuint program,GLenum interface,GLuint index,bool extended){
    const GLenum properties[]{GL_REFERENCED_BY_VERTEX_SHADER,GL_REFERENCED_BY_FRAGMENT_SHADER,GL_REFERENCED_BY_COMPUTE_SHADER,
        GL_REFERENCED_BY_GEOMETRY_SHADER,GL_REFERENCED_BY_TESS_CONTROL_SHADER,GL_REFERENCED_BY_TESS_EVALUATION_SHADER};
    const char* names[]{"vertex","fragment","compute","geometry","tessellationControl","tessellationEvaluation"};
    GLint flags[6]{};const auto count=extended?6:3;clear();glGetProgramResourceiv(program,interface,index,count,properties,count,nullptr,flags);
    std::vector<std::string> result;if(glGetError()!=GL_NO_ERROR)return result;for(int i=0;i<count;++i)if(flags[i])result.push_back(names[i]);return result;
}
unsigned components(GLenum type){
    switch(type){
    case GL_FLOAT_VEC2:case GL_INT_VEC2:case GL_UNSIGNED_INT_VEC2:case GL_BOOL_VEC2:return 2;
    case GL_FLOAT_VEC3:case GL_INT_VEC3:case GL_UNSIGNED_INT_VEC3:case GL_BOOL_VEC3:return 3;
    case GL_FLOAT_VEC4:case GL_INT_VEC4:case GL_UNSIGNED_INT_VEC4:case GL_BOOL_VEC4:case GL_FLOAT_MAT2:return 4;
    case GL_FLOAT_MAT3:return 9;case GL_FLOAT_MAT4:return 16;
    case GL_FLOAT_MAT2x3:case GL_FLOAT_MAT3x2:return 6;
    case GL_FLOAT_MAT2x4:case GL_FLOAT_MAT4x2:return 8;
    case GL_FLOAT_MAT3x4:case GL_FLOAT_MAT4x3:return 12;
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    case GL_DOUBLE_VEC2:return 2;
    case GL_DOUBLE_VEC3:return 3;
    case GL_DOUBLE_VEC4:case GL_DOUBLE_MAT2:return 4;
    case GL_DOUBLE_MAT3:return 9;case GL_DOUBLE_MAT4:return 16;
    case GL_DOUBLE_MAT2x3:case GL_DOUBLE_MAT3x2:return 6;
    case GL_DOUBLE_MAT2x4:case GL_DOUBLE_MAT4x2:return 8;
    case GL_DOUBLE_MAT3x4:case GL_DOUBLE_MAT4x3:return 12;
#endif
    default:return 1;
    }
}
bool unsignedType(GLenum type){return type==GL_UNSIGNED_INT||type==GL_UNSIGNED_INT_VEC2||type==GL_UNSIGNED_INT_VEC3||type==GL_UNSIGNED_INT_VEC4;}
bool integerType(GLenum type){
    const auto label=name(type);if(label.find("SAMPLER")!=std::string::npos||label.find("IMAGE")!=std::string::npos)return true;
    return type==GL_INT||type==GL_INT_VEC2||type==GL_INT_VEC3||type==GL_INT_VEC4||type==GL_BOOL||type==GL_BOOL_VEC2||type==GL_BOOL_VEC3||type==GL_BOOL_VEC4||
        (type>=GL_SAMPLER_2D&&type<=GL_SAMPLER_CUBE)||type==GL_SAMPLER_2D_SHADOW||type==GL_SAMPLER_2D_ARRAY||type==GL_SAMPLER_2D_ARRAY_SHADOW||type==GL_SAMPLER_CUBE_SHADOW||
        (type>=GL_INT_SAMPLER_2D&&type<=GL_UNSIGNED_INT_SAMPLER_BUFFER)||type==GL_SAMPLER_2D_MULTISAMPLE||type==GL_INT_SAMPLER_2D_MULTISAMPLE||type==GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE;
}
Json uniformValue(GLuint program,GLint location,GLenum type){
    if(location<0)return nullptr;const auto count=components(type);clear();
    if(unsignedType(type)){std::vector<GLuint> values(count);glGetUniformuiv(program,location,values.data());return glGetError()==GL_NO_ERROR?Json(values):Json(nullptr);}
    if(integerType(type)){std::vector<GLint> values(count);glGetUniformiv(program,location,values.data());return glGetError()==GL_NO_ERROR?Json(values):Json(nullptr);}
    std::vector<GLfloat> values(count);glGetUniformfv(program,location,values.data());return glGetError()==GL_NO_ERROR?Json(values):Json(nullptr);
}
Json indexedBuffer(GLenum binding,GLenum start,GLenum size,GLuint index){
    GLint object=0;GLint64 offset=0,bytes=0;clear();glGetIntegeri_v(binding,index,&object);glGetInteger64i_v(start,index,&offset);glGetInteger64i_v(size,index,&bytes);
    if(glGetError()!=GL_NO_ERROR)return nullptr;
    return {{"replay_buffer",object},{"offset",offset},{"bytes",bytes}};
}
unsigned columns(GLenum type){switch(type){case GL_FLOAT_MAT2:case GL_FLOAT_MAT2x3:case GL_FLOAT_MAT2x4:return 2;case GL_FLOAT_MAT3:case GL_FLOAT_MAT3x2:case GL_FLOAT_MAT3x4:return 3;case GL_FLOAT_MAT4:case GL_FLOAT_MAT4x2:case GL_FLOAT_MAT4x3:return 4;default:return 1;}}
Json attributes(GLuint program,bool separate){
    Json result=Json::array();const auto count=std::min(programInt(program,GL_ACTIVE_ATTRIBUTES),128);const auto maximum=programInt(program,GL_ACTIVE_ATTRIBUTE_MAX_LENGTH);
    if(maximum<=0||maximum>65536)return result;std::vector<char> text(maximum+1);
    for(GLint i=0;i<count;++i){
        GLsizei length=0;GLint elements=0;GLenum type=0;glGetActiveAttrib(program,i,maximum,&length,&elements,&type,text.data());
        const std::string label(text.data(),length);const auto firstLocation=glGetAttribLocation(program,label.c_str());
        const auto locations=columns(type);
        for(GLint element=0;element<std::min(elements,128);++element)for(unsigned column=0;column<locations;++column){
        const auto location=firstLocation<0?-1:firstLocation+element*locations+column;if(location>=integer(GL_MAX_VERTEX_ATTRIBS))continue;
        Json row{{"name",label},{"location",location},{"shader_type",name(type)},{"array_size",elements},{"array_element",element},{"matrix_column",column}};
        if(location>=0){
            auto get=[&](GLenum key)->Json{GLint value=0;clear();glGetVertexAttribiv(location,key,&value);return glGetError()==GL_NO_ERROR?Json(value):Json(nullptr);};
            row["enabled"]=get(GL_VERTEX_ATTRIB_ARRAY_ENABLED);row["components"]=get(GL_VERTEX_ATTRIB_ARRAY_SIZE);row["normalized"]=get(GL_VERTEX_ATTRIB_ARRAY_NORMALIZED);
            row["integer"]=get(GL_VERTEX_ATTRIB_ARRAY_INTEGER);row["type"]=get(GL_VERTEX_ATTRIB_ARRAY_TYPE);row["stride"]=get(GL_VERTEX_ATTRIB_ARRAY_STRIDE);
            row["storage_type"]=row["type"].is_number_integer()?Json(name(row["type"].get<GLenum>())):Json(nullptr);
            row["replay_buffer"]=get(GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING);row["divisor"]=get(GL_VERTEX_ATTRIB_ARRAY_DIVISOR);
            void* pointer=nullptr;clear();glGetVertexAttribPointerv(location,GL_VERTEX_ATTRIB_ARRAY_POINTER,&pointer);
            row["legacy_pointer_or_offset"]=glGetError()==GL_NO_ERROR?Json(hex(reinterpret_cast<uintptr_t>(pointer))):Json(nullptr);
            if(unsignedType(type)){GLuint values[4]{};glGetVertexAttribIuiv(location,GL_CURRENT_VERTEX_ATTRIB,values);row["constant_value"]={values[0],values[1],values[2],values[3]};row["constant_integer"]=true;row["constant_unsigned"]=true;}
            else if(integerType(type)){GLint values[4]{};glGetVertexAttribIiv(location,GL_CURRENT_VERTEX_ATTRIB,values);row["constant_value"]={values[0],values[1],values[2],values[3]};row["constant_integer"]=true;row["constant_unsigned"]=false;}
            else{GLfloat values[4]{};glGetVertexAttribfv(location,GL_CURRENT_VERTEX_ATTRIB,values);row["constant_value"]={values[0],values[1],values[2],values[3]};}
            row["binding_offset"]=reinterpret_cast<uintptr_t>(pointer);row["relative_offset"]=0;
            const auto storage=row["type"].is_number_integer()?row["type"].get<GLenum>():GL_FLOAT;
            const auto scalarBytes=storage==GL_BYTE||storage==GL_UNSIGNED_BYTE?1:storage==GL_SHORT||storage==GL_UNSIGNED_SHORT||storage==GL_HALF_FLOAT?2:4;
            row["binding_stride"]=row["stride"].is_number_integer()&&row["stride"].get<int>()?row["stride"]:Json((storage==GL_INT_2_10_10_10_REV||storage==GL_UNSIGNED_INT_2_10_10_10_REV)?4:scalarBytes*row.value("components",4));
            if(separate){
                row["binding"]=get(GL_VERTEX_ATTRIB_BINDING);row["relative_offset"]=get(GL_VERTEX_ATTRIB_RELATIVE_OFFSET);
                if(row["binding"].is_number_integer()){
                    const auto binding=row["binding"].get<GLuint>();GLint stride=0,divisor=0;GLint64 offset=0;clear();
                    glGetIntegeri_v(GL_VERTEX_BINDING_STRIDE,binding,&stride);glGetIntegeri_v(GL_VERTEX_BINDING_DIVISOR,binding,&divisor);glGetInteger64i_v(GL_VERTEX_BINDING_OFFSET,binding,&offset);
                    if(glGetError()==GL_NO_ERROR){row["binding_stride"]=stride;row["binding_offset"]=offset;row["binding_divisor"]=divisor;}
                }
            }
        }result.push_back(row);
        }
    }return result;
}
Json uniforms(GLuint program,bool interfaces,bool extended,std::set<std::string>& stages){
    Json result=Json::array();const auto count=std::min(programInt(program,GL_ACTIVE_UNIFORMS),2048);const auto maximum=programInt(program,GL_ACTIVE_UNIFORM_MAX_LENGTH);
    if(maximum<=0||maximum>65536)return result;std::vector<char> text(maximum+1);
    for(GLint i=0;i<count;++i){
        GLsizei length=0;GLint elements=0;GLenum type=0;glGetActiveUniform(program,i,maximum,&length,&elements,&type,text.data());
        const std::string label(text.data(),length);const auto location=glGetUniformLocation(program,label.c_str());
        Json row{{"name",label},{"type",name(type)},{"array_size",elements},{"location",location},{"first_element_values",uniformValue(program,location,type)}};
        const GLuint index=i;
        for(const auto& property:{std::pair<GLenum,const char*>{GL_UNIFORM_BLOCK_INDEX,"block_index"},{GL_UNIFORM_OFFSET,"offset"},{GL_UNIFORM_ARRAY_STRIDE,"array_stride"},{GL_UNIFORM_MATRIX_STRIDE,"matrix_stride"},{GL_UNIFORM_IS_ROW_MAJOR,"row_major"}}){
            GLint value=0;clear();glGetActiveUniformsiv(program,1,&index,property.first,&value);if(glGetError()==GL_NO_ERROR)row[property.second]=value;
        }
        if(interfaces){const auto refs=references(program,GL_UNIFORM,index,extended);row["referenced_by"]=refs;stages.insert(refs.begin(),refs.end());}
        result.push_back(row);
    }return result;
}
Json blocks(GLuint program,bool interfaces,bool extended,std::set<std::string>& stages){
    Json result=Json::array();const auto count=std::min(programInt(program,GL_ACTIVE_UNIFORM_BLOCKS),128);
    for(GLint i=0;i<count;++i){
        GLint length=0,binding=0,size=0;glGetActiveUniformBlockiv(program,i,GL_UNIFORM_BLOCK_NAME_LENGTH,&length);if(length<=0||length>65536)continue;
        std::vector<char> text(length+1);glGetActiveUniformBlockName(program,i,length,nullptr,text.data());
        glGetActiveUniformBlockiv(program,i,GL_UNIFORM_BLOCK_BINDING,&binding);glGetActiveUniformBlockiv(program,i,GL_UNIFORM_BLOCK_DATA_SIZE,&size);
        Json row{{"name",text.data()},{"index",i},{"binding",binding},{"layout_bytes",size},{"range",indexedBuffer(GL_UNIFORM_BUFFER_BINDING,GL_UNIFORM_BUFFER_START,GL_UNIFORM_BUFFER_SIZE,binding)}};
        if(interfaces){const auto refs=references(program,GL_UNIFORM_BLOCK,i,extended);row["referenced_by"]=refs;stages.insert(refs.begin(),refs.end());}
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        else {
            const GLenum properties[]{GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER,GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER,
                GL_UNIFORM_BLOCK_REFERENCED_BY_GEOMETRY_SHADER,GL_UNIFORM_BLOCK_REFERENCED_BY_TESS_CONTROL_SHADER,GL_UNIFORM_BLOCK_REFERENCED_BY_TESS_EVALUATION_SHADER};
            const char* names[]{"vertex","fragment","geometry","tessellationControl","tessellationEvaluation"};
            Json refs=Json::array();
            for(int stage=0;stage<(extended?5:3);++stage){
                GLint used=0;glGetActiveUniformBlockiv(program,i,properties[stage],&used);
                if(used)refs.push_back(names[stage]);
            }
            row["referenced_by"]=std::move(refs);
        }
#endif
        result.push_back(row);
    }return result;
}
Json interfaceRows(GLuint program,GLenum interface,bool extended,std::set<std::string>& stages){
    GLint count=0,maximum=0;clear();glGetProgramInterfaceiv(program,interface,GL_ACTIVE_RESOURCES,&count);glGetProgramInterfaceiv(program,interface,GL_MAX_NAME_LENGTH,&maximum);
    Json result=Json::array();if(glGetError()!=GL_NO_ERROR||maximum<=0||maximum>65536)return result;std::vector<char> text(maximum+1);
    for(GLint index=0;index<std::min(count,256);++index){
        GLsizei length=0;glGetProgramResourceName(program,interface,index,maximum,&length,text.data());Json row{{"name",std::string(text.data(),length)},{"index",index}};
        if(interface==GL_SHADER_STORAGE_BLOCK){
            const GLenum props[]{GL_BUFFER_BINDING,GL_BUFFER_DATA_SIZE};GLint values[2]{};glGetProgramResourceiv(program,interface,index,2,props,2,nullptr,values);
            row["binding"]=values[0];row["layout_bytes"]=values[1];row["range"]=indexedBuffer(GL_SHADER_STORAGE_BUFFER_BINDING,GL_SHADER_STORAGE_BUFFER_START,GL_SHADER_STORAGE_BUFFER_SIZE,values[0]);
            const auto refs=references(program,interface,index,extended);row["referenced_by"]=refs;stages.insert(refs.begin(),refs.end());
        }else{
            const GLenum props[]{GL_TYPE,GL_LOCATION,GL_ARRAY_SIZE};GLint values[3]{};glGetProgramResourceiv(program,interface,index,3,props,3,nullptr,values);
            row["type"]=name(values[0]);row["location"]=values[1];row["array_size"]=values[2];
        }result.push_back(row);
    }return result;
}
Json samplers(GLuint program,const Json& uniforms,bool objects){
    Json result=Json::array();const auto active=integer(GL_ACTIVE_TEXTURE);
    for(const auto& uniform:uniforms){
        const auto type=uniform.value("type",std::string{});GLenum target=0,binding=0;
        if(type.find("SAMPLER")==std::string::npos)continue;
        if(type.find("2D_ARRAY")!=std::string::npos){target=GL_TEXTURE_2D_ARRAY;binding=GL_TEXTURE_BINDING_2D_ARRAY;}
        #ifdef GFXRECON_DESKTOP_GL_INSPECTION
        else if(type.find("CUBE_MAP_ARRAY")!=std::string::npos||type.find("CUBE_ARRAY")!=std::string::npos){target=GL_TEXTURE_CUBE_MAP_ARRAY;binding=GL_TEXTURE_BINDING_CUBE_MAP_ARRAY;}
        else if(type.find("2D_RECT")!=std::string::npos){target=GL_TEXTURE_RECTANGLE;binding=GL_TEXTURE_BINDING_RECTANGLE;}
        else if(type.find("1D_ARRAY")!=std::string::npos){target=GL_TEXTURE_1D_ARRAY;binding=GL_TEXTURE_BINDING_1D_ARRAY;}
        else if(type.find("1D")!=std::string::npos){target=GL_TEXTURE_1D;binding=GL_TEXTURE_BINDING_1D;}
        else if(type.find("2D_MULTISAMPLE_ARRAY")!=std::string::npos){target=GL_TEXTURE_2D_MULTISAMPLE_ARRAY;binding=GL_TEXTURE_BINDING_2D_MULTISAMPLE_ARRAY;}
        else if(type.find("2D_MULTISAMPLE")!=std::string::npos){target=GL_TEXTURE_2D_MULTISAMPLE;binding=GL_TEXTURE_BINDING_2D_MULTISAMPLE;}
#endif
        else if(type.find("CUBE")!=std::string::npos){target=GL_TEXTURE_CUBE_MAP;binding=GL_TEXTURE_BINDING_CUBE_MAP;}
        else if(type.find("3D")!=std::string::npos){target=GL_TEXTURE_3D;binding=GL_TEXTURE_BINDING_3D;}
        else if(type.find("EXTERNAL")!=std::string::npos){target=0x8D65;binding=0x8D67;}
        else if(type.find("2D")!=std::string::npos&&type.find("MULTISAMPLE")==std::string::npos){target=GL_TEXTURE_2D;binding=GL_TEXTURE_BINDING_2D;}
        if(!target)continue;
        const auto base=uniform.at("name").get<std::string>();
        for(int element=0;element<std::min(uniform.value("array_size",1),64);++element){
            auto text=base;const auto bracket=text.find("[0]");if(bracket!=std::string::npos)text.replace(bracket,3,"["+std::to_string(element)+"]");
            const auto location=glGetUniformLocation(program,text.c_str());if(location<0)continue;GLint unit=0;glGetUniformiv(program,location,&unit);
            if(unit<0||unit>=integer(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS))continue;glActiveTexture(GL_TEXTURE0+unit);
            const auto texture=integers(binding);GLint sampler=0;if(objects)glGetIntegeri_v(GL_SAMPLER_BINDING,unit,&sampler);
            Json row{{"uniform",text},{"array_index",element},{"unit",unit},{"target",name(target)},{"texture_target",target},{"replay_texture",texture},{"replay_sampler",sampler},{"referenced_by",uniform.value("referenced_by",Json::array())}};
            if(texture.is_number_integer()&&texture.get<int>()!=0){
                for(const auto& prop:{std::pair<GLenum,const char*>{GL_TEXTURE_MIN_FILTER,"min_filter"},{GL_TEXTURE_MAG_FILTER,"mag_filter"},{GL_TEXTURE_WRAP_S,"wrap_s"},{GL_TEXTURE_WRAP_T,"wrap_t"},{GL_TEXTURE_WRAP_R,"wrap_r"},{GL_TEXTURE_COMPARE_MODE,"compare_mode"},{GL_TEXTURE_COMPARE_FUNC,"compare_function"}}){
                    GLint value=0;clear();if(sampler)glGetSamplerParameteriv(sampler,prop.first,&value);else glGetTexParameteriv(target,prop.first,&value);row[prop.second]=glGetError()==GL_NO_ERROR?Json(name(value)):Json(nullptr);
                }
                GLint base=0,maximum=0;clear();glGetTexParameteriv(target,GL_TEXTURE_BASE_LEVEL,&base);row["base_level"]=glGetError()==GL_NO_ERROR?Json(base):Json(nullptr);
                clear();glGetTexParameteriv(target,GL_TEXTURE_MAX_LEVEL,&maximum);row["max_level_parameter"]=glGetError()==GL_NO_ERROR?Json(maximum):Json(nullptr);
            }result.push_back(row);
        }
    }glActiveTexture(active);clear();return result;
}
Json attachments(GLint framebuffer){
    Json result=Json::array();if(!framebuffer)return result;
    const auto maximum=std::min(integer(GL_MAX_COLOR_ATTACHMENTS),16);
    for(int i=0;i<maximum+2;++i){
        const auto attachment=i<maximum?GL_COLOR_ATTACHMENT0+i:i==maximum?GL_DEPTH_ATTACHMENT:GL_STENCIL_ATTACHMENT;
        GLint type=0,object=0;clear();glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&type);
        if(glGetError()!=GL_NO_ERROR||type==GL_NONE)continue;glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&object);
        Json row{{"aspect",i<maximum?"COLOR":i==maximum?"DEPTH":"STENCIL"},{"location",i<maximum?i:0},{"replay_object",object},{"object_type",name(type)}};
        if(type==GL_TEXTURE){
            for(const auto& prop:{std::pair<GLenum,const char*>{GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL,"mip"},{GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER,"layer"},{GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE,"cube_face"}}){
                GLint value=0;clear();glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,prop.first,&value);if(glGetError()==GL_NO_ERROR)row[prop.second]=value;
            }
        }result.push_back(row);
    }return result;
}
Json draw(const trace::Call& call){
    Json result{{"function",call.name()},{"native_call",call.no},{"thread",call.thread_id},{"parameters",Json::object()}};
    const std::set<std::string> scalar{"mode","type","count","first","instancecount","primcount","drawcount","basevertex","baseinstance","stride","start","end","num_groups_x","num_groups_y","num_groups_z"};
    for(size_t i=0;i<call.args.size();++i){
        const std::string key=call.sig->arg_names[i];const auto& value=call.arg(unsigned(i));
        if(scalar.count(key)&&!value.toArray())result["parameters"][key]=value.toSInt();
        else if(key=="indices"||key=="indirect"){
            if(const auto* blob=value.toBlob())result["parameters"][key]={{"recorded_client_bytes",blob->size}};
            else if(!value.toArray())result["parameters"][key]=hex(value.toUInt());
        }
    }return result;
}
Json describeProgram(GLuint program,Json provenance,bool interfaces,bool extended){
    Json info=std::move(provenance);info["replay_program"]=program;info["linked"]=program?Json(programInt(program,GL_LINK_STATUS)!=0):Json(nullptr);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    const bool separatePrograms=gfxgl::versionAtLeast(4,1);
    info["separable"]=program&&separatePrograms&&programInt(program,GL_PROGRAM_SEPARABLE)!=0;
    info["retrievable_binary_bytes"]=program&&separatePrograms?programInt(program,GL_PROGRAM_BINARY_LENGTH):0;
#else
    info["separable"]=program?Json(programInt(program,GL_PROGRAM_SEPARABLE)!=0):Json(nullptr);info["retrievable_binary_bytes"]=program?programInt(program,GL_PROGRAM_BINARY_LENGTH):0;
#endif
    if(program&&!info.value("linked",false)){
        info["stages"]=Json::array();info["source_available"]=false;
        info["source_reason"]="The most recent link/binary load did not succeed; its sources cannot identify an older still-current executable";
    }
    std::set<std::string> stages;
    if(program){
        info["attributes"]=attributes(program,interfaces);info["uniforms"]=uniforms(program,interfaces,extended,stages);info["uniform_blocks"]=blocks(program,interfaces,extended,stages);
        if(interfaces){info["outputs"]=interfaceRows(program,GL_PROGRAM_OUTPUT,extended,stages);info["storage_blocks"]=interfaceRows(program,GL_SHADER_STORAGE_BLOCK,extended,stages);}
    }
    for(const auto& ref:stages){
        const auto& current=info["stages"];const bool found=std::any_of(current.begin(),current.end(),[&](const auto& shader){return shader.value("stage",std::string{})==ref;});
        if(!found)info["stages"].push_back({{"stage",ref},{"source",""},{"trace_shader",nullptr},{"source_reason",info.value("source_reason",std::string("No recorded GLSL source association"))},{"evidence","Native active resource references this stage"}});
    }
    return info;
}

}
Json activeProgramBindings(){
    Json result=Json::array();const auto monolithic=integer(GL_CURRENT_PROGRAM);
    if(monolithic){result.push_back({{"program",monolithic},{"stages",Json::array()}});return result;}
    const auto pipeline=integer(GL_PROGRAM_PIPELINE_BINDING);if(!pipeline)return result;
    const GLenum types[]{GL_VERTEX_SHADER,GL_FRAGMENT_SHADER,GL_GEOMETRY_SHADER,GL_TESS_CONTROL_SHADER,GL_TESS_EVALUATION_SHADER,GL_COMPUTE_SHADER};
    const char* names[]{"vertex","fragment","geometry","tessellationControl","tessellationEvaluation","compute"};
    std::map<GLuint,Json> programs;
    for(int i=0;i<6;++i){GLint program=0;clear();glGetProgramPipelineiv(pipeline,types[i],&program);if(glGetError()!=GL_NO_ERROR||!program)continue;
        auto found=programs.find(GLuint(program));if(found==programs.end())found=programs.emplace(GLuint(program),Json::array()).first;found->second.push_back(names[i]);}
    for(const auto& [program,stages]:programs)result.push_back({{"program",program},{"stages",stages}});clear();return result;
}
Json pipelineState(const trace::Call& call){
    const auto* version=glGetString(GL_VERSION);
    const GLint major=integer(GL_MAJOR_VERSION),minor=integer(GL_MINOR_VERSION);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    const bool interfaces=major>4||(major==4&&minor>=3),extended=major>=4;
    const bool separatePrograms=major>4||(major==4&&minor>=1),indirect=major>=4;
    const auto context=gfxgl::contextIdentity();
    const char* api="opengl";
#else
    const bool interfaces=major>3||(major==3&&minor>=1),extended=major>3||(major==3&&minor>=2);
    const bool separatePrograms=interfaces,indirect=interfaces;
    const auto context=hex(reinterpret_cast<uintptr_t>(eglGetCurrentContext()));
    const char* api="gles";
#endif
    const auto program=GLuint(integer(GL_CURRENT_PROGRAM));const auto framebuffer=integer(GL_DRAW_FRAMEBUFFER_BINDING);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    Json info=describeProgram(program,gfxgl::programProvenance(program),interfaces,extended);
#else
    Json info=describeProgram(program,recordedProgram(call.thread_id),interfaces,extended);
#endif
    Json textureRows=Json::array();
    if(program)textureRows=samplers(program,info.value("uniforms",Json::array()),major>=3);
    else if(separatePrograms&&integer(GL_PROGRAM_PIPELINE_BINDING)){
        const auto bindings=activeProgramBindings();
        info["binding_kind"]="program_pipeline";info["replay_pipeline"]=integer(GL_PROGRAM_PIPELINE_BINDING);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        info["trace_pipeline"]=0;
#else
        const auto recorded=recordedPipeline(call.thread_id);
        info["trace_pipeline"]=recorded.at("trace_pipeline");
#endif
        info["executables"]=Json::object();info["stage_programs"]=Json::object();info["stages"]=Json::array();info["separable"]=true;info["linked"]=true;info["source_available"]=false;
        info["source_reason"]="Choose an active separate-program stage to inspect its retained source";info["origin"]="Recorded separate program pipeline";
        for(const auto* name:{"attributes","uniforms","uniform_blocks","storage_blocks","outputs"})info[name]=Json::array();
        for(const auto& binding:bindings){
            const auto native=binding.at("program").get<GLuint>();const auto key=std::to_string(native);
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
            Json provenance=gfxgl::programProvenance(native);
#else
            Json provenance=recordedProgram(call.thread_id);
            provenance["stages"]=Json::array();provenance["trace_program"]=0;provenance["source_available"]=false;provenance["source_reason"]="No matching recorded stage assignment for this native executable";
            for(const auto& stage:binding.at("stages"))if(recorded.at("stages").contains(stage.get<std::string>())){
                const auto& candidate=recorded.at("stages").at(stage.get<std::string>());const auto original=candidate.value("trace_program",GLuint{0});
                if(original&&candidate.value("generation",uint64_t{0})&&candidate.value("link_call",uint64_t{0})&&gfxGlesMappedProgram(original)==native){provenance=candidate;break;}
            }
#endif
            auto executable=describeProgram(native,provenance,interfaces,extended);info["executables"][key]=executable;
            info["linked"]=info.at("linked").get<bool>()&&executable.value("linked",false);info["source_available"]=info.at("source_available").get<bool>()||executable.value("source_available",false);
            auto relevant=[&](const Json& row){const auto references=row.value("referenced_by",Json::array());for(const auto& stage:binding.at("stages"))if(std::find(references.begin(),references.end(),stage)!=references.end())return true;return !row.contains("referenced_by");};
            for(const auto& stage:binding.at("stages")){
                const auto name=stage.get<std::string>();info["stage_programs"][name]=key;info["stages"].push_back({{"stage",name},{"trace_program",executable.value("trace_program",Json{})},{"replay_program",native}});
                if(name=="vertex")info["attributes"]=executable.value("attributes",Json::array());if(name=="fragment")info["outputs"]=executable.value("outputs",Json::array());
            }
            for(const auto* name:{"uniforms","uniform_blocks","storage_blocks"})for(auto row:executable.value(name,Json::array()))if(relevant(row)){
                row["trace_program"]=executable.value("trace_program",Json{});row["replay_program"]=native;info[name].push_back(row);
            }
            for(auto row:samplers(native,executable.value("uniforms",Json::array()),true))if(relevant(row)){row["replay_program"]=native;textureRows.push_back(row);}
        }
    }
    Json state{{"schema","gfx-gles-state/1"},{"call",call.no},{"api",api},{"draw",draw(call)},
        {"gl_version",version?reinterpret_cast<const char*>(version):"unknown"},{"replay_context",context},
        {"object_identity","Queried object handles are replay GL objects scoped by this GL context; recorded program identities are separate"},{"program",info},
        {"program_pipeline_binding",separatePrograms?integers(GL_PROGRAM_PIPELINE_BINDING):Json(nullptr)},
        {"textures",textureRows},
        {"vertex_input",{{"replay_vao",integers(GL_VERTEX_ARRAY_BINDING)},{"element_buffer",integers(GL_ELEMENT_ARRAY_BUFFER_BINDING)},{"indirect_buffer",indirect?integers(GL_DRAW_INDIRECT_BUFFER_BINDING):Json(nullptr)}}},
        {"rasterizer",{{"cull_enabled",enabled(GL_CULL_FACE)},{"cull_face",enumeration(GL_CULL_FACE_MODE)},{"front_face",enumeration(GL_FRONT_FACE)},{"discard",enabled(GL_RASTERIZER_DISCARD)},
            {"polygon_offset",enabled(GL_POLYGON_OFFSET_FILL)},{"offset_factor",floats(GL_POLYGON_OFFSET_FACTOR)},{"offset_units",floats(GL_POLYGON_OFFSET_UNITS)},{"line_width",floats(GL_LINE_WIDTH)}}},
        {"viewport",integers(GL_VIEWPORT,4)},{"scissor",{{"enabled",enabled(GL_SCISSOR_TEST)},{"box",integers(GL_SCISSOR_BOX,4)}}},
        {"depth",{{"enabled",enabled(GL_DEPTH_TEST)},{"function",enumeration(GL_DEPTH_FUNC)},{"write_mask",integers(GL_DEPTH_WRITEMASK)},{"range",floats(GL_DEPTH_RANGE,2)}}},
        {"blend",{{"enabled",enabled(GL_BLEND)},{"source_rgb",enumeration(GL_BLEND_SRC_RGB)},{"destination_rgb",enumeration(GL_BLEND_DST_RGB)},{"source_alpha",enumeration(GL_BLEND_SRC_ALPHA)},
            {"destination_alpha",enumeration(GL_BLEND_DST_ALPHA)},{"equation_rgb",enumeration(GL_BLEND_EQUATION_RGB)},{"equation_alpha",enumeration(GL_BLEND_EQUATION_ALPHA)},{"constant",floats(GL_BLEND_COLOR,4)},{"color_write_mask",integers(GL_COLOR_WRITEMASK,4)}}},
        {"multisample",{{"sample_buffers",integers(GL_SAMPLE_BUFFERS)},{"samples",integers(GL_SAMPLES)},{"alpha_to_coverage",enabled(GL_SAMPLE_ALPHA_TO_COVERAGE)},{"coverage",enabled(GL_SAMPLE_COVERAGE)},{"coverage_value",floats(GL_SAMPLE_COVERAGE_VALUE)}}},
        {"framebuffer",{{"draw",framebuffer},{"read",integers(GL_READ_FRAMEBUFFER_BINDING)},{"status",name(glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER))},{"attachments",attachments(framebuffer)}}}};
    state["multisample"]["coverage_invert"]=integers(GL_SAMPLE_COVERAGE_INVERT);
    if(interfaces){
        state["multisample"]["sample_mask_enabled"]=enabled(GL_SAMPLE_MASK);state["multisample"]["sample_mask_words"]=Json::array();
        for(int index=0;index<std::min(integer(GL_MAX_SAMPLE_MASK_WORDS),32);++index){GLint word=0;clear();glGetIntegeri_v(GL_SAMPLE_MASK_VALUE,index,&word);if(glGetError()==GL_NO_ERROR)state["multisample"]["sample_mask_words"].push_back(hex(uint32_t(word)));}
        state["images"]=Json::array();
        for(int unit=0;unit<std::min(integer(GL_MAX_IMAGE_UNITS),256);++unit){GLint object=0;clear();glGetIntegeri_v(GL_IMAGE_BINDING_NAME,unit,&object);if(glGetError()!=GL_NO_ERROR||!object)continue;
            Json row{{"unit",unit},{"replay_texture",object}};
            for(const auto& property:{std::pair<GLenum,const char*>{GL_IMAGE_BINDING_LEVEL,"mip"},{GL_IMAGE_BINDING_LAYERED,"layered"},{GL_IMAGE_BINDING_LAYER,"layer"},{GL_IMAGE_BINDING_ACCESS,"access"},{GL_IMAGE_BINDING_FORMAT,"format"}}){GLint value=0;glGetIntegeri_v(property.first,unit,&value);row[property.second]=property.first==GL_IMAGE_BINDING_ACCESS||property.first==GL_IMAGE_BINDING_FORMAT?Json(name(GLenum(value))):Json(value);}
            state["images"].push_back(row);
        }
    }
    if(extended){
        state["multisample"]["sample_shading_enabled"]=enabled(GL_SAMPLE_SHADING);state["multisample"]["minimum_sample_shading"]=floats(GL_MIN_SAMPLE_SHADING_VALUE);
        state["blend"]["targets"]=Json::array();
        for(int index=0;index<std::min(integer(GL_MAX_DRAW_BUFFERS),16);++index){Json row{{"location",index},{"enabled",glIsEnabledi(GL_BLEND,index)==GL_TRUE}};
            for(const auto& property:{std::pair<GLenum,const char*>{GL_BLEND_SRC_RGB,"source_rgb"},{GL_BLEND_DST_RGB,"destination_rgb"},{GL_BLEND_SRC_ALPHA,"source_alpha"},{GL_BLEND_DST_ALPHA,"destination_alpha"},{GL_BLEND_EQUATION_RGB,"equation_rgb"},{GL_BLEND_EQUATION_ALPHA,"equation_alpha"}}){GLint value=0;glGetIntegeri_v(property.first,index,&value);row[property.second]=name(GLenum(value));}
            GLboolean mask[4]{};glGetBooleani_v(GL_COLOR_WRITEMASK,index,mask);row["color_write_mask"]={mask[0]!=0,mask[1]!=0,mask[2]!=0,mask[3]!=0};state["blend"]["targets"].push_back(row);
        }
    }
    state["stencil"]["enabled"]=enabled(GL_STENCIL_TEST);
    const GLenum stencil[][7]={{GL_STENCIL_FUNC,GL_STENCIL_REF,GL_STENCIL_VALUE_MASK,GL_STENCIL_WRITEMASK,GL_STENCIL_FAIL,GL_STENCIL_PASS_DEPTH_FAIL,GL_STENCIL_PASS_DEPTH_PASS},
        {GL_STENCIL_BACK_FUNC,GL_STENCIL_BACK_REF,GL_STENCIL_BACK_VALUE_MASK,GL_STENCIL_BACK_WRITEMASK,GL_STENCIL_BACK_FAIL,GL_STENCIL_BACK_PASS_DEPTH_FAIL,GL_STENCIL_BACK_PASS_DEPTH_PASS}};
    const char* keys[]{"function","reference","read_mask","write_mask","fail","depth_fail","pass"};
    for(int face=0;face<2;++face)for(int i=0;i<7;++i){const auto value=integers(stencil[face][i]);
        state["stencil"][face?"back":"front"][keys[i]]=value.is_number_integer()?(i==0||i>=4?Json(name(value.get<GLenum>())):i==2||i==3?Json(hex(uint32_t(value.get<GLint>()))):value):Json(nullptr);}
    clear();return state;
}
}
