// Bounded, app-private GPU checkpoint. The checkpoint owns copies of mutable
// storage, while original objects/programs and apitrace name mappings stay alive.
// An unsupported window is rejected BEFORE any result can be served from it.
#include "gfx_gles_session.hpp"
#include "gfx_gles_checkpoint.hpp"
#include "gfx_gles_replay.hpp"
#include "gfx_gles_state.hpp"
#include "gfx_gles_compiler.hpp"
#include "glproc.hpp"
#include "glretrace.hpp"
#include "retrace.hpp"
#include "trace_parser.hpp"
#include <nlohmann/json.hpp>
#include <EGL/egl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <signal.h>

unsigned gfxGlesMappedTexture(unsigned);
unsigned gfxGlesMappedBuffer(unsigned);
unsigned gfxGlesMappedProgram(unsigned);
unsigned gfxGlesMappedFramebuffer(unsigned);
extern retrace::Retracer retracer;
namespace gfxgles {
namespace {
using Json=nlohmann::json;
using Clock=std::chrono::steady_clock;
namespace fs=std::filesystem;
trace::AbstractParser* sourceParser=nullptr;
thread_local unsigned executedThread=~0u;
std::atomic<long> activeOwner{0};
const auto processStarted=Clock::now();
void checked(const char* phase){if(auto e=glGetError())throw std::runtime_error(std::string(phase)+": GL error "+std::to_string(e));}
GLint get(GLenum e){GLint v=0;glGetIntegerv(e,&v);checked(("Query "+std::to_string(e)).c_str());return v;}
GLint geti(GLenum e,GLuint i){GLint v=0;glGetIntegeri_v(e,i,&v);checked(("Indexed query "+std::to_string(e)).c_str());return v;}
void publish(const fs::path& path,const Json& j){auto tmp=path;tmp+=".partial";std::ofstream out(tmp);out<<j.dump(2);out.close();if(!out||std::rename(tmp.c_str(),path.c_str()))throw std::runtime_error("Cannot publish session response");}
struct Buffer {GLuint object=0;GLint64 bytes=0;GLint usage=0;std::vector<unsigned char> data;};
struct Image {GLuint object=0,copy=0;GLenum target=0;GLint level=0,w=0,h=0,d=1;};
struct Checkpoint {
    std::vector<std::function<void()>> state;
    std::vector<Buffer> buffers;
    std::vector<Image> images;
    GLuint defaultCopy=0,defaultColor=0,defaultDepth=0;
    GLsizei width=0,height=0;
    uint64_t bytes=0;unsigned long long group=0;
    void reserve(uint64_t n){bytes+=n;if(bytes>uint64_t(1024)*1024*1024)throw std::runtime_error("GPU checkpoint exceeds 1 GiB budget");}
    void buffer(GLuint object){
        if(!object||std::any_of(buffers.begin(),buffers.end(),[&](auto& b){return b.object==object;}))return;
        if(!glIsBuffer(object))throw std::runtime_error("Mutable buffer is not live at the checkpoint boundary");
        Buffer b;b.object=object;glBindBuffer(GL_COPY_READ_BUFFER,object);glGetBufferParameteri64v(GL_COPY_READ_BUFFER,GL_BUFFER_SIZE,&b.bytes);
        glGetBufferParameteriv(GL_COPY_READ_BUFFER,GL_BUFFER_USAGE,&b.usage);
        GLint mapped=0;glGetBufferParameteriv(GL_COPY_READ_BUFFER,GL_BUFFER_MAPPED,&mapped);if(mapped)throw std::runtime_error("Mapped buffer checkpoint requires explicit map recovery");
        GLint immutable=0;glGetBufferParameteriv(GL_COPY_READ_BUFFER,GL_BUFFER_IMMUTABLE_STORAGE,&immutable);const auto queryError=glGetError();if(queryError!=GL_NO_ERROR&&queryError!=GL_INVALID_ENUM)throw std::runtime_error("Cannot query buffer storage flags");
        if(immutable){GLint flags=0;glGetBufferParameteriv(GL_COPY_READ_BUFFER,GL_BUFFER_STORAGE_FLAGS,&flags);if(!(flags&GL_DYNAMIC_STORAGE_BIT))throw std::runtime_error("Immutable writable buffer requires a GPU restore path");}
        if(b.bytes<0)throw std::runtime_error("Invalid buffer extent");reserve(b.bytes);
        b.data.resize(b.bytes);if(b.bytes){const auto* data=glMapBufferRange(GL_COPY_READ_BUFFER,0,b.bytes,GL_MAP_READ_BIT);if(!data)throw std::runtime_error("Cannot map mutable buffer snapshot");std::copy_n(static_cast<const unsigned char*>(data),b.bytes,b.data.data());if(!glUnmapBuffer(GL_COPY_READ_BUFFER))throw std::runtime_error("Mutable buffer snapshot was invalidated");}checked("Snapshot buffer");buffers.push_back(std::move(b));
    }
    void image(GLuint object,GLenum target){
        if(!object||std::any_of(images.begin(),images.end(),[&](auto& i){return i.object==object;}))return;
        if(target!=GL_TEXTURE_2D&&target!=GL_TEXTURE_2D_ARRAY&&target!=GL_TEXTURE_3D&&target!=GL_TEXTURE_CUBE_MAP)
            throw std::runtime_error("Unsupported mutable texture target "+std::to_string(target));
        glBindTexture(target,object);
        const auto levels=recordedTextureLevels(group,object,target,0);
        // Never infer allocation from an undefined Adreno level query.
        if(levels.empty())throw std::runtime_error("Mutable texture allocation inventory unavailable: "+std::to_string(object));
        GLint maximum=0;for(auto it=levels.begin();it!=levels.end();++it)maximum=std::max(maximum,std::stoi(it.key()));
        if(levels.size()!=size_t(maximum+1))throw std::runtime_error("Sparse texture level allocation is unsupported");
        const auto face=target==GL_TEXTURE_CUBE_MAP?GL_TEXTURE_CUBE_MAP_POSITIVE_X:target;
        GLint w=0,h=0,d=1,format=0;glGetTexLevelParameteriv(face,0,GL_TEXTURE_WIDTH,&w);glGetTexLevelParameteriv(face,0,GL_TEXTURE_HEIGHT,&h);
        glGetTexLevelParameteriv(face,0,GL_TEXTURE_INTERNAL_FORMAT,&format);if(target==GL_TEXTURE_3D||target==GL_TEXTURE_2D_ARRAY)glGetTexLevelParameteriv(target,0,GL_TEXTURE_DEPTH,&d);
        if(w<=0||h<=0||d<=0||maximum>15)throw std::runtime_error("Unsupported mutable texture extent");
        GLuint copy=0;glGenTextures(1,&copy);glBindTexture(target,copy);
        if(target==GL_TEXTURE_3D||target==GL_TEXTURE_2D_ARRAY)glTexStorage3D(target,maximum+1,format,w,h,d);else glTexStorage2D(target,maximum+1,format,w,h);
        checked("Allocate image checkpoint");
        for(auto it=levels.begin();it!=levels.end();++it){Image i;i.object=object;i.copy=copy;i.target=target;i.level=std::stoi(it.key());i.w=it.value().at(0);i.h=it.value().at(1);i.d=target==GL_TEXTURE_CUBE_MAP?6:it.value().at(2).get<int>();
            reserve(uint64_t(i.w)*i.h*i.d*16);glCopyImageSubData(object,target,i.level,0,0,0,copy,target,i.level,0,0,0,i.w,i.h,i.d);checked("Snapshot image");images.push_back(i);}
    }
    void defaultFramebuffer(){
        EGLDisplay display=eglGetCurrentDisplay();EGLSurface surface=eglGetCurrentSurface(EGL_DRAW);
        eglQuerySurface(display,surface,EGL_WIDTH,&width);eglQuerySurface(display,surface,EGL_HEIGHT,&height);
        glBindFramebuffer(GL_FRAMEBUFFER,0);if(get(GL_SAMPLES))throw std::runtime_error("Default multisample checkpoint not implemented");
        // The owned pbuffer is RGBA8 / depth24-stencil8. Check, rather than
        // silently converting an incompatible default framebuffer.
        if(get(GL_RED_BITS)!=8||get(GL_GREEN_BITS)!=8||get(GL_BLUE_BITS)!=8||get(GL_ALPHA_BITS)!=8||get(GL_DEPTH_BITS)!=24||get(GL_STENCIL_BITS)!=8)
            throw std::runtime_error("Unexpected pbuffer checkpoint format");
        reserve(uint64_t(width)*height*8);glGenFramebuffers(1,&defaultCopy);glBindFramebuffer(GL_FRAMEBUFFER,defaultCopy);
        glGenRenderbuffers(1,&defaultColor);glBindRenderbuffer(GL_RENDERBUFFER,defaultColor);glRenderbufferStorage(GL_RENDERBUFFER,GL_RGBA8,width,height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_RENDERBUFFER,defaultColor);
        glGenRenderbuffers(1,&defaultDepth);glBindRenderbuffer(GL_RENDERBUFFER,defaultDepth);glRenderbufferStorage(GL_RENDERBUFFER,GL_DEPTH24_STENCIL8,width,height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,GL_DEPTH_STENCIL_ATTACHMENT,GL_RENDERBUFFER,defaultDepth);
        if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)throw std::runtime_error("Incomplete pbuffer checkpoint");
        glDisable(GL_SCISSOR_TEST);glBindFramebuffer(GL_READ_FRAMEBUFFER,0);glBlitFramebuffer(0,0,width,height,0,0,width,height,GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT,GL_NEAREST);checked("Snapshot pbuffer");
    }
    void restore(){
        while(glGetError()){}glMemoryBarrier(GL_ALL_BARRIER_BITS);
        for(auto& b:buffers){glBindBuffer(GL_COPY_WRITE_BUFFER,b.object);GLint64 size=0;GLint usage=0;glGetBufferParameteri64v(GL_COPY_WRITE_BUFFER,GL_BUFFER_SIZE,&size);glGetBufferParameteriv(GL_COPY_WRITE_BUFFER,GL_BUFFER_USAGE,&usage);
            if(size!=b.bytes||usage!=b.usage)glBufferData(GL_COPY_WRITE_BUFFER,b.bytes,b.data.data(),b.usage);else if(b.bytes)glBufferSubData(GL_COPY_WRITE_BUFFER,0,b.bytes,b.data.data());checked("Restore buffer");}
        for(auto& i:images){glCopyImageSubData(i.copy,i.target,i.level,0,0,0,i.object,i.target,i.level,0,0,0,i.w,i.h,i.d);checked("Restore image");}
        glDisable(GL_SCISSOR_TEST);glBindFramebuffer(GL_READ_FRAMEBUFFER,defaultCopy);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,0);
        glBlitFramebuffer(0,0,width,height,0,0,width,height,GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT|GL_STENCIL_BUFFER_BIT,GL_NEAREST);
        checked("Restore checkpoint storage");for(auto& apply:state)apply();glMemoryBarrier(GL_ALL_BARRIER_BITS);glFinish();checked("Restore checkpoint state");
    }
    void contextState(){
        while(glGetError()){}
        // Capture state affected by the accepted command vocabulary and by our
        // own readback. Object-local state is captured separately below.
        const auto program=get(GL_CURRENT_PROGRAM),pipeline=get(GL_PROGRAM_PIPELINE_BINDING),vao=get(GL_VERTEX_ARRAY_BINDING),renderbuffer=get(GL_RENDERBUFFER_BINDING);
        const auto draw=get(GL_DRAW_FRAMEBUFFER_BINDING),read=get(GL_READ_FRAMEBUFFER_BINDING),active=get(GL_ACTIVE_TEXTURE);
        const auto trackedProgram=glretrace::getCurrentContext()->currentProgram,trackedUser=glretrace::getCurrentContext()->currentUserProgram;
        checked("Query context objects");
        state.push_back([=]{glBindVertexArray(vao);glUseProgram(program);glBindProgramPipeline(pipeline);glBindRenderbuffer(GL_RENDERBUFFER,renderbuffer);glretrace::getCurrentContext()->currentProgram=trackedProgram;glretrace::getCurrentContext()->currentUserProgram=trackedUser;});
        for(auto cap:{GL_CULL_FACE,GL_DEPTH_TEST,GL_STENCIL_TEST,GL_SCISSOR_TEST,GL_RASTERIZER_DISCARD,GL_POLYGON_OFFSET_FILL,GL_SAMPLE_ALPHA_TO_COVERAGE,GL_SAMPLE_COVERAGE,GL_SAMPLE_MASK,GL_DITHER,GL_PRIMITIVE_RESTART_FIXED_INDEX}){
            const bool enabled=glIsEnabled(cap);state.push_back([=]{if(enabled)glEnable(cap);else glDisable(cap);});}
        checked("Query enables");
        GLint viewport[4],scissor[4];GLfloat range[2];glGetIntegerv(GL_VIEWPORT,viewport);glGetIntegerv(GL_SCISSOR_BOX,scissor);glGetFloatv(GL_DEPTH_RANGE,range);
        const auto cull=get(GL_CULL_FACE_MODE),front=get(GL_FRONT_FACE),depth=get(GL_DEPTH_FUNC),depthMask=get(GL_DEPTH_WRITEMASK);
        std::array<GLint,4> v{viewport[0],viewport[1],viewport[2],viewport[3]},s{scissor[0],scissor[1],scissor[2],scissor[3]};
        state.push_back([=]{glViewport(v[0],v[1],v[2],v[3]);glScissor(s[0],s[1],s[2],s[3]);glDepthRangef(range[0],range[1]);glCullFace(cull);glFrontFace(front);glDepthFunc(depth);glDepthMask(depthMask);});
        checked("Query raster state");
        for(int i=0;i<get(GL_MAX_DRAW_BUFFERS);++i){const bool blend=glIsEnabledi(GL_BLEND,i);const auto sr=geti(GL_BLEND_SRC_RGB,i),dr=geti(GL_BLEND_DST_RGB,i),sa=geti(GL_BLEND_SRC_ALPHA,i),da=geti(GL_BLEND_DST_ALPHA,i),er=geti(GL_BLEND_EQUATION_RGB,i),ea=geti(GL_BLEND_EQUATION_ALPHA,i);
            GLint mask[4];glGetIntegeri_v(GL_COLOR_WRITEMASK,i,mask);std::array<GLint,4> m{mask[0],mask[1],mask[2],mask[3]};state.push_back([=]{if(blend)glEnablei(GL_BLEND,i);else glDisablei(GL_BLEND,i);glBlendFuncSeparatei(i,sr,dr,sa,da);glBlendEquationSeparatei(i,er,ea);glColorMaski(i,m[0],m[1],m[2],m[3]);});}
        checked("Query blend state");
        for(int i=0;i<get(GL_MAX_VERTEX_ATTRIBS);++i){GLint enabled,size,type,normalized,integer,binding,relative;glGetVertexAttribiv(i,GL_VERTEX_ATTRIB_ARRAY_ENABLED,&enabled);glGetVertexAttribiv(i,GL_VERTEX_ATTRIB_ARRAY_SIZE,&size);glGetVertexAttribiv(i,GL_VERTEX_ATTRIB_ARRAY_TYPE,&type);glGetVertexAttribiv(i,GL_VERTEX_ATTRIB_ARRAY_NORMALIZED,&normalized);glGetVertexAttribiv(i,GL_VERTEX_ATTRIB_ARRAY_INTEGER,&integer);glGetVertexAttribiv(i,GL_VERTEX_ATTRIB_BINDING,&binding);glGetVertexAttribiv(i,GL_VERTEX_ATTRIB_RELATIVE_OFFSET,&relative);
            state.push_back([=]{glBindVertexArray(vao);if(enabled)glEnableVertexAttribArray(i);else glDisableVertexAttribArray(i);if(integer)glVertexAttribIFormat(i,size,type,relative);else glVertexAttribFormat(i,size,type,normalized,relative);glVertexAttribBinding(i,binding);});}
        checked("Query vertex attributes");
        for(int i=0;i<get(GL_MAX_VERTEX_ATTRIB_BINDINGS);++i){const auto buffer=geti(GL_VERTEX_BINDING_BUFFER,i),stride=geti(GL_VERTEX_BINDING_STRIDE,i),divisor=geti(GL_VERTEX_BINDING_DIVISOR,i);GLint64 offset=0;glGetInteger64i_v(GL_VERTEX_BINDING_OFFSET,i,&offset);
            state.push_back([=]{glBindVertexArray(vao);glBindVertexBuffer(i,buffer,offset,stride);glVertexBindingDivisor(i,divisor);});}
        checked("Query vertex bindings");
        for(auto pair:{std::pair<GLenum,GLenum>{GL_ARRAY_BUFFER,GL_ARRAY_BUFFER_BINDING},{GL_ELEMENT_ARRAY_BUFFER,GL_ELEMENT_ARRAY_BUFFER_BINDING},{GL_COPY_READ_BUFFER,GL_COPY_READ_BUFFER_BINDING},{GL_COPY_WRITE_BUFFER,GL_COPY_WRITE_BUFFER_BINDING},{GL_PIXEL_PACK_BUFFER,GL_PIXEL_PACK_BUFFER_BINDING},{GL_PIXEL_UNPACK_BUFFER,GL_PIXEL_UNPACK_BUFFER_BINDING},{GL_UNIFORM_BUFFER,GL_UNIFORM_BUFFER_BINDING},{GL_SHADER_STORAGE_BUFFER,GL_SHADER_STORAGE_BUFFER_BINDING},{GL_DRAW_INDIRECT_BUFFER,GL_DRAW_INDIRECT_BUFFER_BINDING},{GL_DISPATCH_INDIRECT_BUFFER,GL_DISPATCH_INDIRECT_BUFFER_BINDING}}){const auto buffer=get(pair.second);state.push_back([=]{glBindBuffer(pair.first,buffer);});}
        checked("Query buffer bindings");
        for(int i=0;i<get(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS);++i){glActiveTexture(GL_TEXTURE0+i);const auto sampler=get(GL_SAMPLER_BINDING);state.push_back([=]{glActiveTexture(GL_TEXTURE0+i);glBindSampler(i,sampler);});
            for(auto pair:{std::pair<GLenum,GLenum>{GL_TEXTURE_2D,GL_TEXTURE_BINDING_2D},{GL_TEXTURE_3D,GL_TEXTURE_BINDING_3D},{GL_TEXTURE_CUBE_MAP,GL_TEXTURE_BINDING_CUBE_MAP},{GL_TEXTURE_2D_ARRAY,GL_TEXTURE_BINDING_2D_ARRAY},{GL_TEXTURE_BUFFER,GL_TEXTURE_BINDING_BUFFER}}){const auto object=get(pair.second);state.push_back([=]{glActiveTexture(GL_TEXTURE0+i);glBindTexture(pair.first,object);});}}
        checked("Query texture bindings");
        for(int i=0;i<get(GL_MAX_IMAGE_UNITS);++i){const auto object=geti(GL_IMAGE_BINDING_NAME,i),level=geti(GL_IMAGE_BINDING_LEVEL,i),layered=geti(GL_IMAGE_BINDING_LAYERED,i),layer=geti(GL_IMAGE_BINDING_LAYER,i),access=geti(GL_IMAGE_BINDING_ACCESS,i),format=geti(GL_IMAGE_BINDING_FORMAT,i);
            state.push_back([=]{glBindImageTexture(i,object,level,layered,layer,access,format);});}
        state.push_back([=]{glActiveTexture(active);glBindFramebuffer(GL_DRAW_FRAMEBUFFER,draw);glBindFramebuffer(GL_READ_FRAMEBUFFER,read);});checked("Snapshot context state");
    }
    void textureParameters(GLuint object,GLenum target){
        if(!object||target==GL_TEXTURE_BUFFER)return;glActiveTexture(GL_TEXTURE0);glBindTexture(target,object);
        for(auto key:{GL_TEXTURE_MIN_FILTER,GL_TEXTURE_MAG_FILTER,GL_TEXTURE_COMPARE_MODE,GL_TEXTURE_BASE_LEVEL,GL_TEXTURE_MAX_LEVEL}){
            GLint value=0;glGetTexParameteriv(target,key,&value);state.insert(state.begin(),[=]{glActiveTexture(GL_TEXTURE0);glBindTexture(target,object);glTexParameteri(target,key,value);});}
        checked("Snapshot texture parameters");
    }
    GLenum textureTarget(GLuint object){
        if(const auto known=recordedTextureTarget(group,object))return known;
        // Buffer textures alias buffer storage and have no TexImage/Storage
        // allocation record. Probing a name's established target is lossless.
        for(auto pair:{std::pair<GLenum,GLenum>{GL_TEXTURE_BUFFER,GL_TEXTURE_BINDING_BUFFER},{GL_TEXTURE_2D,GL_TEXTURE_BINDING_2D},{GL_TEXTURE_2D_ARRAY,GL_TEXTURE_BINDING_2D_ARRAY},{GL_TEXTURE_3D,GL_TEXTURE_BINDING_3D},{GL_TEXTURE_CUBE_MAP,GL_TEXTURE_BINDING_CUBE_MAP}}){const auto previous=get(pair.second);glBindTexture(pair.first,object);const bool matches=glGetError()==GL_NO_ERROR;glBindTexture(pair.first,previous);checked("Restore texture probe binding");if(matches)return pair.first;}
        throw std::runtime_error("Unknown texture target: "+std::to_string(object));
    }
    void mutableImage(GLuint object){const auto target=textureTarget(object);if(target==GL_TEXTURE_BUFFER){glBindTexture(target,object);GLint storage=0;glGetTexLevelParameteriv(target,0,GL_TEXTURE_BUFFER_DATA_STORE_BINDING,&storage);checked("Query image buffer alias");buffer(storage);}else image(object,target);}
    void program(GLuint object){
        GLint count=0,maximum=0;glGetProgramiv(object,GL_ACTIVE_UNIFORMS,&count);glGetProgramiv(object,GL_ACTIVE_UNIFORM_MAX_LENGTH,&maximum);std::vector<char> name(std::max(maximum,1));
        for(int i=0;i<count;++i){GLenum type=0;GLint elements=0;GLsizei length=0;glGetActiveUniform(object,i,maximum,&length,&elements,&type,name.data());
            if(type==GL_SAMPLER_EXTERNAL_OES)throw std::runtime_error("External sampler checkpoint is unsupported");
            // Other uniform types cannot change in the accepted vocabulary.
            if(type!=GL_FLOAT_VEC4&&type!=GL_INT_VEC4&&type!=GL_UNSIGNED_INT_VEC4)continue;
            for(int e=0;e<elements;++e){std::string label(name.data(),length);auto bracket=label.find("[0]");if(bracket!=std::string::npos)label.replace(bracket,3,"["+std::to_string(e)+"]");const auto loc=glGetUniformLocation(object,label.c_str());if(loc<0)continue;
                if(type==GL_FLOAT_VEC4){std::array<GLfloat,4> value;glGetUniformfv(object,loc,value.data());state.insert(state.begin(),[=]{glUseProgram(object);glUniform4fv(loc,1,value.data());});}
                else if(type==GL_INT_VEC4){std::array<GLint,4> value;glGetUniformiv(object,loc,value.data());state.insert(state.begin(),[=]{glUseProgram(object);glUniform4iv(loc,1,value.data());});}
                else{std::array<GLuint,4> value;glGetUniformuiv(object,loc,value.data());state.insert(state.begin(),[=]{glUseProgram(object);glUniform4uiv(loc,1,value.data());});}
            }
        }checked("Snapshot uniforms");
    }
};
// This is a deliberately closed vocabulary. New mutations need explicit state
// coverage and a replay-vs-reference test before they can use this checkpoint.
bool supported(const std::string& n){static const std::set<std::string> names={
    "eglGetCurrentContext","eglSwapBuffers","glActiveTexture","glBindBuffer","glBindFramebuffer","glBindImageTexture","glBindSampler","glBindTexture","glBindVertexBuffer",
    "glBlendEquationSeparatei","glBlendFuncSeparatei","glBlendFunci","glBufferData","glBufferSubData","glClearBufferfi","glClearBufferfv","glClearBufferiv","glClientWaitSync","glColorMaski","glCullFace","glDepthFunc","glDepthMask","glDepthRangef",
    "glDisable","glDisableVertexAttribArray","glDisablei","glDispatchCompute","glDrawBuffers","glDrawElements","glDrawElementsInstanced","glEnable","glEnableVertexAttribArray","glEnablei","glFlush","glInvalidateFramebuffer","glMemoryBarrier","glPopGroupMarkerEXT","glPushGroupMarkerEXT","glReadBuffer","glScissor","glUniform4fv","glUniform4iv","glUniform4uiv","glUseProgram","glVertexAttribBinding","glVertexAttribFormat","glVertexAttribIFormat","glVertexBindingDivisor","glViewport"};return names.count(n);}
}
void sessionParser(trace::AbstractParser* parser){sourceParser=parser;static unsigned count=0;if((++count&16383)==0)if(const auto* owner=std::getenv("GFX_GLES_SESSION_OWNER")){const auto pid=std::strtol(owner,nullptr,10);if(pid>1&&kill(pid,0))std::exit(125);}}
void sessionExecuted(const trace::Call& call){executedThread=call.thread_id;}
void sessionHandoff(const trace::Call* next){static const bool enabled=std::getenv("GFX_GLES_SESSION")!=nullptr||checkpointTracking();if(enabled&&next&&next->thread_id!=executedThread&&glretrace::getCurrentContext())glFinish();}
int sessionMain(int argc,char** argv){
    const char* path=std::getenv("GFX_GLES_STATE_CACHE");
    if(argc>1&&std::string(argv[1]).rfind("--gfx-compile-",0)==0)return -1;
    if(std::getenv("GFX_GLES_SESSION")){
        if(const auto* owner=std::getenv("GFX_GLES_SESSION_OWNER"))activeOwner=std::strtol(owner,nullptr,10);
        std::thread([]{for(;;){std::this_thread::sleep_for(std::chrono::milliseconds(50));const auto owner=activeOwner.load();if((owner>1&&kill(owner,0))||Clock::now()-processStarted>std::chrono::minutes(30))kill(getpid(),SIGKILL);}}).detach();
        return -1;
    }
    if(!path)return -1;
    try{
        const fs::path root(path);const auto name=root.filename().string();
        if(root.parent_path().filename()!="sessions"||name.size()!=64||name.find_first_not_of("0123456789abcdef")!=std::string::npos)throw std::runtime_error("Invalid owned state cache path");
        fs::create_directories(root.parent_path());const int lock=open((root.parent_path()/"coordinator.lock").c_str(),O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);
        if(lock<0||flock(lock,LOCK_EX))throw std::runtime_error("Cannot lock GPU state cache");
        struct Unlock{int fd;~Unlock(){close(fd);}}unlock{lock};
        const auto output=std::getenv("GFX_GLES_OUTPUT"),selection=std::getenv("GFX_GLES_SELECT_CALL");
        if(!output||!selection)throw std::runtime_error("Missing finite session request");
        Json environment=Json::object();for(const auto* key:{"GFX_GLES_PROFILE","GFX_GLES_SHADER_OVERRIDE","GFX_GLES_IMAGE_VIEW","GFX_GLES_SUBDRAW","GFX_GLES_DIAGNOSTIC","GFX_GLES_UV_VARYING","GFX_GLES_POSTVS","GFX_GLES_MESH_INSTANCE","GFX_GLES_STAGE_PROBE","GFX_GLES_RESOURCES"})if(const auto* value=std::getenv(key))environment[key]=value;
        auto json=[](const fs::path& p){std::ifstream input(p);return Json::parse(input);};
        auto alive=[&](){try{std::ifstream in(root/"pid");long pid=0;in>>pid;if(pid<=1||kill(pid,0))return false;std::error_code ec;const auto exe=fs::read_symlink("/proc/"+std::to_string(pid)+"/exe",ec);return !ec&&exe==root/"runner";}catch(...){return false;}};
        bool running=alive();
        if(!running&&fs::exists(root/"failed.json")){fprintf(stderr,"state_cache_unavailable: %s\n",json(root/"failed.json").dump().c_str());return -1;}
        if(!running){
            // Single active capture, including during input replacement. Verify
            // executable ownership before killing a PID that could be recycled.
            for(const auto& entry:fs::directory_iterator(root.parent_path())){if(!entry.is_directory()||entry.path()==root)continue;const auto label=entry.path().filename().string();if(label.size()!=64||label.find_first_not_of("0123456789abcdef")!=std::string::npos)continue;
                std::ifstream in(entry.path()/"pid");long pid=0;in>>pid;if(pid>1){std::error_code ec;if(fs::read_symlink("/proc/"+std::to_string(pid)+"/exe",ec)==entry.path()/"runner")kill(pid,SIGKILL);}fs::remove_all(entry.path());}
            fs::remove_all(root);fs::create_directory(root);fs::copy_file("/proc/self/exe",root/"runner");fs::permissions(root/"runner",fs::perms::owner_all);
            const auto owner=std::to_string(getpid());const auto child=fork();if(child<0)throw std::runtime_error("Cannot start GPU state preparation");
            if(!child){setsid();const int input=open("/dev/null",O_RDONLY),log=open((root/"log").c_str(),O_WRONLY|O_CREAT|O_TRUNC,0600);if(input<0||log<0)_exit(126);dup2(input,0);dup2(log,1);dup2(log,2);close(input);close(log);
                setenv("GFX_GLES_SESSION",path,1);setenv("GFX_GLES_SESSION_OWNER",owner.c_str(),1);setenv("GFX_GLES_OUTPUT",path,1);setenv("GFX_GLES_SELECT_CALL","18446744073709551615",1);setenv("GFX_GLES_RESOURCES","1",1);unsetenv("GFX_GLES_PREPARE_ONLY");unsetenv("GFX_GLES_PROFILE");
                {std::ofstream pid(root/"pid");pid<<getpid();}std::vector<std::string> args;args.push_back((root/"runner").string());for(int i=1;i<argc;++i)args.push_back(argv[i]);std::vector<char*> pointers;for(auto& arg:args)pointers.push_back(arg.data());pointers.push_back(nullptr);execv(pointers[0],pointers.data());_exit(126);
            }
        }
        auto wait=[&](const fs::path& response){const auto start=Clock::now();while(Clock::now()-start<std::chrono::minutes(29)){
            if(fs::exists(response))return true;if(fs::exists(root/"failed.json")||!alive())return false;std::this_thread::sleep_for(std::chrono::milliseconds(20));}return false;};
        // The child publishes its PID immediately; give exec/publication a bounded
        // grace interval before considering a freshly started session dead.
        for(int i=0;i<100&&!alive();++i)std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (!wait(root/"ready.json")) {
            if (fs::exists(root/"failed.json"))
                fprintf(stderr, "state_cache_unavailable: %s\n", json(root/"failed.json").dump().c_str());
            else
                fprintf(stderr, "state_cache_unavailable: preparation failed; falling back to full history\n");
            return -1;
        }
        if(std::getenv("GFX_GLES_PREPARE_ONLY")){fs::copy_file(root/"program-cache.json",fs::path(output)/"program-cache.json",fs::copy_options::overwrite_existing);return 0;}
        const auto token=fs::path(output).filename().string();publish(root/"request.json",{{"token",token},{"call",std::strtoull(selection,nullptr,10)},{"output",output},{"environment",environment},{"owner",getpid()},{"preparation_reused",running}});
        if(!wait(fs::path(output)/"session.json")){std::ifstream log(root/"log");fprintf(stderr,"state_cache_request_failed: %s\n",std::string(std::istreambuf_iterator<char>(log),{}).substr(0,4000).c_str());return 2;}
        return 0;
    }catch(const std::exception& e){fprintf(stderr,"state_cache_failed: %s\n",e.what());return 2;}
}
void sessionBoundary(trace::Call& first){
    static const auto* directory=std::getenv("GFX_GLES_SESSION");
    static const uint64_t boundary=std::getenv("GFX_GLES_SESSION_BOUNDARY")?std::strtoull(std::getenv("GFX_GLES_SESSION_BOUNDARY"),nullptr,10):UINT64_MAX;
    static bool entered=false;
    if(entered||!directory||first.no!=boundary)return;
    entered=true;
    try{
        const auto started=Clock::now();const fs::path root(directory);const auto* lastText=std::getenv("GFX_GLES_SESSION_LAST");if(!lastText||!sourceParser)throw std::runtime_error("Missing session window");const auto last=std::strtoull(lastText,nullptr,10);
        while(glGetError()){}std::map<GLenum,GLuint> bufferBindings{{GL_ARRAY_BUFFER,GLuint(get(GL_ARRAY_BUFFER_BINDING))},{GL_ELEMENT_ARRAY_BUFFER,GLuint(get(GL_ELEMENT_ARRAY_BUFFER_BINDING))}};
        std::vector<std::unique_ptr<trace::Call>> window;std::set<GLuint> programs,buffers,fbos,writableImages;std::map<GLuint,GLenum> textures;
        std::vector<trace::Call*> fencePolls;
        // first remains owned by the normal parser; the broker never returns.
        window.emplace_back(&first);
        while(window.back()->no<last){auto* next=sourceParser->parse_call();if(!next)throw std::runtime_error("Truncated checkpoint window");window.emplace_back(next);if(window.size()>100000)throw std::runtime_error("Checkpoint window exceeds 100k calls");}
        auto live=[](uint64_t original,GLuint mapped,bool exists){if(original&&(!mapped||!exists))throw std::runtime_error("Window requires an object not live at its boundary");};
        for(auto& ptr:window){auto& c=*ptr;const std::string n=c.name();if(c.thread_id!=first.thread_id||!supported(n))throw std::runtime_error("Unsupported checkpoint window call: "+n);
            if (n == "glClientWaitSync") {
                // A zero-time, no-flush poll of a signaled fence is read-only.
                // Fence creation, deletion and server waits remain outside
                // this window vocabulary, so a pre-window fence stays live.
                if (c.args.size() != 3 || !c.arg(0).toUInt() || c.arg(1).toUInt() ||
                    c.arg(2).toUInt() || !c.ret || c.ret->toUInt() != GL_ALREADY_SIGNALED)
                    throw std::runtime_error("Unsupported checkpoint fence wait");
                fencePolls.push_back(&c);
            }
            if(n=="glEnable"||n=="glDisable"){static const std::set<GLenum> caps={GL_BLEND,GL_CULL_FACE,GL_DEPTH_TEST,GL_STENCIL_TEST,GL_SCISSOR_TEST,GL_RASTERIZER_DISCARD,GL_POLYGON_OFFSET_FILL,GL_SAMPLE_ALPHA_TO_COVERAGE,GL_SAMPLE_COVERAGE,GL_SAMPLE_MASK,GL_DITHER,GL_PRIMITIVE_RESTART_FIXED_INDEX};if(!caps.count(c.arg(0).toUInt()))throw std::runtime_error("Uncovered context enable");}
            if((n=="glEnablei"||n=="glDisablei")&&c.arg(0).toUInt()!=GL_BLEND)throw std::runtime_error("Uncovered indexed enable");
            if(n=="glBindBuffer"){static const std::set<GLenum> targets={GL_ARRAY_BUFFER,GL_ELEMENT_ARRAY_BUFFER,GL_UNIFORM_BUFFER,GL_SHADER_STORAGE_BUFFER,GL_COPY_READ_BUFFER,GL_COPY_WRITE_BUFFER,GL_PIXEL_PACK_BUFFER,GL_PIXEL_UNPACK_BUFFER,GL_DRAW_INDIRECT_BUFFER,GL_DISPATCH_INDIRECT_BUFFER};if(!targets.count(c.arg(0).toUInt()))throw std::runtime_error("Uncovered generic buffer binding");}
            if(n=="glBindTexture"){static const std::set<GLenum> targets={GL_TEXTURE_2D,GL_TEXTURE_3D,GL_TEXTURE_CUBE_MAP,GL_TEXTURE_2D_ARRAY,GL_TEXTURE_BUFFER};if(!targets.count(c.arg(0).toUInt()))throw std::runtime_error("Uncovered texture binding");}
            if(n=="glUseProgram"){const auto object=gfxGlesMappedProgram(c.arg(0).toUInt());live(c.arg(0).toUInt(),object,glIsProgram(object));programs.insert(object);}
            if(n=="glBindBuffer"){const auto object=gfxGlesMappedBuffer(c.arg(1).toUInt());live(c.arg(1).toUInt(),object,glIsBuffer(object));bufferBindings[c.arg(0).toUInt()]=object;}
            if(n=="glBindVertexBuffer"){const auto object=gfxGlesMappedBuffer(c.arg(1).toUInt());live(c.arg(1).toUInt(),object,glIsBuffer(object));}
            if(n=="glBufferData"||n=="glBufferSubData"){const auto target=c.arg(0).toUInt();if(!bufferBindings.count(target))throw std::runtime_error("Unknown mutable buffer boundary binding");buffers.insert(bufferBindings.at(target));}
            if(n=="glBindFramebuffer"){const auto object=gfxGlesMappedFramebuffer(c.arg(1).toUInt());live(c.arg(1).toUInt(),object,glIsFramebuffer(object));fbos.insert(object);}
            if(n=="glBindTexture"){const auto object=gfxGlesMappedTexture(c.arg(1).toUInt());live(c.arg(1).toUInt(),object,glIsTexture(object));textures[object]=c.arg(0).toUInt();}
            if(n=="glBindImageTexture"){const auto object=gfxGlesMappedTexture(c.arg(1).toUInt());live(c.arg(1).toUInt(),object,glIsTexture(object));writableImages.insert(object);}
        }
        glFinish();
        for (auto* poll : fencePolls) {
            // Use the normal apitrace mapping and wait handling after draining
            // the prefix. Leave its GL errors available for this coverage gate.
            const auto debug = retrace::debug;
            retrace::debug = 0;
            retracer.retrace(*poll);
            retrace::debug = debug;
            checked("Validate pre-window fence");
        }
        GLboolean feedback=GL_FALSE;glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE,&feedback);if(feedback)throw std::runtime_error("Active transform feedback checkpoint is unsupported");
        for(auto target:{GL_ANY_SAMPLES_PASSED,GL_ANY_SAMPLES_PASSED_CONSERVATIVE,GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN}){GLint query=0;glGetQueryiv(target,GL_CURRENT_QUERY,&query);if(query)throw std::runtime_error("Active query checkpoint is unsupported");}checked("Validate query checkpoint coverage");
        Checkpoint checkpoint;checkpoint.group=recordedShareGroup(first.thread_id);checkpoint.contextState();
        const auto recorded=recordedProgram(first.thread_id).value("trace_program",uint64_t(0));const auto thread=first.thread_id;
        checkpoint.state.push_back([=]{restoreRecordedProgramBinding(thread,recorded);});
        for(int i=0;i<get(GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS);++i){glActiveTexture(GL_TEXTURE0+i);for(auto binding:{GL_TEXTURE_BINDING_2D,GL_TEXTURE_BINDING_2D_ARRAY,GL_TEXTURE_BINDING_3D,GL_TEXTURE_BINDING_CUBE_MAP,GL_TEXTURE_BINDING_BUFFER}){const auto object=get(binding);if(object)textures[object]=checkpoint.textureTarget(object);}}
        for(int i=0;i<get(GL_MAX_IMAGE_UNITS);++i)writableImages.insert(geti(GL_IMAGE_BINDING_NAME,i));
        programs.insert(get(GL_CURRENT_PROGRAM));for(auto object:programs)if(object)checkpoint.program(object);
        // Compute may write any bound storage buffer/image, even if the window
        // never rebinds it. Capture those boundary bindings as well.
        for(int i=0;i<get(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS);++i)buffers.insert(geti(GL_SHADER_STORAGE_BUFFER_BINDING,i));
        for(int i=0;i<get(GL_MAX_ATOMIC_COUNTER_BUFFER_BINDINGS);++i)buffers.insert(geti(GL_ATOMIC_COUNTER_BUFFER_BINDING,i));
        for(auto object:buffers)checkpoint.buffer(object);
        fbos.insert(get(GL_DRAW_FRAMEBUFFER_BINDING));fbos.insert(get(GL_READ_FRAMEBUFFER_BINDING));
        for(auto fbo:fbos)if(fbo){glBindFramebuffer(GL_FRAMEBUFFER,fbo);const auto read=get(GL_READ_BUFFER);std::vector<GLenum> draws;
            for(int i=0;i<get(GL_MAX_DRAW_BUFFERS);++i)draws.push_back(get(GL_DRAW_BUFFER0+i));checkpoint.state.insert(checkpoint.state.begin(),[=]{glBindFramebuffer(GL_FRAMEBUFFER,fbo);glReadBuffer(read);glDrawBuffers(draws.size(),draws.data());});
            for(int i=0;i<get(GL_MAX_COLOR_ATTACHMENTS)+2;++i){const GLenum attachment=i<get(GL_MAX_COLOR_ATTACHMENTS)?GL_COLOR_ATTACHMENT0+i:i==get(GL_MAX_COLOR_ATTACHMENTS)?GL_DEPTH_ATTACHMENT:GL_STENCIL_ATTACHMENT;GLint type=0,object=0;glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,&type);if(!type)continue;glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER,attachment,GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,&object);
                if(type!=GL_TEXTURE)throw std::runtime_error("Mutable renderbuffer checkpoint not implemented");auto target=recordedTextureTarget(checkpoint.group,object);if(!target)throw std::runtime_error("Attachment texture target unavailable");textures[object]=target;checkpoint.image(object,target);}
        }
        for(auto object:writableImages)if(object){textures[object]=checkpoint.textureTarget(object);checkpoint.mutableImage(object);}
        for(auto [object,target]:textures)if(object){if(!target)throw std::runtime_error("Texture parameter target unavailable");checkpoint.textureParameters(object,target);}
        checkpoint.defaultFramebuffer();glFinish();checkpoint.restore();glFinish();checked("Complete checkpoint");
        const auto lifetime=Clock::now();auto used=lifetime;
        unsetenv("GFX_GLES_SESSION_OWNER");activeOwner=0;
        finishCompiler();const auto prepareMs=std::chrono::duration<double,std::milli>(Clock::now()-started).count();const auto totalPrepareMs=std::chrono::duration<double,std::milli>(Clock::now()-processStarted).count();publish(root/"ready.json",{{"schema",1},{"pid",getpid()},{"boundary",first.no},{"last",last},{"calls",window.size()},{"checkpoint_bytes",checkpoint.bytes},{"snapshot_ms",prepareMs},{"prepare_total_ms",totalPrepareMs}});
        while(Clock::now()-lifetime<std::chrono::minutes(30)&&Clock::now()-used<std::chrono::minutes(5)){
            if(fs::exists(root/"stop"))break;
            const auto requestPath=root/"request.json";if(!fs::exists(requestPath)){std::this_thread::sleep_for(std::chrono::milliseconds(20));continue;}
            std::ifstream in(requestPath);auto request=Json::parse(in);in.close();fs::remove(requestPath);used=Clock::now();
            const auto token=request.at("token").get<std::string>();if(token.size()!=20||token.find_first_not_of("0123456789abcdef")!=std::string::npos)throw std::runtime_error("Invalid request token");
            const auto selection=request.at("call").get<uint64_t>();if(std::none_of(window.begin(),window.end(),[&](auto& c){return c->no==selection;}))throw std::runtime_error("Selection outside prepared window");
            const auto owner=request.value("owner",long(0));
            activeOwner=owner;
            const auto output=request.at("output").get<std::string>();const auto expected=root.parent_path().parent_path()/"runs"/token;if(fs::path(output)!=expected)throw std::runtime_error("Request output outside owned run directory");
            for(const auto* key:{"GFX_GLES_OUTPUT","GFX_GLES_SELECT_CALL","GFX_GLES_PROFILE","GFX_GLES_SHADER_OVERRIDE","GFX_GLES_IMAGE_VIEW","GFX_GLES_SUBDRAW","GFX_GLES_DIAGNOSTIC","GFX_GLES_UV_VARYING","GFX_GLES_POSTVS","GFX_GLES_MESH_INSTANCE","GFX_GLES_STAGE_PROBE"})unsetenv(key);
            for(auto it=request.at("environment").begin();it!=request.at("environment").end();++it){if(it.key().rfind("GFX_GLES_",0)!=0)throw std::runtime_error("Invalid request environment");setenv(it.key().c_str(),it.value().get<std::string>().c_str(),1);}
            setenv("GFX_GLES_OUTPUT",output.c_str(),1);setenv("GFX_GLES_SELECT_CALL",std::to_string(selection).c_str(),1);resetRequest();
            const auto restoreStart=Clock::now();checkpoint.restore();const auto replayStart=Clock::now();
            bool completed=false;for(auto& c:window){if(owner>1&&kill(owner,0))std::exit(125);const auto stamp=beginCall(*c);if(!handledCall(*c))retracer.retrace(*c);endCall(*c,stamp);if(selected(*c)){completed=true;break;}}
            if(!completed)throw std::runtime_error("Session did not reach requested call");finish();glFinish();checked("Complete selection");
            activeOwner=0;publish(expected/"session.json",{{"schema",1},{"pid",getpid()},{"call",selection},{"preparation_reused",request.value("preparation_reused",true)},{"prepare_total_ms",totalPrepareMs},{"restore_ms",std::chrono::duration<double,std::milli>(replayStart-restoreStart).count()},{"selection_ms",std::chrono::duration<double,std::milli>(Clock::now()-replayStart).count()},{"checkpoint_bytes",checkpoint.bytes}});
        }
        fs::remove(root/"ready.json");std::exit(0);
    }catch(const std::exception& e){try{publish(fs::path(directory)/"failed.json",{{"schema",1},{"error",e.what()}});}catch(...){}fprintf(stderr,"checkpoint_session_failed: %s\n",e.what());std::exit(2);}
}
}
