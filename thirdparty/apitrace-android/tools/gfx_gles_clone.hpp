#pragma once
#include <nlohmann/json.hpp>
#include <string>
namespace gfxgles {
// Builds an independent source-backed executable and copies actual uniforms.
// The caller owns the result. The current program is restored before return.
unsigned cloneProgram(const nlohmann::json& program,const nlohmann::json& edits,bool positions,std::string& error,bool copyBindings=true,bool validateOutputs=true);
void applyShaderOverride(nlohmann::json& state);
void finishShaderOverride();
void capturePostVs(nlohmann::json& state,const char* directory);
void probeBinaryVertexStage(nlohmann::json& state);
}
