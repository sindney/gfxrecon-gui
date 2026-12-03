// Finite host indexer: scan binary startup records without constructing values,
// then decode only the requested complete frame window. Never trims replay data.
#include "trace_parser.hpp"
#include "trace_dump.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
uint64_t number(const char* text) {
    uint64_t value=0;const auto end=text+std::char_traits<char>::length(text);
    const auto parsed=std::from_chars(text,end,value);
    if(parsed.ec!=std::errc{}||parsed.ptr!=end||text==end)throw std::runtime_error("Invalid frame count");
    return value;
}
}
int main(int argc,char** argv) {
    using Json=nlohmann::json;namespace fs=std::filesystem;
    try {
        if(argc==2&&std::string(argv[1])=="--version"){
            std::cout<<"GFXReconstruct GLES window index protocol 1 (apitrace 14.0)\n";return 0;
        }
        if(!std::getenv("GFX_GLES_INDEX_REFERENCE_ALLOCATOR")){
#ifdef _WIN32
            _putenv_s("GFX_GLES_VALUE_POOL","1");
#else
            setenv("GFX_GLES_VALUE_POOL","1",1);
#endif
        }
        if(argc!=6)throw std::runtime_error("usage: gfx-gles-window-index TRACE WARMUP_FRAMES WINDOW_FRAMES DUMP META");
        const auto warmup=number(argv[2]),window=number(argv[3]);
        if(!window||window>10000||warmup>100000000)throw std::runtime_error("Frame window exceeds indexer bounds");
        const auto dump=fs::u8path(argv[4]),meta=fs::u8path(argv[5]);
        if(fs::exists(dump)||fs::exists(meta))throw std::runtime_error("Refusing to overwrite index output");
        const auto partial=fs::u8path(dump.u8string()+".partial"),metaPartial=fs::u8path(meta.u8string()+".partial");
        struct Remove {fs::path a,b;~Remove(){std::error_code e;fs::remove(a,e);fs::remove(b,e);}} remove{partial,metaPartial};
        trace::Parser parser;if(!parser.open(argv[1]))throw std::runtime_error("Could not open trace");
        std::ofstream out(partial,std::ios::binary);if(!out)throw std::runtime_error("Could not create index staging output");
        const auto started=std::chrono::steady_clock::now();uint64_t frames=0,prefixCalls=0,windowCalls=0,dumpedCalls=0,first=0,last=0,prefixMax=0,scanned=0;
        bool prefixSeen=false;
        for(;;){
            const bool decoding=frames>=warmup&&frames<warmup+window;
            std::unique_ptr<trace::Call> call(decoding?parser.parse_call():parser.scan_call());if(!call)break;
            ++scanned;
            if(frames<warmup){++prefixCalls;prefixMax=std::max(prefixMax,uint64_t(call->no));prefixSeen=true;}
            else if(decoding){
                if((!windowCalls&&prefixSeen&&call->no<=prefixMax)||(windowCalls&&call->no<=last))
                    throw std::runtime_error("window_index_fallback: Cross-boundary/out-of-order calls require full decoding");
                // A call entered during SCAN can return after the boundary. Its
                // entry arguments are unavailable: reject, never invent them.
                if(call->args.size()!=call->sig->num_args)throw std::runtime_error("window_index_fallback: A pending call crosses the frame boundary");
                for(const auto& arg:call->args)if(!arg.value)throw std::runtime_error("window_index_fallback: A pending call crosses the frame boundary");
                if(!windowCalls)first=call->no;last=call->no;++windowCalls;
                if(!(call->flags&trace::CALL_FLAG_VERBOSE)){
                    trace::dump(*call,out,trace::DUMP_FLAG_NO_COLOR|trace::DUMP_FLAG_THREAD_IDS|trace::DUMP_FLAG_NO_MULTILINE);
                    out<<'\n';++dumpedCalls;
                }
                if(!out||out.tellp()>std::streamoff(256ull*1024*1024))throw std::runtime_error("Window text exceeds the 256 MiB index quota");
            }else if(windowCalls&&call->no<=last)throw std::runtime_error("window_index_fallback: A trailing asynchronous call overlaps the window");
            if(call->flags&trace::CALL_FLAG_END_FRAME)++frames;
        }
        if(frames!=warmup+window||!windowCalls)throw std::runtime_error("manifest_mismatch: Complete frame window does not match the trace");
        out.close();if(!out)throw std::runtime_error("Could not finish window index");
        Json info{{"schema","gfx-gles-window-index/1"},{"warmup_frames",warmup},{"window_frames",window},
            {"total_frames",frames},{"first_call",first},{"last_call",last},{"window_calls",windowCalls},{"dumped_calls",dumpedCalls},
            {"prefix_calls",prefixCalls},{"scanned_calls",scanned},{"replay_state","unchanged_full_trace"},
            {"native_ms",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count()}};
        std::ofstream metadata(metaPartial);metadata<<info.dump(2);metadata.close();if(!metadata)throw std::runtime_error("Could not finish window metadata");
        fs::rename(partial,dump);fs::rename(metaPartial,meta);std::cout<<info.dump()<<'\n';return 0;
    }catch(const std::exception& error){std::cerr<<error.what()<<'\n';return 1;}
}
