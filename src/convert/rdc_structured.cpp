#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlwapi.h>
#include <xmllite.h>
#include <wrl/client.h>

#include <unzip.h>
#include <iowin32.h>

#include "convert/rdc_structured.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>

namespace gfx::rdc {
namespace {
constexpr size_t kMaxElements = 750000;
constexpr size_t kMaxDepth = 32;
constexpr uint64_t kMaxBlob = 64ull * 1024 * 1024;
constexpr uint64_t kMaxBlobTotal = 512ull * 1024 * 1024;

std::string ToUtf8(const wchar_t* value, unsigned count) {
    if (!count) return {};
    const auto length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, static_cast<int>(count),
                                           nullptr, 0, nullptr, nullptr);
    Require(length > 0, "Invalid Unicode in RenderDoc XML");
    std::string result(length, '\0');
    Require(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, static_cast<int>(count),
                                result.data(), length, nullptr, nullptr) == length, "Invalid RenderDoc XML text");
    return result;
}

std::string Name(IXmlReader& reader) {
    const wchar_t* value = nullptr;
    unsigned count = 0;
    Require(SUCCEEDED(reader.GetQualifiedName(&value, &count)), "Missing XML element name");
    return ToUtf8(value, count);
}

std::string Text(IXmlReader& reader) {
    const wchar_t* value = nullptr;
    unsigned count = 0;
    Require(SUCCEEDED(reader.GetValue(&value, &count)), "Missing XML value");
    return ToUtf8(value, count);
}

template <typename T> T ParseNumber(std::string_view text) {
    T result{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, result);
    Require(!text.empty() && parsed.ec == std::errc{} && parsed.ptr == end, "Invalid RenderDoc numeric field");
    return result;
}
} // namespace

void Require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

void CheckCancelled(const std::atomic_bool* cancel) {
    Require(!cancel || !cancel->load(), "Operation cancelled");
}

uint64_t Unsigned(std::string_view value) {
    return ParseNumber<uint64_t>(value);
}

std::string_view Element::Attribute(std::string_view key) const {
    const auto it = attributes.find(key);
    Require(it != attributes.end(), "Missing XML attribute " + std::string(key));
    return it->second;
}

const Element& Element::Field(std::string_view name) const {
    const Element* found = nullptr;
    for (const auto& child : children) {
        const auto field = child.attributes.find("name");
        if ((field != child.attributes.end() ? std::string_view(field->second) : std::string_view(child.tag)) == name) {
            Require(!found, "Repeated XML field " + std::string(name));
            found = &child;
        }
    }
    Require(found, "Missing XML field " + std::string(name));
    return *found;
}

double Element::FloatValue() const {
    Require(children.empty() && (tag == "float" || tag == "double"), "Expected a RenderDoc floating-point field");
    return ParseNumber<double>(text);
}

Json Element::Value() const {
    if (tag == "array") {
        auto result = Json::array();
        for (const auto& item : children) result.push_back(item.Value());
        return result;
    }
    Require(children.empty(), "Unexpected nested RenderDoc value");
    if (tag == "string") return text;
    if (tag == "bool") {
        Require(text == "true" || text == "false" || text == "0" || text == "1", "Invalid XML boolean");
        return text == "true" || text == "1";
    }
    if (tag == "float" || tag == "double") {
        const auto value = FloatValue();
        Require(std::isfinite(value), "Non-finite RenderDoc numeric field");
        return value;
    }
    static const std::set<std::string> integerTags{"int", "uint", "enum", "ResourceId"};
    Require(integerTags.count(tag) != 0, "Unsupported RenderDoc value " + tag);
    if (text.empty() || text.front() == '-') return ParseNumber<int64_t>(text);
    return Unsigned(text);
}

Element ReadXml(const std::filesystem::path& file, const std::atomic_bool* cancel) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IStream> input;
    Require(SUCCEEDED(SHCreateStreamOnFileEx(file.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE,
                                            0, FALSE, nullptr, input.GetAddressOf())), "Cannot open RenderDoc XML");
    ComPtr<IXmlReader> parser;
    Require(SUCCEEDED(CreateXmlReader(__uuidof(IXmlReader),
                                      reinterpret_cast<void**>(parser.GetAddressOf()), nullptr)) &&
            SUCCEEDED(parser->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) &&
            SUCCEEDED(parser->SetProperty(XmlReaderProperty_MaxElementDepth, kMaxDepth)) &&
            SUCCEEDED(parser->SetInput(input.Get())), "Cannot initialize RenderDoc XML parser");
    Element document;
    std::vector<Element*> stack{&document};
    size_t elements = 0;
    XmlNodeType type;
    HRESULT status;
    while ((status = parser->Read(&type)) == S_OK) {
        CheckCancelled(cancel);
        if (type == XmlNodeType_Element) {
            Require(++elements <= kMaxElements, "RenderDoc XML exceeds element limit");
            auto& element = stack.back()->children.emplace_back();
            element.tag = Name(*parser.Get());
            const bool empty = parser->IsEmptyElement();
            auto attribute = parser->MoveToFirstAttribute();
            while (attribute == S_OK) {
                Require(element.attributes.size() < 32 &&
                        element.attributes.emplace(Name(*parser.Get()), Text(*parser.Get())).second,
                        "Invalid RenderDoc XML attributes");
                attribute = parser->MoveToNextAttribute();
            }
            Require(attribute == S_FALSE, "Cannot read RenderDoc XML attributes");
            if (!element.attributes.empty())
                Require(parser->MoveToElement() == S_OK, "Could not restore XML element position");
            if (!empty) stack.push_back(&element);
        } else if (type == XmlNodeType_EndElement) {
            Require(stack.size() > 1, "Invalid XML nesting");
            stack.pop_back();
        } else if (type == XmlNodeType_Text || type == XmlNodeType_CDATA ||
                   (type == XmlNodeType_Whitespace && stack.back()->tag == "string")) {
            stack.back()->text += Text(*parser.Get());
            Require(stack.back()->text.size() <= 4 * 1024 * 1024, "Oversized RenderDoc XML field");
        }
    }
    Require(status == S_FALSE && stack.size() == 1 && document.children.size() == 1 &&
            document.children.front().tag == "rdc", "Malformed RenderDoc XML");
    return std::move(document.children.front());
}

struct Blobs::Archive {
    struct Entry { unz64_file_pos position; uint64_t bytes; };
    unzFile file = nullptr;
    std::map<uint64_t, Entry> entries;
    const std::atomic_bool* cancel;
    uint64_t readBytes = 0;
    ~Archive() { if (file) unzClose(file); }
};

Blobs::Blobs(const std::filesystem::path& file, const std::atomic_bool* cancel)
    : archive_(std::make_unique<Archive>()) {
    archive_->cancel = cancel;
    zlib_filefunc64_def fileFunctions;
    fill_win32_filefunc64W(&fileFunctions);
    archive_->file = unzOpen2_64(file.c_str(), &fileFunctions);
    Require(archive_->file, "Malformed RenderDoc blob ZIP");
    unz_global_info64 info{};
    Require(unzGetGlobalInfo64(archive_->file, &info) == UNZ_OK && info.number_entry <= 20000,
            "RenderDoc blob ZIP exceeds entry limit");
    uint64_t aggregate = 0;
    std::set<std::string> names;
    auto status = unzGoToFirstFile(archive_->file);
    for (uint64_t i = 0; i < info.number_entry; ++i) {
        CheckCancelled(cancel);
        unz_file_info64 metadata{};
        char filename[32]{};
        Require(status == UNZ_OK &&
                unzGetCurrentFileInfo64(archive_->file, &metadata, filename, sizeof(filename), nullptr, 0, nullptr, 0) == UNZ_OK &&
                metadata.size_filename < sizeof(filename), "Malformed ZIP entry metadata");
        const std::string name(filename, metadata.size_filename);
        const bool blobName = name.size() == 6 && name.find_first_not_of("0123456789") == std::string::npos;
        Require((blobName || name == "thumb.jpg" || name == "thumb.png" || name == "ext_thumb.png" ||
                 name == "ext_thumb.jpg") && names.insert(name).second, "Unexpected or repeated RenderDoc ZIP entry");
        Require((metadata.flag & 1) == 0 && (metadata.compression_method == 0 || metadata.compression_method == Z_DEFLATED) &&
                metadata.uncompressed_size <= kMaxBlob && metadata.uncompressed_size <= kMaxBlobTotal - aggregate,
                "Unsupported or oversized ZIP entry");
        aggregate += metadata.uncompressed_size;
        if (blobName) {
            unz64_file_pos position{};
            Require(unzGetFilePos64(archive_->file, &position) == UNZ_OK, "Cannot locate RenderDoc blob");
            archive_->entries.emplace(Unsigned(name), Archive::Entry{position, metadata.uncompressed_size});
        }
        status = unzGoToNextFile(archive_->file);
    }
    Require(status == UNZ_END_OF_LIST_OF_FILE, "Inconsistent ZIP directory length");
}

Blobs::~Blobs() = default;

size_t Blobs::Size(const Element& reference) const {
    Require(reference.tag == "buffer", "Expected a RenderDoc blob reference");
    const auto length = Unsigned(reference.Attribute("byteLength"));
    if (!length) return 0;
    const auto it = archive_->entries.find(Unsigned(reference.text));
    Require(it != archive_->entries.end() && it->second.bytes == length, "Missing RenderDoc blob or inconsistent byte length");
    return static_cast<size_t>(length);
}

void Blobs::Read(const Element& reference, char* destination, size_t bytes) {
    const auto length = Size(reference);
    Require(bytes == length && length <= kMaxBlobTotal - archive_->readBytes, "RenderDoc upload byte budget exceeded");
    if (!length) return;
    const auto& entry = archive_->entries.at(Unsigned(reference.text));
    Require(unzGoToFilePos64(archive_->file, &entry.position) == UNZ_OK &&
            unzOpenCurrentFile(archive_->file) == UNZ_OK, "Cannot open RenderDoc blob");
    try {
        size_t offset = 0;
        while (offset < length) {
            CheckCancelled(archive_->cancel);
            const auto count = unzReadCurrentFile(archive_->file, destination + offset,
                                                  static_cast<unsigned>(std::min<size_t>(256 * 1024, length - offset)));
            Require(count > 0, "Truncated or corrupt RenderDoc blob");
            offset += static_cast<unsigned>(count);
        }
    } catch (...) {
        unzCloseCurrentFile(archive_->file);
        throw;
    }
    Require(unzCloseCurrentFile(archive_->file) == UNZ_OK, "RenderDoc blob checksum mismatch");
    archive_->readBytes += length;
}

} // namespace gfx::rdc
