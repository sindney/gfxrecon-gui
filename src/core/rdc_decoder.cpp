#include "core/rdc_decoder.h"
#include "platform/process.h"

#include <algorithm>
#include <fstream>
#include <regex>
#include <set>

namespace gfx {
namespace {
constexpr uint64_t kMaxCapture = 256ull * 1024 * 1024;
constexpr uint64_t kMaxDecoded = 512ull * 1024 * 1024;
constexpr uint64_t kMaxXml = 64ull * 1024 * 1024;

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

// Read only the metadata documented by RenderDoc 1.43 in serialise/rdcfile.cpp.
class RdcHeaderReader {
public:
    explicit RdcHeaderReader(const std::filesystem::path& file)
        : input_(file, std::ios::binary), size_(std::filesystem::file_size(file)) {
        Require(bool(input_) && size_ <= kMaxCapture, "RDC input is unreadable or exceeds 256 MiB");
    }

    uint64_t Number(size_t bytes) {
        const auto value = Bytes(bytes);
        uint64_t number = 0;
        for (size_t i = 0; i < bytes; ++i)
            number |= uint64_t(static_cast<unsigned char>(value[i])) << (i * 8);
        return number;
    }
    std::string Bytes(size_t count) {
        Require(count <= size_ - offset_, "Truncated RDC metadata");
        std::string value(count, '\0');
        if (count) input_.read(value.data(), static_cast<std::streamsize>(count));
        Require(bool(input_), "Cannot read RDC metadata");
        offset_ += count;
        return value;
    }
    std::string Text(size_t count) {
        auto value = Bytes(count);
        const auto terminator = value.find('\0');
        Require(terminator != std::string::npos, "RDC metadata string is not terminated");
        value.resize(terminator);
        Require(std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c <= 126; }),
                "RDC metadata string is not printable ASCII");
        return value;
    }
    void Skip(uint64_t count) {
        Require(count <= size_ - offset_, "RDC section extends beyond the input file");
        input_.seekg(static_cast<std::streamoff>(count), std::ios::cur);
        Require(bool(input_), "Cannot seek within RDC input");
        offset_ += count;
    }
    uint64_t Offset() const { return offset_; }
    bool End() const { return offset_ == size_; }

private:
    std::ifstream input_;
    uint64_t size_, offset_ = 0;
};
} // namespace

std::filesystem::path ManagedRdcDecoderDirectory(const std::filesystem::path& settingsDir) {
    return settingsDir / "tools" / "renderdoc" / kRdcDecoderVersion;
}

RdcDecoder InspectRdcDecoder(const ToolMap& tools, const std::atomic_bool* cancel, bool probeVersion) {
    RdcDecoder result;
    const auto configured = tools.find("renderdoccmd");
    if (configured != tools.end() && !configured->second.empty()) result.path = FindExecutablePath(configured->second);
    if (result.path.empty()) {
        result.reason = "Run gfxrecon-cli setup renderdoc or configure RenderDoc 1.43 in gfxrecon_tools.json";
        return result;
    }
    if (!probeVersion) return result;
    ProcessRequest request{result.path, {"version"}};
    request.timeout = std::chrono::seconds(10);
    request.outputLimit = 4096;
    try {
        const auto process = RunProcess(request, cancel);
        const std::regex expected(R"(^renderdoccmd (x64 |x86 |arm64 )?v1\.43 built from [0-9a-f]{40}[\r\n]*$)");
        result.available = process.Success() && !process.outputTruncated && std::regex_match(process.output, expected);
        if (process.Success()) result.identity = process.output.substr(0, process.output.find_first_of("\r\n"));
        if (!result.available) {
            result.reason = process.cancelled ? "Decoder probe cancelled" :
                process.timedOut ? "Decoder probe timed out" :
                "Expected RenderDoc 1.43 renderdoccmd. Run gfxrecon-cli setup renderdoc or update the configured path";
        }
    } catch (const std::exception& error) {
        result.reason = error.what();
    }
    return result;
}

Json ProbeAndroidGlesRdc(const std::filesystem::path& source) {
    RdcHeaderReader reader(source);
    Require(reader.Bytes(8) == std::string("RDOC\0\0\0\0", 8), "Invalid RDC file magic");
    const auto container = reader.Number(4);
    Require(container >= 0x100 && container <= 0x102, "Unsupported RenderDoc container version (expected 0x100 through 0x102)");
    const auto headerBytes = reader.Number(4);
    const auto producer = reader.Text(16);
    reader.Skip(4); // thumbnail dimensions
    const auto thumbnailBytes = reader.Number(4);
    Require(thumbnailBytes <= 10u * 1024 * 1024, "RDC thumbnail exceeds 10 MiB");
    reader.Skip(thumbnailBytes);
    const auto machine = reader.Number(8);
    const auto driver = reader.Number(4);
    const auto api = reader.Text(static_cast<size_t>(reader.Number(1)));
    if (container >= 0x102) reader.Skip(16); // capture time base
    Require(reader.Offset() == headerBytes, "Invalid RDC header extent");
    Require((machine & 0xff) == 8, "Unsupported capture platform (expected Android)");
    Require(driver == 9 && api == "OpenGLES", "Unsupported capture API (expected OpenGLES)");
    uint64_t frameSchema = 0, decoded = 0;
    std::set<std::string> sectionNames;
    while (!reader.End()) {
        Require(sectionNames.size() < 64 && reader.Number(4) == 0, "Unsupported RDC section encoding");
        const auto type = reader.Number(4);
        const auto storedBytes = reader.Number(8);
        const auto rawBytes = reader.Number(8);
        const auto version = reader.Number(8);
        const auto flags = reader.Number(4);
        const auto nameBytes = reader.Number(4);
        Require(nameBytes > 1 && nameBytes <= 256, "Invalid RDC section name extent");
        const auto name = reader.Text(static_cast<size_t>(nameBytes));
        Require(sectionNames.insert(name).second, "Duplicate RDC section");
        Require((flags == 0 || flags == 2 || flags == 4) && rawBytes <= kMaxDecoded - decoded,
                "Unsupported compression or excessive decoded RDC section size");
        Require(flags || storedBytes == rawBytes, "Invalid uncompressed RDC section extent");
        if (sectionNames.size() == 1 || type == 1) {
            Require(sectionNames.size() == 1 && type == 1 && name == "renderdoc/internal/framecapture",
                    "Invalid RDC frame capture section");
            Require(IsSupportedRdcFrameSchema(version), "Unsupported OpenGLES frame schema (expected 0x1A through 0x24)");
            frameSchema = version;
        }
        reader.Skip(storedBytes);
        decoded += rawBytes;
    }
    Require(frameSchema != 0, "RDC has no frame capture section");
    return {{"container_version", container}, {"producer", producer}, {"machine_ident", machine},
            {"platform", "android"}, {"api", api}, {"frame_schema", frameSchema}};
}

void ExportRdc(const RdcDecoder& decoder, const std::filesystem::path& stagedRdc,
               std::chrono::milliseconds timeout, const std::atomic_bool* cancel) {
    ProcessRequest request{decoder.path, {"convert", "-i", "rdc", "-c", "zip.xml",
                                          "-f", "capture.rdc", "-o", "capture.zip.xml"}};
    const auto directory = stagedRdc.parent_path();
    request.workingDirectory = directory.u8string();
    request.timeout = timeout;
    request.outputLimit = 65536;
    request.stagedFileLimits = {{directory / "capture.zip.xml", kMaxXml}, {directory / "capture.zip", kMaxDecoded}};
    const auto process = RunProcess(request, cancel);
    Require(!process.cancelled, "RenderDoc decode cancelled");
    Require(!process.timedOut, "RenderDoc decode timed out");
    Require(!process.fileLimitExceeded, "RenderDoc structured export exceeded its file size limit");
    if (!process.Success() || process.outputTruncated)
        throw std::runtime_error("RenderDoc structured export failed: " + process.output);
    for (const auto& [name, limit] : {std::pair{"capture.zip.xml", kMaxXml}, std::pair{"capture.zip", kMaxDecoded}}) {
        const auto file = directory / name;
        Require(std::filesystem::symlink_status(file).type() == std::filesystem::file_type::regular &&
                std::filesystem::file_size(file) > 0 && std::filesystem::file_size(file) <= limit,
                "RenderDoc produced a missing, empty or oversized structured artifact");
    }
}
} // namespace gfx
