#include "cli/cli.h"
#include "convert/rdc_setup.h"
#include "convert/rdc_structured.h"
#include "convert/rdc_to_trace.h"
#include "core/rdc_decoder.h"
#include "platform/process.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

namespace gfx::tests {
namespace {
using namespace std::chrono_literals;
using std::filesystem::path;

void Check(bool value, const std::string& description) {
    if (!value) throw std::runtime_error("RDC test failed: " + description);
}
template<class Function> void Rejected(Function operation, const std::string& message) {
    try {
        operation();
    } catch (const std::exception& error) {
        Check(std::string(error.what()).find(message) != std::string::npos, std::string(error.what()) + " expected " + message);
        return;
    }
    throw std::runtime_error("RDC test expected rejection: " + message);
}
void Save(const path& file, std::string_view contents) {
    std::ofstream stream(file, std::ios::binary);
    stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    Check(bool(stream), "could not write fixture");
}
void Number(std::string& bytes, uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) {
        bytes.push_back(static_cast<char>(value & 0xff));
        value >>= 8;
    }
}
std::string CaptureHeader(unsigned driver = 9, unsigned schema = 0x23, unsigned machine = 8712) {
    std::string bytes("RDOC\0\0\0\0", 8);
    Number(bytes, 0x102, 4);
    Number(bytes, 78, 4);
    bytes.append("1.26 abcdef", 11);
    bytes.append(5 + 8, '\0'); // producer padding and empty thumbnail
    Number(bytes, machine, 8);
    Number(bytes, driver, 4);
    Number(bytes, 9, 1);
    bytes.append("OpenGLES\0", 9);
    bytes.append(16, '\0'); // time base
    Number(bytes, 0, 4);
    Number(bytes, 1, 4);
    Number(bytes, 1, 8);
    Number(bytes, 1, 8);
    Number(bytes, schema, 8);
    Number(bytes, 0, 4);
    Number(bytes, 32, 4);
    bytes.append("renderdoc/internal/framecapture\0", 32);
    bytes.push_back('x');
    return bytes;
}

std::string ZipOneBlob() {
    std::string bytes;
    Number(bytes, 0x04034b50, 4);
    Number(bytes, 20, 2);
    bytes.append(8, '\0');
    Number(bytes, 0x8cdc1683, 4); // crc32("x")
    Number(bytes, 1, 4);
    Number(bytes, 1, 4);
    Number(bytes, 6, 2);
    Number(bytes, 0, 2);
    bytes += "000000x";
    const auto directory = bytes.size();
    Number(bytes, 0x02014b50, 4);
    Number(bytes, 20, 2);
    Number(bytes, 20, 2);
    bytes.append(8, '\0');
    Number(bytes, 0x8cdc1683, 4);
    Number(bytes, 1, 4);
    Number(bytes, 1, 4);
    Number(bytes, 6, 2);
    bytes.append(16, '\0');
    bytes += "000000";
    const auto length = bytes.size() - directory;
    Number(bytes, 0x06054b50, 4);
    bytes.append(4, '\0');
    Number(bytes, 1, 2);
    Number(bytes, 1, 2);
    Number(bytes, length, 4);
    Number(bytes, directory, 4);
    Number(bytes, 0, 2);
    return bytes;
}
} // namespace

std::optional<int> RunRdcTestWorker(int argc, char** argv) {
    if (argc == 3 && std::string_view(argv[1]) == "--rdc-lower-export") {
        try {
            const auto directory = std::filesystem::u8path(argv[2]);
            const auto profile = ProbeAndroidGlesRdc(directory / "capture.rdc");
            const auto result = LowerRdcFrame(directory, profile, std::chrono::steady_clock::now() + 10s, nullptr);
            std::cout << result.at("draws").size() << " draws\n";
            return 0;
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }
    if (argc == 2 && std::string_view(argv[1]) == "version") {
        const auto name = std::filesystem::path(argv[0]).filename().string();
        std::cout << "renderdoccmd x64 v" << (name == "rdc-wrong-version.exe" ? "1.42" : "1.43")
                  << " built from 286e07140d96bf3acda4059e085e8f5eb0e92608\n";
        return 0;
    }
    if (argc != 10 || std::string_view(argv[1]) != "convert") return std::nullopt;
    std::string mode;
    std::ifstream input("capture.rdc");
    input >> mode;
    if (mode == "sleep") {
        std::this_thread::sleep_for(10s);
    } else if (mode == "oversized_xml" || mode == "oversized_zip") {
        std::ofstream file(mode == "oversized_xml" ? "capture.zip.xml" : "capture.zip", std::ios::binary);
        file.seekp(mode == "oversized_xml" ? 64ll * 1024 * 1024 : 512ll * 1024 * 1024);
        file.put('x');
        file.close();
        std::this_thread::sleep_for(10s);
    } else {
        Save("capture.zip.xml", "<rdc><unclosed></rdc>");
        Save("capture.zip", "invalid ZIP");
    }
    return 0;
}

void RunRdcConversionTests(const path& root) {
    {
        const auto settings = root / "decoder-settings";
        const auto managed = ManagedRdcDecoderDirectory(settings) / "renderdoccmd.exe";
        std::filesystem::create_directories(managed.parent_path());
        Save(managed, "fixture");
        Save(settings / "gfxrecon_tools.json", R"({"renderdoccmd":""})");
        Check(ResolveTools(settings, root).at("renderdoccmd") == managed.u8string(),
              "managed decoder survives an empty saved path");
        const auto configured = (root / "decoder-override.exe").u8string();
        Save(settings / "gfxrecon_tools.json", Json{{"renderdoccmd", configured}}.dump());
        Check(ResolveTools(settings, root).at("renderdoccmd") == configured,
              "explicit decoder path takes precedence over a managed install");
    }
    {
        const auto archive = root / "unverified-bundle.zip";
        const auto destination = root / "unpacked";
        Save(archive, ZipOneBlob());
        Rejected([&] { ExtractRdcDecoder(archive, destination, std::chrono::steady_clock::now() + 1s, nullptr); },
                 "SHA-256 or size");
        Check(!std::filesystem::exists(destination), "an unverified bundle cannot create an installation");
        std::filesystem::create_directory(destination);
        const auto staged = root / "staged-decoder";
        std::filesystem::create_directory(staged);
        Save(staged / "marker", "staged");
        Rejected([&] { PublishRdcDecoder(staged, destination); }, "Publish the RenderDoc tool directory");
        Check(std::filesystem::is_empty(destination) && std::filesystem::is_regular_file(staged / "marker"),
              "setup cannot replace an existing version directory");
    }
    const auto input = root / "capture.rdc";
    Save(input, CaptureHeader());
    const auto profile = ProbeAndroidGlesRdc(input);
    Check(profile.at("frame_schema") == 0x23 && profile.at("container_version") == 0x102 &&
          profile.at("producer") == "1.26 abcdef", "container, producer and schema are independent");
    Save(input, CaptureHeader(3));
    Rejected([&] { ProbeAndroidGlesRdc(input); }, "capture API");
    Save(input, CaptureHeader(9, 0x24));
    Rejected([&] { ProbeAndroidGlesRdc(input); }, "frame schema");
    Save(input, CaptureHeader(9, 0x23, 2));
    Rejected([&] { ProbeAndroidGlesRdc(input); }, "capture platform");
    Save(input, CaptureHeader().substr(0, 95));
    Rejected([&] { ProbeAndroidGlesRdc(input); }, "Truncated");

    const auto self = std::filesystem::absolute(std::filesystem::u8path(NativeArguments().front()));
    const auto wrong = root / "rdc-wrong-version.exe";
    std::filesystem::copy_file(self, wrong);
    const auto decoder = InspectRdcDecoder({{"renderdoccmd", self.u8string()}}, nullptr);
    Check(decoder.available && !InspectRdcDecoder({{"renderdoccmd", wrong.u8string()}}, nullptr).available,
          "only RenderDoc 1.43 passes decoder discovery");
    Save(input, "sleep");
    Rejected([&] { ExportRdc(decoder, input, 200ms, nullptr); }, "timed out");
    std::atomic_bool cancel{false};
    std::thread requestCancel([&] { std::this_thread::sleep_for(200ms); cancel = true; });
    try {
        Rejected([&] { ExportRdc(decoder, input, 3s, &cancel); }, "cancelled");
    } catch (...) {
        requestCancel.join();
        throw;
    }
    requestCancel.join();
    for (const auto* mode : {"oversized_xml", "oversized_zip"}) {
        Save(input, mode);
        Rejected([&] { ExportRdc(decoder, input, 5s, nullptr); }, "file size limit");
        std::filesystem::remove(root / "capture.zip.xml");
        std::filesystem::remove(root / "capture.zip");
    }
    Save(input, "malformed");
    ExportRdc(decoder, input, 5s, nullptr);
    Rejected([&] { rdc::ReadXml(root / "capture.zip.xml", nullptr); }, "Malformed");
    Rejected([&] { rdc::Blobs archive(root / "capture.zip", nullptr); }, "Malformed");
    Save(root / "capture.zip", ZipOneBlob());
    rdc::Blobs archive(root / "capture.zip", nullptr);
    rdc::Element blob{"buffer", "0", {{"byteLength", "1"}}, {}};
    char value = 0;
    archive.Read(blob, &value, 1);
    Check(value == 'x', "validated ZIP transfer");
    blob.text = "1";
    Rejected([&] { archive.Size(blob); }, "Missing RenderDoc blob");
    Save(root / "capture.zip.xml", "<!DOCTYPE rdc [<!ENTITY xxe SYSTEM 'capture.rdc'>]><rdc>&xxe;</rdc>");
    Rejected([&] { rdc::ReadXml(root / "capture.zip.xml", nullptr); }, "Malformed");
}
} // namespace gfx::tests
