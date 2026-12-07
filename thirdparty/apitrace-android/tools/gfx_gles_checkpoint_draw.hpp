#pragma once

#include <map>
#include <nlohmann/json.hpp>

namespace trace { class Call; }
namespace gfxgles {
// A strict development path for one terminal default-framebuffer draw.
nlohmann::json captureTerminalDraw(const trace::Call& call, unsigned recordedProgram,
                                   const std::map<unsigned, unsigned>& buffers,
                                   const std::map<unsigned, unsigned>& textures);
void restoreTerminalDraw(const nlohmann::json& state);
bool terminalDrawCall(const trace::Call& call, bool first, bool last);
}
