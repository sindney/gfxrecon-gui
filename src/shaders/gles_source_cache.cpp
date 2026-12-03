#include "shaders/gles_source_cache.h"
#include "core/artifacts.h"
#include "core/compression.h"
#include <sqlite3.h>
#include <lz4.h>
#include <fstream>
#include <array>
#include <algorithm>
#include <cstring>
#include <memory>
#include <map>
#include <set>
#include <stdexcept>

namespace gfx {
namespace {
using Bytes=std::vector<uint8_t>;
void check(bool value,const std::string& message){if(!value)throw std::runtime_error("source_cache_invalid: "+message);}
void cancelled(const std::atomic_bool* flag){if(flag&&flag->load())throw std::runtime_error("cancelled: Shader source association cancelled");}
uint32_t u32(const Bytes& data,size_t at){check(at<=data.size()&&data.size()-at>=4,"Truncated cache record");return uint32_t(data[at])|(uint32_t(data[at+1])<<8)|(uint32_t(data[at+2])<<16)|(uint32_t(data[at+3])<<24);}
std::string hex(const uint8_t* data,size_t length){const char* digits="0123456789abcdef";std::string out;for(size_t i=0;i<length;++i){out+=digits[data[i]>>4];out+=digits[data[i]&15];}return out;}
Bytes file(const std::filesystem::path& path){const auto size=std::filesystem::file_size(path);check(size&&size<=256ull*1024*1024,"Application cache exceeds the 256 MiB bound");std::ifstream input(path,std::ios::binary);Bytes bytes(size);check(bool(input.read(reinterpret_cast<char*>(bytes.data()),std::streamsize(size))),"Cannot read application cache");return bytes;}
uint64_t format(const Json& value){return value.is_string()?std::stoull(value.get<std::string>(),nullptr,0):value.get<uint64_t>();}
struct Database {
    sqlite3* db=nullptr;
    explicit Database(const std::filesystem::path& path){const auto status=sqlite3_open_v2(path.u8string().c_str(),&db,SQLITE_OPEN_READONLY,nullptr);if(status!=SQLITE_OK){if(db)sqlite3_close_v2(db);db=nullptr;check(false,"Cannot open the application shader database read-only");}sqlite3_busy_timeout(db,1000);}
    ~Database(){if(db)sqlite3_close_v2(db);}
    Bytes shader(const uint8_t* hash,std::string& usedKey){
        uint64_t key=0;for(unsigned i=0;i<8;++i)key|=uint64_t(hash[i])<<(i*8);
        std::array<std::string,2> forms{std::to_string(key),std::to_string(int64_t(key))};Bytes result;
        for(size_t n=0;n<forms.size();++n){if(n&&forms[n]==forms[0])continue;
            sqlite3_stmt* raw=nullptr;check(sqlite3_prepare_v2(db,"SELECT Value FROM MyTable WHERE Key=?",-1,&raw,nullptr)==SQLITE_OK,"Unsupported shader database schema");
            std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)> statement(raw,sqlite3_finalize);sqlite3_bind_text(raw,1,forms[n].c_str(),-1,SQLITE_TRANSIENT);
            const auto status=sqlite3_step(raw);if(status==SQLITE_DONE)continue;check(status==SQLITE_ROW,"Cannot read application shader row");
            const auto count=sqlite3_column_bytes(raw,0);check(sqlite3_column_type(raw,0)==SQLITE_BLOB&&count>0&&count<=2*1024*1024,"Invalid shader database blob");
            check(result.empty(),"Ambiguous signed/unsigned shader database keys");const auto* data=static_cast<const uint8_t*>(sqlite3_column_blob(raw,0));result.assign(data,data+count);usedKey=forms[n];
            check(sqlite3_step(raw)==SQLITE_DONE,"Duplicate shader database key");
        }check(!result.empty(),"The exact engine shader key was not found in the application database");return result;
    }
};
}
Json ResolveGlesApplicationSourceBatch(const std::filesystem::path& programCache,const std::filesystem::path& shaderDatabase,const Json& binaries,const std::atomic_bool* cancel){
    check(binaries.is_array()&&binaries.size()<=4097,"Invalid or oversized binary inventory");
    auto identity=[](uint64_t value,const std::string& hash){return std::to_string(value)+":"+hash;};
    std::map<std::string,Json> wanted;std::set<uint64_t> sizes;
    for(const auto& binary:binaries){const auto hash=binary.at("sha256").get<std::string>();const auto count=binary.at("bytes").get<uint64_t>();
        check(hash.size()==64&&hash.find_first_not_of("0123456789abcdef")==std::string::npos&&count&&count<=32*1024*1024,"Invalid requested binary identity");
        wanted[identity(format(binary.at("format")),hash)]=binary;sizes.insert(count+4);
    }
    const auto bytes=file(programCache);check(u32(bytes,0)==4,"Unsupported UE program cache version");const auto compressed=u32(bytes,20),count=u32(bytes,24),valid=u32(bytes,28);
    check(compressed<=1&&count>0&&count<=100000&&valid>=32&&valid<=bytes.size(),"Invalid UE cache header");
    struct Match{Json program;std::array<std::array<uint8_t,20>,6> hashes{};bool ambiguous=false;};std::map<std::string,Match> matches;size_t at=32;
    for(uint32_t i=0;i<count;++i){cancelled(cancel);check(at<=valid&&valid-at>=124,"Truncated UE program key");const auto begin=at;const auto size=u32(bytes,at+120);at+=124;
        check(size&&size<=32*1024*1024&&size<=valid-at,"Invalid UE program payload length");const auto decodedSize=compressed?(size>=4?u32(bytes,at):0):size;
        if(sizes.count(decodedSize)){const auto data=compressed?InflateZlibData(bytes.data()+at+4,size-4,size_t(decodedSize)):Bytes(bytes.begin()+at,bytes.begin()+at+size);
            const auto hash=Sha256Text(std::string(reinterpret_cast<const char*>(data.data()+4),data.size()-4));const auto binaryFormat=u32(data,0);const auto key=identity(binaryFormat,hash);const auto request=wanted.find(key);
            if(request!=wanted.end()&&request->second.at("bytes").get<uint64_t>()==data.size()-4){
                const auto previous=matches.find(key);auto& match=matches[key];std::array<std::array<uint8_t,20>,6> hashes{};
                for(size_t stage=0;stage<6;++stage)std::copy_n(bytes.data()+begin+stage*20,20,hashes[stage].begin());
                if(previous!=matches.end()){if(match.hashes!=hashes)match.ambiguous=true;}
                else{match.hashes=hashes;match.program={{"format",binaryFormat},{"binary_sha256",hash},{"binary_bytes",data.size()-4},{"program_cache_offset",begin},{"association","Exact driver binary SHA-256 to serialized UE program key to the application's shader database key"},{"stages",Json::array()}};}
            }
        }at+=size;
    }
    check(at==valid,"Program count and valid cache size disagree");
    Database database(shaderDatabase);const char* stages[]{"vertex","fragment","geometry","tessellationControl","tessellationEvaluation","compute"};const char frequencies[]{'V','P','G','H','D','C'};
    const auto programHash=CachedSha256File(programCache,cancel),databaseHash=CachedSha256File(shaderDatabase,cancel);Json result={{"programs",Json::array()},{"unavailable",Json::array()}};
    for(const auto& request:wanted){cancelled(cancel);const auto entry=matches.find(request.first);
        if(entry==matches.end()){result["unavailable"].push_back({{"binary",request.second},{"reason","Application cache does not contain this exact captured driver binary"}});continue;}
        if(entry->second.ambiguous){result["unavailable"].push_back({{"binary",request.second},{"reason","Different engine stage keys claim the same binary; source association is ambiguous"}});continue;}
        auto found=entry->second.program;const auto& hashes=entry->second.hashes;
        try{
    for(size_t i=0;i<hashes.size();++i){cancelled(cancel);const auto& hash=hashes[i];if(std::all_of(hash.begin(),hash.end(),[](uint8_t b){return b==0;}))continue;
        std::string key;const auto compressedCode=database.shader(hash.data(),key);Bytes code(2*1024*1024);const auto size=LZ4_decompress_safe(reinterpret_cast<const char*>(compressedCode.data()),reinterpret_cast<char*>(code.data()),int(compressedCode.size()),int(code.size()));
        check(size>6,"Invalid LZ4 shader data");code.resize(size);check(u32(code,0)==0x474c534c&&code[4]=='S'&&code[5]==frequencies[i],"Shader code header does not match its program stage");
        const auto marker=std::search(code.begin(),code.end(),std::begin("#version"),std::end("#version")-1);check(marker!=code.end()&&size_t(marker-code.begin())<65536,"No bounded GLSL source in shader code");
        const auto end=std::find(marker,code.end(),uint8_t{0});check(end!=code.end(),"Unterminated application GLSL");const std::string source(marker,end);
        found["stages"].push_back({{"stage",stages[i]},{"source",source},{"source_sha256",Sha256Text(source)},{"engine_shader_hash",hex(hash.data(),hash.size())},{"database_key",key},{"lookup","Engine's first-eight-SHA1-bytes uint64 lookup; signed/unsigned SQLite representation preserved"}});
    }
    check(!found["stages"].empty(),"The associated program contains no shader stages");

            found["program_cache_sha256"]=programHash;found["shader_database_sha256"]=databaseHash;result["programs"].push_back(std::move(found));
        }catch(const std::exception& error){cancelled(cancel);result["unavailable"].push_back({{"binary",request.second},{"reason",error.what()}});}
    }return result;
}
Json ResolveGlesApplicationSources(const std::filesystem::path& programCache,const std::filesystem::path& shaderDatabase,const Json& binary,const std::atomic_bool* cancel){
    const auto result=ResolveGlesApplicationSourceBatch(programCache,shaderDatabase,Json::array({binary}),cancel);
    if(result.at("programs").empty())check(false,result.at("unavailable").front().at("reason").get<std::string>());return result.at("programs").front();
}
Json GlesSourceBinaries(const Json& pipeline){
    Json values=Json::array();if(pipeline.contains("program_binaries"))values=pipeline.at("program_binaries").value("programs",Json::array());
    check(values.is_array()&&values.size()<=4096,"Invalid captured program inventory");
    auto add=[&](const Json& program){if(program.contains("binary")&&program.at("binary").is_object()){
        const auto& binary=program.at("binary");if(std::none_of(values.begin(),values.end(),[&](const auto& old){return old.at("sha256")==binary.at("sha256")&&format(old.at("format"))==format(binary.at("format"));}))values.push_back(binary);}};
    if(pipeline.contains("program")){const auto& program=pipeline.at("program");add(program);if(program.contains("executables"))for(const auto& executable:program.at("executables"))add(executable);}
    return values;
}
std::filesystem::path GlesProgramSourcesPath(const std::filesystem::path& trace,const std::string& traceHash){return std::filesystem::u8path(trace.u8string()+".sources")/(traceHash.empty()?CachedSha256File(trace):traceHash)/"program-sources.json";}
Json ReadGlesProgramSources(const std::filesystem::path& trace,const std::string& hash,const std::atomic_bool* cancel){
    const auto path=GlesProgramSourcesPath(trace,hash);if(!std::filesystem::is_regular_file(path))return Json::object();cancelled(cancel);
    check(std::filesystem::file_size(path)<=16*1024*1024,"Source companion exceeds 16 MiB");std::ifstream input(path);const auto pack=Json::parse(input);
    check(pack.value("schema",std::string{})=="gfx-gles-program-sources/1"&&pack.at("trace_sha256")==hash&&pack.at("programs").is_array(),"Source companion belongs to another capture/schema");
    for(const auto& program:pack.at("programs")){check(program.at("binary_sha256").is_string()&&program.at("binary_sha256").get<std::string>().size()==64&&program.at("stages").is_array(),"Invalid source program identity");
        for(const auto& stage:program.at("stages")){const auto source=stage.at("source").get<std::string>();check(source.size()<=2*1024*1024&&source.find('\0')==std::string::npos&&stage.at("source_sha256")==Sha256Text(source),"Associated GLSL content changed");}
    }return pack;
}
void WriteGlesProgramSources(const std::filesystem::path& trace,const std::string& hash,const Json& input,const std::atomic_bool* cancel){
    check(hash.size()==64&&hash.find_first_not_of("0123456789abcdef")==std::string::npos,"Invalid capture digest for a source companion");
    check(input.at("trace_sha256")==hash,"Source companion does not match its output capture");auto pack=input;const auto old=ReadGlesProgramSources(trace,hash,cancel);
    if(!old.empty())for(const auto& program:old.at("programs"))if(std::none_of(pack["programs"].begin(),pack["programs"].end(),[&](const auto& value){return value.at("format")==program.at("format")&&value.at("binary_sha256")==program.at("binary_sha256");}))pack["programs"].push_back(program);
    check(pack.dump().size()<=16*1024*1024,"Materialized source companion exceeds 16 MiB");
    const auto root=std::filesystem::u8path(trace.u8string()+".sources"),directory=root/hash;
    check(std::filesystem::weakly_canonical(root).parent_path()==std::filesystem::weakly_canonical(trace.parent_path())&&std::filesystem::weakly_canonical(directory).parent_path()==std::filesystem::weakly_canonical(root),"Source companion escaped its owned hash-scoped directory");
    std::filesystem::create_directories(directory);cancelled(cancel);AtomicJson(directory/"program-sources.json",pack);
}
void AttachGlesProgramSources(const Capture& capture,const Json& program,const std::atomic_bool* cancel){
    AttachGlesProgramSourceBatch(capture,Json::array({program}),cancel);
}
void AttachGlesProgramSourceBatch(const Capture& capture,const Json& programs,const std::atomic_bool* cancel){
    const auto hash=CachedSha256File(capture.source,cancel);check(capture.fingerprint.empty()||capture.fingerprint==hash,"Capture changed before associating shader sources");
    auto pack=ReadGlesProgramSources(capture.source,hash,cancel);if(pack.empty())pack={{"schema","gfx-gles-program-sources/1"},{"trace_sha256",hash},{"programs",Json::array()}};
    for(const auto& program:programs){bool replaced=false;for(auto& old:pack["programs"])if(old.at("binary_sha256")==program.at("binary_sha256")&&old.at("format")==program.at("format")){old=program;replaced=true;break;}
    if(!replaced)pack["programs"].push_back(program);}WriteGlesProgramSources(capture.source,hash,pack,cancel);
}
bool AttachCachedGlesApplicationSources(const Capture& capture,const Json& pipeline,const std::filesystem::path& registry,const std::atomic_bool* cancel){
    if(!std::filesystem::is_regular_file(registry))return false;
    check(std::filesystem::file_size(registry)<=65536,"Oversized application source registry");std::ifstream input(registry);const auto files=Json::parse(input);
    if(files.value("schema",std::string{})!="gfx-gles-source-cache/1"||files.value("package",std::string{})!=capture.header.value("replay_package",std::string{}))return false;
    auto binaries=GlesSourceBinaries(pipeline);const auto hash=capture.fingerprint.empty()?CachedSha256File(capture.source,cancel):capture.fingerprint;auto existing=ReadGlesProgramSources(capture.source,hash,cancel);
    const auto registryHash=Sha256Text(files.dump());const auto resolution=existing.value("application_cache_resolution",Json::object());
    auto identity=[](const Json& binary){return std::to_string(format(binary.at("format")))+":"+binary.at("sha256").get<std::string>();};
    if(!existing.empty())binaries.erase(std::remove_if(binaries.begin(),binaries.end(),[&](const auto& binary){
        if(std::any_of(existing.at("programs").begin(),existing.at("programs").end(),[&](const auto& old){return old.at("binary_sha256")==binary.at("sha256")&&format(old.at("format"))==format(binary.at("format"));}))return true;
        return resolution.value("registry_sha256",std::string{})==registryHash&&resolution.value("attempted",Json::object()).contains(identity(binary));
    }),binaries.end());
    if(binaries.empty())return false;
    const auto program=std::filesystem::u8path(files.at("path").get<std::string>()),database=std::filesystem::u8path(files.at("shader_database").at("path").get<std::string>());
    if(!std::filesystem::is_regular_file(program)||!std::filesystem::is_regular_file(database)||CachedSha256File(program,cancel)!=files.at("sha256")||CachedSha256File(database,cancel)!=files.at("shader_database").at("sha256"))return false;
    const auto resolved=ResolveGlesApplicationSourceBatch(program,database,binaries,cancel);
    check(CachedSha256File(capture.source,cancel)==hash,"Capture changed during automatic source association");
    if(!resolved.at("programs").empty())AttachGlesProgramSourceBatch(capture,resolved.at("programs"),cancel);
    existing=ReadGlesProgramSources(capture.source,hash,cancel);if(existing.empty())existing={{"schema","gfx-gles-program-sources/1"},{"trace_sha256",hash},{"programs",Json::array()}};
    auto receipt=resolution.value("registry_sha256",std::string{})==registryHash?resolution:Json{{"registry_sha256",registryHash},{"attempted",Json::object()}};
    for(const auto& binary:binaries)receipt["attempted"][identity(binary)]="resolved";
    for(const auto& unavailable:resolved.at("unavailable"))receipt["attempted"][identity(unavailable.at("binary"))]=unavailable.at("reason");
    existing["application_cache_resolution"]=receipt;WriteGlesProgramSources(capture.source,hash,existing,cancel);return !resolved.at("programs").empty();
}
}
