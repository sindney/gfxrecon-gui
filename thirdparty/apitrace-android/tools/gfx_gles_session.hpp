#pragma once
#include <cstdint>
namespace trace { class Call; class AbstractParser; }
namespace gfxgles {
int sessionMain(int argc,char** argv);
void sessionParser(trace::AbstractParser* parser);
void sessionHandoff(const trace::Call* next);
void sessionExecuted(const trace::Call& call);
void sessionBoundary(trace::Call& call);
}
