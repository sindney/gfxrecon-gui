#pragma once
#include <nlohmann/json.hpp>
namespace trace { class Call; }
namespace gfxgles {
void observe(const trace::Call& call);
nlohmann::json recordedProgram(unsigned thread,unsigned long long program=~0ull);
nlohmann::json recordedPipeline(unsigned thread);
nlohmann::json recordedProgramBinaries();
nlohmann::json activeProgramBindings();
unsigned long long recordedShareGroup(unsigned thread);
void restoreRecordedProgramBinding(unsigned thread,unsigned long long program);
void observeTextureAllocation(const trace::Call& call);
nlohmann::json recordedTextureLevels(unsigned long long group,unsigned object,unsigned target,unsigned face);
unsigned recordedTextureTarget(unsigned long long group,unsigned object);
nlohmann::json pipelineState(const trace::Call& call);
void captureBuffers(const trace::Call& call,nlohmann::json& state,const char* directory);
bool prepareSubdraw(trace::Call& call,nlohmann::json& state);
bool renderDiagnostic(const trace::Call& call,nlohmann::json& state,const char* directory,const char* mode=nullptr);
void finishDiagnostic();
nlohmann::json diagnosticCapabilities(const nlohmann::json& state);
void configureMultiDrawEmulation(unsigned thread,const nlohmann::json& program=nlohmann::json::object());
void* multiDrawEmulationProc(const char* name);
}
