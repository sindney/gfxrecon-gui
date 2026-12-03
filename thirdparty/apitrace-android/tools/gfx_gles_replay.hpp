#pragma once
#include <cstdint>
namespace trace { class Call; class AbstractParser; }
namespace gfxgles {
trace::Call* parse(trace::AbstractParser* parser);
uint64_t beginCall(trace::Call& call);
void endCall(const trace::Call& call, uint64_t start);
void finish();
bool selected(const trace::Call& call);
void inspect(const trace::Call& call, const char* directory);
bool handledCall(const trace::Call& call);
void finishDiagnostic();
void resetRequest();
}
