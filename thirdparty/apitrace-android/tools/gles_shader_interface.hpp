#pragma once

#include <charconv>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gfx::gles_live::shader_interface {

inline bool Word(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

inline std::optional<int> Integer(std::string_view token) {
    if (token.empty()) return {};
    int value = 0;
    const auto end = token.data() + token.size();
    const auto parsed = std::from_chars(token.data(), end, value);
    if (parsed.ec == std::errc{} && parsed.ptr == end) return value;
    return {};
}

class Tokens {
public:
    explicit Tokens(std::string_view source) : source_(source) {}

    std::string_view Next() {
        while (offset_ < source_.size()) {
            const auto tail = source_.substr(offset_);
            if (std::isspace(static_cast<unsigned char>(tail.front()))) { ++offset_; continue; }
            if (tail.substr(0, 2) == "/*") {
                const auto end = source_.find("*/", offset_ + 2);
                offset_ = end == source_.npos ? source_.size() : end + 2;
                continue;
            }
            if (tail.front() == '#' || tail.substr(0, 2) == "//") {
                const bool directive = tail.front() == '#';
                const auto begin = offset_;
                bool continued = false;
                do {
                    const auto end = source_.find('\n', offset_);
                    if (end == source_.npos) { offset_ = source_.size(); break; }
                    const auto last = end && source_[end - 1] == '\r' ? end - 1 : end;
                    continued = directive && last > offset_ && source_[last - 1] == '\\';
                    offset_ = end + 1;
                } while (continued && offset_ < source_.size());
                if (directive) {
                    Tokens fields(source_.substr(begin + 1, offset_ - begin - 1));
                    const auto kind = fields.Next();
                    if (kind == "if" || kind == "ifdef" || kind == "ifndef") ++conditionalDepth;
                    if (kind == "endif" && conditionalDepth) --conditionalDepth;
                    if (kind == "version") version = Integer(fields.Next()).value_or(100);
                }
                continue;
            }
            const auto begin = offset_++;
            if (Word(tail.front())) while (offset_ < source_.size() && Word(source_[offset_])) ++offset_;
            return source_.substr(begin, offset_ - begin);
        }
        return {};
    }

    int version = 100;
    unsigned conditionalDepth = 0;

private:
    std::string_view source_;
    size_t offset_ = 0;
};

struct Varying {
    std::string_view name, type, declaration, precision;
    std::string_view interpolation = "smooth";
    std::vector<std::string> dimensions;
    std::vector<std::string_view> blockMembers;
    std::optional<int> arraySize = 1, location;
    bool block = false, centroid = false, sample = false, conditional = false;
};

struct Interface {
    std::vector<Varying> varyings;
    std::string inputDeclarations;
    bool conditionalDeclarations = false;
};

inline bool Qualifier(std::string_view token) {
    return token == "lowp" || token == "mediump" || token == "highp" || token == "precise" ||
           token == "flat" || token == "smooth" || token == "noperspective" || token == "centroid" ||
           token == "sample" || token == "invariant" || token == "patch";
}

// Parse global declarations in retained GLSL. The driver alone can resolve its
// preprocessor, implicit locations and active resources.
inline Interface Parse(std::string_view text, std::string_view storage, bool inherit = false) {
    Interface result;
    Tokens tokens(text);
    std::vector<std::string_view> statement;
    unsigned braces = 0, parens = 0;
    bool collecting = false, conditional = false;
    for (auto token = tokens.Next(); !token.empty(); token = tokens.Next()) {
        if (statement.empty() && !braces && !parens) conditional = tokens.conditionalDepth != 0;
        if (!braces && !parens && (token == storage || token == "varying")) collecting = true;
        if (!braces || collecting) statement.push_back(token);
        if (token == "(") ++parens;
        if (token == ")" && parens) --parens;
        if (token == "{") ++braces;
        if (token == "}" && braces) --braces;
        if (braces || parens || (token != ";" && (token != "}" || collecting))) continue;
        const auto begin = statement.front().data() - text.data();
        const auto declaration = text.substr(begin, token.data() + token.size() - text.data() - begin);
        if (inherit && (collecting || statement.front() == "precision")) {
            result.conditionalDeclarations |= conditional || tokens.conditionalDepth != 0;
            result.inputDeclarations.append(declaration);
            result.inputDeclarations += '\n';
        }
        if (collecting) {
            Varying base;
            base.declaration = declaration;
            base.conditional = conditional;
            size_t index = 0;
            int layoutDepth = 0;
            for (; index < statement.size(); ++index) {
                const auto word = statement[index];
                if (word == "(") { ++layoutDepth; continue; }
                if (word == ")") { --layoutDepth; continue; }
                if (layoutDepth) {
                    if (word == "location" && index + 3 < statement.size() && statement[index + 1] == "=" &&
                        (statement[index + 3] == ")" || statement[index + 3] == ","))
                        base.location = Integer(statement[index + 2]);
                    continue;
                }
                if (word == storage || word == "varying" || word == "layout") continue;
                if (word == "centroid") base.centroid = true;
                if (word == "sample") base.sample = true;
                if (word == "flat" || word == "smooth" || word == "noperspective") base.interpolation = word;
                if (word == "lowp" || word == "mediump" || word == "highp") base.precision = word;
                if (Qualifier(word)) continue;
                base.type = word;
                ++index;
                break;
            }
            if (index < statement.size() && statement[index] == "{") {
                base.block = true;
                unsigned members = 1;
                while (++index < statement.size() && members) {
                    if (statement[index] == "{") ++members;
                    if (statement[index] == "}") --members;
                    if (members) base.blockMembers.push_back(statement[index]);
                }
                if (index < statement.size() && statement[index] == ";") {
                    base.name = base.type;
                    result.varyings.push_back(base);
                }
            }
            while (index < statement.size() && Word(statement[index].front())) {
                Varying value = base;
                value.name = statement[index++];
                while (index < statement.size() && statement[index] == "[") {
                    std::string extent;
                    unsigned depth = 1;
                    while (++index < statement.size()) {
                        if (statement[index] == "]" && --depth == 0) { ++index; break; }
                        if (statement[index] == "[") ++depth;
                        extent += statement[index];
                    }
                    value.dimensions.push_back(std::move(extent));
                }
                if (!value.dimensions.empty())
                    value.arraySize = value.dimensions.size() == 1 ? Integer(value.dimensions.front()) : std::nullopt;
                result.varyings.push_back(std::move(value));
                // Additional names in one declaration can consume multiple locations.
                base.location.reset();
                if (index == statement.size() || statement[index++] != ",") break;
            }
        }
        statement.clear();
        collecting = false;
    }
    return result;
}

} // namespace gfx::gles_live::shader_interface
