#include "shaders/gles_source_cache.h"
#include "core/artifacts.h"
#include <algorithm>
#include <fstream>
#include <stdexcept>

namespace gfx {
namespace {
constexpr size_t kMaxSourcePackBytes = 16 * 1024 * 1024;

void check(bool value, const std::string& message) {
    if (!value) throw std::runtime_error("source_cache_invalid: " + message);
}

void cancelled(const std::atomic_bool* flag) {
    if (flag && flag->load()) throw std::runtime_error("cancelled: Shader source association cancelled");
}

void ValidateSourcePack(const Json& pack, const std::string& hash, const std::atomic_bool* cancel) {
    check(pack.is_object() && pack.value("schema", "") == "gfx-gles-program-sources/1" &&
          pack.at("trace_sha256") == hash && pack.at("programs").is_array(),
          "Source companion belongs to another capture/schema");
    for (const auto& program : pack.at("programs")) {
        cancelled(cancel);
        const auto binary = program.at("binary_sha256").get<std::string>();
        check(binary.size() == 64 && binary.find_first_not_of("0123456789abcdef") == std::string::npos &&
              program.contains("format") && program.at("stages").is_array(), "Invalid source program identity");
        for (const auto& stage : program.at("stages")) {
            const auto source = stage.at("source").get<std::string>();
            check(stage.at("stage").is_string() && source.size() <= 2 * 1024 * 1024 &&
                  source.find('\0') == std::string::npos && stage.at("source_sha256") == Sha256Text(source),
                  "Associated GLSL content changed");
        }
    }
}

Json LoadSourcePack(const std::filesystem::path& path, const std::string& hash, const std::atomic_bool* cancel) {
    cancelled(cancel);
    check(std::filesystem::is_regular_file(path) && std::filesystem::file_size(path) <= kMaxSourcePackBytes,
          "Source companion must be a readable JSON file of at most 16 MiB");
    std::ifstream input(path, std::ios::binary);
    const auto pack = Json::parse(input);
    ValidateSourcePack(pack, hash, cancel);
    return pack;
}
} // namespace

std::filesystem::path GlesProgramSourcesPath(const std::filesystem::path& trace, const std::string& traceHash) {
    return std::filesystem::u8path(trace.u8string() + ".sources") /
           (traceHash.empty() ? CachedSha256File(trace) : traceHash) / "program-sources.json";
}

Json ReadGlesProgramSources(const std::filesystem::path& trace, const std::string& hash, const std::atomic_bool* cancel) {
    const auto path = GlesProgramSourcesPath(trace, hash);
    return std::filesystem::is_regular_file(path) ? LoadSourcePack(path, hash, cancel) : Json::object();
}

void WriteGlesProgramSources(const std::filesystem::path& trace, const std::string& hash, const Json& input,
                             const std::atomic_bool* cancel) {
    check(hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == std::string::npos,
          "Invalid capture digest for a source companion");
    ValidateSourcePack(input, hash, cancel);
    auto pack = input;
    const auto old = ReadGlesProgramSources(trace, hash, cancel);
    if (!old.empty()) {
        for (const auto& program : old.at("programs")) {
            const auto& programs = pack.at("programs");
            if (std::none_of(programs.begin(), programs.end(), [&](const auto& value) {
                    return value.at("format") == program.at("format") && value.at("binary_sha256") == program.at("binary_sha256");
                })) pack["programs"].push_back(program);
        }
    }
    check(pack.dump().size() <= kMaxSourcePackBytes, "Materialized source companion exceeds 16 MiB");
    const auto root = std::filesystem::u8path(trace.u8string() + ".sources"), directory = root / hash;
    check(std::filesystem::weakly_canonical(root).parent_path() == std::filesystem::weakly_canonical(trace.parent_path()) &&
          std::filesystem::weakly_canonical(directory).parent_path() == std::filesystem::weakly_canonical(root),
          "Source companion escaped its owned hash-scoped directory");
    std::filesystem::create_directories(directory);
    cancelled(cancel);
    AtomicJson(directory / "program-sources.json", pack);
}

size_t ImportGlesProgramSources(const Capture& capture, const std::filesystem::path& path, const std::atomic_bool* cancel) {
    const auto hash = CachedSha256File(capture.source, cancel);
    check(capture.fingerprint.empty() || capture.fingerprint == hash, "Capture changed before associating shader sources");
    const auto pack = LoadSourcePack(path, hash, cancel);
    WriteGlesProgramSources(capture.source, hash, pack, cancel);
    return pack.at("programs").size();
}

} // namespace gfx
