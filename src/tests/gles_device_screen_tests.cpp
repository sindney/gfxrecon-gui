// Device-free tests for the bounded host screen-acquisition helper. No ADB binary, no device:
// a fake transport answers `adb -s <serial> exec-out screencap -p` in memory.
#include "capture/gles_device_screen.h"
#include "core/image_io.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace gfx;

constexpr const char* kSerial = "phone-a";

void Require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error("GLES device screen check failed: " + message);
}
std::string ReadBytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    Require(bool(input), "Cannot read " + path.u8string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
uint32_t Crc32(const std::string& bytes) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) value = (value & 1u) ? 0xEDB88320u ^ (value >> 1) : value >> 1;
            table[i] = value;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (char c : bytes) crc = table[(crc ^ static_cast<uint8_t>(c)) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}
std::string BigEndian(uint32_t value) {
    std::string out;
    for (int shift = 24; shift >= 0; shift -= 8) out += static_cast<char>((value >> shift) & 0xFF);
    return out;
}
// A PNG whose header declares an arbitrary extent; the body is never decoded for these cases.
std::string PngHeaderOnly(uint32_t width, uint32_t height) {
    const std::string header = BigEndian(width) + BigEndian(height) + std::string("\x08\x06\0\0\0", 5);
    return std::string("\x89PNG\r\n\x1a\n", 8) + BigEndian(13) + "IHDR" + header + BigEndian(Crc32("IHDR" + header));
}

// What the fake device does for one screencap.
struct FakeDevice {
    std::string bytes;                  // the captured stream
    bool present = true;                // false: no stdoutFile/stderr content at all
    int exitCode = 0;
    bool truncated = false, timedOut = false;
    bool cancelDuring = false;          // the device request observes cancellation mid-flight
    std::atomic_bool* cancel = nullptr;
    unsigned requests = 0;
    ProcessRequest last;

    ProcessResult Run(const ProcessRequest& request, const std::atomic_bool*) {
        ++requests;
        last = request;
        if (cancelDuring && cancel) cancel->store(true);
        ProcessResult result;
        result.exitCode = exitCode;
        result.output = present ? bytes : std::string();
        result.outputTruncated = truncated;
        result.timedOut = timedOut;
        return result;
    }
};
struct Fixture {
    FakeDevice device;
    std::atomic_bool cancel{false};
    AdbConnection adb;
    explicit Fixture(FakeDevice value)
        : device(std::move(value)),
          adb{"fake-adb", kSerial, &cancel, [this](const ProcessRequest& request, const std::atomic_bool* token) {
              return device.Run(request, token);
          }} {
        device.cancel = &cancel;
    }
};
template <class F> std::string ExpectFailure(F function, const std::string& code) {
    try { function(); }
    catch (const std::exception& error) {
        const std::string text = error.what();
        Require(text.rfind(code + ":", 0) == 0, "Expected error " + code + ", got: " + text);
        return text;
    }
    throw std::runtime_error("Expected the device screen sample to fail with " + code);
}

// A real PNG produced by the host encoder: the shape the helper must accept and decode.
std::string ValidPng(const fs::path& scratch, uint32_t width, uint32_t height) {
    Image image{width, height, std::vector<uint8_t>(static_cast<size_t>(width) * height * 4)};
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const auto at = (static_cast<size_t>(y) * width + x) * 4;
            image.rgba[at] = static_cast<uint8_t>(x * 8 + 1);
            image.rgba[at + 1] = static_cast<uint8_t>(y * 4 + 2);
            image.rgba[at + 2] = static_cast<uint8_t>(x + y);
            image.rgba[at + 3] = 255;
        }
    const auto file = scratch / "source.png";
    WritePng(file, image);
    const auto bytes = ReadBytes(file);
    fs::remove(file);
    return bytes;
}

void RunValidSample(const fs::path& scratch) {
    Fixture f({});
    f.device.bytes = ValidPng(scratch, 9, 5);
    const auto screen = ReadGlesDeviceScreen(f.adb);
    Require(screen.image.width == 9 && screen.image.height == 5, "the sample decodes to the encoded extent");
    Require(screen.image.rgba.size() == 9u * 5u * 4u, "the sample decodes to tightly packed RGBA");
    Require(screen.png == f.device.bytes, "the sample keeps the exact validated PNG bytes");
    const auto at = (static_cast<size_t>(2) * 9 + 3) * 4;
    Require(screen.image.rgba[at] == static_cast<uint8_t>(3 * 8 + 1) && screen.image.rgba[at + 1] == static_cast<uint8_t>(2 * 4 + 2) &&
            screen.image.rgba[at + 2] == static_cast<uint8_t>(5) && screen.image.rgba[at + 3] == 255,
            "the decoded pixels are RGBA in top-down rows");
    Require(screen.image.rgba[0] == 1 && screen.image.rgba[1] == 2, "the first row is the top row");

    // The device stays pinned and the sample never touches the filesystem.
    Require(f.device.requests == 1 && f.device.last.arguments.size() == 5 && f.device.last.arguments[0] == "-s" &&
            f.device.last.arguments[1] == kSerial && f.device.last.arguments[2] == "exec-out" &&
            f.device.last.arguments[3] == "screencap" && f.device.last.arguments[4] == "-p",
            "the capture runs screencap against the pinned device");
    Require(f.device.last.stdoutFile.empty() && f.device.last.stdinFile.empty(),
            "the sample is captured in memory, never through a per-update file");
    Require(f.device.last.outputLimit == kGlesDeviceScreenMaxPngBytes, "the capture is capped at the encoded-size bound");

    // Repeated updates stay file-free: the feed cannot leave an artifact per sample.
    const auto before = fs::exists(scratch) ? fs::recursive_directory_iterator(scratch) : fs::recursive_directory_iterator();
    (void)before;
    std::vector<fs::path> files;
    for (const auto& entry : fs::recursive_directory_iterator(scratch)) files.push_back(entry.path());
    for (unsigned i = 0; i < 4; ++i) Require(ReadGlesDeviceScreen(f.adb).image.width == 9, "each update decodes");
    Require(f.device.requests == 5, "every update is one bounded screencap");
    std::vector<fs::path> after;
    for (const auto& entry : fs::recursive_directory_iterator(scratch)) after.push_back(entry.path());
    Require(files == after, "repeated samples write no artifacts");

    // ADB diagnostics around the image are tolerated; the image itself is kept byte-exact.
    f.device.bytes = "adb: warning\n" + ValidPng(scratch, 4, 4) + "\ntrailing note\n";
    const auto noisy = ReadGlesDeviceScreen(f.adb);
    Require(noisy.image.width == 4 && noisy.png == f.device.bytes.substr(f.device.bytes.find("\x89PNG", 1), f.device.bytes.rfind("\ntrailing") - f.device.bytes.find("\x89PNG", 1)),
            "the validated PNG is kept without the surrounding diagnostics");
}

void RunEmptySample() {
    Fixture f({});
    f.device.bytes.clear();
    ExpectFailure([&] { ReadGlesDeviceScreen(f.adb); }, "device_screen_empty");
    // A device that produced no stream at all is empty too, not silently accepted.
    Fixture silent({});
    silent.device.present = false;
    ExpectFailure([&] { ReadGlesDeviceScreen(silent.adb); }, "device_screen_empty");
    // A failed screencap is reported as such, with its bounded output.
    Fixture failed({});
    failed.device.exitCode = 1;
    failed.device.bytes = "error: device offline";
    const auto text = ExpectFailure([&] { ReadGlesDeviceScreen(failed.adb); }, "device_screen_failed");
    Require(text.find("device offline") != std::string::npos, "the failure keeps the device's message");
    // Text is not an image.
    Fixture prose({});
    prose.device.bytes = std::string(256, 'p');
    ExpectFailure([&] { ReadGlesDeviceScreen(prose.adb); }, "device_screen_invalid");
}

void RunTruncatedSample(const fs::path& scratch) {
    const auto png = ValidPng(scratch, 16, 16);
    // The stream ends before the final chunk.
    Fixture tail({});
    tail.device.bytes = png.substr(0, png.size() - 20);
    ExpectFailure([&] { ReadGlesDeviceScreen(tail.adb); }, "device_screen_truncated");
    // The stream ends inside the image data.
    Fixture mid({});
    mid.device.bytes = png.substr(0, png.size() / 2);
    ExpectFailure([&] { ReadGlesDeviceScreen(mid.adb); }, "device_screen_truncated");
    // The stream ends inside the signature.
    Fixture head({});
    head.device.bytes = png.substr(0, 4);
    ExpectFailure([&] { ReadGlesDeviceScreen(head.adb); }, "device_screen_truncated");
    // A complete chunk sequence without IEND is still truncated.
    Fixture noEnd({});
    const auto iend = png.rfind(std::string("\0\0\0\0IEND", 8));
    Require(iend != std::string::npos, "the source PNG carries an end chunk");
    noEnd.device.bytes = png.substr(0, iend);
    ExpectFailure([&] { ReadGlesDeviceScreen(noEnd.adb); }, "device_screen_truncated");
    // A damaged chunk checksum is never repaired.
    Fixture corrupt({});
    corrupt.device.bytes = png;
    corrupt.device.bytes[png.size() / 2] = static_cast<char>(corrupt.device.bytes[png.size() / 2] ^ 0xFF);
    ExpectFailure([&] { ReadGlesDeviceScreen(corrupt.adb); }, "device_screen_invalid");
    // A complete-looking but undecodable image is rejected after validation.
    Fixture undecodable({});
    undecodable.device.bytes = PngHeaderOnly(8, 8) + std::string("\0\0\0\0IEND\xae\x42\x60\x82", 12);
    ExpectFailure([&] { ReadGlesDeviceScreen(undecodable.adb); }, "device_screen_invalid");
}

void RunOversizedSample() {
    // The transport reports an over-cap stream instead of buffering it without bound.
    Fixture truncated({});
    truncated.device.truncated = true;
    truncated.device.bytes = std::string(kGlesDeviceScreenMaxPngBytes, 'p');
    ExpectFailure([&] { ReadGlesDeviceScreen(truncated.adb); }, "device_screen_oversized");
    // An extent beyond the per-side cap is rejected, not scaled.
    Fixture wide({});
    wide.device.bytes = PngHeaderOnly(kGlesDeviceScreenMaxDimension + 1, 4);
    ExpectFailure([&] { ReadGlesDeviceScreen(wide.adb); }, "device_screen_oversized");
    // An extent inside the per-side cap but beyond the pixel budget is rejected too.
    Fixture many({});
    many.device.bytes = PngHeaderOnly(4096, 8192);
    ExpectFailure([&] { ReadGlesDeviceScreen(many.adb); }, "device_screen_oversized");
    // The pure decoder applies the same bounds to bytes from anywhere.
    ExpectFailure([] { DecodeGlesDeviceScreen(PngHeaderOnly(9000, 9000)); }, "device_screen_oversized");
    ExpectFailure([] { DecodeGlesDeviceScreen(std::string()); }, "device_screen_empty");
}

void RunTimeoutAndCancellation() {
    // The wait is bounded by default and a caller cannot ask for an unbounded one.
    Fixture f({});
    f.device.bytes = "x";
    ExpectFailure([&] { ReadGlesDeviceScreen(f.adb); }, "device_screen_invalid");
    Require(f.device.last.timeout == kGlesDeviceScreenTimeout, "the default wait is bounded");
    GlesDeviceScreenOptions options;
    options.timeout = std::chrono::minutes(10);
    ExpectFailure([&] { ReadGlesDeviceScreen(f.adb, options); }, "device_screen_invalid");
    Require(f.device.last.timeout == kGlesDeviceScreenTimeoutLimit, "an excessive wait is clamped to the limit");
    options.timeout = std::chrono::milliseconds(1500);
    ExpectFailure([&] { ReadGlesDeviceScreen(f.adb, options); }, "device_screen_invalid");
    Require(f.device.last.timeout == std::chrono::milliseconds(1500), "a shorter wait is honored");

    // A stalled capture is reported as a timeout, never as an empty image.
    Fixture stalled({});
    stalled.device.timedOut = true;
    stalled.device.bytes.clear();
    ExpectFailure([&] { ReadGlesDeviceScreen(stalled.adb); }, "device_screen_timeout");

    // Cancellation before the request reaches the transport does no work at all.
    Fixture early({});
    early.device.bytes = "x";
    early.cancel.store(true);
    ExpectFailure([&] { ReadGlesDeviceScreen(early.adb); }, "device_screen_cancelled");
    Require(early.device.requests == 0, "a cancelled request never runs screencap");
    // Cancellation during the capture discards whatever came back, including a valid image.
    Fixture during({});
    during.device.cancelDuring = true;
    during.device.bytes = "x";
    ExpectFailure([&] { ReadGlesDeviceScreen(during.adb); }, "device_screen_cancelled");
    // A device that reports cancellation itself is honored.
    AdbConnection selfCancelled{"fake-adb", kSerial, nullptr, [](const ProcessRequest&, const std::atomic_bool*) {
        ProcessResult result;
        result.cancelled = true;
        return result;
    }};
    ExpectFailure([&] { ReadGlesDeviceScreen(selfCancelled); }, "device_screen_cancelled");
    // Without a pinned device nothing runs.
    AdbConnection unpinned{"fake-adb", "", nullptr, [](const ProcessRequest&, const std::atomic_bool*) -> ProcessResult {
        throw std::runtime_error("the transport must not run without a device");
    }};
    ExpectFailure([&] { ReadGlesDeviceScreen(unpinned); }, "device_screen_failed");
}
} // namespace

int main(int argc, char** argv) {
    const auto scratch = fs::temp_directory_path() / ("gfx-gles-device-screen-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        fs::create_directories(scratch);
        if (argc > 1 && std::string(argv[1]) == "--keep") std::cout << scratch.u8string() << '\n';
        RunValidSample(scratch);
        RunEmptySample();
        RunTruncatedSample(scratch);
        RunOversizedSample();
        RunTimeoutAndCancellation();
        fs::remove_all(scratch);
        std::cout << "GLES device screen checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::error_code ignored;
        fs::remove_all(scratch, ignored);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
