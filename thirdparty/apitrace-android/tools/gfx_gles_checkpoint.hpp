#pragma once

namespace trace { class AbstractParser; class Call; }

namespace gfxgles {
bool checkpointWindowInput(const trace::AbstractParser& parser);

#ifdef GFXRECON_APITRACE_PORTABLE_CHECKPOINTS
int checkpointMain(int& argc, char** argv);
bool checkpointTracking();
unsigned checkpointShareGroup(unsigned thread);
void checkpointParser(trace::AbstractParser* parser);
void checkpointObserve(const trace::Call& call);
void checkpointBoundary(trace::Call& call);
void checkpointFinish();
#else
inline int checkpointMain(int&, char**) { return -1; }
inline bool checkpointTracking() { return false; }
inline unsigned checkpointShareGroup(unsigned) { return 0; }
inline void checkpointParser(trace::AbstractParser*) {}
inline void checkpointObserve(const trace::Call&) {}
inline void checkpointBoundary(trace::Call&) {}
inline void checkpointFinish() {}
#endif
}
