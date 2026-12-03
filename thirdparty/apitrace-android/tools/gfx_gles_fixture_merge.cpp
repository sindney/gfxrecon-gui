// Bounded development trace transformation, never used by capture/replay runtime.
// Coalesce adjacent equivalent real draws into an explicitly derived fixture.
#include "trace_parser.hpp"
#include "trace_writer.hpp"
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#include <algorithm>
#include <sys/stat.h>
int main(int argc,char** argv){
    if(argc!=4||(!strcmp(argv[1],argv[2]))){fprintf(stderr,"usage: fixture-merge input output arrays|indirect\n");return 2;}
    struct stat existing{};if(stat(argv[2],&existing)==0){fprintf(stderr,"Refusing to overwrite an existing output\n");return 2;}
    struct stat source{};if(stat(argv[1],&source)!=0||source.st_size>16*1024*1024){fprintf(stderr,"Fixture input is missing or exceeds 16 MiB\n");return 2;}
    const bool indirect=!strcmp(argv[3],"indirect");if(!indirect&&strcmp(argv[3],"arrays"))return 2;
    trace::Parser parser;if(!parser.open(argv[1]))return 1;std::vector<std::unique_ptr<trace::Call>> calls;unsigned signature=0;
    while(auto* call=parser.parse_call()){calls.emplace_back(call);signature=std::max(signature,call->sig->id);if(calls.size()>20000){fprintf(stderr,"Fixture exceeds 20,000 calls\n");return 2;}}
    static const char* directNames[]{"mode","first","count","drawcount"};static const char* indirectNames[]{"mode","indirect","drawcount","stride"};
    const trace::FunctionSig function{signature+1,indirect?"glMultiDrawArraysIndirectEXT":"glMultiDrawArraysEXT",4,indirect?indirectNames:directNames};
    auto properties=parser.getProperties();properties["gfxrecon.derived_fixture"]="Adjacent real draw calls coalesced; compare against original capture";
    trace::Writer writer;if(!writer.open(argv[2],parser.getVersion(),properties))return 1;unsigned merged=0;
    for(size_t i=0;i<calls.size();++i){auto& first=*calls[i];bool match=false;
        if(i+1<calls.size()){const auto& second=*calls[i+1];const char* name=indirect?"glDrawArraysIndirect":"glDrawArrays";
            match=!strcmp(first.name(),name)&&!strcmp(second.name(),name)&&first.thread_id==second.thread_id&&first.arg(0).toSInt()==second.arg(0).toSInt();
            if(match&&indirect)match=second.arg(1).toUInt()==first.arg(1).toUInt()+16;
        }
        if(!match){writer.writeCall(&first);continue;}
        const auto& second=*calls[i+1];trace::Call combined(&function,trace::CALL_FLAG_RENDER,first.thread_id);combined.args[0].value=new trace::UInt(uint64_t(first.arg(0).toSInt()));
        if(indirect){combined.args[1].value=new trace::Pointer(first.arg(1).toUInt());combined.args[2].value=new trace::SInt(2);combined.args[3].value=new trace::SInt(0);}
        else{
            auto* starts=new trace::Array(2);starts->values[0]=new trace::SInt(first.arg(1).toSInt());starts->values[1]=new trace::SInt(second.arg(1).toSInt());
            auto* counts=new trace::Array(2);counts->values[0]=new trace::SInt(first.arg(2).toSInt());counts->values[1]=new trace::SInt(second.arg(2).toSInt());
            combined.args[1].value=starts;combined.args[2].value=counts;combined.args[3].value=new trace::SInt(2);
        }
        writer.writeCall(&combined);++i;++merged;
    }
    writer.close();if(!merged){fprintf(stderr,"No adjacent equivalent fixture draws found\n");return 1;}printf("Coalesced %u pairs; explicit owned emulation manifest is required\n",merged);return 0;
}
