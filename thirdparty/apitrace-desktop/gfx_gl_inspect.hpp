#pragma once
#include <cstdint>
#include <nlohmann/json.hpp>

namespace trace { class Call; }

namespace gfxgl {
bool enabled();
bool versionAtLeast(int major, int minor);
uint64_t contextIdentity();
nlohmann::json programProvenance(unsigned nativeProgram);
void retainLinkedProgram(const trace::Call& call, unsigned nativeProgram);
void inspectCall(const trace::Call& call, bool after);
}
