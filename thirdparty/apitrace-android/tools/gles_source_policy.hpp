#pragma once
// Capture-only capability view. The driver binary entry points remain usable
// for applications which ignore the advertised no-cache profile.
#include <string>
#include <sstream>
#include <map>
#include <mutex>

namespace gfx::gles_agent::source_policy {
inline bool BinaryExtension(const std::string& value){return value=="GL_OES_get_program_binary"||value=="GL_ARB_get_program_binary";}
inline std::string Filter(const std::string& extensions){
    std::istringstream input(extensions);std::string token,result;
    while(input>>token)if(!BinaryExtension(token)){if(!result.empty())result+=' ';result+=token;}return result;
}
inline const unsigned char* Intern(const unsigned char* extensions){
    if(!extensions)return nullptr;
    static std::mutex mutex;static std::map<std::string,std::string> strings;
    std::lock_guard<std::mutex> guard(mutex);const std::string raw(reinterpret_cast<const char*>(extensions));
    const auto old=strings.find(raw);if(old!=strings.end())return reinterpret_cast<const unsigned char*>(old->second.c_str());
    // GL strings have context lifetime. Never invalidate a pointer already
    // returned to the application; unusual unbounded driver views pass through.
    if(raw.size()>65536||strings.size()>=64)return extensions;
    const auto entry=strings.emplace(raw,Filter(raw));return reinterpret_cast<const unsigned char*>(entry.first->second.c_str());
}
template<class Getter> unsigned Count(unsigned rawCount,Getter get){unsigned count=0;for(unsigned i=0;i<rawCount;++i){const auto* value=get(i);if(value&&!BinaryExtension(reinterpret_cast<const char*>(value)))++count;}return count;}
template<class Getter> unsigned Index(unsigned index,unsigned rawCount,Getter get){
    unsigned filtered=0;for(unsigned i=0;i<rawCount;++i){const auto* value=get(i);if(value&&!BinaryExtension(reinterpret_cast<const char*>(value))&&filtered++==index)return i;}
    return rawCount; // Let the real driver produce INVALID_VALUE for an invalid index.
}
}
