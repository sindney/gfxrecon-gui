// Bounded pre-draw input readback. Staging copies never map or rewrite the
// application's original buffer and restore both copy-buffer bindings.
#include "gfx_gles_state.hpp"
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
#include "gfx_gl_inspect.hpp"
#endif
#include "glproc.hpp"
#include "trace_model.hpp"
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace gfxgles {
namespace {
using Json=nlohmann::json;
constexpr uint64_t quota=64ull*1024*1024,maxVertices=1000000;
void clear(){while(glGetError()!=GL_NO_ERROR){}}
uint64_t value(const Json& object,const char* key,uint64_t fallback=0){const auto it=object.find(key);return it!=object.end()&&it->is_number_integer()&&it->get<int64_t>()>=0?it->get<uint64_t>():fallback;}
uint64_t parameter(const Json& p,const char* key,uint64_t fallback=0){return value(p,key,fallback);}
unsigned scalarBytes(GLenum type){switch(type){case GL_BYTE:case GL_UNSIGNED_BYTE:return 1;case GL_SHORT:case GL_UNSIGNED_SHORT:case GL_HALF_FLOAT:return 2;case GL_FLOAT:case GL_FIXED:case GL_INT:case GL_UNSIGNED_INT:return 4;default:return 0;}}
unsigned attributeBytes(const Json& attribute){const auto type=GLenum(value(attribute,"type"));if(type==GL_INT_2_10_10_10_REV||type==GL_UNSIGNED_INT_2_10_10_10_REV)return 4;return scalarBytes(type)*unsigned(value(attribute,"components"));}
struct Reader {
    std::string directory;Json files=Json::array();uint64_t used=0;
    bool read(GLuint buffer,uint64_t offset,uint64_t size,std::vector<uint8_t>& data,std::string& error){
        if(!buffer||!size||size>quota-used){error="Buffer input exceeds its 64 MiB readback budget or is not buffer-backed";return false;}
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        if(gfxgl::versionAtLeast(4,2))glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
#else
        GLint major=0,minor=0;glGetIntegerv(GL_MAJOR_VERSION,&major);glGetIntegerv(GL_MINOR_VERSION,&minor);
        if(major>3||(major==3&&minor>=1))glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
#endif
        GLint oldRead=0;
        glGetIntegerv(GL_COPY_READ_BUFFER_BINDING,&oldRead);
        glBindBuffer(GL_COPY_READ_BUFFER,buffer);
        GLint64 total=0;
        glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&total);
        if(total<0||offset>uint64_t(total)||size>uint64_t(total)-offset){glBindBuffer(GL_COPY_READ_BUFFER,oldRead);error="Selected input addresses bytes outside the actual GL buffer";return false;}
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        clear();
        data.resize(size);
        glGetBufferSubData(GL_COPY_READ_BUFFER,GLintptr(offset),GLsizeiptr(size),data.data());
        const bool okay=glGetError()==GL_NO_ERROR;
        glBindBuffer(GL_COPY_READ_BUFFER,oldRead);
#else
        GLint oldWrite=0;
        glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING,&oldWrite);
        GLuint temporary=0;glGenBuffers(1,&temporary);glBindBuffer(GL_COPY_WRITE_BUFFER,temporary);clear();
        glBufferData(GL_COPY_WRITE_BUFFER,GLsizeiptr(size),nullptr,GL_STREAM_READ);glCopyBufferSubData(GL_COPY_READ_BUFFER,GL_COPY_WRITE_BUFFER,GLintptr(offset),0,GLsizeiptr(size));
        bool okay=glGetError()==GL_NO_ERROR;
        if(okay){glBindBuffer(GL_COPY_READ_BUFFER,temporary);const auto* bytes=static_cast<const uint8_t*>(glMapBufferRange(GL_COPY_READ_BUFFER,0,GLsizeiptr(size),GL_MAP_READ_BIT));
            okay=bytes!=nullptr;if(okay){data.assign(bytes,bytes+size);okay=glUnmapBuffer(GL_COPY_READ_BUFFER)==GL_TRUE;}}
        glDeleteBuffers(1,&temporary);glBindBuffer(GL_COPY_READ_BUFFER,oldRead);glBindBuffer(GL_COPY_WRITE_BUFFER,oldWrite);
#endif
        clear();
        if(!okay)error="Input buffer cannot be copied/read in its current mapping/storage state";return okay;
    }
    bool save(GLuint buffer,uint64_t offset,const std::vector<uint8_t>& data,const std::string& role,Json metadata,std::string& file){
        if(data.empty()||data.size()>quota-used)return false;
        file="buffer-"+std::to_string(files.size())+".bin";std::ofstream output(directory+"/"+file,std::ios::binary);output.write(reinterpret_cast<const char*>(data.data()),data.size());output.close();if(!output)return false;
        metadata["file"]=file;metadata["replay_buffer"]=buffer;metadata["bufferId"]=buffer;metadata["offset"]=offset;metadata["bytes"]=data.size();metadata["role"]=role;
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
        metadata["api"]="opengl";
#else
        metadata["api"]="gles";
#endif
        files.push_back(metadata);used+=data.size();return true;
    }
};
uint64_t index(const uint8_t* bytes,unsigned size){uint32_t result=0;for(unsigned i=0;i<size;++i)result|=uint32_t(bytes[i])<<(8*i);return result;}
}
bool prepareSubdraw(trace::Call& call,Json& state){
    const auto* choice=std::getenv("GFX_GLES_SUBDRAW");const int selected=choice?std::atoi(choice):-1;
    const std::string function=call.name();const bool multi=function.find("MultiDraw")!=std::string::npos,indirect=function.find("Indirect")!=std::string::npos,indexed=function.find("Elements")!=std::string::npos;
    Json info{{"schema","gfx-gles-subdraws/1"},{"call",call.no},{"count",1},{"selected",selected},{"known",true},{"kind",multi?indirect?"multi_indirect":"multi_direct":indirect?"single_indirect":"single"},{"parameters",Json::array()}};
    if(multi&&std::getenv("GFX_GLES_EMULATE_MULTI_DRAW"))info["execution_backend"]="Explicit owned public-GLES emulation; retained vertex source has no draw-ID access";
    auto locate=[&](const char* name){for(size_t i=0;i<call.args.size();++i)if(std::string(call.sig->arg_names[i])==name)return int(i);return -1;};
    auto scalar=[&](const char* name,int64_t fallback=0)->int64_t{const auto at=locate(name);return at>=0?call.arg(at).toSInt():fallback;};
    auto fail=[&](const std::string& reason){info["known"]=false;info["unavailable"]=reason;state["subdraws"]=info;return selected<0;};
    auto hexadecimal=[](uint64_t value){char text[24];snprintf(text,sizeof(text),"0x%llx",static_cast<unsigned long long>(value));return std::string(text);};
    if(function.find("DispatchCompute")!=std::string::npos){info["kind"]="dispatch";info["count"]=0;info["unavailable"]="A compute dispatch has no graphics subdraws.";state["subdraws"]=info;return selected<0;}
    int countArgument=-1;int64_t count=1;
    if(multi){countArgument=locate("drawcount");if(countArgument<0)countArgument=locate("primcount");if(countArgument<0)return fail("This multi-draw count variant is not supported");count=scalar(call.sig->arg_names[countArgument]);}
    const bool countBuffer=multi&&function.find("IndirectCount")!=std::string::npos;
    Reader reader;std::string error;
    if(countBuffer){
        GLint buffer=0;glGetIntegerv(GL_PARAMETER_BUFFER_BINDING_ARB,&buffer);const auto maximum=scalar("maxdrawcount");const auto offset=scalar("drawcount");std::vector<uint8_t> packet;
        if(maximum<0||offset<0||!reader.read(GLuint(buffer),uint64_t(offset),4,packet,error))return fail("Indirect count buffer unavailable: "+error);
        uint32_t actual=0;memcpy(&actual,packet.data(),4);count=std::min<uint64_t>(actual,uint64_t(maximum));countArgument=locate("maxdrawcount");
    }
    info["count"]=count;
    if(count<0||count>65536)return fail("Subdraw inspection supports at most 65,536 actual commands");
    if(selected>=count||selected< -1)return fail("Requested subdraw ordinal is outside the actual command count");
    if(!multi&&!indirect){
        info["unavailable"]="This native call contains one draw; its instance count is not a subdraw count.";
        info["parameters"].push_back({{"index",0},{"function",function},{"parameters",state["draw"]["parameters"]}});state["subdraws"]=info;return true;
    }
    if(indirect){
        if(function.find("Bindless")!=std::string::npos)return fail("Bindless multi-draw commands require a separate command layout");
        const auto at=locate("indirect");if(at<0||call.arg(at).toBlob())return fail("Indirect commands require a bound GPU command buffer");
        const auto offset=call.arg(at).toUInt();const uint64_t commandBytes=indexed?20:16;const auto recordedStride=scalar("stride");
        if(recordedStride<0||(recordedStride&&((recordedStride&3)||uint64_t(recordedStride)<commandBytes)))return fail("Invalid indirect command stride");
        const auto stride=recordedStride?uint64_t(recordedStride):commandBytes;std::vector<uint8_t> commands;
        if(count&&(!reader.read(GLuint(value(state["vertex_input"],"indirect_buffer")),offset,uint64_t(count-1)*stride+commandBytes,commands,error)))return fail(error);
        for(int64_t index=0;index<count;++index){uint32_t words[5]{};memcpy(words,commands.data()+uint64_t(index)*stride,size_t(commandBytes));
            Json parameters{{"mode",scalar("mode")},{"count",words[0]},{"instancecount",words[1]}};
            if(indexed){const auto type=GLenum(scalar("type"));int32_t base=0;memcpy(&base,&words[3],4);
                parameters["type"]=type;parameters["indices"]=hexadecimal(uint64_t(words[2])*scalarBytes(type));parameters["basevertex"]=base;parameters["baseinstance"]=words[4];}
            else{parameters["first"]=words[2];parameters["baseinstance"]=words[3];}
            info["parameters"].push_back({{"index",index},{"function",indexed?"glDrawElementsInstancedBaseVertexBaseInstance":"glDrawArraysInstancedBaseInstance"},{"parameters",parameters}});
        }
        info["command_parameters_read_before_call"]=true;
    }else{
        const auto counts=locate("count"),starts=locate(indexed?"indices":"first"),bases=locate("basevertex");
        const auto* countsArray=counts>=0?call.arg(counts).toArray():nullptr;const auto* startsArray=starts>=0?call.arg(starts).toArray():nullptr;const auto* baseArray=bases>=0?call.arg(bases).toArray():nullptr;
        if(!countsArray||!startsArray||countsArray->values.size()<size_t(count)||startsArray->values.size()<size_t(count)||(baseArray&&baseArray->values.size()<size_t(count)))return fail("Recorded multi-draw arrays do not cover the command count");
        for(int64_t index=0;index<count;++index){Json parameters{{"mode",scalar("mode")},{"count",(*countsArray)[index].toSInt()},{"instancecount",1}};
            if(indexed){parameters["type"]=scalar("type");const auto& pointer=(*startsArray)[index];parameters["indices"]=pointer.toBlob()?Json{{"recorded_client_bytes",pointer.toBlob()->size}}:Json(hexadecimal(pointer.toUInt()));parameters["basevertex"]=baseArray?(*baseArray)[index].toSInt():0;}
            else parameters["first"]=(*startsArray)[index].toSInt();
            info["parameters"].push_back({{"index",index},{"function",indexed?"glDrawElementsBaseVertex":"glDrawArrays"},{"parameters",parameters}});
        }
    }
    if(selected>=0||(!multi&&indirect)){
        const auto index=selected>=0?selected:0;
        if(count){state["selected_draw"]=info["parameters"][index];state["selected_draw"]["draw_id"]=index;state["selected_draw"]["indirect"]=indirect;}
    }
    if(multi&&selected>=0){delete call.args[countArgument].value;call.args[countArgument].value=new trace::SInt(selected+1);info["replayed_prefix_count"]=selected+1;}
    else info["replayed_prefix_count"]=count;
    state["subdraws"]=info;return true;
}
void captureBuffers(const trace::Call& call,Json& state,const char* directory){
    Reader reader;reader.directory=directory;const bool selected=state.contains("selected_draw");auto parameters=selected?state["selected_draw"]["parameters"]:state["draw"]["parameters"];
    const std::string function=selected?state["selected_draw"]["function"].get<std::string>():call.name();Json mesh{{"schema","gfx-gles-input-mesh/1"},{"call",call.no},{"function",function},{"source_function",call.name()},{"draw_id",selected?state["selected_draw"].value("draw_id",0):0}};
    if(selected&&state["selected_draw"].value("indirect",false))mesh["indirect_parameters_captured_before_draw"]=true;
    std::string failure;uint64_t first=parameter(parameters,"first"),count=parameter(parameters,"count"),instances=parameter(parameters,"instancecount",parameter(parameters,"primcount",1)),baseInstance=parameter(parameters,"baseinstance");
    int64_t baseVertex=parameters.value("basevertex",int64_t{0});const bool indexed=function.find("Elements")!=std::string::npos;
    GLenum indexType=GLenum(parameter(parameters,"type"));uint64_t indexOffset=0;
    if(parameters.contains("indices")&&parameters["indices"].is_string())indexOffset=std::strtoull(parameters["indices"].get<std::string>().c_str(),nullptr,16);
    const auto indexBuffer=GLuint(value(state["vertex_input"],"element_buffer"));
    if(function.find("MultiDraw")!=std::string::npos)failure="Multi-draw input geometry requires an explicit subdraw selection";
    if(function.find("Indirect")!=std::string::npos&&failure.empty()){
        uint64_t offset=0;if(parameters.contains("indirect")&&parameters["indirect"].is_string())offset=std::strtoull(parameters["indirect"].get<std::string>().c_str(),nullptr,16);
        std::vector<uint8_t> packet;
        if(reader.read(GLuint(value(state["vertex_input"],"indirect_buffer")),offset,indexed?20:16,packet,failure)){
            uint32_t words[5]{};memcpy(words,packet.data(),packet.size());count=words[0];instances=words[1];
            if(indexed){indexOffset=uint64_t(words[2])*scalarBytes(indexType);int32_t signedBase=0;memcpy(&signedBase,&words[3],4);baseVertex=signedBase;baseInstance=words[4];}
            else{first=words[2];baseInstance=words[3];}
            mesh["indirect_parameters_captured_before_draw"]=true;
        }
    }
    mesh["indexed"]=indexed;mesh["count"]=count;mesh["first"]=first;mesh["instance_count"]=instances;mesh["base_instance"]=baseInstance;mesh["base_vertex"]=baseVertex;
    mesh["mode"]=parameter(parameters,"mode");mesh["index_type"]=indexType;mesh["index_offset"]=indexOffset;
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
    const bool fixedRestart=gfxgl::versionAtLeast(4,3)&&glIsEnabled(GL_PRIMITIVE_RESTART_FIXED_INDEX)==GL_TRUE;
    const bool customRestart=!fixedRestart&&glIsEnabled(GL_PRIMITIVE_RESTART)==GL_TRUE;
    GLint restartIndex=0;
    if(customRestart){glGetIntegerv(GL_PRIMITIVE_RESTART_INDEX,&restartIndex);mesh["primitive_restart_index"]=uint32_t(restartIndex);}
    const bool restart=fixedRestart||customRestart;
#else
    const bool restart=glIsEnabled(GL_PRIMITIVE_RESTART_FIXED_INDEX)==GL_TRUE;
#endif
    mesh["primitive_restart"]=restart;
    if(failure.empty()&&(!count||!instances))failure="The selected draw has no emitted input vertices/instances";
    if(count>maxVertices)failure="The selected draw exceeds the one-million input-element budget";
    uint64_t minimum=first,maximum=first+(count?count-1:0);std::vector<uint8_t> indices;
    if(indexed&&failure.empty()){
        const auto size=scalarBytes(indexType);
        if(indexType!=GL_UNSIGNED_BYTE&&indexType!=GL_UNSIGNED_SHORT&&indexType!=GL_UNSIGNED_INT)failure="Unknown element index format";
        else if(!indexBuffer)failure="Client index arrays require recorded allocation bounds";
        else if(reader.read(indexBuffer,indexOffset,count*size,indices,failure)){
            minimum=UINT64_MAX;maximum=0;uint64_t sentinel=size==4?UINT32_MAX:(uint64_t{1}<<(size*8))-1;
#ifdef GFXRECON_DESKTOP_GL_INSPECTION
            if(customRestart)sentinel=uint32_t(restartIndex);
#endif
            for(uint64_t i=0;i<count;++i){const auto id=index(indices.data()+i*size,size);if(restart&&id==sentinel)continue;
                const auto vertex=int64_t(id)+baseVertex;if(vertex<0){failure="A base-vertex index addresses before the input buffer";break;}minimum=std::min(minimum,uint64_t(vertex));maximum=std::max(maximum,uint64_t(vertex));}
            if(minimum==UINT64_MAX)failure="The draw contains only primitive-restart indices";
            std::string file;if(failure.empty()){if(reader.save(indexBuffer,indexOffset,indices,"indexBuffer",{{"category","mesh"},{"index_type",indexType}},file))mesh["index_file"]=file;else failure="Could not publish the index readback";}
        }
    }
    if(failure.empty()&&maximum-minimum>maxVertices)failure="The selected sparse vertex range exceeds the readback budget";
    mesh["minimum_vertex"]=minimum;mesh["maximum_vertex"]=maximum;mesh["attributes"]=Json::array();
    if(failure.empty())for(auto attribute:state["program"].value("attributes",Json::array())){
        if(!value(attribute,"enabled")){mesh["attributes"].push_back(attribute);continue;}
        const auto buffer=GLuint(value(attribute,"replay_buffer"));const auto elementBytes=attributeBytes(attribute);
        const auto stride=value(attribute,"binding_stride",value(attribute,"stride",elementBytes));
        const auto divisor=value(attribute,"binding_divisor",value(attribute,"divisor"));
        const auto offset=value(attribute,"binding_offset")+value(attribute,"relative_offset");
        const auto low=divisor?baseInstance:minimum,high=divisor?baseInstance+(instances-1)/divisor:maximum;
        if(!buffer||!elementBytes||high>UINT64_MAX/std::max<uint64_t>(stride,1)||offset>UINT64_MAX-elementBytes||high*stride>UINT64_MAX-offset-elementBytes){failure="Unsupported client, packed or overflowing vertex attribute layout";break;}
        const auto start=offset+low*stride,bytes=(high-low)*stride+elementBytes;
        std::vector<uint8_t> data;std::string file;
        const auto binding=value(attribute,"binding",value(attribute,"location"));
        if(!reader.read(buffer,start,bytes,data,failure)||!reader.save(buffer,start,data,"vertexBuffer",{{"category","mesh"},{"vertexBufferBinding",binding}},file)){if(failure.empty())failure="Could not publish the vertex readback";break;}
        attribute["file"]=file;attribute["source_offset"]=start;attribute["attribute_offset"]=offset;attribute["effective_stride"]=stride;attribute["effective_divisor"]=divisor;mesh["attributes"].push_back(attribute);
    }
    for(const auto& block:state["program"].value("uniform_blocks",Json::array())){
        if(!block.contains("range")||!block["range"].is_object())continue;const auto& range=block["range"];const auto buffer=GLuint(value(range,"replay_buffer"));
        const auto bytes=value(block,"layout_bytes");if(!buffer||!bytes)continue;std::vector<uint8_t> data;std::string error,file;
        if(reader.read(buffer,value(range,"offset"),bytes,data,error))reader.save(buffer,value(range,"offset"),data,"uniformBuffer",{{"category","input"},{"block",block.value("name",std::string{})},{"binding",value(block,"binding")},{"stage","program"},{"referenced_by",block.value("referenced_by",Json::array())},{"replay_program",block.value("replay_program",state["program"].value("replay_program",Json{}))}},file);
    }
    mesh["unavailable"]=failure;state["mesh"]=mesh;state["buffers"]=reader.files;state["buffer_readback_bytes"]=reader.used;clear();
}
}
