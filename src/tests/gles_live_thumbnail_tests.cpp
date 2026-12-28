#include "capture/gles_live_thumbnail.h"
#include "capture/gles_live_evidence.h"
#include "capture/gles_program_inspection.h"
#include "core/artifacts.h"
#include <iostream>
#include <stdexcept>

using namespace gfx;
namespace {
using Json = nlohmann::json;
using namespace std::chrono_literals;

void Check(bool passed, const char* what) {
    if (!passed) throw std::runtime_error(what);
}

void TestBindingAndRetry() {
    const Json base{{"uniform", "image"}, {"sampler_type", "sampler2D"}, {"target", 0x0DE1}, {"unit", 2},
                    {"texture", 1}, {"sampler_object", 4}, {"base_level", 0}, {"width", 64}, {"height", 32}};
    Check(!GlesLiveThumbnailUnavailable(base), "supported binding was skipped");
    const auto key = GlesLiveThumbnailKey("program-a", base);
    Check(key == GlesLiveThumbnailKey("program-a", base) && key != GlesLiveThumbnailKey("program-b", base),
          "cache key did not preserve exact identity");
    for (const char* field : {"texture", "base_level", "unit", "sampler_object", "width", "height", "target"}) {
        auto changed = base;
        changed[field] = base.at(field).get<int>() + 1;
        Check(key != GlesLiveThumbnailKey("program-a", changed), "a changed binding reused the old thumbnail key");
    }
    auto unavailable = base;
    unavailable["texture"] = 0;
    Check(GlesLiveThumbnailUnavailable(unavailable), "unbound row was schedulable");
    unavailable = base;
    unavailable["sampler_type"] = "usampler2D";
    Check(GlesLiveThumbnailUnavailable(unavailable), "unsupported row was schedulable");
    unavailable = base;
    unavailable["internal_format"] = 0x88F0;
    Check(GlesLiveThumbnailUnavailable(unavailable), "depth/stencil row was schedulable");
    GlesLiveThumbnailRetry retry;
    const auto now = GlesLiveThumbnailRetry::Clock::now();
    Check(retry.Ready(now), "first attempt was delayed");
    retry.Fail(now);
    Check(!retry.Ready(now + 4s) && retry.Ready(now + 5s), "failed preview did not back off");
    retry.Fail(now + 5s);
    Check(!retry.Ready(now + 1h), "automatic retry budget was not enforced");
}

void TestEvidence() {
    Json row{{"identity_resolved", true}, {"replacement", {{"generation", 3}, {"state", "replaced"},
              {"replacement_draws", 10}, {"draw_fbo", 5}}}};
    const auto label = [&](bool supported = true, bool connected = true, uint64_t generation = 3) {
        return std::string(GlesLiveReplacement(row, supported, connected, generation).text);
    };
    Check(label() == "Observed", "current scoped draw evidence was not reported");
    Check(label(true, true, 4) == "Stale" && label(true, false) == "Stale", "stale evidence marked a current replacement");
    Check(label(false) == "Unavailable", "legacy agent inferred replacement evidence");
    auto& evidence = row.at("replacement");
    evidence["replacement_draws"] = 0;
    Check(label() == "Pending", "no-draw evidence was treated as observed");
    evidence["state"] = "accepted";
    Check(label() == "Pending", "accepted rule was treated as observed");
    evidence["state"] = "failed";
    Check(label() == "Failed", "failure was not shown");
    evidence["temporary_palette"] = true;
    Check(label() == "—", "palette evidence was mistaken for a persistent replacement");
    row["retired"] = true;
    Check(label() == "Retired", "a retired program was treated as actionable");
}

void TestPaletteMatch() {
    const std::array<unsigned char, 4> pixel{0x33, 0x8c, 0xed, 255};
    const Json exact{{"state", "active"}, {"color_slot", 1}, {"rgb", "#338ced"},
                     {"identity", "exact"}, {"replacement_draws", 5}};
    const Json farther{{"state", "active"}, {"color_slot", 2}, {"rgb", "#e76624"},
                       {"identity", "farther"}, {"replacement_draws", 4}};
    Json overlay{{"state", "active"}, {"assignments", Json::array({exact, farther})}};
    const auto match = [&] { return GlesLiveClosestPaletteColor(overlay, pixel); };
    Check(match() && match()->slot == 1 && match()->distanceSquared == 0, "a later candidate displaced an exact match");
    overlay["assignments"][0]["replacement_draws"] = 0;
    Check(match() && match()->slot == 2, "matched an assignment without any replacement draws");
    overlay["assignments"][1]["state"] = "failed";
    Check(!match(), "matched a failed assignment");
    overlay["assignments"] = Json::array({exact});
    overlay["state"] = "released";
    Check(!match(), "matched a retained assignment after release");
    Check(!GlesLiveClosestPaletteColor(Json(), pixel), "matched a missing palette");
}

void TestReadback() {
    std::string pixels("\x00\x90\xff\x0d", 4);
    Json sample{{"schema", "gles-live-program-inspection/1"}, {"identity", "one"},
                {"interface", {{"textures", Json::array()}}},
                {"texture_preview", {{"uniform", "image"}, {"width", 1}, {"height", 1}, {"encoding", "rgba8-sampled"},
                                     {"sha256", Sha256Text(pixels)}}}};
    int reads = 0, cleanup = 0;
    const AdbConnection adb{"fake", "test-device", nullptr, [&](const ProcessRequest& request, const std::atomic_bool*) {
        Check(request.arguments[0] == "-s" && request.arguments[1] == "test-device", "readback lost its pinned serial");
        Check(request.stdoutFile.empty(), "readback created a disk artifact");
        if (request.arguments[2] == "shell") { ++cleanup; return ProcessResult{0, {}}; }
        Check(request.arguments[2] == "exec-out" && request.allowChildServices && request.outputLimit == 4 && request.timeout == 3s,
              "readback size, process ownership, or timeout is unbounded");
        ++reads;
        return ProcessResult{0, pixels};
    }};
    Json receipt;
    const auto image = ReadGlesLiveThumbnail(adb, "test.package", "files/gles-test", "one", sample, "image", receipt);
    Check(image.width == 1 && image.height == 1 && image.rgba == std::vector<uint8_t>({0, 0x90, 0xff, 0x0d}), "Incorrect decoded RGBA");
    Check(reads == 1 && cleanup == 1 && receipt.at("identity") == "one", "readback did not clean up or identify the sample");
    const auto expectReject = [&] {
        try { ReadGlesLiveThumbnail(adb, "test.package", "files/gles-test", "one", sample, "image", receipt); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("invalid preview passed verification");
    };
    pixels[2] = 0;
    expectReject();
    Check(reads == 2 && cleanup == 2, "readback error did not clean up");
    auto& preview = sample["texture_preview"];
    preview["width"] = 513;
    expectReject();
    Check(reads == 2 && cleanup == 3, "oversized preview was read");
    preview["unavailable"] = "Driver refused readback";
    const auto unavailable = ReadGlesLiveThumbnail(adb, "test.package", "files/gles-test", "one", sample, "image", receipt);
    Check(unavailable.rgba.empty() && receipt.at("texture_preview").at("unavailable") == "Driver refused readback" &&
          reads == 2 && cleanup == 4, "unavailable preview should report a reason without attempting to read");
}
} // namespace

int main() {
    try { TestBindingAndRetry(); TestEvidence(); TestPaletteMatch(); TestReadback(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    std::cout << "GLES thumbnail binding, retry and readback checks passed\n";
    return 0;
}
