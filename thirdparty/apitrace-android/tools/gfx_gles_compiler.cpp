// Finite process-isolated program preparation and checksum-verified binary reuse.
// The coordinator never initializes EGL before spawning fresh worker images.
#include "gfx_gles_compiler.hpp"
#include <nlohmann/json.hpp>
#include "trace_model.hpp"
#include "glproc.hpp"
#include "sha256.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <thread>
extern unsigned gfxGlesMappedShader(unsigned original);
namespace gfxgles {
nlohmann::json compilerPlan(const char* trace);
namespace {
using Json=nlohmann::json;namespace fs=std::filesystem;using Clock=std::chrono::steady_clock;
constexpr uint64_t cacheQuota=1024ull*1024*1024,planLimit=192ull*1024*1024,binaryLimit=32ull*1024*1024;
double milliseconds(Clock::time_point start){return std::chrono::duration<double,std::milli>(Clock::now()-start).count();}
void require(bool value,const std::string& message){if(!value)throw std::runtime_error(message);}
bool hexKey(const std::string& value){return value.size()==64&&value.find_first_not_of("0123456789abcdef")==std::string::npos;}
std::string digest(const std::string& text){gles_sha256_ctx context;gles_sha256_init(&context);gles_sha256_update(&context,reinterpret_cast<const uint8_t*>(text.data()),text.size());uint8_t value[32];gles_sha256_final(&context,value);char result[65];for(unsigned i=0;i<32;++i)snprintf(result+2*i,3,"%02x",value[i]);return result;}
std::string traceDigest(const char* path){std::ifstream input(path,std::ios::binary);require(bool(input),"Cannot checksum preparation trace");gles_sha256_ctx context;gles_sha256_init(&context);std::vector<uint8_t> bytes(1024*1024);while(input){input.read(reinterpret_cast<char*>(bytes.data()),std::streamsize(bytes.size()));const auto count=input.gcount();if(count>0)gles_sha256_update(&context,bytes.data(),size_t(count));}require(input.eof(),"Cannot complete trace checksum");uint8_t value[32];gles_sha256_final(&context,value);char result[65];for(unsigned i=0;i<32;++i)snprintf(result+2*i,3,"%02x",value[i]);return result;}
std::string read(const fs::path& path,uint64_t limit){
    const int fd=open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);require(fd>=0,"Cannot open "+path.string());
    struct Close{int fd;~Close(){close(fd);}} closeFile{fd};struct stat status{};
    require(fstat(fd,&status)==0&&S_ISREG(status.st_mode)&&status.st_size>=0&&uint64_t(status.st_size)<=limit,"Invalid or oversized compiler file");
    std::string bytes(size_t(status.st_size),'\0');size_t at=0;while(at<bytes.size()){const auto count=::read(fd,bytes.data()+at,bytes.size()-at);require(count>0,"Truncated compiler file");at+=size_t(count);}return bytes;
}
Json readJson(const fs::path& path,uint64_t limit=planLimit){return Json::parse(read(path,limit));}
void atomic(const fs::path& path,const std::string& bytes,bool durable=true){
    const auto temporary=path.string()+".partial-"+std::to_string(getpid());const int fd=open(temporary.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
    require(fd>=0,"Cannot create compiler staging file");size_t at=0;bool success=true;
    while(at<bytes.size()){const auto count=::write(fd,bytes.data()+at,bytes.size()-at);if(count<=0){success=false;break;}at+=size_t(count);}
    if(durable)success=success&&fsync(fd)==0;close(fd);if(!success||rename(temporary.c_str(),path.c_str())){unlink(temporary.c_str());throw std::runtime_error("Cannot publish compiler file");}
}
void directory(const fs::path& path){fs::create_directories(path);require(fs::is_directory(fs::symlink_status(path)),"Compiler directory is not an owned directory");}
struct Lock {
    int fd=-1;explicit Lock(const fs::path& path){fd=open(path.c_str(),O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);require(fd>=0,"Cannot open compiler lock");
        const auto start=Clock::now();while(flock(fd,LOCK_EX|LOCK_NB)){if(milliseconds(start)>30000){close(fd);fd=-1;throw std::runtime_error("Compiler cache lock timed out");}std::this_thread::sleep_for(std::chrono::milliseconds(20));}}
    ~Lock(){if(fd>=0){flock(fd,LOCK_UN);close(fd);}}
};
void parentDeath(const char* parent){const auto expected=pid_t(std::stol(parent));require(expected>1&&prctl(PR_SET_PDEATHSIG,SIGKILL)==0&&getppid()==expected,"Compiler parent exited");}
struct Egl {
    EGLDisplay display=EGL_NO_DISPLAY;EGLConfig config=nullptr;EGLSurface surface=EGL_NO_SURFACE;EGLContext context=EGL_NO_CONTEXT;int minor=-1;
    Egl(){display=eglGetDisplay(EGL_DEFAULT_DISPLAY);EGLint major=0,version=0;require(display!=EGL_NO_DISPLAY&&eglInitialize(display,&major,&version)&&eglBindAPI(EGL_OPENGL_ES_API),"Compiler EGL initialization failed");
        const EGLint attributes[]{EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES3_BIT_KHR,EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,EGL_NONE};EGLint count=0;
        require(eglChooseConfig(display,attributes,&config,1,&count)&&count==1,"Compiler EGL configuration failed");const EGLint size[]{EGL_WIDTH,1,EGL_HEIGHT,1,EGL_NONE};surface=eglCreatePbufferSurface(display,config,size);require(surface!=EGL_NO_SURFACE,"Compiler pbuffer failed");use(0);
    }
    void use(int version){if(context!=EGL_NO_CONTEXT&&minor==version)return;
        eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);if(context!=EGL_NO_CONTEXT)eglDestroyContext(display,context);
        const EGLint attributes[]{EGL_CONTEXT_MAJOR_VERSION_KHR,3,EGL_CONTEXT_MINOR_VERSION_KHR,version,EGL_NONE};context=eglCreateContext(display,config,EGL_NO_CONTEXT,attributes);
        require(context!=EGL_NO_CONTEXT&&eglMakeCurrent(display,surface,surface,context),"Compiler GLES context failed");minor=version;
    }
    ~Egl(){if(display!=EGL_NO_DISPLAY){eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);if(context!=EGL_NO_CONTEXT)eglDestroyContext(display,context);if(surface!=EGL_NO_SURFACE)eglDestroySurface(display,surface);eglTerminate(display);}}
};
std::string glString(GLenum name){const auto* value=_glGetString(name);return value?reinterpret_cast<const char*>(value):"";}
Json driver(){
    GLint count=0;_glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS,&count);require(count>=0&&count<=128,"Invalid program binary format count");std::vector<GLint> formats(size_t(count),0);if(count)_glGetIntegerv(GL_PROGRAM_BINARY_FORMATS,formats.data());
    return {{"vendor",glString(GL_VENDOR)},{"renderer",glString(GL_RENDERER)},{"version",glString(GL_VERSION)},{"glsl",glString(GL_SHADING_LANGUAGE_VERSION)},{"extensions",glString(GL_EXTENSIONS)},{"formats",formats}};
}
uint64_t treeBytes(const fs::path& root){uint64_t total=0;for(const auto& entry:fs::recursive_directory_iterator(root,fs::directory_options::skip_permission_denied)){const auto status=entry.symlink_status();if(fs::is_regular_file(status))total+=entry.file_size();}return total;}
void prune(const fs::path& base,const fs::path& current){
    std::vector<std::pair<fs::file_time_type,fs::path>> old;uint64_t other=0;
    for(const auto& entry:fs::directory_iterator(base))if(entry.path()!=current&&hexKey(entry.path().filename().string())&&fs::is_directory(entry.symlink_status())){old.push_back({entry.last_write_time(),entry.path()});other+=treeBytes(entry.path());}
    std::sort(old.begin(),old.end());size_t count=old.size();for(const auto& entry:old){if(other<=cacheQuota&&count<=8)break;const auto size=treeBytes(entry.second);fs::remove_all(entry.second);other-=std::min(other,size);--count;}
}
bool present(const fs::path& root,const std::string& key){return hexKey(key)&&fs::is_regular_file(fs::symlink_status(root/(key+".json")))&&fs::is_regular_file(fs::symlink_status(root/(key+".bin")));}
void store(const fs::path& root,const std::string& key,const std::string& driverKey,GLenum format,const std::string& data){
    require(hexKey(key)&&hexKey(driverKey)&&!data.empty()&&data.size()<=binaryLimit,"Invalid prepared binary identity");
    const Json metadata{{"schema","gfx-gles-program-binary/1"},{"key",key},{"driver",driverKey},{"format",format},{"bytes",data.size()},{"sha256",digest(data)}};
    {Lock lock(root/"usage.lock");const auto usage=root/"usage";uint64_t bytes=std::stoull(read(usage,64));const auto extra=data.size()+metadata.dump().size();require(extra<=cacheQuota&&bytes<=cacheQuota-extra,"Program binary cache quota exceeded");atomic(usage,std::to_string(bytes+extra),false);}
    // Cache entries are regenerable. Atomic rename and content checks protect
    // readers; a power-loss miss recompiles. Avoid a disk barrier per program.
    atomic(root/(key+".bin"),data,false);atomic(root/(key+".json"),metadata.dump(),false);
}
void materializeSources(Json& plan,const fs::path& root);
Json shaderCode(const Json& plan,const std::string& key,const fs::path& root){
    require(hexKey(key),"Invalid source key");auto code=plan.at("shaders").at(key);
    std::string text;try{text=read(root/"sources"/(key+".glsl"),2*1024*1024);require(!text.empty()&&text.size()==code.at("bytes").get<uint64_t>()&&digest(text)==code.at("sha256"),"Prepared GLSL source checksum mismatch");}
    catch(const std::exception&){const auto* trace=std::getenv("GFX_GLES_INPUT_TRACE");const auto* expected=std::getenv("GFX_GLES_TRACE_SHA");require(trace&&expected&&traceDigest(trace)==expected,"Cannot recover source from a changed trace");auto restored=compilerPlan(trace);require(traceDigest(trace)==expected,"Trace changed during source recovery");materializeSources(restored,root);text=read(root/"sources"/(key+".glsl"),2*1024*1024);require(text.size()==code.at("bytes").get<uint64_t>()&&digest(text)==code.at("sha256"),"Recovered source identity differs from its descriptor");}
    code["source"]=text;return code;
}
void materializeSources(Json& plan,const fs::path& root){
    directory(root/"sources");uint64_t total=0;
    for(auto it=plan.at("shaders").begin();it!=plan.at("shaders").end();++it){require(hexKey(it.key()),"Invalid collected source identity");auto& code=it.value();const auto& text=code.at("source").get_ref<const std::string&>();total+=text.size();require(text.size()<=2*1024*1024&&total<=512ull*1024*1024,"GLSL materialization quota exceeded");
        const auto hash=digest(text);atomic(root/"sources"/(it.key()+".glsl"),text,false);code["bytes"]=text.size();code["sha256"]=hash;code.erase("source");
    }
    plan["source_storage"]="checked-content-files/1";require(treeBytes(root)<=cacheQuota,"Prepared sources exceed cache quota");
}
std::string shaderLog(GLuint shader){GLint size=0;_glGetShaderiv(shader,GL_INFO_LOG_LENGTH,&size);std::string text(size_t(std::max(1,std::min(size,8192))),'\0');_glGetShaderInfoLog(shader,GLsizei(text.size()),nullptr,text.data());return text;}
std::string programLog(GLuint program){GLint size=0;_glGetProgramiv(program,GL_INFO_LOG_LENGTH,&size);std::string text(size_t(std::max(1,std::min(size,8192))),'\0');_glGetProgramInfoLog(program,GLsizei(text.size()),nullptr,text.data());return text;}
GLuint compile(const Json& code){const auto shader=_glCreateShader(code.at("type").get<GLenum>());require(shader!=0,"Cannot create worker shader");const auto& text=code.at("source").get_ref<const std::string&>();const char* source=text.c_str();GLint length=GLint(text.size());_glShaderSource(shader,1,&source,&length);_glCompileShader(shader);GLint status=0;_glGetShaderiv(shader,GL_COMPILE_STATUS,&status);if(!status){const auto log=shaderLog(shader);_glDeleteShader(shader);throw std::runtime_error("Worker shader compilation failed: "+log);}return shader;}
void linkSettings(GLuint program,const Json& job){
    _glProgramParameteri(program,GL_PROGRAM_BINARY_RETRIEVABLE_HINT,GL_TRUE);_glProgramParameteri(program,GL_PROGRAM_SEPARABLE,job.at("separable").get<bool>()?GL_TRUE:GL_FALSE);
    for(auto it=job.at("attributes").begin();it!=job.at("attributes").end();++it)_glBindAttribLocation(program,it.value().get<GLuint>(),it.key().c_str());
    for(auto it=job.at("fragments").begin();it!=job.at("fragments").end();++it){const auto index=it.value().at(1).get<GLuint>();
        using Bind=void(*)(GLuint,GLuint,GLuint,const char*);using Single=void(*)(GLuint,GLuint,const char*);
        if(index){auto fn=reinterpret_cast<Bind>(eglGetProcAddress("glBindFragDataLocationIndexedEXT"));require(fn!=nullptr,"Indexed fragment binding unavailable");fn(program,it.value().at(0).get<GLuint>(),index,it.key().c_str());}
        else {auto fn=reinterpret_cast<Single>(eglGetProcAddress("glBindFragDataLocationEXT"));require(fn!=nullptr,"Fragment binding unavailable");fn(program,it.value().at(0).get<GLuint>(),it.key().c_str());}
    }
    {std::vector<std::string> names=job.at("feedback").get<std::vector<std::string>>();std::vector<const char*> pointers;for(const auto& name:names)pointers.push_back(name.c_str());_glTransformFeedbackVaryings(program,GLsizei(pointers.size()),pointers.empty()?nullptr:pointers.data(),job.at("feedback_mode").get<GLenum>());}
}
Json worker(const fs::path& planPath,const fs::path& queue,const fs::path& root,const std::string& driverKey){
    const auto started=Clock::now();const auto plan=readJson(planPath);Egl egl;require(digest(driver().dump())==driverKey,"Compiler worker driver identity changed");
    const auto pending=readJson(queue.string()+".jobs");Json report{{"pid",getpid()},{"programs",0},{"compile_calls",0},{"failures",Json::object()}};
    std::map<std::string,GLuint> shaders;std::deque<std::string> order;double compileMs=0,linkMs=0,binaryMs=0,storeMs=0;
    for(;;){size_t index=0;{Lock lock(queue.string()+".lock");index=size_t(std::stoull(read(queue,64)));if(index>=pending.size())break;atomic(queue,std::to_string(index+1),false);}
        const auto key=pending.at(index).get<std::string>();GLuint program=0;
        try{const auto& job=plan.at("jobs").at(key);const auto minor=job.at("profile").at("minor").get<int>();if(egl.minor!=minor){for(const auto& item:shaders)_glDeleteShader(item.second);shaders.clear();order.clear();egl.use(minor);}
            program=_glCreateProgram();require(program!=0,"Cannot create worker program");linkSettings(program,job);
            for(const auto& stage:job.at("stages")){const auto shaderKey=stage.get<std::string>();auto found=shaders.find(shaderKey);
                if(found==shaders.end()){const auto before=Clock::now();const auto shader=compile(shaderCode(plan,shaderKey,root));compileMs+=milliseconds(before);found=shaders.emplace(shaderKey,shader).first;order.push_back(shaderKey);report["compile_calls"]=report.at("compile_calls").get<unsigned>()+1;}
                _glAttachShader(program,found->second);
            }
            const auto linkStarted=Clock::now();_glLinkProgram(program);GLint status=0;_glGetProgramiv(program,GL_LINK_STATUS,&status);linkMs+=milliseconds(linkStarted);require(status!=0,"Worker link failed: "+programLog(program));
            GLint length=0;_glGetProgramiv(program,GL_PROGRAM_BINARY_LENGTH,&length);require(length>0&&uint64_t(length)<=binaryLimit,"Worker returned no bounded program binary");
            const auto binaryStarted=Clock::now();std::string binary(size_t(length),'\0');GLsizei written=0;GLenum format=0;_glGetProgramBinary(program,length,&written,&format,binary.data());binaryMs+=milliseconds(binaryStarted);require(written>0&&written<=length,"Worker binary export failed");binary.resize(size_t(written));const auto storeStarted=Clock::now();store(root,key,driverKey,format,binary);storeMs+=milliseconds(storeStarted);report["programs"]=report.at("programs").get<unsigned>()+1;
        }catch(const std::exception& error){report["failures"][key]=error.what();}
        if(program)_glDeleteProgram(program);while(order.size()>256){const auto key=order.front();_glDeleteShader(shaders.at(key));shaders.erase(key);order.pop_front();}
    }
    for(const auto& item:shaders)_glDeleteShader(item.second);struct rusage usage{};getrusage(RUSAGE_SELF,&usage);report["peak_rss_kb"]=usage.ru_maxrss;report["wall_ms"]=milliseconds(started);report["compile_ms"]=compileMs;report["link_ms"]=linkMs;report["binary_export_ms"]=binaryMs;report["store_ms"]=storeMs;report["user_cpu_ms"]=usage.ru_utime.tv_sec*1000.0+usage.ru_utime.tv_usec/1000.0;report["system_cpu_ms"]=usage.ru_stime.tv_sec*1000.0+usage.ru_stime.tv_usec/1000.0;return report;
}
pid_t launch(const std::string& executable,const std::vector<std::string>& arguments){
    std::vector<char*> argv;argv.push_back(const_cast<char*>(executable.c_str()));for(const auto& argument:arguments)argv.push_back(const_cast<char*>(argument.c_str()));argv.push_back(nullptr);
    const auto parent=getpid();const auto pid=fork();require(pid>=0,"Cannot spawn compiler process");if(pid==0){if(prctl(PR_SET_PDEATHSIG,SIGKILL)||getppid()!=parent)_exit(125);
        execv(executable.c_str(),argv.data());_exit(126);
    }return pid;
}
bool waitAll(std::vector<pid_t> children,unsigned seconds){const auto start=Clock::now();bool success=true;
    while(!children.empty()){for(auto it=children.begin();it!=children.end();){int status=0;const auto result=waitpid(*it,&status,WNOHANG);if(result==*it){success&=WIFEXITED(status)&&WEXITSTATUS(status)==0;it=children.erase(it);}else if(result<0){success=false;it=children.erase(it);}else ++it;}
        if(milliseconds(start)>seconds*1000.0){for(auto pid:children)kill(pid,SIGKILL);for(auto pid:children)waitpid(pid,nullptr,0);return false;}if(!children.empty())std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }return success;
}
struct Runtime {Json plan,report;fs::path root,output;std::string driverKey;std::set<uint64_t> skip;std::set<std::string> valid,rejected;uint64_t hits=0,fallbacks=0,skipped=0;bool enabled=false;};
Runtime& runtime(){static Runtime value;return value;}
void report(){auto& state=runtime();if(state.output.empty())return;state.report["binary_loads"]=state.hits;state.report["source_fallback_links"]=state.fallbacks;state.report["skipped_compile_calls"]=state.skipped;state.report["rejected_binaries"]=state.rejected.size();if(state.enabled){state.report["ready_programs"]=state.valid.size()-state.rejected.size();state.report["complete"]=state.valid.size()==state.plan.at("jobs").size()&&state.plan.at("unsupported_links")==0&&state.rejected.empty();}atomic(state.output,state.report.dump(2));}
void prepare(const char* executable,const char* trace){
    setenv("GFX_GLES_INPUT_TRACE",trace,1);
    auto& state=runtime();const auto started=Clock::now();const auto* cache=std::getenv("GFX_GLES_PROGRAM_CACHE");const auto* output=std::getenv("GFX_GLES_OUTPUT");const auto* traceHash=std::getenv("GFX_GLES_TRACE_SHA");require(cache&&output&&traceHash&&hexKey(traceHash),"Missing compiler cache identity");
    const fs::path scratch(output),base(cache);state.output=scratch/"program-cache.json";directory(base);directory(scratch);Lock global(base/"coordinator.lock");
    const auto probe=scratch/"compiler-probe.json";const auto parent=std::to_string(getpid());
    require(waitAll({launch(executable,{"--gfx-compile-probe",probe.string(),parent})},15),"Compiler driver probe failed");const auto identity=readJson(probe,65536);require(!identity.at("formats").empty(),"Driver exposes no program binary formats");state.driverKey=digest(identity.dump());
    const std::string build=std::getenv("GFX_GLES_DRIVER_BUILD")?std::getenv("GFX_GLES_DRIVER_BUILD"):"";
    const auto key=digest(std::string("gfx-gles-compiler/2:")+traceHash+":"+state.driverKey+":"+build);state.root=base/key;prune(base,state.root);directory(state.root);
    // Recover only our staging names. Published binary/header pairs are verified below.
    for(const auto& entry:fs::recursive_directory_iterator(state.root))if(entry.path().filename().string().find(".partial-")!=std::string::npos&&!fs::is_directory(entry.symlink_status()))fs::remove(entry.path());
    const auto planPath=state.root/"plan.json";bool reused=false;
    // The immutable descriptor is validated here. Individual source/binary
    // payloads are checked when consumed, not scanned across the whole catalog.
    try{state.plan=readJson(planPath);reused=state.plan.value("schema",std::string{})=="gfx-gles-compile-plan/2"&&state.plan.value("trace_sha256",std::string{})==traceHash&&state.plan.value("driver",std::string{})==state.driverKey&&state.plan.value("content_sha256",std::string{})==digest(state.plan.at("content").dump());}catch(...){reused=false;}
    if(!reused){require(traceDigest(trace)==traceHash,"Preparation trace checksum mismatch");auto plan=compilerPlan(trace);require(traceDigest(trace)==traceHash,"Trace changed while collecting programs");materializeSources(plan,state.root);const auto text=plan.dump();require(text.size()<=planLimit,"Program plan exceeds disk quota");state.plan={{"schema","gfx-gles-compile-plan/2"},{"trace_sha256",traceHash},{"driver",state.driverKey},{"content_sha256",digest(text)},{"content",std::move(plan)}};const auto serialized=state.plan.dump();require(serialized.size()<=planLimit,"Materialized program plan exceeds disk quota");atomic(planPath,serialized);}
    auto content=std::move(state.plan["content"]);state.plan=std::move(content);atomic(state.root/"usage",std::to_string(treeBytes(state.root)),false);
    Json pending=Json::array();size_t hits=0;for(auto it=state.plan.at("jobs").begin();it!=state.plan.at("jobs").end();++it){
        const auto ready=present(state.root,it.key());
        if(!ready)pending.push_back(it.key());else{++hits;state.valid.insert(it.key());}
    }
    unsigned workers=8;if(const auto* count=std::getenv("GFX_GLES_COMPILER_WORKERS"))workers=unsigned(std::stoul(count));require(workers>=1&&workers<=8,"Compiler workers must be 1..8");workers=std::min(workers,unsigned(pending.size()));
    state.report={{"schema","gfx-gles-program-cache/1"},{"compiler_abi",2},{"trace_sha256",traceHash},{"driver",identity},{"driver_sha256",state.driverKey},{"cache_directory",state.root.string()},{"plan_reused",reused},{"source_bytes",state.plan.at("source_bytes")},{"source_storage",state.plan.at("source_storage")},{"jobs",state.plan.at("jobs").size()},{"links",state.plan.at("links").size()},{"unsupported_links",state.plan.at("unsupported_links")},{"cache_hits",hits},{"cache_misses",pending.size()},{"workers",workers},{"worker_reports",Json::array()}};
    const auto queue=scratch/"compiler-queue";atomic(queue,"0");atomic(queue.string()+".jobs",pending.dump());const auto workerPlan=scratch/"compiler-plan.json";
    if(workers){atomic(workerPlan,state.plan.dump());std::vector<pid_t> children;
        for(unsigned i=0;i<workers;++i){const auto path=(scratch/("compiler-worker-"+std::to_string(i)+".json")).string();const auto pid=launch(executable,{"--gfx-compile-worker",workerPlan.string(),queue.string(),state.root.string(),state.driverKey,path,parent});children.push_back(pid);atomic(scratch/("compiler-worker-"+std::to_string(i)+".pid"),std::to_string(pid),false);}
        unsigned seconds=150;if(const auto* value=std::getenv("GFX_GLES_COMPILER_SECONDS"))seconds=unsigned(std::stoul(value));require(seconds>=1&&seconds<=1770,"Invalid compiler time bound");state.report["workers_exited_cleanly"]=waitAll(children,seconds);
        for(unsigned i=0;i<workers;++i)try{state.report["worker_reports"].push_back(readJson(scratch/("compiler-worker-"+std::to_string(i)+".json"),4*1024*1024));}catch(...){state.report["worker_reports"].push_back({{"error","Worker exited without a complete report"}});}
    }
    state.report["validation_policy"]="on_use";
    for(const auto& key:pending){const auto value=key.get<std::string>();if(present(state.root,value))state.valid.insert(value);}
    std::set<uint64_t> blocked;for(const auto& link:state.plan.at("links")){const bool valid=state.valid.count(link.at("key").get<std::string>())!=0;for(const auto& stage:link.at("stages")){const auto call=stage.at("compile").get<uint64_t>();if(call)(valid?state.skip:blocked).insert(call);}}
    for(auto value:blocked)state.skip.erase(value);state.enabled=true;state.report["ready_programs"]=state.valid.size();state.report["complete"]=state.valid.size()==state.plan.at("jobs").size()&&state.plan.at("unsupported_links")==0;state.report["cache_bytes"]=treeBytes(state.root);state.report["prepare_ms"]=milliseconds(started);report();
    // Source plan is durable; workers' large job descriptions belong only to this run.
    fs::remove(workerPlan);
}
}
int compilerMain(int argc,char** argv){
    try{
        if(argc==4&&std::string(argv[1])=="--gfx-compile-probe"){parentDeath(argv[3]);Egl egl;atomic(argv[2],driver().dump());return 0;}
        if(argc==8&&std::string(argv[1])=="--gfx-compile-worker"){parentDeath(argv[7]);const auto value=worker(argv[2],argv[3],argv[4],argv[5]);atomic(argv[6],value.dump());return 0;}
        if(!std::getenv("GFX_GLES_PROGRAM_CACHE"))return -1;
        prepare(argv[0],argv[argc-1]);if(std::getenv("GFX_GLES_PREPARE_ONLY"))return 0;return -1;
    }catch(const std::exception& error){fprintf(stderr,"program_cache_unavailable: %s\n",error.what());
        if(argc>1&&std::string(argv[1]).rfind("--gfx-compile-",0)==0)return 2;
        auto& state=runtime();state.enabled=false;state.skip.clear();state.valid.clear();state.report={{"schema","gfx-gles-program-cache/1"},{"compiler_abi",2},{"trace_sha256",std::getenv("GFX_GLES_TRACE_SHA")?std::getenv("GFX_GLES_TRACE_SHA"):""},{"complete",false},{"unavailable",error.what()}};try{report();}catch(...){}
        return std::getenv("GFX_GLES_PREPARE_ONLY")?2:-1;
    }
}
bool skipCachedCompile(const trace::Call& call){auto& state=runtime();if(!state.enabled||!state.skip.count(call.no))return false;++state.skipped;return true;}
bool loadCachedProgram(unsigned program,const trace::Call& call){
    auto& state=runtime();if(!state.enabled)return false;const auto found=state.plan.at("links").find(std::to_string(call.no));if(found==state.plan.at("links").end())return false;const auto key=found->at("key").get<std::string>();if(!state.valid.count(key)){++state.fallbacks;return false;}
    try{const auto metadata=readJson(state.root/(key+".json"),65536);require(metadata.value("schema",std::string{})=="gfx-gles-program-binary/1"&&metadata.value("key",std::string{})==key&&metadata.value("driver",std::string{})==state.driverKey,"Prepared binary identity mismatch");const auto data=read(state.root/(key+".bin"),binaryLimit);
        require(!data.empty()&&data.size()==metadata.at("bytes").get<uint64_t>()&&digest(data)==metadata.at("sha256"),"Prepared binary checksum mismatch at use");
        _glProgramBinary(program,metadata.at("format").get<GLenum>(),data.data(),GLsizei(data.size()));GLint linked=0;_glGetProgramiv(program,GL_LINK_STATUS,&linked);require(linked!=0,"Driver rejected prepared binary");++state.hits;return true;
    }catch(const std::exception& error){fprintf(stderr,"program_cache_fallback: %s\n",error.what());++state.fallbacks;
        state.rejected.insert(key);
        // Remove the rejected proof first. The next operation will prepare this
        // one job again instead of repeatedly loading a driver-rejected binary.
        unlink((state.root/(key+".json")).c_str());unlink((state.root/(key+".bin")).c_str());
        // Restore each original shader's last compiled source, not a later
        // glShaderSource mutation. Keep current source text for subsequent calls.
        for(const auto& stage:found->at("stages")){const auto shader=gfxGlesMappedShader(stage.at("shader").get<unsigned>());const auto shaderKey=stage.at("key").get<std::string>();if(shaderKey.empty())continue;
            GLint length=0;_glGetShaderiv(shader,GL_SHADER_SOURCE_LENGTH,&length);std::string current(size_t(std::max(1,length)),'\0');GLsizei actual=0;_glGetShaderSource(shader,GLsizei(current.size()),&actual,current.data());
            const auto code=shaderCode(state.plan,shaderKey,state.root);const auto& text=code.at("source").get_ref<const std::string&>();const char* source=text.c_str();GLint size=GLint(text.size());_glShaderSource(shader,1,&source,&size);_glCompileShader(shader);source=current.c_str();size=actual;_glShaderSource(shader,1,&source,&size);
        }
        // Consume the binary-load error before executing the genuine source link.
        for(unsigned i=0;i<16&&_glGetError()!=GL_NO_ERROR;++i){} _glLinkProgram(program);return true;
    }
}
void finishCompiler(){try{report();}catch(const std::exception& error){fprintf(stderr,"program_cache_report_failed: %s\n",error.what());}}
void compilerRequest(const std::string& output){auto& state=runtime();state.output=std::filesystem::path(output)/"program-cache.json";state.hits=state.fallbacks=state.skipped=0;state.report["prepare_ms"]=0;state.report["workers"]=0;state.report["cache_misses"]=0;state.report["state_resident"]=true;}
bool compilerRecordedSource(unsigned long long link,unsigned long long shader,std::string& source,unsigned long long& compiled){
    auto& state=runtime();if(!state.enabled)return false;
    try{const auto found=state.plan.at("links").find(std::to_string(link));if(found==state.plan.at("links").end())return false;for(const auto& stage:found->at("stages"))if(stage.at("shader").get<uint64_t>()==shader&&!stage.at("key").get<std::string>().empty()){
        const auto code=shaderCode(state.plan,stage.at("key").get<std::string>(),state.root);source=code.at("source").get<std::string>();compiled=stage.at("compile").get<uint64_t>();return !source.empty();
    }}catch(...){}return false;
}
}
