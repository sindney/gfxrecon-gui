#include "capture/gles_program_inspection.h"

#include "core/artifacts.h"
#include "core/image_io.h"
#include "../../thirdparty/apitrace-android/tools/gles_live_diagnostics.hpp"
#include "../../thirdparty/apitrace-android/tools/gles_shader_interface.hpp"
#include "../../thirdparty/apitrace-android/tools/gles_texture_payload.hpp"

#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>

namespace gfx {
namespace {
using Json = nlohmann::json;

constexpr auto kVaryingBasis = "Retained GLSL declarations. Implicit locations, activity and preprocessor expansion are unknown.";

Json Varyings(std::string_view text, std::string_view storage) {
    auto result = Json::array();
    for (const auto& item : gles_live::shader_interface::Parse(text, storage).varyings) {
        if (result.size() == 256) break;
        result.push_back({{"name", item.name}, {"type", item.type}, {"interface_block", item.block},
                          {"array_size", item.arraySize ? Json(*item.arraySize) : Json()},
                          {"location", item.location ? Json(*item.location) : Json()},
                          {"interpolation", item.interpolation}, {"centroid", item.centroid},
                          {"sample", item.sample}, {"conditional", item.conditional},
                          {"declaration", item.declaration.substr(0, 1024)}});
    }
    return result;
}

void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(std::string("inspection_unavailable: ") + message);
}
} // namespace

Json SaveGlesProgramInspection(const AdbConnection& adb, const std::string& package,
    const std::string& remoteDirectory, const std::filesystem::path& session, const std::string& requestId,
    const std::string& identity, const Json& sample, const std::string& textureSampler) {
    Check(sample.value("schema", "") == "gles-live-program-inspection/1" && sample.value("identity", "") == identity,
          "The agent returned a different program snapshot");
    const auto fragmentBytes = sample.value("fragment_bytes", uint64_t{0});
    const auto vertexBytes = sample.value("vertex_bytes", uint64_t{0});
    Check(fragmentBytes > 0 && fragmentBytes <= gles_live::kMaxSourceBytes && vertexBytes <= gles_live::kMaxSourceBytes,
          "The agent returned invalid shader source sizes");
    const auto live = session / "live";
    const auto destination = live / ("program-" + requestId);
    const auto pending = live / (".program-" + requestId + ".partial");
    Json report = sample.at("interface");
    Json sources = {{"fragment", "fragment.glsl"}};
    std::filesystem::create_directories(live);
    Check(!std::filesystem::exists(destination) && std::filesystem::create_directory(pending), "Program output already exists; use a fresh request ID");
    const auto fetch = [&](const char* remoteName, const char* localName, uint64_t bytes, const std::string& expectedDigest) {
        const std::string remote = remoteDirectory + "/" + remoteName;
        const auto source = pending / localName;
        adb.Get(package, remote, source, bytes);
        Check(Sha256File(source, adb.cancel) == expectedDigest, "The transferred inspection artifact does not match the reported digest");
        adb.TryShell({"run-as", package, "rm", "-f", remote});
    };

    try {
        fetch("diag-program.frag", "fragment.glsl", fragmentBytes, sample.value("fragment_sha256", ""));
        if (vertexBytes) {
            fetch("diag-program.vert", "vertex.glsl", vertexBytes, sample.value("vertex_sha256", ""));
            sources["vertex"] = "vertex.glsl";
        } else report["vertex_source_unavailable"] = "The driver did not return retained vertex GLSL";
        if (!textureSampler.empty()) {
            Json preview = sample.value("texture_preview", Json::object());
            Check(preview.value("uniform", "") == textureSampler, "The agent did not report the requested texture preview");
            if (!preview.contains("unavailable")) {
                const auto width = preview.value("width", 0u), height = preview.value("height", 0u);
                const auto edge = preview.value("full_size", false) ? gles_live::texture_payload::kMaxEdge : gles_live::kTexturePreviewEdge;
                Check(width && height && width <= edge && height <= edge &&
                      preview.value("encoding", "") == "rgba8-sampled", "The agent returned invalid preview dimensions or encoding");
                const auto bytes = size_t(width) * height * 4;
                fetch("diag-texture.rgba", "texture.rgba", bytes, preview.value("sha256", ""));
                std::ifstream data(pending / "texture.rgba", std::ios::binary);
                Image image{width, height, std::vector<uint8_t>(bytes)};
                data.read(reinterpret_cast<char*>(image.rgba.data()), bytes);
                Check(bool(data), "Could not read the complete texture preview");
                data.close();
                WritePng(pending / "texture.png", image);
                std::filesystem::remove(pending / "texture.rgba");
                preview["image"] = "texture.png";
            }
            report["texture_preview"] = std::move(preview);
        }
        const auto declarations = [&](const char* file, std::string_view storage) {
            std::ifstream source(pending / file, std::ios::binary);
            Check(bool(source), "The transferred shader source could not be opened");
            const std::string text((std::istreambuf_iterator<char>(source)), std::istreambuf_iterator<char>());
            return Varyings(text, storage);
        };
        report["fragment_inputs"] = declarations("fragment.glsl", "in");
        report["vertex_outputs"] = vertexBytes ? declarations("vertex.glsl", "out") : Json::array();
        report["fragment_inputs_basis"] = kVaryingBasis;
        report["vertex_outputs_basis"] = kVaryingBasis;
        report["schema"] = "gfx-gles-live-program/1";
        report["identity"] = identity;
        report["source_files"] = sources;
        report["source_sha256"] = {{"fragment", sample.at("fragment_sha256")}};
        if (vertexBytes) report["source_sha256"]["vertex"] = sample.at("vertex_sha256");
        if (adb.cancel && adb.cancel->load()) throw std::runtime_error("cancelled: Live program inspection cancelled");
        std::ofstream record(pending / "interface.json", std::ios::binary);
        record << report.dump(2, ' ', false, Json::error_handler_t::replace) << '\n';
        record.close();
        Check(bool(record), "The program interface report could not be published");
        std::filesystem::rename(pending, destination);
    } catch (...) {
        std::error_code ignored;
        for (const auto* file : {"interface.json", "vertex.glsl", "fragment.glsl", "texture.rgba", "texture.png"})
            std::filesystem::remove(pending / file, ignored);
        std::filesystem::remove(pending, ignored);
        throw;
    }
    Json receipt = {{"identity", identity}, {"report", (destination / "interface.json").u8string()},
                    {"fragment_outputs", report.at("fragment_outputs")}, {"samplers", report.at("samplers")},
                    {"program_interface_query_available", report.at("program_interface_query_available")}};
    if (!vertexBytes) receipt["vertex_source_unavailable"] = report.at("vertex_source_unavailable");
    for (const char* field : {"draw", "textures", "effective_textures", "textures_truncated", "textures_unavailable", "texture_preview"})
        if (report.contains(field)) receipt[field] = report.at(field);
    if (receipt.contains("texture_preview") && receipt["texture_preview"].contains("image"))
        receipt["texture_preview"]["image"] = (destination / "texture.png").u8string();
    for (const std::string kind : {"fragment_inputs", "vertex_outputs"}) {
        receipt[kind + "_basis"] = report.at(kind + "_basis");
        receipt[kind] = Json::array();
        for (const auto& item : report.at(kind))
            receipt[kind].push_back({{"name", item.at("name")}, {"type", item.at("type")},
                                     {"array_size", item.at("array_size")}, {"location", item.at("location")}});
    }
    for (auto item = sources.begin(); item != sources.end(); ++item)
        receipt["sources"][item.key()] = (destination / item.value().get<std::string>()).u8string();
    return receipt;
}
Image ReadGlesLiveThumbnail(const AdbConnection& adb, const std::string& package, const std::string& remoteDirectory,
    const std::string& identity, const Json& sample, const std::string& sampler, Json& receipt) {
    Check(sample.value("schema", "") == "gles-live-program-inspection/1" && sample.value("identity", "") == identity,
          "The agent returned a different program snapshot");
    const auto fragment = remoteDirectory + "/diag-program.frag";
    const auto vertex = remoteDirectory + "/diag-program.vert";
    const auto texture = remoteDirectory + "/diag-texture.rgba";
    // The agent publishes these fixed-size diagnostic files for the existing single-sampler command.
    // The caller holds the per-device lock, including across cancellation and cleanup.
    const auto clean = [&] {
        try { adb.TryShell({"run-as", package, "rm", "-f", fragment, vertex, texture}, true); } catch (...) {}
    };
    Image image;
    try {
        const auto& report = sample.at("interface");
        auto preview = sample.value("texture_preview", Json::object());
        Check(preview.value("uniform", "") == sampler, "The agent did not report the requested texture preview");
        if (!preview.contains("unavailable")) {
            const auto width = preview.value("width", 0u), height = preview.value("height", 0u);
            Check(width && height && width <= gles_live::kTexturePreviewEdge && height <= gles_live::kTexturePreviewEdge &&
                  !preview.value("full_size", false) && preview.value("encoding", "") == "rgba8-sampled",
                  "The agent returned invalid thumbnail dimensions or encoding");
            const auto bytes = size_t(width) * height * 4;
            ProcessRequest request{adb.executable, {"-s", adb.serial, "exec-out", AndroidCommand({"run-as", package, "cat", texture})}};
            request.allowChildServices = true;
            request.outputLimit = bytes;
            request.timeout = std::chrono::seconds(3);
            const auto result = adb.transport ? adb.transport(request, adb.cancel) : RunProcess(request, adb.cancel);
            Check(result.Success() && !result.outputTruncated && result.output.size() == bytes &&
                  Sha256Text(result.output) == preview.value("sha256", ""), "The thumbnail transfer failed size or digest verification");
            image = {width, height, std::vector<uint8_t>(result.output.begin(), result.output.end())};
        }
        receipt = {{"identity", identity}, {"textures", report.value("textures", Json::array())}, {"texture_preview", std::move(preview)}};
    } catch (...) {
        clean();
        throw;
    }
    clean();
    return image;
}
} // namespace gfx
