#include "capture/gles_device_screen.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>

// A private, static copy of the bundled PNG decoder: image_io.cpp keeps its own
// static copy, so the two cannot clash and this helper stays self-contained.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_MAX_DIMENSIONS 8192
#include "../../thirdparty/SFML/extlibs/headers/stb_image/stb_image.h"

namespace gfx {
namespace {
static_assert(kGlesDeviceScreenMaxDimension == 8192, "The decoder's dimension guard must match the sample cap");
constexpr char kPngSignature[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n'};
// stdout and stderr share one captured pipe, so a successful screencap may still carry a few
// ADB diagnostics around the image. Only bounded printable text is tolerated there; anything
// else is a rejected sample, never a guessed-at image.
constexpr size_t kDiagnosticBytes = 4096;

[[noreturn]] void Fail(const char* code, const std::string& message) {
    throw std::runtime_error(std::string(code) + ": " + message);
}
uint32_t BigEndian32(const std::string& bytes, size_t at) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(bytes[at + 3]));
}
uint32_t Crc32(const char* data, size_t size) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> entries{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) value = (value & 1u) ? 0xEDB88320u ^ (value >> 1) : value >> 1;
            entries[i] = value;
        }
        return entries;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i)
        crc = table[(crc ^ static_cast<uint8_t>(data[i])) & 0xFFu] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}
bool DiagnosticText(const std::string& bytes, size_t from, size_t to) {
    if (to < from || to - from > kDiagnosticBytes) return false;
    for (size_t i = from; i < to; ++i) {
        const auto c = static_cast<unsigned char>(bytes[i]);
        if (c != '\n' && c != '\r' && c != '\t' && (c < 0x20 || c > 0x7e)) return false;
    }
    return true;
}
std::string Excerpt(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size() && i < 240; ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        out += (c >= 0x20 && c <= 0x7e) ? static_cast<char>(c) : ' ';
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

struct ValidatedPng {
    size_t begin = 0, end = 0; // the exact PNG bytes inside the captured stream
    uint32_t width = 0, height = 0;
};
// Whole-stream validation: signature, IHDR first and once, every chunk checksum, at least one
// IDAT, and a final IEND that ends the image. A stream that stops early is reported as
// truncated; a stream that is complete but wrong is reported as invalid.
ValidatedPng ValidatePng(const std::string& bytes) {
    if (bytes.empty()) Fail("device_screen_empty", "The device returned no screen data");
    if (bytes.size() > kGlesDeviceScreenMaxPngBytes)
        Fail("device_screen_oversized", "The device screen exceeds the " + std::to_string(kGlesDeviceScreenMaxPngBytes) + " byte sample cap");
    const std::string signature(kPngSignature, sizeof kPngSignature);
    const auto begin = bytes.find(signature);
    if (begin == std::string::npos) {
        // A stream that stops inside the signature was cut short rather than being wrong.
        size_t matched = 0;
        while (matched < bytes.size() && matched < signature.size() && bytes[matched] == signature[matched]) ++matched;
        if (matched && matched == bytes.size() && matched < signature.size())
            Fail("device_screen_truncated", "The device screen PNG ends inside its signature");
        Fail("device_screen_invalid", "The device did not return a PNG image");
    }
    if (!DiagnosticText(bytes, 0, begin)) Fail("device_screen_invalid", "Unexpected data precedes the device screen PNG");

    ValidatedPng png;
    png.begin = begin;
    size_t at = begin + signature.size();
    bool header = false;
    unsigned dataChunks = 0;
    for (;;) {
        if (bytes.size() - at < 8) Fail("device_screen_truncated", "The device screen PNG ends inside a chunk header");
        const size_t length = BigEndian32(bytes, at);
        const std::string type = bytes.substr(at + 4, 4);
        const size_t available = bytes.size() - at - 8;
        if (length > available || available - length < 4)
            Fail("device_screen_truncated", "The device screen PNG ends inside chunk " + type);
        const size_t chunkEnd = at + 8 + length + 4;
        if (Crc32(bytes.data() + at + 4, 4 + length) != BigEndian32(bytes, at + 8 + length))
            Fail("device_screen_invalid", "The device screen PNG chunk " + type + " fails its checksum");
        if (type == "IHDR") {
            if (header) Fail("device_screen_invalid", "The device screen PNG declares more than one header");
            if (length != 13) Fail("device_screen_invalid", "The device screen PNG header has an invalid length");
            png.width = BigEndian32(bytes, at + 8);
            png.height = BigEndian32(bytes, at + 12);
            if (!png.width || !png.height) Fail("device_screen_invalid", "The device screen PNG declares an empty extent");
            if (png.width > kGlesDeviceScreenMaxDimension || png.height > kGlesDeviceScreenMaxDimension)
                Fail("device_screen_oversized", "The device screen extent exceeds " + std::to_string(kGlesDeviceScreenMaxDimension) + " pixels per side");
            if (static_cast<uint64_t>(png.width) * png.height > kGlesDeviceScreenMaxPixels)
                Fail("device_screen_oversized", "The device screen exceeds " + std::to_string(kGlesDeviceScreenMaxPixels) + " pixels");
            header = true;
        } else {
            if (!header) Fail("device_screen_invalid", "The device screen PNG does not start with a header chunk");
            if (type == "IDAT") ++dataChunks;
            if (type == "IEND") {
                if (length) Fail("device_screen_invalid", "The device screen PNG end chunk carries data");
                if (!dataChunks) Fail("device_screen_invalid", "The device screen PNG carries no image data");
                png.end = chunkEnd;
                break;
            }
        }
        at = chunkEnd;
    }
    if (!DiagnosticText(bytes, png.end, bytes.size()))
        Fail("device_screen_invalid", "Unexpected data follows the device screen PNG");
    return png;
}
} // namespace

GlesDeviceScreen DecodeGlesDeviceScreen(const std::string& png) {
    const auto validated = ValidatePng(png);
    int width = 0, height = 0, channels = 0;
    const auto length = static_cast<int>(validated.end - validated.begin);
    auto* pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(png.data() + validated.begin), length,
                                         &width, &height, &channels, 4);
    struct Release {
        stbi_uc* pixels;
        ~Release() { if (pixels) stbi_image_free(pixels); }
    } release{pixels};
    if (!pixels) Fail("device_screen_decode", std::string("The device screen PNG could not be decoded: ") + stbi_failure_reason());
    if (width <= 0 || height <= 0 || static_cast<uint32_t>(width) != validated.width ||
        static_cast<uint32_t>(height) != validated.height)
        Fail("device_screen_decode", "The decoded device screen does not match the PNG header");
    GlesDeviceScreen screen;
    screen.image.width = static_cast<uint32_t>(width);
    screen.image.height = static_cast<uint32_t>(height);
    screen.image.rgba.assign(pixels, pixels + static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    screen.png = png.substr(validated.begin, validated.end - validated.begin);
    return screen;
}

GlesDeviceScreen ReadGlesDeviceScreen(const AdbConnection& adb, const GlesDeviceScreenOptions& options) {
    if (adb.serial.empty()) Fail("device_screen_failed", "Select an Android device first.");
    if (adb.cancel && adb.cancel->load()) Fail("device_screen_cancelled", "The device screen request was cancelled");
    auto timeout = options.timeout.count() > 0 ? options.timeout : kGlesDeviceScreenTimeout;
    timeout = std::min(timeout, kGlesDeviceScreenTimeoutLimit);
    // The sample is taken from the explicitly pinned device and kept entirely in memory: a
    // latest-only feed must not leave a file behind for every update.
    ProcessRequest request{adb.executable, {"-s", adb.serial, "exec-out", "screencap", "-p"}};
    request.allowChildServices = true; // The shared host ADB server is not this client's child workload.
    request.timeout = timeout;
    request.outputLimit = kGlesDeviceScreenMaxPngBytes; // the encoded-size cap; overflow reports outputTruncated
    ProcessResult result;
    try {
        result = adb.transport ? adb.transport(request, adb.cancel) : RunProcess(request, adb.cancel);
    } catch (const std::exception& error) {
        Fail("device_screen_failed", std::string("Could not run screencap on ") + adb.serial + ": " + error.what());
    }
    if (result.cancelled || (adb.cancel && adb.cancel->load()))
        Fail("device_screen_cancelled", "The device screen request was cancelled");
    if (result.timedOut)
        Fail("device_screen_timeout", "The device did not return a screen sample within " + std::to_string(timeout.count()) + " ms");
    if (result.outputTruncated)
        Fail("device_screen_oversized", "The device screen exceeds the " + std::to_string(kGlesDeviceScreenMaxPngBytes) + " byte sample cap");
    if (!result.Success()) {
        const auto detail = Excerpt(result.output);
        Fail("device_screen_failed", "screencap failed on " + adb.serial + (detail.empty() ? "" : ": " + detail));
    }
    return DecodeGlesDeviceScreen(result.output);
}

GlesDeviceScreen ReadGlesDeviceScreen(const AdbConnection& adb) {
    return ReadGlesDeviceScreen(adb, GlesDeviceScreenOptions{});
}
} // namespace gfx
