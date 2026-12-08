#include "convert/rdc_setup.h"
#include "core/artifacts.h"

#include <windows.h>
#include <winhttp.h>
#include <unzip.h>
#include <iowin32.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace gfx {
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint64_t kArchiveBytes = 99475099;
constexpr uint64_t kExpandedLimit = 256ull * 1024 * 1024;

void CheckDeadline(Clock::time_point deadline, const std::atomic_bool* cancel) {
    if (cancel && cancel->load()) throw std::runtime_error("RenderDoc setup cancelled");
    if (Clock::now() >= deadline) throw std::runtime_error("RenderDoc setup timed out");
}

void CheckWindows(bool success, const char* message) {
    if (!success) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), message);
}

struct HttpHandle {
    HINTERNET value;
    explicit HttpHandle(HINTERNET handle) : value(handle) {}
    ~HttpHandle() { if (value) WinHttpCloseHandle(value); }
    HttpHandle(const HttpHandle&) = delete;
    HttpHandle& operator=(const HttpHandle&) = delete;
};

struct ZipFile {
    unzFile value;
    explicit ZipFile(unzFile file) : value(file) {}
    ~ZipFile() { if (value) unzClose(value); }
    ZipFile(const ZipFile&) = delete;
    ZipFile& operator=(const ZipFile&) = delete;
};

std::string_view BundleMember(std::string_view name) {
    constexpr std::string_view prefix = "RenderDoc_1.43_64/";
    if (name.substr(0, prefix.size()) != prefix)
        throw std::runtime_error("Unexpected root in the RenderDoc ZIP");
    name.remove_prefix(prefix.size());
    auto rest = name;
    while (!rest.empty()) {
        const auto split = rest.find('/');
        const auto part = rest.substr(0, split);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' ||
            part.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.+") != std::string_view::npos)
            throw std::runtime_error("Invalid path in the RenderDoc ZIP");
        if (split == std::string_view::npos) break;
        rest.remove_prefix(split + 1);
    }
    return name;
}

void ExtractFile(unzFile archive, const std::filesystem::path& destination, uint64_t bytes,
                 Clock::time_point deadline, const std::atomic_bool* cancel) {
    if (unzOpenCurrentFile(archive) != UNZ_OK) throw std::runtime_error("Cannot open RenderDoc ZIP entry");
    try {
        std::ofstream output(destination, std::ios::binary);
        if (!output) throw std::runtime_error("Cannot open RenderDoc ZIP output file");
        std::array<char, 64 * 1024> buffer{};
        uint64_t written = 0;
        for (;;) {
            CheckDeadline(deadline, cancel);
            const int read = unzReadCurrentFile(archive, buffer.data(), static_cast<unsigned>(buffer.size()));
            if (read < 0 || static_cast<uint64_t>(read) > bytes - written)
                throw std::runtime_error("Corrupt RenderDoc ZIP entry");
            if (!read) break;
            output.write(buffer.data(), read);
            if (!output) throw std::runtime_error("Cannot write RenderDoc ZIP output file");
            written += static_cast<uint64_t>(read);
        }
        output.close();
        if (!output || written != bytes) throw std::runtime_error("Incomplete RenderDoc ZIP entry");
    } catch (...) {
        unzCloseCurrentFile(archive);
        throw;
    }
    if (unzCloseCurrentFile(archive) != UNZ_OK) throw std::runtime_error("RenderDoc ZIP entry checksum mismatch");
}
} // namespace

void DownloadRdcDecoder(const std::filesystem::path& archive, Clock::time_point deadline,
                        const std::atomic_bool* cancel) {
    CheckDeadline(deadline, cancel);
    HttpHandle session{WinHttpOpen(L"GFXReconstruct Inspector", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    CheckWindows(session.value != nullptr, "Open RenderDoc HTTPS session");
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    const auto timeout = static_cast<int>(std::clamp<int64_t>(remaining, 1, 20000));
    CheckWindows(WinHttpSetTimeouts(session.value, timeout, timeout, timeout, timeout), "Set RenderDoc download timeouts");
    HttpHandle connection{WinHttpConnect(session.value, L"renderdoc.org", INTERNET_DEFAULT_HTTPS_PORT, 0)};
    CheckWindows(connection.value != nullptr, "Connect to the RenderDoc download site");
    HttpHandle request{WinHttpOpenRequest(connection.value, L"GET", L"/stable/1.43/RenderDoc_1.43_64.zip",
                                          nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
    CheckWindows(request.value != nullptr, "Open the RenderDoc download request");
    DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    CheckWindows(WinHttpSetOption(request.value, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect)),
                 "Set the RenderDoc download origin");
    CheckWindows(WinHttpSendRequest(request.value, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0),
                 "Request the RenderDoc ZIP");
    CheckDeadline(deadline, cancel);
    CheckWindows(WinHttpReceiveResponse(request.value, nullptr), "Receive the RenderDoc ZIP");
    DWORD status = 0;
    DWORD size = sizeof(status);
    CheckWindows(WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX),
                 "Read the RenderDoc download status");
    if (status != 200) throw std::runtime_error("RenderDoc download returned HTTP " + std::to_string(status));

    std::ofstream output(archive, std::ios::binary);
    if (!output) throw std::runtime_error("Cannot open the staged RenderDoc download");
    std::array<char, 64 * 1024> buffer{};
    uint64_t written = 0;
    for (;;) {
        CheckDeadline(deadline, cancel);
        DWORD read = 0;
        CheckWindows(WinHttpReadData(request.value, buffer.data(), static_cast<DWORD>(buffer.size()), &read), "Download RenderDoc ZIP");
        if (!read) break;
        if (read > kArchiveBytes - written) throw std::runtime_error("RenderDoc ZIP exceeds the pinned download size");
        output.write(buffer.data(), read);
        if (!output) throw std::runtime_error("Cannot write the staged RenderDoc download");
        written += read;
    }
    output.close();
    if (!output || written != kArchiveBytes) throw std::runtime_error("Incomplete RenderDoc ZIP download");
}

void ExtractRdcDecoder(const std::filesystem::path& archive, const std::filesystem::path& directory,
                       Clock::time_point deadline, const std::atomic_bool* cancel) {
    CheckDeadline(deadline, cancel);
    if (std::filesystem::file_size(archive) != kArchiveBytes || Sha256File(archive, cancel) != kRenderDocZipSha256)
        throw std::runtime_error("RenderDoc ZIP SHA-256 or size does not match the pinned release");
    CheckDeadline(deadline, cancel);
    if (!std::filesystem::create_directory(directory)) throw std::runtime_error("RenderDoc extraction directory already exists");
    zlib_filefunc64_def io;
    fill_win32_filefunc64W(&io);
    ZipFile zip{unzOpen2_64(archive.c_str(), &io)};
    unz_global_info64 global{};
    if (!zip.value || unzGetGlobalInfo64(zip.value, &global) != UNZ_OK || global.number_entry > 256)
        throw std::runtime_error("Invalid RenderDoc release ZIP");

    uint64_t expanded = 0;
    std::set<std::string> seen;
    auto status = unzGoToFirstFile(zip.value);
    for (uint64_t i = 0; i < global.number_entry; ++i) {
        CheckDeadline(deadline, cancel);
        unz_file_info64 info{};
        char filename[256]{};
        if (status != UNZ_OK ||
            unzGetCurrentFileInfo64(zip.value, &info, filename, sizeof(filename), nullptr, 0, nullptr, 0) != UNZ_OK ||
            info.size_filename >= sizeof(filename) || info.uncompressed_size > kExpandedLimit - expanded)
            throw std::runtime_error("Invalid RenderDoc ZIP entry or expanded size");
        const auto member = BundleMember(std::string_view(filename, info.size_filename));
        std::string key(member);
        std::transform(key.begin(), key.end(), key.begin(), [](char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        });
        if (!seen.insert(key).second) throw std::runtime_error("Duplicate path in the RenderDoc ZIP");
        if (!member.empty()) {
            const auto target = directory / std::filesystem::u8path(member);
            if (member.back() == '/') {
                std::filesystem::create_directories(target);
            } else {
                std::filesystem::create_directories(target.parent_path());
                ExtractFile(zip.value, target, info.uncompressed_size, deadline, cancel);
            }
        }
        expanded += info.uncompressed_size;
        status = unzGoToNextFile(zip.value);
    }
    if (status != UNZ_END_OF_LIST_OF_FILE) throw std::runtime_error("Invalid RenderDoc ZIP directory");
}

void PublishRdcDecoder(const std::filesystem::path& staged, const std::filesystem::path& destination) {
    CheckWindows(MoveFileW(staged.c_str(), destination.c_str()), "Publish the RenderDoc tool directory");
}
} // namespace gfx
