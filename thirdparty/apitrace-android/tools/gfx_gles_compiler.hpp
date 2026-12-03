#pragma once
#include <string>
namespace trace { class Call; }
namespace gfxgles {
// Called before retrace initializes EGL. Child workers always exec a fresh image.
int compilerMain(int argc,char** argv);
bool skipCachedCompile(const trace::Call& call);
bool loadCachedProgram(unsigned program,const trace::Call& call);
void finishCompiler();
void compilerRequest(const std::string& output);
bool compilerRecordedSource(unsigned long long link,unsigned long long shader,std::string& source,unsigned long long& compiled);
}
