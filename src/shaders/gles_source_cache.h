#pragma once
#include "analysis/capture.h"
namespace gfx {
// Resolves an exact driver binary through UE's serialized stage keys and its
// shader-code database. Does not decompile a binary or change a GPU program.
Json ResolveGlesApplicationSources(const std::filesystem::path& programCache,const std::filesystem::path& shaderDatabase,
                                   const Json& binary,const std::atomic_bool* cancel=nullptr);
// One bounded cache scan and database connection for all observed binary identities.
Json ResolveGlesApplicationSourceBatch(const std::filesystem::path& programCache,const std::filesystem::path& shaderDatabase,
                                      const Json& binaries,const std::atomic_bool* cancel=nullptr);
Json GlesSourceBinaries(const Json& pipeline);
bool AttachCachedGlesApplicationSources(const Capture& capture,const Json& pipeline,const std::filesystem::path& registry,
                                       const std::atomic_bool* cancel=nullptr);
void AttachGlesProgramSourceBatch(const Capture& capture,const Json& programs,const std::atomic_bool* cancel=nullptr);
std::filesystem::path GlesProgramSourcesPath(const std::filesystem::path& trace,const std::string& traceHash={});
Json ReadGlesProgramSources(const std::filesystem::path& trace,const std::string& traceHash,const std::atomic_bool* cancel=nullptr);
void WriteGlesProgramSources(const std::filesystem::path& trace,const std::string& traceHash,const Json& pack,const std::atomic_bool* cancel=nullptr);
void AttachGlesProgramSources(const Capture& capture,const Json& program,const std::atomic_bool* cancel=nullptr);
}
