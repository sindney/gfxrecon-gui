#pragma once
#include "analysis/capture.h"
namespace gfx {
size_t ImportGlesProgramSources(const Capture& capture, const std::filesystem::path& path, const std::atomic_bool* cancel = nullptr);
std::filesystem::path GlesProgramSourcesPath(const std::filesystem::path& trace,const std::string& traceHash={});
Json ReadGlesProgramSources(const std::filesystem::path& trace,const std::string& traceHash,const std::atomic_bool* cancel=nullptr);
void WriteGlesProgramSources(const std::filesystem::path& trace,const std::string& traceHash,const Json& pack,const std::atomic_bool* cancel=nullptr);
}
