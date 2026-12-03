// Selected-call GLES inspection. Runs once, after replay, immediately before exit.
// No image is substituted from the live application or another call.
#include "gfx_gles_replay.hpp"
#include "gfx_gles_state.hpp"
#include "glproc.hpp"
#include "glstate.hpp"
#include "glstate_internal.hpp"
#include "glretrace.hpp"
#include "image.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <vector>

namespace gfxgles {
namespace {
using Json=nlohmann::json;
unsigned long long readbackShareGroup=0;
[[noreturn]] void failed(const char* text){fprintf(stderr,"inspection_failed: %s\n",text);std::exit(2);}
struct Texture { GLuint object=0; GLenum target=GL_TEXTURE_2D; GLint unit=0,level=0,layer=0,face=0,sourceBase=-1,sourceMax=-1; std::string uniform,stage="unknown"; std::vector<std::string> stages; };
struct Description { GLint width=0,height=0,depth=1,format=0; };
struct Export {
    std::string directory;
    Json resources=Json::array(),unavailable=Json::array();
    std::string primary;
    uint64_t bytes=0;
    unsigned ordinal=0;
    static constexpr uint64_t quota=128ull*1024*1024;
    void missing(const Json& identity,const std::string& reason){auto entry=identity;entry["reason"]=reason;unavailable.push_back(entry);}
    std::string save(const std::vector<uint8_t>& rgba,int width,int height,Json metadata,const std::vector<float>& depth={}){
        const auto pixels=uint64_t(width)*height;
        const auto count=pixels*4+54+depth.size()*sizeof(float);
        if(width<=0||height<=0||rgba.size()!=pixels*4||bytes+count>quota){missing(metadata,"Selected-call readback exceeds the 128 MiB quota");return {};}
        const auto name="image-"+std::to_string(ordinal++)+".bmp";
        // GL rows are bottom-up; a positive BMP height preserves those rows.
        std::vector<uint8_t> bmp(54+rgba.size());bmp[0]='B';bmp[1]='M';
        auto put=[&](size_t at,uint32_t value){for(int i=0;i<4;++i)bmp[at+i]=uint8_t(value>>(8*i));};
        put(2,uint32_t(bmp.size()));put(10,54);put(14,40);put(18,width);put(22,height);bmp[26]=1;bmp[28]=32;put(34,uint32_t(rgba.size()));
        for(size_t p=0;p<pixels;++p){bmp[54+4*p]=rgba[4*p+2];bmp[55+4*p]=rgba[4*p+1];bmp[56+4*p]=rgba[4*p];bmp[57+4*p]=rgba[4*p+3];}
        std::ofstream out(directory+"/"+name,std::ios::binary);out.write(reinterpret_cast<const char*>(bmp.data()),bmp.size());out.close();
        if(!out)failed("Cannot write selected-call image");
        if(!depth.empty()){
            // The viewer's raw depth companion is top-down, matching decoded pixels.
            std::ofstream raw(directory+"/"+name+".depth.bin",std::ios::binary);
            for(int y=height-1;y>=0;--y)raw.write(reinterpret_cast<const char*>(depth.data()+size_t(y)*width),width*sizeof(float));
            raw.close();if(!raw)failed("Cannot write selected-call depth samples");
            metadata["sourceFormat"]=metadata.value("format",std::string{});metadata["format"]="D32_SFLOAT";
            metadata["readback_format"]="float32 depth values sampled from the selected attachment";
        }
        metadata["file"]=name;metadata["dimensions"]={width,height};metadata["extent"]={width,height,1};
        metadata["mipLevel"]=metadata.value("mipLevel",0);metadata["mipLevels"]=metadata.value("mipLevels",1);metadata["exportedMipLevels"]=Json::array({metadata["mipLevel"]});
        metadata["arrayLayer"]=metadata.value("arrayLayer",0);metadata["arrayLayers"]=metadata.value("arrayLayers",1);
        metadata["api"]="gles";metadata["object_identity"]="replay GL object; not an imported trace handle";
        resources.push_back(metadata);bytes+=count;
        if(metadata.value("category",std::string{})=="output"&&primary.empty())primary=name;
        return name;
    }
};
void clearErrors(){while(glGetError()!=GL_NO_ERROR){}}
Description describe(const Texture& texture){
    Description d;glBindTexture(texture.target,texture.object);
    const auto face=texture.target==GL_TEXTURE_CUBE_MAP?GL_TEXTURE_CUBE_MAP_POSITIVE_X+texture.face:texture.target;
    glGetTexLevelParameteriv(face,texture.level,GL_TEXTURE_WIDTH,&d.width);
    glGetTexLevelParameteriv(face,texture.level,GL_TEXTURE_HEIGHT,&d.height);
    glGetTexLevelParameteriv(face,texture.level,GL_TEXTURE_INTERNAL_FORMAT,&d.format);
    if(texture.target==GL_TEXTURE_2D_ARRAY||texture.target==GL_TEXTURE_3D)glGetTexLevelParameteriv(face,texture.level,GL_TEXTURE_DEPTH,&d.depth);return d;
}
void allocation(const Texture& texture,Json& metadata){
    glBindTexture(texture.target,texture.object);const auto target=texture.target==GL_TEXTURE_CUBE_MAP?GL_TEXTURE_CUBE_MAP_POSITIVE_X+texture.face:texture.target;
    Json extents=recordedTextureLevels(readbackShareGroup,texture.object,texture.target,texture.face);std::vector<int> levels;int maximum=-1;
    GLint immutable=0,base=0,maxParameter=0;glGetTexParameteriv(texture.target,GL_TEXTURE_IMMUTABLE_LEVELS,&immutable);glGetTexParameteriv(texture.target,GL_TEXTURE_BASE_LEVEL,&base);glGetTexParameteriv(texture.target,GL_TEXTURE_MAX_LEVEL,&maxParameter);
    if(texture.sourceBase>=0){metadata["sourceBaseLevel"]=texture.sourceBase;metadata["sourceMaxLevelParameter"]=texture.sourceMax;}
    metadata["allocationKnown"]=true;
    if(!extents.empty())metadata["allocation_source"]="Recorded allocation calls, scoped by EGL share group and replay texture generation";
    else if(texture.target==GL_TEXTURE_CUBE_MAP&&immutable<=0){
        metadata["allocationKnown"]=false;metadata["allocationReason"]="Mutable cube allocation is not proven by recorded calls; this driver can alias undefined level queries";
    }else{
        metadata["allocation_source"]=immutable>0?"Immutable storage level count and native level dimensions":"Native mutable texture level queries";
        GLint limit=0;glGetIntegerv(texture.target==GL_TEXTURE_3D?GL_MAX_3D_TEXTURE_SIZE:texture.target==GL_TEXTURE_CUBE_MAP?GL_MAX_CUBE_MAP_TEXTURE_SIZE:GL_MAX_TEXTURE_SIZE,&limit);
        for(GLint level=0;level<32&&(uint64_t{1}<<level)<=uint64_t(std::max(limit,0));++level){
            if(immutable>0&&level>=immutable)break;
            GLint width=0,height=0,depth=1;clearErrors();glGetTexLevelParameteriv(target,level,GL_TEXTURE_WIDTH,&width);glGetTexLevelParameteriv(target,level,GL_TEXTURE_HEIGHT,&height);
            if(glGetError()!=GL_NO_ERROR||width<=0||height<=0)continue;
            if(texture.target==GL_TEXTURE_2D_ARRAY||texture.target==GL_TEXTURE_3D)glGetTexLevelParameteriv(target,level,GL_TEXTURE_DEPTH,&depth);
            extents[std::to_string(level)]={width,height,depth};
        }
    }
    for(auto it=extents.begin();it!=extents.end();++it){const auto level=std::atoi(it.key().c_str());levels.push_back(level);maximum=std::max(maximum,level);}std::sort(levels.begin(),levels.end());
    metadata["textureTarget"]=texture.target;metadata["textureTargetName"]=glstate::enumToString(texture.target);
    metadata["allocatedMipLevels"]=levels;metadata["sourceMipCount"]=levels.size();metadata["mipLevels"]=maximum+1;metadata["mipExtents"]=extents;
    const auto d=describe(texture);metadata["arrayLayers"]=texture.target==GL_TEXTURE_2D_ARRAY?d.depth:1;
    metadata["cubeFaces"]=texture.target==GL_TEXTURE_CUBE_MAP?6:1;metadata["cubeFace"]=texture.face;
    metadata["sliceCount"]=texture.target==GL_TEXTURE_3D?d.depth:1;metadata["depth"]=texture.target==GL_TEXTURE_3D?texture.layer:0;
    metadata["arrayLayer"]=texture.target==GL_TEXTURE_2D_ARRAY?texture.layer:0;clearErrors();
}

GLenum samplerTarget(GLenum type){
    switch(type){
    case GL_SAMPLER_2D:case GL_SAMPLER_2D_SHADOW:case GL_INT_SAMPLER_2D:case GL_UNSIGNED_INT_SAMPLER_2D:return GL_TEXTURE_2D;
    case GL_SAMPLER_CUBE:case GL_SAMPLER_CUBE_SHADOW:case GL_INT_SAMPLER_CUBE:case GL_UNSIGNED_INT_SAMPLER_CUBE:return GL_TEXTURE_CUBE_MAP;
    case GL_SAMPLER_2D_ARRAY:case GL_SAMPLER_2D_ARRAY_SHADOW:case GL_INT_SAMPLER_2D_ARRAY:case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY:return GL_TEXTURE_2D_ARRAY;
    case GL_SAMPLER_3D:case GL_INT_SAMPLER_3D:case GL_UNSIGNED_INT_SAMPLER_3D:return GL_TEXTURE_3D;
    default:return GL_NONE;
    }
}
std::vector<Texture> inputs(GLuint program,const std::vector<std::string>& allowed={}){
    std::vector<Texture> result;GLint count=0,maximum=0;glGetProgramiv(program,GL_ACTIVE_UNIFORMS,&count);glGetProgramiv(program,GL_ACTIVE_UNIFORM_MAX_LENGTH,&maximum);
    if(!program||maximum<=0||maximum>65536)return result;
    std::vector<char> name(maximum+1);
    for(GLint i=0;i<count;++i){
        GLsizei length=0;GLint elements=0;GLenum type=0;glGetActiveUniform(program,i,maximum,&length,&elements,&type,name.data());
        const auto target=samplerTarget(type);if(target==GL_NONE)continue;
        std::string base(name.data(),length);
        for(GLint element=0;element<std::min(elements,64);++element){
            Texture t;t.target=target;t.uniform=base;const auto bracket=t.uniform.find("[0]");
            if(elements>1){if(bracket!=std::string::npos)t.uniform.replace(bracket,3,"["+std::to_string(element)+"]");else t.uniform+="["+std::to_string(element)+"]";}
            const auto location=glGetUniformLocation(program,t.uniform.c_str());if(location<0)continue;glGetUniformiv(program,location,&t.unit);
            glActiveTexture(GL_TEXTURE0+t.unit);GLint object=0;glGetIntegerv(glstate::getTextureBinding(target),&object);t.object=object;
            if(object){glGetTexParameteriv(target,GL_TEXTURE_BASE_LEVEL,&t.level);t.sourceBase=t.level;glGetTexParameteriv(target,GL_TEXTURE_MAX_LEVEL,&t.sourceMax);}
            if(!t.object)continue;glGetTexParameteriv(target,GL_TEXTURE_BASE_LEVEL,&t.level);
            // The active uniform index addresses the entire array, including
            // elements whose nonzero names some drivers reject in reflection.
            const GLenum props[]{GL_REFERENCED_BY_VERTEX_SHADER,GL_REFERENCED_BY_FRAGMENT_SHADER,GL_REFERENCED_BY_COMPUTE_SHADER,GL_REFERENCED_BY_GEOMETRY_SHADER,GL_REFERENCED_BY_TESS_CONTROL_SHADER,GL_REFERENCED_BY_TESS_EVALUATION_SHADER};
            const char* stageNames[]{"vertex","fragment","compute","geometry","tessellationControl","tessellationEvaluation"};GLint flags[6]{};
            GLint major=0,minor=0;glGetIntegerv(GL_MAJOR_VERSION,&major);glGetIntegerv(GL_MINOR_VERSION,&minor);const auto stageCount=major>3||(major==3&&minor>=2)?6:3;
            clearErrors();glGetProgramResourceiv(program,GL_UNIFORM,GLuint(i),stageCount,props,stageCount,nullptr,flags);
            if(glGetError()==GL_NO_ERROR)for(int stage=0;stage<stageCount;++stage)if(flags[stage]&&(allowed.empty()||std::find(allowed.begin(),allowed.end(),stageNames[stage])!=allowed.end()))t.stages.push_back(stageNames[stage]);
            if(!allowed.empty()&&t.stages.empty())continue;
            if(!t.stages.empty())t.stage=t.stages.front();
            clearErrors();result.push_back(t);
        }
    }return result;
}
GLuint shader(GLenum stage,const char* source){
    const auto object=glCreateShader(stage);glShaderSource(object,1,&source,nullptr);glCompileShader(object);GLint okay=0;glGetShaderiv(object,GL_COMPILE_STATUS,&okay);
    if(!okay){glDeleteShader(object);return 0;}return object;
}
bool sampledPixels(const Texture& texture,const Description& d,std::vector<uint8_t>& rgba,std::vector<float>& values,bool depth){
    if(texture.target!=GL_TEXTURE_2D&&texture.target!=GL_TEXTURE_2D_ARRAY&&texture.target!=GL_TEXTURE_3D&&texture.target!=GL_TEXTURE_CUBE_MAP)return false;
    const char* vertex="#version 300 es\nvoid main(){vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(p*2.0-1.0,0,1);}";
    const auto type=texture.target==GL_TEXTURE_2D_ARRAY?"sampler2DArray":texture.target==GL_TEXTURE_3D?"sampler3D":texture.target==GL_TEXTURE_CUBE_MAP?"samplerCube":"sampler2D";
    const auto sample=texture.target==GL_TEXTURE_2D?"texelFetch(sourceTexture,ivec2(gl_FragCoord.xy),sourceLevel)":
        texture.target==GL_TEXTURE_CUBE_MAP?"textureLod(sourceTexture,cubeDirection(),float(sourceLevel))":
        "texelFetch(sourceTexture,ivec3(ivec2(gl_FragCoord.xy),sourceLayer),sourceLevel)";
    const char* cube="vec3 cubeDirection(){vec2 p=gl_FragCoord.xy/vec2(textureSize(sourceTexture,0))*2.0-1.0;if(sourceFace==0)return vec3(1,-p.y,-p.x);if(sourceFace==1)return vec3(-1,-p.y,p.x);if(sourceFace==2)return vec3(p.x,1,p.y);if(sourceFace==3)return vec3(p.x,-1,-p.y);if(sourceFace==4)return vec3(p.x,-p.y,1);return vec3(-p.x,-p.y,-1);}";
    const auto body=depth?"uint v=floatBitsToUint(sampleValue.r);color=vec4(float(v&255u),float((v>>8u)&255u),float((v>>16u)&255u),float((v>>24u)&255u))/255.0;":"color=sampleValue;";
    const std::string fragment=std::string("#version 300 es\nprecision highp float;precision highp int;uniform highp ")+type+" sourceTexture;uniform int sourceLevel;uniform int sourceLayer;uniform int sourceFace;out vec4 color;"+(texture.target==GL_TEXTURE_CUBE_MAP?cube:"")+"void main(){vec4 sampleValue="+sample+";"+body+"}";
    const auto vs=shader(GL_VERTEX_SHADER,vertex),fs=shader(GL_FRAGMENT_SHADER,fragment.c_str());if(!vs||!fs)return false;
    const auto program=glCreateProgram();glAttachShader(program,vs);glAttachShader(program,fs);glLinkProgram(program);glDeleteShader(vs);glDeleteShader(fs);
    GLint linked=0;glGetProgramiv(program,GL_LINK_STATUS,&linked);if(!linked){glDeleteProgram(program);return false;}
    GLuint fbo=0,color=0,vao=0;glGenTextures(1,&color);glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,color);
    glTexStorage2D(GL_TEXTURE_2D,1,GL_RGBA8,d.width,d.height);glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,color,0);
    const GLenum draw=GL_COLOR_ATTACHMENT0;glDrawBuffers(1,&draw);glReadBuffer(draw);
    if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE){glDeleteFramebuffers(1,&fbo);glDeleteTextures(1,&color);glDeleteProgram(program);return false;}
    for(const auto flag:{GL_BLEND,GL_DEPTH_TEST,GL_STENCIL_TEST,GL_SCISSOR_TEST,GL_CULL_FACE,GL_RASTERIZER_DISCARD,GL_DITHER,GL_SAMPLE_ALPHA_TO_COVERAGE,GL_SAMPLE_COVERAGE,GL_SAMPLE_MASK})glDisable(flag);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);glViewport(0,0,d.width,d.height);glGenVertexArrays(1,&vao);glBindVertexArray(vao);
    glUseProgram(program);glBindTexture(texture.target,texture.object);glBindSampler(0,0);glTexParameteri(texture.target,GL_TEXTURE_COMPARE_MODE,GL_NONE);
    // ES 3.2 section 8.14: explicit fetch LOD is relative to BASE_LEVEL.
    // Pin the real allocated level and sample LOD zero; this terminal inspector
    // exits after export, so these sampler parameters cannot affect later draws.
    glTexParameteri(texture.target,GL_TEXTURE_BASE_LEVEL,texture.level);glTexParameteri(texture.target,GL_TEXTURE_MAX_LEVEL,texture.level);
    glTexParameteri(texture.target,GL_TEXTURE_MIN_FILTER,GL_NEAREST);glTexParameteri(texture.target,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glUniform1i(glGetUniformLocation(program,"sourceTexture"),0);glUniform1i(glGetUniformLocation(program,"sourceLevel"),0);glUniform1i(glGetUniformLocation(program,"sourceLayer"),texture.layer);glUniform1i(glGetUniformLocation(program,"sourceFace"),texture.face);
    glBindBuffer(GL_PIXEL_PACK_BUFFER,0);glPixelStorei(GL_PACK_ALIGNMENT,1);glPixelStorei(GL_PACK_ROW_LENGTH,0);glPixelStorei(GL_PACK_SKIP_ROWS,0);glPixelStorei(GL_PACK_SKIP_PIXELS,0);
    clearErrors();glDrawArrays(GL_TRIANGLES,0,3);rgba.resize(size_t(d.width)*d.height*4);glReadPixels(0,0,d.width,d.height,GL_RGBA,GL_UNSIGNED_BYTE,rgba.data());
    const bool okay=glGetError()==GL_NO_ERROR;
    if(okay&&depth){values.resize(rgba.size()/4);for(size_t p=0;p<values.size();++p){uint32_t bits=uint32_t(rgba[p*4])|(uint32_t(rgba[p*4+1])<<8)|(uint32_t(rgba[p*4+2])<<16)|(uint32_t(rgba[p*4+3])<<24);std::memcpy(&values[p],&bits,4);
        const auto gray=uint8_t(std::max(0.0f,std::min(1.0f,std::isfinite(values[p])?values[p]:0.0f))*255.0f);rgba[p*4]=rgba[p*4+1]=rgba[p*4+2]=gray;rgba[p*4+3]=255;}}
    glDeleteVertexArrays(1,&vao);glDeleteFramebuffers(1,&fbo);glDeleteTextures(1,&color);glDeleteProgram(program);return okay;
}
bool depthFormat(GLenum format){return format==GL_DEPTH_COMPONENT16||format==GL_DEPTH_COMPONENT24||format==GL_DEPTH_COMPONENT32F||format==GL_DEPTH24_STENCIL8||format==GL_DEPTH32F_STENCIL8;}
GLenum textureTarget(GLuint object){
    glActiveTexture(GL_TEXTURE0);
    for(const auto target:{GL_TEXTURE_2D,GL_TEXTURE_2D_ARRAY,GL_TEXTURE_3D,GL_TEXTURE_CUBE_MAP}){
        clearErrors();glBindTexture(target,object);if(glGetError()==GL_NO_ERROR)return target;
    }return GL_NONE;
}
void attachmentAddress(Texture& texture,GLenum attachment){
    if(texture.target==GL_TEXTURE_CUBE_MAP){GLint face=0;glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE,&face);if(face>=GL_TEXTURE_CUBE_MAP_POSITIVE_X&&face<=GL_TEXTURE_CUBE_MAP_NEGATIVE_Z)texture.face=face-GL_TEXTURE_CUBE_MAP_POSITIVE_X;}
    if(texture.target==GL_TEXTURE_2D_ARRAY||texture.target==GL_TEXTURE_3D)glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER,&texture.layer);
}
void textureImage(Export& out,const Texture& texture,Json metadata){
    glActiveTexture(GL_TEXTURE0);clearErrors();const auto d=describe(texture);
    metadata["format"]=glstate::enumToString(d.format);metadata["imageId"]=metadata.value("imageId",texture.object);metadata["mipLevel"]=texture.level;allocation(texture,metadata);
    if(!metadata.value("allocationKnown",true)){out.missing(metadata,metadata.value("allocationReason",std::string("Texture allocation unknown")));return;}
    if(!metadata.at("mipExtents").contains(std::to_string(texture.level))){out.missing(metadata,"The requested texture level has no recorded/queried allocation");return;}
    if(d.width<=0||d.height<=0||uint64_t(d.width)*d.height*8>Export::quota-out.bytes){out.missing(metadata,"Texture dimensions unavailable or readback quota exceeded");return;}
    std::vector<uint8_t> rgba;std::vector<float> depth;
    if(depthFormat(d.format)){
        metadata["aspect"]="DEPTH";
        if(!sampledPixels(texture,d,rgba,depth,true)){out.missing(metadata,"Depth readback unavailable for this texture target");return;}
    }else{
        GLuint fbo=0;glGenFramebuffers(1,&fbo);glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);
        if(texture.target==GL_TEXTURE_2D||texture.target==GL_TEXTURE_CUBE_MAP)
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,texture.target==GL_TEXTURE_CUBE_MAP?GL_TEXTURE_CUBE_MAP_POSITIVE_X+texture.face:GL_TEXTURE_2D,texture.object,texture.level);
        else glFramebufferTextureLayer(GL_READ_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,texture.object,texture.level,texture.layer);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        const bool complete=glCheckFramebufferStatus(GL_READ_FRAMEBUFFER)==GL_FRAMEBUFFER_COMPLETE;
        glBindBuffer(GL_PIXEL_PACK_BUFFER,0);glPixelStorei(GL_PACK_ALIGNMENT,1);glPixelStorei(GL_PACK_ROW_LENGTH,0);glPixelStorei(GL_PACK_SKIP_ROWS,0);glPixelStorei(GL_PACK_SKIP_PIXELS,0);
        clearErrors();rgba.resize(size_t(d.width)*d.height*4);if(complete)glReadPixels(0,0,d.width,d.height,GL_RGBA,GL_UNSIGNED_BYTE,rgba.data());
        const auto error=complete?glGetError():GL_INVALID_FRAMEBUFFER_OPERATION;glDeleteFramebuffers(1,&fbo);
        if(error!=GL_NO_ERROR){
            if(!sampledPixels(texture,d,rgba,depth,false)){out.missing(metadata,"Native color readback and decoded preview are unavailable for this format/target");return;}
            metadata["sourceFormat"]=metadata["format"];metadata["format"]="GL_RGBA8";metadata["readback_format"]="RGBA8 decoded preview; original compressed/float storage is not exported";
        }
        metadata["aspect"]="COLOR";
    }
    out.save(rgba,d.width,d.height,metadata,depth);
}
}
void inspect(const trace::Call& call,const char* directory){
    const auto start=std::chrono::steady_clock::now();readbackShareGroup=recordedShareGroup(call.thread_id);Export out;out.directory=directory;
    // Upstream's ES pixel-pack guard omits ES3 row/skip state. A selected
    // attachment is tightly packed regardless of the application's readbacks.
    GLint major=0;glGetIntegerv(GL_MAJOR_VERSION,&major);glPixelStorei(GL_PACK_ALIGNMENT,1);
    if(major>=3){glBindBuffer(GL_PIXEL_PACK_BUFFER,0);glPixelStorei(GL_PACK_ROW_LENGTH,0);glPixelStorei(GL_PACK_SKIP_ROWS,0);glPixelStorei(GL_PACK_SKIP_PIXELS,0);}
    GLint fbo=0,program=0;glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&fbo);glGetIntegerv(GL_CURRENT_PROGRAM,&program);
    const bool resources=!std::getenv("GFX_GLES_RESOURCES")||std::string(std::getenv("GFX_GLES_RESOURCES"))!="0";
    std::vector<Texture> textures;
    if(resources)for(const auto& executable:activeProgramBindings())for(auto texture:inputs(executable.at("program").get<GLuint>(),executable.at("stages").get<std::vector<std::string>>())){
        const auto found=std::find_if(textures.begin(),textures.end(),[&](const auto& old){return old.object==texture.object&&old.target==texture.target&&old.unit==texture.unit&&old.uniform==texture.uniform&&old.level==texture.level;});
        if(found==textures.end())textures.push_back(std::move(texture));else{for(const auto& stage:texture.stages)if(std::find(found->stages.begin(),found->stages.end(),stage)==found->stages.end())found->stages.push_back(stage);found->stage.clear();for(const auto& stage:found->stages){if(!found->stage.empty())found->stage+=",";found->stage+=stage;}}
    }
    const auto publish=[&](const Json& view=Json::object()){
        Json report{{"schema","gfx-gles-inspection/1"},{"call",call.no},{"framebuffer",fbo},{"program",program},
            {"primary",out.primary},{"resources",out.resources},{"unavailable",out.unavailable},{"bytes",out.bytes},
            {"inspection_ms",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()}};
        if(!view.empty())report["image_view"]=view;
        std::ofstream file(out.directory+"/inspection.json");file<<report.dump(2);file.close();if(!file)failed("Cannot write selected-call inspection manifest");
    };
    if(const auto* path=std::getenv("GFX_GLES_IMAGE_VIEW")){
        std::ifstream input(path);const auto view=Json::parse(input,nullptr,false);
        if(view.is_discarded()||!view.is_object()||view.value("schema",std::string{})!="gfx-gles-image-view/1"||view.value("call",uint64_t{0})!=call.no||view.value("category",std::string{})!="input")failed("Invalid selected-call texture view request");
        bool found=false;
        for(auto texture:textures){
            if(texture.object!=view.value("image_id",GLuint{0})||texture.target!=view.value("target",GLenum{0})||texture.unit!=view.value("binding",GLint{-1})||texture.uniform!=view.value("uniform",std::string{}))continue;
            texture.level=view.value("mip",0);texture.face=view.value("face",0);
            texture.layer=texture.target==GL_TEXTURE_3D?view.value("slice",0):view.value("layer",0);
            if(texture.level<0||texture.level>=32||texture.face<0||texture.face>=6||texture.layer<0)failed("Texture subresource address exceeds its supported range");
            glActiveTexture(GL_TEXTURE0);const auto d=describe(texture);
            if(d.width<=0||d.height<=0||((texture.target==GL_TEXTURE_2D_ARRAY||texture.target==GL_TEXTURE_3D)&&texture.layer>=d.depth))failed("Requested mip/layer/slice is not allocated on the selected texture");
            if(texture.target!=GL_TEXTURE_CUBE_MAP&&texture.face!=0)failed("A cube-face address requires a cube texture");
            if(texture.target!=GL_TEXTURE_2D_ARRAY&&view.value("layer",0)!=0)failed("An array-layer address requires a 2D array texture");
            if(texture.target!=GL_TEXTURE_3D&&view.value("slice",0)!=0)failed("A volume slice requires a 3D texture");
            textureImage(out,texture,{{"category","input"},{"binding",texture.unit},{"set",0},{"arrayIndex",0},{"stage",texture.stage},{"stages",texture.stages},{"uniform",texture.uniform}});found=true;break;
        }
        if(!found)failed("Requested image identity is not an active texture binding at this native call");
        if(out.resources.empty())failed(out.unavailable.dump().c_str());
        out.primary=out.resources.front().at("file").get<std::string>();publish(view);return;
    }
    if(!resources)fbo=0; // A swap presents the EGL surface even if an offscreen FBO remains bound.
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER,fbo);clearErrors();
    GLint count=1;if(fbo)glGetIntegerv(GL_MAX_DRAW_BUFFERS,&count);
    for(GLint index=0;index<std::min(count,16);++index){
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,fbo);
        std::unique_ptr<image::Image> image(glstate::getDrawBufferImage(index,false));
        Json metadata{{"category","output"},{"aspect","COLOR"},{"location",index},{"imageId",0},{"format","GL_RGBA8"},{"framebuffer",fbo}};
        GLint object=0,type=0,level=0;
        if(fbo){
            GLint attachment=0;glGetIntegerv(GL_DRAW_BUFFER0+index,&attachment);
            if(attachment>=GL_COLOR_ATTACHMENT0&&attachment<GL_COLOR_ATTACHMENT0+32){
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&object);
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&type);
                if(type==GL_TEXTURE)glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL,&level);
                metadata["imageId"]=object;
                if(type==GL_TEXTURE&&object){
                    Texture texture;texture.object=object;texture.level=level;texture.target=textureTarget(object);
                    if(texture.target!=GL_NONE){attachmentAddress(texture,attachment);allocation(texture,metadata);metadata["mipLevel"]=level;const auto d=describe(texture);if(d.format)metadata["format"]=glstate::enumToString(d.format);}
                }
            }
        }
        if(image&&image->channels==4&&image->channelType==image::TYPE_UNORM8)
            out.save(std::vector<uint8_t>(image->pixels,image->pixels+size_t(image->width)*image->height*4),image->width,image->height,metadata);
        else if(type==GL_TEXTURE&&object){
            Texture texture;texture.object=object;texture.level=level;texture.target=textureTarget(object);
            GLint attachment=GL_COLOR_ATTACHMENT0;glGetIntegerv(GL_DRAW_BUFFER0+index,&attachment);attachmentAddress(texture,attachment);
            if(texture.target!=GL_NONE)textureImage(out,texture,metadata);else out.missing(metadata,"Output texture target is not supported for readback");
        }else if(object)out.missing(metadata,"Color renderbuffer format/sample layout is not readable");
        if(!resources)break;
    }
    // A depth-only pass has no color snapshot. Read its real attachment instead.
    if(fbo&&(resources||out.primary.empty())){
        glBindFramebuffer(GL_FRAMEBUFFER,fbo);GLint type=0,object=0,level=0;
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&type);
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&object);
        if(type==GL_TEXTURE&&object){
            glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,GL_DEPTH_ATTACHMENT,GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL,&level);
            Texture texture;texture.object=object;texture.level=level;texture.target=textureTarget(object);
            attachmentAddress(texture,GL_DEPTH_ATTACHMENT);
            if(texture.target!=GL_NONE)textureImage(out,texture,{{"category","output"},{"aspect","DEPTH"},{"location",0},{"framebuffer",fbo}});
            else out.missing({{"category","output"},{"aspect","DEPTH"},{"imageId",object}},"Depth texture target is not supported for readback");
        }else if(type==GL_RENDERBUFFER&&object){
            GLint width=0,height=0,format=0,samples=0;glBindRenderbuffer(GL_RENDERBUFFER,object);
            glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_WIDTH,&width);glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_HEIGHT,&height);
            glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_INTERNAL_FORMAT,&format);glGetRenderbufferParameteriv(GL_RENDERBUFFER,GL_RENDERBUFFER_SAMPLES,&samples);
            Json metadata{{"category","output"},{"aspect","DEPTH"},{"imageId",object},{"source_object_type","renderbuffer"},{"location",0},{"framebuffer",fbo}};
            if(width>0&&height>0&&!samples&&uint64_t(width)*height*8<=Export::quota-out.bytes){
                GLuint copy=0,target=0;glGenTextures(1,&copy);glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,copy);glTexStorage2D(GL_TEXTURE_2D,1,format,width,height);
                glGenFramebuffers(1,&target);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,target);
                glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,format==GL_DEPTH24_STENCIL8||format==GL_DEPTH32F_STENCIL8?GL_DEPTH_STENCIL_ATTACHMENT:GL_DEPTH_ATTACHMENT,GL_TEXTURE_2D,copy,0);
                const GLenum none=GL_NONE;glDrawBuffers(1,&none);glBindFramebuffer(GL_READ_FRAMEBUFFER,fbo);clearErrors();
                glBlitFramebuffer(0,0,width,height,0,0,width,height,GL_DEPTH_BUFFER_BIT,GL_NEAREST);
                if(glGetError()==GL_NO_ERROR){Texture texture;texture.object=copy;textureImage(out,texture,metadata);}
                else out.missing(metadata,"Depth renderbuffer copy failed");
                glDeleteFramebuffers(1,&target);glDeleteTextures(1,&copy);
            }else out.missing(metadata,"Multisample depth renderbuffers and oversized attachments require a separate resolve path");
        }
    }
    for(const auto& texture:textures)textureImage(out,texture,{{"category","input"},{"binding",texture.unit},{"set",0},{"arrayIndex",0},{"stage",texture.stage},{"stages",texture.stages},{"uniform",texture.uniform}});
    publish();
}
}
