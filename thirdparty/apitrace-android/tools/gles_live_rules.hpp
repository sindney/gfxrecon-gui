#pragma once
// Pure request parsing and validation for live shader diagnostics. Header-only so the agent and the
// device-free host tests compile the same code. No shader text is ever accepted from the host.
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

namespace gfx::gles_live::rules {

// Every view the protocol accepts. A view is listed as available only after it has been checked on a
// device (design decision 6); the agent reports the available subset in its status.
inline constexpr const char* kViews[] = {"solid", "tint", "uv", "uv_density", "program_id"};
inline const char* const* ViewNames() { return kViews; }
inline size_t ViewCount() { return sizeof(kViews) / sizeof(kViews[0]); }
inline const char* const* AvailableViews() { return kViews; }
inline size_t AvailableViewCount() { return ViewCount(); }

// Fixed RGB diagnostic values, before any blending/tonemapping in the running app.
inline constexpr uint32_t kProgramIdPalette[] = {0x338ced, 0xe76624, 0x00a888};
inline constexpr size_t kProgramIdColors = sizeof(kProgramIdPalette) / sizeof(kProgramIdPalette[0]);

struct Rule {
    bool enabled = false;
    std::string view = "solid";
    // Selects programs whose fragment source contains this text. Empty: not a text match.
    std::string match;
    // Selects one program by identity: "<context>:<program>:<digest>" or "<program>:<digest>".
    // Empty: not an identity match. When both are set, both must hold.
    std::string identity;
    // UV views only: the fragment input carrying UVs. Empty: the first vec2/vec3/vec4 "in" input.
    std::string varying;
    // Tiling factor (uv) or gain (uv_density). Each view has its own default.
    double scale = 8.0;
    bool scaleGiven = false;
    size_t colorSlot = 0; // one-based index in kProgramIdPalette
    // Selects every program bound while the rule is enabled.
    bool all = false;
    // Parsed `identity`: the program (and, when given, the EGL context) and the source digest.
    bool hasIdentity = false;
    uint64_t identityContext = 0, identityProgram = 0;
    std::string identityDigest;
};

struct Request {
    bool valid = false;
    std::string error;        // explicit rejection reason
    std::string errorCode;    // stable machine code
    std::string requestId;
    std::string action;
    Rule densityTarget;
    std::vector<Rule> rules;
    bool clear = false;       // apply with an empty or fully disabled rule set
};

// --- Minimal JSON reading, matching the agent's own field reader ---------------------------------------------

inline std::string Trim(const std::string& value) {
    const char* ws = " \t\r\n";
    const auto first = value.find_first_not_of(ws);
    const auto last = value.find_last_not_of(ws);
    return first == std::string::npos ? "" : value.substr(first, last - first + 1);
}

// Reads the raw token of `key` at the top level of an object: a string (unescaped), or a number/bool/null
// token. Returns false when the key is absent.
inline bool Field(const std::string& text, const std::string& key, std::string& out) {
    const auto quoted = '"' + key + '"';
    auto at = text.find(quoted);
    while (at != std::string::npos) {
        // Skip a key that appears inside a string value: a match must be preceded by '{' or ','.
        auto before = at;
        while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t' || text[before - 1] == '\n' || text[before - 1] == '\r')) --before;
        if (before > 0 && (text[before - 1] == '{' || text[before - 1] == ',')) {
            const auto colon = text.find(':', at + quoted.size());
            if (colon == std::string::npos) return false;
            auto value = colon + 1;
            while (value < text.size() && (text[value] == ' ' || text[value] == '\t' || text[value] == '\n' || text[value] == '\r')) ++value;
            if (value >= text.size()) return false;
            if (text[value] == '"') {
                std::string result; ++value;
                for (; value < text.size(); ++value) {
                    if (text[value] == '"') { out = result; return true; }
                    if (text[value] == '\\' && value + 1 < text.size()) {
                        const char next = text[++value];
                        if (next == 'n') result += '\n'; else if (next == 't') result += '\t';
                        else if (next == 'r') result += '\r'; else if (next == 'b') result += '\b';
                        else if (next == 'f') result += '\f';
                        else if (next == 'u' && value + 4 < text.size()) {
                            // Only code points below 0x80 are needed here; anything else becomes '?'.
                            const auto code = std::strtoul(text.substr(value + 1, 4).c_str(), nullptr, 16);
                            result += code < 0x80 ? char(code) : '?';
                            value += 4;
                        } else result += next;
                        continue;
                    }
                    result += text[value];
                }
                return false; // unterminated string
            }
            const auto end = text.find_first_of(",}\n\r ", value);
            out = Trim(text.substr(value, end == std::string::npos ? std::string::npos : end - value));
            return true;
        }
        at = text.find(quoted, at + quoted.size());
    }
    return false;
}

// The raw text of the array or object value of `key` (balanced, strings respected).
inline bool Container(const std::string& text, const std::string& key, std::string& out) {
    std::string token;
    if (!Field(text, key, token)) return false;
    const auto colon = [&] {
        const auto quoted = '"' + key + '"';
        auto at = text.find(quoted);
        while (at != std::string::npos) {
            auto before = at;
            while (before > 0 && (text[before - 1] == ' ' || text[before - 1] == '\t' || text[before - 1] == '\n' || text[before - 1] == '\r')) --before;
            if (before > 0 && (text[before - 1] == '{' || text[before - 1] == ',')) return text.find(':', at + quoted.size());
            at = text.find(quoted, at + quoted.size());
        }
        return std::string::npos;
    }();
    if (colon == std::string::npos) return false;
    auto at = colon + 1;
    while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r')) ++at;
    if (at >= text.size() || (text[at] != '[' && text[at] != '{')) return false;
    const char open = text[at], close = open == '[' ? ']' : '}';
    int depth = 0; bool inString = false;
    for (size_t i = at; i < text.size(); ++i) {
        const char c = text[i];
        if (inString) {
            if (c == '\\') ++i;
            else if (c == '"') inString = false;
            continue;
        }
        if (c == '"') inString = true;
        else if (c == open) ++depth;
        else if (c == close && --depth == 0) { out = text.substr(at, i - at + 1); return true; }
    }
    return false;
}

// Splits the interior of a JSON array into object tokens, without splitting nested values or strings.
inline bool Elements(const std::string& array, std::vector<std::string>& result) {
    if (array.size() < 2 || array.front() != '[' || array.back() != ']') return false;
    const auto end = array.size() - 1;
    const char* ws = " \t\r\n";
    auto at = array.find_first_not_of(ws, 1);
    if (at == end) return true;
    while (at < end) {
        if (array[at] != '{') return false;
        const auto start = at++;
        std::string closing = "}";
        bool inString = false;
        for (; at < end && !closing.empty(); ++at) {
            const char c = array[at];
            if (inString) {
                if (c == '\\') ++at;
                else if (c == '"') inString = false;
            } else if (c == '"') inString = true;
            else if (c == '{' || c == '[') closing += c == '{' ? '}' : ']';
            else if (c == '}' || c == ']') {
                if (c != closing.back()) return false;
                closing.pop_back();
            }
        }
        if (!closing.empty()) return false;
        result.push_back(array.substr(start, at - start));
        at = array.find_first_not_of(ws, at);
        if (at == end) return true;
        if (at == std::string::npos || array[at] != ',') return false;
        at = array.find_first_not_of(ws, at + 1);
    }
    return false;
}

// Keys that would carry shader text. The first version supports built-in views only.
inline bool CarriesShaderSource(const std::string& object) {
    static const char* const keys[] = {"source", "glsl", "shader", "shader_source", "fragment_source", "vertex_source", "fragment", "vertex", "code", "text"};
    for (const char* key : keys) {
        std::string value;
        if (Field(object, key, value) && !value.empty() && value != "false" && value != "null") return true;
    }
    return false;
}

inline bool KnownView(const std::string& view) {
    const auto names = ViewNames();
    for (size_t i = 0; i < ViewCount(); ++i)
        if (view == names[i]) return true;
    return false;
}

inline bool SafeText(const std::string& value, size_t limit) {
    if (value.size() > limit) return false;
    for (unsigned char c : value)
        if (c < 0x20 && c != '\t' && c != '\n') return false;
    return true;
}

inline bool ParseIdentity(const std::string& value, uint64_t& context, uint64_t& program, std::string& digest) {
    // "<context>:<program>:<digest>" or "<program>:<digest>"; digest is the 16 hex digits of the
    // fragment source digest.
    const auto first = value.find(':');
    if (first == std::string::npos) return false;
    const auto second = value.find(':', first + 1);
    std::string contextText = "0", programText, digestText;
    if (second == std::string::npos) {
        programText = value.substr(0, first);
        digestText = value.substr(first + 1);
    } else {
        contextText = value.substr(0, first);
        programText = value.substr(first + 1, second - first - 1);
        digestText = value.substr(second + 1);
    }
    // Match the inventory's wire format: hexadecimal context/digest, decimal GL program name.
    if (contextText.empty() || contextText.size() > 16 || programText.empty() ||
        programText.size() > 10 || digestText.size() != 16) return false;
    for (const auto* part : {&contextText, &digestText})
        for (unsigned char c : *part)
            if (!std::isxdigit(c)) return false;
    for (unsigned char c : programText)
        if (c < '0' || c > '9') return false;
    const auto programId = std::strtoull(programText.c_str(), nullptr, 10);
    if (programId == 0 || programId > (std::numeric_limits<uint32_t>::max)()) return false;
    context = std::strtoull(contextText.c_str(), nullptr, 16);
    program = programId;
    digest = digestText;
    for (char& c : digest) c = char(std::tolower((unsigned char)c));
    return true;
}

inline Request Parse(const std::string& text, const std::string& controlSchema, int protocolVersion) {
    Request request;
    std::string schema, version, protocol;
    if (!Field(text, "schema", schema) || schema != controlSchema) {
        request.errorCode = "unsupported_schema";
        request.error = "unsupported schema '" + schema + "'; this agent implements " + controlSchema;
        return request;
    }
    if (!Field(text, "protocol_version", version) || std::atoi(version.c_str()) != protocolVersion) {
        request.errorCode = "unsupported_protocol_version";
        request.error = "unsupported protocol_version '" + version + "'; this agent implements " + std::to_string(protocolVersion);
        return request;
    }
    Field(text, "request_id", request.requestId);
    Field(text, "action", request.action);
    if (request.requestId.empty() || request.requestId.size() > 64) {
        request.errorCode = "invalid_request";
        request.error = "request_id is missing or too long";
        return request;
    }
    for (unsigned char c : request.requestId)
        if (!std::isalnum(c) && c != '-' && c != '_') {
            request.errorCode = "invalid_request";
            request.error = "request_id has an unsupported character";
            return request;
        }
    if (request.action == "clear") { request.clear = true; request.valid = true; return request; }
    if (request.action == "density") {
        auto& target = request.densityTarget;
        if (!Field(text, "identity", target.identity) || CarriesShaderSource(text) ||
            !ParseIdentity(target.identity, target.identityContext, target.identityProgram, target.identityDigest) ||
            !target.identityContext || target.identityDigest == "0000000000000000") {
            request.errorCode = "invalid_request";
            request.error = "live-density requires a full identity with a resolved fragment digest";
            return request;
        }
        request.valid = true;
        return request;
    }
    if (request.action != "apply" && request.action != "list" && request.action != "status") {
        request.errorCode = "invalid_request";
        request.error = "unknown action '" + request.action + "'";
        return request;
    }
    if (request.action != "apply") { request.valid = true; return request; }

    std::string array;
    if (!Container(text, "rules", array) || array.front() != '[') {
        request.errorCode = "invalid_rules";
        request.error = "apply requires a rules array";
        return request;
    }
    if (CarriesShaderSource(text)) {
        request.errorCode = "shader_source_not_supported";
        request.error = "this version supports built-in views only; shader source text is not accepted";
        return request;
    }
    std::vector<std::string> elements;
    if (!Elements(array, elements)) {
        request.errorCode = "invalid_rules";
        request.error = "rules must be a well-formed array of objects";
        return request;
    }
    if (elements.size() > 16) {
        request.errorCode = "invalid_rules";
        request.error = "a rule set is limited to 16 rules";
        return request;
    }
    bool anyEnabled = false;
    unsigned usedSlots = 0;
    for (const auto& element : elements) {
        Rule rule;
        std::string enabled, scale;
        if (CarriesShaderSource(element)) {
            request.errorCode = "shader_source_not_supported";
            request.error = "this version supports built-in views only; shader source text is not accepted";
            return request;
        }
        Field(element, "enabled", enabled);
        rule.enabled = enabled == "true" || enabled == "1";
        std::string all;
        Field(element, "all", all);
        rule.all = all == "true" || all == "1";
        if (!Field(element, "view", rule.view) || rule.view.empty()) {
            request.errorCode = "invalid_rules";
            request.error = "a rule is missing its view";
            return request;
        }
        if (!KnownView(rule.view)) {
            request.errorCode = "unknown_view";
            request.error = "unknown view '" + rule.view + "'";
            return request;
        }
        Field(element, "match", rule.match);
        Field(element, "identity", rule.identity);
        Field(element, "varying", rule.varying);
        if (Field(element, "scale", scale) && !scale.empty()) {
            char* end = nullptr;
            const auto value = std::strtod(scale.c_str(), &end);
            if (!end || *end != 0 || !(value > 0.0 && value <= 4096.0)) {
                request.errorCode = "invalid_rules";
                request.error = "rule scale must be a number in (0, 4096]";
                return request;
            }
            rule.scale = value;
            rule.scaleGiven = true;
        }
        if (rule.enabled && !rule.all && rule.match.empty() && rule.identity.empty()) {
            request.errorCode = "invalid_rules";
            request.error = "an enabled rule must select by match text, by program identity, or every program with \"all\"";
            return request;
        }
        if (!SafeText(rule.match, 256) || !SafeText(rule.varying, 64) || rule.identity.size() > 96) {
            request.errorCode = "invalid_rules";
            request.error = "a rule selector is too long or has control characters";
            return request;
        }
        if (!rule.varying.empty())
            for (unsigned char c : rule.varying)
                if (!std::isalnum(c) && c != '_') {
                    request.errorCode = "invalid_rules";
                    request.error = "rule varying must be a GLSL identifier";
                    return request;
                }
        if (!rule.identity.empty()) {
            if (!ParseIdentity(rule.identity, rule.identityContext, rule.identityProgram, rule.identityDigest)) {
                request.errorCode = "invalid_rules";
                request.error = "rule identity must be '<context>:<program>:<digest>' or '<program>:<digest>'";
                return request;
            }
            rule.hasIdentity = true;
        }
        std::string slot;
        const bool hasSlot = Field(element, "color_slot", slot);
        if (rule.view == "program_id") {
            if (!rule.hasIdentity || !rule.identityContext || rule.all || !rule.match.empty() || !rule.varying.empty() ||
                rule.scaleGiven || !hasSlot || slot.size() != 1 || slot[0] < '1' || size_t(slot[0] - '0') > kProgramIdColors) {
                request.errorCode = "invalid_rules";
                request.error = "program_id requires one full context:program:digest identity and color_slot 1, 2, or 3";
                return request;
            }
            rule.colorSlot = size_t(slot[0] - '0');
            const unsigned bit = 1u << rule.colorSlot;
            if (rule.enabled && (usedSlots & bit)) {
                request.errorCode = "invalid_rules";
                request.error = "each enabled program_id rule needs a unique color_slot";
                return request;
            }
            if (rule.enabled) usedSlots |= bit;
        } else if (hasSlot) {
            request.errorCode = "invalid_rules";
            request.error = "color_slot is only used by program_id";
            return request;
        }
        anyEnabled = anyEnabled || rule.enabled;
        request.rules.push_back(rule);
    }
    request.clear = !anyEnabled;
    request.valid = true;
    return request;
}

} // namespace gfx::gles_live::rules
