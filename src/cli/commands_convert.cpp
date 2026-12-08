#include "cli/cli.h"
#include "core/rdc_decoder.h"

#ifdef GFXRECON_RDC_CONVERTER
#include "convert/rdc_setup.h"
#include "convert/rdc_to_trace.h"
#include "core/artifacts.h"
#include "core/gles_capability.h"
#include "platform/process.h"

#include <array>
#include <fstream>
#include <random>
#include <regex>
#include <sstream>
#endif

namespace gfx::cli {
namespace {
#ifdef GFXRECON_RDC_CONVERTER
using Clock = std::chrono::steady_clock;
using std::filesystem::path;

struct Staging {
    path directory;
    explicit Staging(const path& parent) {
        std::random_device random;
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            directory = parent / (".gfxrecon-rdc-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (std::filesystem::create_directory(directory)) return;
        }
        throw std::runtime_error("Cannot create an owned staging directory beside the output");
    }
    ~Staging() {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }
};

std::chrono::milliseconds Remaining(Clock::time_point deadline, const std::atomic_bool* cancel) {
    if (cancel && cancel->load()) throw std::runtime_error("RDC conversion cancelled");
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    if (remaining.count() < 1) throw std::runtime_error("RDC conversion timed out");
    return remaining;
}

void CopyCapture(const path& source, const path& staged, Clock::time_point deadline, const std::atomic_bool* cancel) {
    std::ifstream input(source, std::ios::binary);
    std::ofstream output(staged, std::ios::binary);
    if (!input || !output) throw std::runtime_error("Could not open source and staged RDC");
    std::array<char, 64 * 1024> bytes{};
    uint64_t copied = 0;
    while (input.read(bytes.data(), bytes.size()) || input.gcount()) {
        Remaining(deadline, cancel);
        copied += static_cast<uint64_t>(input.gcount());
        if (copied > 256ull * 1024 * 1024) throw std::runtime_error("RDC input exceeds 256 MiB");
        output.write(bytes.data(), input.gcount());
        if (!output) throw std::runtime_error("Could not write staged RDC");
    }
    output.close();
    if (!input.eof() || !output) throw std::runtime_error("Could not finish staging RDC");
}

void ValidateTrace(const GlesValidatorInfo& validator, const path& directory, const Json& map,
                   Clock::time_point deadline, const std::atomic_bool* cancel) {
    auto run = [&](std::vector<std::string> args) {
        ProcessRequest request{validator.path, std::move(args), directory.u8string()};
        request.timeout = Remaining(deadline, cancel);
        request.outputLimit = 4 * 1024 * 1024;
        const auto result = RunProcess(request, cancel);
        if (!result.Success() || result.outputTruncated)
            throw std::runtime_error("apitrace validator failed or exceeded its output bound");
        return result.output;
    };
    const auto info = Json::parse(run({"info", "--dump-frames", "output.trace"}));
    if (info.at("ContainerVersion") != kGlesTraceVersion || info.at("ContainerType") != "Snappy" ||
        info.at("API").get<std::string>().find("EGL") == std::string::npos || info.at("FramesCount") != 1)
        throw std::runtime_error("Staged file is not a complete native EGL apitrace v6");
    const auto& frame = info.at("Frames").at(0);
    if (frame.at("FirstCallId") != 0 || frame.at("LastCallId") != map.at("frame_end_call") ||
        frame.at("TotalCalls") != map.at("call_count"))
        throw std::runtime_error("Staged frame boundaries or call count differ from the conversion receipt");
    const std::regex draw(R"(^(\d+) (glDrawElements(?:Instanced)?)\(mode = (\d+), count = (\d+), type = (\d+), indices = (NULL|0x[0-9a-f]+)(?:, instancecount = (\d+))?\)$)");
    std::istringstream selected(run({"dump", "--color=never", "--calls=0-6,draw,frame", "output.trace"}));
    const std::array<const char*, 7> bootstrap{"eglGetDisplay", "eglInitialize", "eglBindAPI", "eglChooseConfig",
                                                "eglCreateContext", "eglCreatePbufferSurface", "eglMakeCurrent"};
    size_t cursor = 0, index = 0;
    bool ended = false;
    for (std::string line; std::getline(selected, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.compare(0, 2, "//") == 0) continue;
        if (cursor < bootstrap.size()) {
            const auto expected = std::to_string(cursor) + " " + bootstrap[cursor] + "(";
            if (line.compare(0, expected.size(), expected) != 0) throw std::runtime_error("Invalid EGL bootstrap");
            ++cursor;
            continue;
        }
        const auto swap = std::to_string(map.at("frame_end_call").get<unsigned>()) + " eglSwapBuffers(";
        if (!ended && line.compare(0, swap.size(), swap) == 0) {
            ended = true;
            continue;
        }
        std::smatch match;
        if (ended || index >= map.at("draws").size() || !std::regex_match(line, match, draw))
            throw std::runtime_error("Unexpected call in native draw sequence: " + line.substr(0, 160));
        const auto& expected = map.at("draws").at(index++);
        const auto offset = match[6].str() == "NULL" ? 0 : std::stoull(match[6].str(), nullptr, 16);
        if (std::stoull(match[1].str()) != expected.at("call") || match[2].str() != expected.at("name") ||
            std::stoull(match[3].str()) != expected.at("mode") || std::stoull(match[4].str()) != expected.at("count") ||
            std::stoull(match[5].str()) != expected.at("index_type") ||
            offset != expected.at("index_offset") ||
            (match[7].matched ? std::stoull(match[7].str()) : 1) != expected.at("instances"))
            throw std::runtime_error("Validated draw parameters differ from the captured frame mapping");
    }
    if (!ended || cursor != bootstrap.size() || index != map.at("draws").size())
        throw std::runtime_error("Staged trace is missing a bootstrap, captured draw or present");
}

void RequireAbsent(const path& file) {
    if (std::filesystem::symlink_status(file).type() != std::filesystem::file_type::not_found)
        throw std::runtime_error("Output already exists: " + file.u8string());
}

RdcDecoder ProbePortableDecoder(const path& directory, const std::atomic_bool* cancel) {
    const auto executable = directory / "renderdoccmd.exe";
    if (std::filesystem::symlink_status(executable).type() != std::filesystem::file_type::regular ||
        std::filesystem::symlink_status(directory / "renderdoc.dll").type() != std::filesystem::file_type::regular)
        throw std::runtime_error("RenderDoc tool directory is incomplete: " + directory.u8string());
    const auto decoder = InspectRdcDecoder({{"renderdoccmd", executable.u8string()}}, cancel);
    if (!decoder.available) throw std::runtime_error("RenderDoc tool directory failed its version probe: " + decoder.reason);
    return decoder;
}

Json SetupRenderDoc(Context& context, const Args& args) {
    if (args.Get("version", kRdcDecoderVersion) != kRdcDecoderVersion)
        throw Usage("Supported RenderDoc setup version: 1.43");

    const auto destination = ManagedRdcDecoderDirectory(context.settingsDir);
    const auto timeout = context.timeout.count() ? std::min(context.timeout, std::chrono::seconds(600)) :
                                                   std::chrono::seconds(180);
    const auto deadline = Clock::now() + timeout;
    const auto result = [&](const std::string& identity, bool installed) {
        return Json{{"version", kRdcDecoderVersion}, {"decoder", identity},
                    {"renderdoccmd", (destination / "renderdoccmd.exe").u8string()}, {"installed", installed}};
    };
    std::string phase = "preflight";
    try {
        const auto existing = std::filesystem::symlink_status(destination).type();
        if (existing == std::filesystem::file_type::directory)
            return result(ProbePortableDecoder(destination, context.cancel).identity, false);
        RequireAbsent(destination);
        std::filesystem::create_directories(destination.parent_path());
        const Staging staging(destination.parent_path());
        const auto archive = staging.directory / "renderdoc.zip";
        const auto extracted = staging.directory / "renderdoc";
        phase = "download";
        context.Progress("Downloading the RenderDoc 1.43 portable ZIP");
        DownloadRdcDecoder(archive, deadline, context.cancel);
        phase = "verify";
        context.Progress("Verifying and extracting RenderDoc 1.43");
        ExtractRdcDecoder(archive, extracted, deadline, context.cancel);
        const auto decoder = ProbePortableDecoder(extracted, context.cancel);
        phase = "publish";
        Remaining(deadline, context.cancel);
        try {
            PublishRdcDecoder(extracted, destination);
        } catch (const std::system_error&) {
            // A concurrent setup may have already published the same version.
            if (std::filesystem::symlink_status(destination).type() != std::filesystem::file_type::directory) throw;
            return result(ProbePortableDecoder(destination, context.cancel).identity, false);
        }
        auto installed = result(decoder.identity, true);
        installed["archive_sha256"] = kRenderDocZipSha256;
        return installed;
    } catch (const std::exception& error) {
        const bool cancelled = context.cancel && context.cancel->load();
        const bool timedOut = Clock::now() >= deadline;
        throw CliError(cancelled || timedOut ? kCancelled : kFailed,
                       cancelled ? "cancelled" : timedOut ? "rdc_setup_timeout" : "rdc_setup_failed",
                       error.what(), {{"phase", phase}, {"version", kRdcDecoderVersion},
                                      {"url", kRenderDocZipUrl}, {"directory", destination.u8string()}});
    }
}

Json ConvertRdc(Context& context, const Args& args) {
    const auto source = std::filesystem::absolute(std::filesystem::u8path(args.Get("input")));
    const auto output = std::filesystem::absolute(std::filesystem::u8path(args.Get("output")));
    const auto receiptFile = std::filesystem::u8path(output.u8string() + ".conversion.json");
    if (source.extension() != ".rdc" || output.extension() != ".trace")
        throw Usage("Expected --input FILE.rdc and --output FILE.trace");
    const auto timeout = context.timeout.count() ? std::min(context.timeout, std::chrono::seconds(300)) :
                                                   std::chrono::seconds(120);
    const auto started = Clock::now();
    const auto deadline = started + timeout;
    std::string phase = "preflight";
    std::string identity;
    Json profile = Json::object(), timings = Json::object();
    auto phaseStarted = started;
    auto next = [&](const std::string& name) {
        const auto now = Clock::now();
        timings[phase + "_ms"] = std::chrono::duration<double, std::milli>(now - phaseStarted).count();
        phaseStarted = now;
        phase = name;
        Remaining(deadline, context.cancel);
    };
    try {
        if (!std::filesystem::is_regular_file(source) || !std::filesystem::is_directory(output.parent_path()))
            throw std::runtime_error("A regular input and an existing output directory are required");
        RequireAbsent(output);
        RequireAbsent(receiptFile);
        profile = ProbeAndroidGlesRdc(source);
        next("capability");
        const auto decoder = InspectRdcDecoder(context.tools, context.cancel);
        identity = decoder.identity;
        if (!decoder.available) {
            Remaining(deadline, context.cancel);
            throw CliError(kMissingTool, "rdc_decoder_unavailable", decoder.reason,
                           {{"phase", phase}, {"decoder", identity}, {"input_profile", profile}});
        }
        const auto validator = InspectGlesValidator(context.tools, context.cancel);
        if (!validator.available) {
            Remaining(deadline, context.cancel);
            throw CliError(kMissingTool, "rdc_validator_unavailable", "Configure the apitrace 14.0 validator",
                           {{"phase", phase}, {"decoder", identity}, {"input_profile", profile}});
        }
        next("stage");
        const Staging staging(output.parent_path());
        const auto stagedRdc = staging.directory / "capture.rdc";
        CopyCapture(source, stagedRdc, deadline, context.cancel);
        if (ProbeAndroidGlesRdc(stagedRdc) != profile) throw std::runtime_error("Input metadata changed during staging");
        const auto inputHash = Sha256File(stagedRdc, context.cancel);
        const auto inputBytes = std::filesystem::file_size(stagedRdc);
        std::vector<RdcVertexLayoutRepair> vertexRepairs;
        if (args.Has("vertex-layout-repair")) {
            next("repair");
            vertexRepairs = ReadRdcVertexLayoutRepairs(std::filesystem::u8path(args.Get("vertex-layout-repair")), inputHash);
        }
        next("decode");
        ExportRdc(decoder, stagedRdc, Remaining(deadline, context.cancel), context.cancel);
        next("lower");
        const auto map = LowerRdcFrame(staging.directory, profile, deadline, context.cancel, vertexRepairs);
        const auto stagedTrace = staging.directory / "output.trace";
        const auto traceBytes = std::filesystem::file_size(stagedTrace);
        if (!traceBytes || traceBytes > 640ull * 1024 * 1024) throw std::runtime_error("Native trace size exceeds bounds");
        next("validate");
        ValidateTrace(validator, staging.directory, map, deadline, context.cancel);
        const auto traceHash = Sha256File(stagedTrace, context.cancel);
        next("publish");
        const auto stagedReceipt = staging.directory / "conversion.json";
        Json receipt{{"schema", "gfxrecon-rdc-to-trace/1"}, {"input_profile", profile}, {"decoder", identity},
                     {"validator", validator.version}, {"trace_version", kGlesTraceVersion},
                     {"input", {{"sha256", inputHash}, {"bytes", inputBytes}}},
                     {"trace", {{"sha256", traceHash}, {"bytes", traceBytes}}},
                     {"mapping", map}, {"timings", timings}};
        AtomicJson(stagedReceipt, receipt);
        Remaining(deadline, context.cancel);
        // Hard links publish on the same volume without replacing preexisting files.
        std::filesystem::create_hard_link(stagedReceipt, receiptFile);
        try {
            Remaining(deadline, context.cancel);
            std::filesystem::create_hard_link(stagedTrace, output);
        } catch (...) {
            std::error_code error;
            std::filesystem::remove(receiptFile, error);
            throw;
        }
        return {{"trace", output.u8string()}, {"receipt", receiptFile.u8string()}, {"input_profile", profile},
                {"decoder", identity}, {"frames", 1}, {"draws", map.at("draws").size()},
                {"trace_bytes", traceBytes}, {"timings", timings}};
    } catch (const CliError&) {
        throw;
    } catch (const std::exception& error) {
        const bool cancelled = context.cancel && context.cancel->load();
        const bool timedOut = Clock::now() >= deadline;
        throw CliError(cancelled ? kCancelled : kFailed, cancelled ? "cancelled" : timedOut ? "rdc_timeout" : "rdc_" + phase + "_failed",
                       error.what(), {{"phase", phase}, {"decoder", identity}, {"input_profile", profile}, {"timings", timings}});
    }
}
#else
Json SetupRenderDoc(Context&, const Args&) {
    throw CliError(kMissingTool, "rdc_setup_unavailable", "Use a Windows build with the pinned apitrace dependencies",
                   {{"phase", "capability"}});
}

Json ConvertRdc(Context&, const Args&) {
    throw CliError(kMissingTool, "rdc_converter_unavailable", "Use a Windows build with the pinned apitrace dependencies",
                   {{"phase", "capability"}});
}
#endif
} // namespace

void RegisterConvertCommands() {
    Register({"setup", "renderdoc", "Install the verified portable RenderDoc decoder into Inspector's tools directory",
        {}, {{"version", "VER", "Supported RenderDoc version (default 1.43)"}}, SetupRenderDoc});
    Register({"convert", "rdc-to-trace", "Convert one supported Android OpenGLES RenderDoc frame to a standalone apitrace",
        {}, {{"input", "FILE", "Android OpenGLES RenderDoc capture", false, true},
             {"output", "FILE", "New .trace path in an existing directory", false, true},
             {"vertex-layout-repair", "FILE", "SHA-256-bound JSON repairs for missing vertex offsets"}}, ConvertRdc});
}
} // namespace gfx::cli
