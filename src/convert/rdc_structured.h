#pragma once

#include "analysis/capture.h"
#include <memory>
#include <string_view>

namespace gfx::rdc {

struct Element {
    std::string tag, text;
    std::map<std::string, std::string, std::less<>> attributes;
    std::vector<Element> children;

    std::string_view Attribute(std::string_view key) const;
    const Element& Field(std::string_view name) const;
    double FloatValue() const;
    Json Value() const;
};

Element ReadXml(const std::filesystem::path& file, const std::atomic_bool* cancel);

class Blobs {
public:
    Blobs(const std::filesystem::path& file, const std::atomic_bool* cancel);
    ~Blobs();
    Blobs(const Blobs&) = delete;
    Blobs& operator=(const Blobs&) = delete;
    size_t Size(const Element& reference) const;
    void Read(const Element& reference, char* destination, size_t bytes);

private:
    struct Archive;
    std::unique_ptr<Archive> archive_;
};

uint64_t Unsigned(std::string_view value);
void Require(bool condition, std::string_view message);
void CheckCancelled(const std::atomic_bool* cancel);

} // namespace gfx::rdc
