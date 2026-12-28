#pragma once
// Pure request parsing and validation for live shader diagnostics. Header-only so the agent and the
// device-free host tests compile the same code. Only explicit custom rules carry shader source.
#include <algorithm>
#include <bitset>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>
#include "gles_texture_payload.hpp"

namespace gfx::gles_live::rules {

// Every view the protocol accepts. A view is listed as available only after it has been checked on a
// device (design decision 6); the agent reports the available subset in its status.
inline constexpr const char* kViews[] = {"solid", "tint", "uv", "uv_density", "program_id"};
inline const char* const* ViewNames() { return kViews; }
inline size_t ViewCount() { return sizeof(kViews) / sizeof(kViews[0]); }
inline const char* const* AvailableViews() { return kViews; }
inline size_t AvailableViewCount() { return ViewCount(); }

// Vary both hue and lightness so color grading has more than hue alone to preserve.
// The first three RGB outputs are kept for existing rule files.
inline constexpr uint32_t kProgramIdPalette[] = {
    0x338ced, 0xe76624, 0x00a888, 0xffdf20, 0xde3b91, 0x884ee8, 0x64e624, 0xe31a35,
    0x1460b0, 0xf5e9c5, 0x23d9f2, 0xa8f0ac, 0x60176b, 0x6d351a, 0xb68b0e, 0xfa20dd,
    0x1849ff, 0x365453, 0x175b22, 0x8d191f, 0x442b23, 0x54672d, 0x899fff, 0x00ed71,
    0x5700cf, 0x006166, 0x970052, 0x49abb0, 0xff9bd7, 0xa693ca, 0xff6e54, 0xa8a8a8,
};
inline constexpr size_t kProgramIdColors = sizeof(kProgramIdPalette) / sizeof(kProgramIdPalette[0]);
inline constexpr size_t kMaxRules = kProgramIdColors;
inline constexpr size_t kMaxShaderBytes = 128 * 1024;
inline constexpr size_t kMaxRequestBytes = 1024 * 1024;
inline constexpr uint32_t kDefaultColor = 0xff00ff;
inline constexpr double kDefaultStrength = 0.6;

inline bool ColorView(const std::string& view) { return view == "solid" || view == "tint"; }

inline bool ParseColor(const std::string& text, uint32_t& rgb) {
    if (text.size() != 7 || text.front() != '#') return false;
    rgb = 0;
    for (size_t i = 1; i < text.size(); ++i) {
        const auto c = std::tolower(static_cast<unsigned char>(text[i]));
        if (c >= '0' && c <= '9') rgb = (rgb << 4) | uint32_t(c - '0');
        else if (c >= 'a' && c <= 'f') rgb = (rgb << 4) | uint32_t(c - 'a' + 10);
        else return false;
    }
    return true;
}

inline std::string FormatColor(uint32_t rgb) {
    constexpr char digits[] = "0123456789abcdef";
    std::string text = "#000000";
    for (size_t i = 1; i < text.size(); ++i) text[i] = digits[(rgb >> ((6 - i) * 4)) & 15];
    return text;
}

inline bool ValidShaderSource(const std::string& source) {
    if (source.empty() || source.size() > kMaxShaderBytes) return false;
    for (unsigned char c : source)
        if (c < 0x20 && c != '\r' && c != '\n' && c != '\t') return false;
    return true;
}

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
    std::optional<uint32_t> drawFbo;
    // UV gradient repeats or checker cells per UV unit.
    double scale = 8.0;
    bool scaleGiven = false;
    bool autoScale = false;
    bool inheritInputs = false;
    size_t colorSlot = 0; // one-based index in kProgramIdPalette
    uint32_t color = kDefaultColor;
    double strength = kDefaultStrength;
    std::shared_ptr<const std::string> vertexSource, fragmentSource;
    // Selects every program bound while the rule is enabled.
    bool all = false;
    // Parsed `identity`: the program (and, when given, the EGL context) and the source digest.
    bool hasIdentity = false;
    uint64_t identityContext = 0, identityProgram = 0;
    std::string identityDigest;
};

inline constexpr size_t kMaxTextureOverrides = 8;
inline constexpr size_t kMaxTextureOverrideBytes = 128 * 1024 * 1024;

struct TextureUpload {
    Rule target;
    std::string sampler, digest;
    unsigned object = 0;
    texture_payload::Layout layout;

    auto Key() const { return std::tie(target.identityContext, target.identityProgram, target.identityDigest, sampler, object); }
};

inline std::string TextureUploadFile(const std::string& requestId, size_t index) {
    return "diag-texture-" + requestId + "-" + std::to_string(index) + ".bin";
}

inline bool TextureDigest(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// A temporary Program ID assignment: one exact identity and one existing palette slot. It never
// becomes a persistent rule and never changes the rule generation.
struct PaletteAssignment {
    std::string identity;
    uint64_t identityContext = 0, identityProgram = 0;
    std::string identityDigest;
    size_t colorSlot = 0; // one-based index in kProgramIdPalette
    // Optional render-side scope: only draws whose currently bound draw framebuffer equals this
    // name are colored. Framebuffer names are context-local, so the agent verifies the binding
    // against the assignment's own identity context on every draw instead of trusting the request.
    // Absent: every draw of the identity is colored, which is the behavior an agent without
    // scoped palettes implements.
    std::optional<uint32_t> drawFbo;

    // Identity, slot and scope together; a renewal that repeats an existing assignment compares
    // equal, and a changed scope is a different assignment rather than a renewal.
    auto Key() const { return std::tie(identityContext, identityProgram, identityDigest, colorSlot, drawFbo); }
};

// The agent's own lease ceiling. A host asking for more is clamped, never refused.
inline constexpr uint64_t kMaxProgramIdLeaseMs = 300000;
inline constexpr uint64_t kDefaultProgramIdLeaseMs = 30000;
// `lease_id` is a local ownership token: the agent keeps it in memory and never publishes it.
inline constexpr size_t kMaxLeaseIdBytes = 96;

// A bounded flash alternates the normal view with one solid orange highlight. Two phases per cycle
// and 500 ms per phase cap the rate at one cycle per second, well inside the two-cycle limit.
inline constexpr uint32_t kFlashColor = 0xff8000;
inline constexpr uint64_t kFlashPhaseMs = 500;
inline constexpr uint64_t kFlashCyclesPerSecond = 2;
// Bounded arming and pulse windows, on the agent's own monotonic clock.
inline constexpr uint64_t kHighlightArmingMs = 5000;
inline constexpr uint64_t kHighlightPulseMs = 3000;

inline bool SafeLeaseId(const std::string& value) {
    if (value.empty() || value.size() > kMaxLeaseIdBytes) return false;
    for (unsigned char c : value)
        if (!std::isalnum(c) && c != '-' && c != '_') return false;
    return true;
}

struct Request {
    bool valid = false;
    std::string error;        // explicit rejection reason
    std::string errorCode;    // stable machine code
    std::string requestId;
    std::string action;
    Rule programTarget;
    std::string textureSampler;
    std::optional<unsigned> textureMip;
    bool textureFullSize = false;
    unsigned textureLayer = 0, textureFace = 0;
    std::vector<TextureUpload> textures;
    std::string textureOverrideId;
    bool inventoryDrawn = false, inventoryUnlisted = false;
    unsigned inventoryFrames = 0, inventoryLimit = 0;
    std::string inventoryCursor;
    std::vector<Rule> rules;
    std::optional<uint64_t> expectedGeneration;
    std::string ruleEdit;
    bool clear = false;       // apply with an empty or fully disabled rule set
    // program-id-overlay: the whole temporary assignment set, replaced or renewed as one unit.
    std::vector<PaletteAssignment> assignments;
    std::string leaseId;
    uint64_t leaseMs = 0;
    // Optional guard against a delayed heartbeat recreating a lapsed overlay: when present, the
    // request only succeeds while an overlay with exactly this epoch is still active.
    std::optional<uint64_t> expectedLeaseEpoch;
    // program-id-flash: a bounded alternating pulse for one exact identity.
    bool flash = false;
};

// --- Minimal JSON reading, matching the agent's own field reader ---------------------------------------------

inline std::string Trim(const std::string& value) {
    const char* ws = " \t\r\n";
    const auto first = value.find_first_not_of(ws);
    const auto last = value.find_last_not_of(ws);
    return first == std::string::npos ? "" : value.substr(first, last - first + 1);
}

// Find a top-level property without confusing nested rule objects or quoted GLSL with properties.
inline size_t ValueAt(const std::string& text, const std::string& key) {
    unsigned depth = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{' || text[i] == '[') ++depth;
        else if (text[i] == '}' || text[i] == ']') {
            if (!depth) return std::string::npos;
            --depth;
        } else if (text[i] == '"') {
            const auto start = i++;
            for (; i < text.size() && text[i] != '"'; ++i)
                if (text[i] == '\\') ++i;
            if (i >= text.size()) return std::string::npos;
            const auto separator = text.find_first_not_of(" \t\r\n", i + 1);
            if (depth == 1 && separator != std::string::npos && text[separator] == ':' &&
                i - start == key.size() + 1 && text.compare(start + 1, key.size(), key) == 0)
                return text.find_first_not_of(" \t\r\n", separator + 1);
        }
    }
    return std::string::npos;
}

// Reads the raw token of `key` at the top level of an object: a string (unescaped), or a number/bool/null
// token. Returns false when the key is absent.
inline bool Field(const std::string& text, const std::string& key, std::string& out, bool* quoted = nullptr) {
    auto value = ValueAt(text, key);
    if (value == std::string::npos) return false;
    if (quoted) *quoted = text[value] == '"';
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

// The raw text of the array or object value of `key` (balanced, strings respected).
inline bool Container(const std::string& text, const std::string& key, std::string& out) {
    const auto at = ValueAt(text, key);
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

// Shader source fields are reserved to the explicit custom rule.
inline bool CarriesShaderSource(const std::string& object, bool custom = false) {
    static const char* const keys[] = {"source", "glsl", "shader", "shader_source", "fragment_source", "vertex_source", "fragment", "vertex", "code", "text"};
    for (const char* key : keys) {
        if (custom && (std::string(key) == "vertex_source" || std::string(key) == "fragment_source")) continue;
        if (ValueAt(object, key) != std::string::npos) return true;
    }
    return false;
}

inline bool KnownView(const std::string& view) {
    if (view == "custom") return true;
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
    bool quotedVersion = false;
    if (!Field(text, "protocol_version", version, &quotedVersion) || quotedVersion || version != std::to_string(protocolVersion)) {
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
    if (ValueAt(text, "expected_generation") != std::string::npos) {
        std::string digits;
        uint64_t generation = 0;
        bool quoted = false;
        if ((request.action != "apply" && request.action != "clear") ||
            !Field(text, "expected_generation", digits, &quoted) || quoted || digits.empty()) {
            request.errorCode = "invalid_request";
            request.error = "expected_generation requires an unsigned integer on apply or clear";
            return request;
        }
        const auto end = digits.data() + digits.size();
        const auto parsed = std::from_chars(digits.data(), end, generation);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            request.errorCode = "invalid_request";
            request.error = "Invalid expected_generation";
            return request;
        }
        request.expectedGeneration = generation;
    }
    if (ValueAt(text, "rule_edit") != std::string::npos) {
        bool quoted = false;
        if (request.action != "apply" || !request.expectedGeneration || !Field(text, "rule_edit", request.ruleEdit, &quoted) ||
            !quoted || (request.ruleEdit != "prepend" && request.ruleEdit != "revert")) {
            request.errorCode = "invalid_request";
            request.error = "rule_edit requires apply with an expected generation and prepend or revert";
            return request;
        }
    }
    if (request.action == "clear") { request.clear = true; request.valid = true; return request; }
    if (request.action == "texture-list" || request.action == "texture-clear") {
        if (ValueAt(text, "texture_override_id") != std::string::npos) {
            bool quoted = false;
            if (request.action != "texture-clear" || !Field(text, "texture_override_id", request.textureOverrideId, &quoted) ||
                !quoted || !TextureDigest(request.textureOverrideId)) {
                request.errorCode = "invalid_request";
                request.error = "Invalid texture override ID";
                return request;
            }
        }
        request.valid = true;
        return request;
    }
    if (request.action == "texture-apply") {
        std::string array;
        std::vector<std::string> items;
        request.errorCode = "invalid_request";
        if (!Container(text, "textures", array) || array.front() != '[' || !Elements(array, items) || items.empty() ||
            items.size() > kMaxTextureOverrides) {
            request.error = "Texture apply needs between one and eight entries";
            return request;
        }
        size_t total = 0;
        for (const auto& item : items) {
            TextureUpload upload;
            const auto number = [&](const char* key, unsigned& value) {
                std::string digits;
                bool quoted = false;
                if (!Field(item, key, digits, &quoted) || quoted || digits.empty()) return false;
                const auto end = digits.data() + digits.size();
                const auto parsed = std::from_chars(digits.data(), end, value);
                return parsed.ec == std::errc{} && parsed.ptr == end;
            };
            bool quoted = false;
            auto& target = upload.target;
            if (!Field(item, "identity", target.identity, &quoted) || !quoted ||
                !ParseIdentity(target.identity, target.identityContext, target.identityProgram, target.identityDigest) ||
                !target.identityContext || target.identityDigest == "0000000000000000" ||
                !Field(item, "texture_sampler", upload.sampler, &quoted) || !quoted ||
                upload.sampler.empty() || !SafeText(upload.sampler, 1023) ||
                !number("texture_object", upload.object) || !upload.object ||
                !number("texture_width", upload.layout.width) || !number("texture_height", upload.layout.height) ||
                !number("texture_astc", upload.layout.astc) || !upload.layout.Bytes() ||
                !Field(item, "texture_sha256", upload.digest, &quoted) || !quoted || !TextureDigest(upload.digest)) {
                request.error = "Invalid texture replacement selector or payload";
                return request;
            }
            if (std::any_of(request.textures.begin(), request.textures.end(),
                            [&](const auto& previous) { return previous.Key() == upload.Key(); })) {
                request.error = "Duplicate texture override key in batch";
                return request;
            }
            total += upload.layout.Bytes();
            if (total > kMaxTextureOverrideBytes) {
                request.error = "Texture batch exceeds the payload budget";
                return request;
            }
            request.textures.push_back(std::move(upload));
        }
        request.errorCode.clear();
        request.valid = true;
        return request;
    }
    if (request.action == "program-id-overlay") {
        // A temporary, leased palette. An absent or empty assignment set releases the overlay.
        request.errorCode = "program_id_invalid";
        bool quoted = false;
        if (CarriesShaderSource(text) || !Field(text, "lease_id", request.leaseId, &quoted) || !quoted ||
            !SafeLeaseId(request.leaseId)) {
            request.error = "program-id-overlay requires a lease_id of letters, digits, '-' or '_' and carries no shader source";
            return request;
        }
        if (ValueAt(text, "lease_ms") != std::string::npos) {
            std::string digits;
            uint64_t lease = 0;
            if (!Field(text, "lease_ms", digits, &quoted) || quoted || digits.empty()) {
                request.error = "lease_ms must be an unsigned integer";
                return request;
            }
            const auto end = digits.data() + digits.size();
            const auto parsed = std::from_chars(digits.data(), end, lease);
            if (parsed.ec != std::errc{} || parsed.ptr != end) {
                request.error = "lease_ms must be an unsigned integer";
                return request;
            }
            request.leaseMs = std::min(lease, kMaxProgramIdLeaseMs); // clamped, never refused
        } else request.leaseMs = kDefaultProgramIdLeaseMs;
        if (ValueAt(text, "expected_lease_epoch") != std::string::npos) {
            std::string digits;
            uint64_t epoch = 0;
            if (!Field(text, "expected_lease_epoch", digits, &quoted) || quoted || digits.empty()) {
                request.error = "expected_lease_epoch must be an unsigned integer";
                return request;
            }
            const auto end = digits.data() + digits.size();
            const auto parsed = std::from_chars(digits.data(), end, epoch);
            if (parsed.ec != std::errc{} || parsed.ptr != end) {
                request.error = "expected_lease_epoch must be an unsigned integer";
                return request;
            }
            request.expectedLeaseEpoch = epoch;
        }
        std::string array;
        if (ValueAt(text, "assignments") == std::string::npos) { request.valid = true; return request; }
        std::vector<std::string> items;
        if (!Container(text, "assignments", array) || array.front() != '[' || !Elements(array, items)) {
            request.error = "assignments must be a well-formed array of objects";
            return request;
        }
        if (items.size() > kProgramIdColors) {
            request.error = "a temporary palette is limited to " + std::to_string(kProgramIdColors) + " assignments";
            return request;
        }
        for (const auto& item : items) {
            PaletteAssignment assignment;
            std::string slot;
            bool slotQuoted = false;
            const auto hasSlot = Field(item, "color_slot", slot, &slotQuoted);
            const auto parsedSlot = !slotQuoted && !slot.empty() && slot.size() <= 2 &&
                slot.find_first_not_of("0123456789") == std::string::npos ? size_t(std::strtoul(slot.c_str(), nullptr, 10)) : 0;
            if (!Field(item, "identity", assignment.identity, &quoted) || !quoted ||
                !ParseIdentity(assignment.identity, assignment.identityContext, assignment.identityProgram,
                               assignment.identityDigest) ||
                !assignment.identityContext || assignment.identityDigest == "0000000000000000" ||
                !hasSlot || parsedSlot == 0 || parsedSlot > kProgramIdColors) {
                request.error = "each assignment needs a full context:program:digest identity and color_slot in [1, " +
                    std::to_string(kProgramIdColors) + "]";
                return request;
            }
            assignment.colorSlot = parsedSlot;
            // An optional render-side scope. It is verified against the bound draw framebuffer on
            // every draw, so an unverified or stale name can never color a pass it does not match.
            if (ValueAt(item, "draw_fbo") != std::string::npos) {
                std::string digits;
                uint32_t framebuffer = 0;
                bool fboQuoted = false;
                if (!Field(item, "draw_fbo", digits, &fboQuoted) || fboQuoted || digits.empty()) {
                    request.error = "Invalid assignment draw_fbo";
                    return request;
                }
                const auto end = digits.data() + digits.size();
                const auto parsed = std::from_chars(digits.data(), end, framebuffer);
                if (parsed.ec != std::errc{} || parsed.ptr != end) {
                    request.error = "Invalid assignment draw_fbo";
                    return request;
                }
                assignment.drawFbo = framebuffer;
            }
            if (std::any_of(request.assignments.begin(), request.assignments.end(), [&](const auto& previous) {
                return previous.colorSlot == assignment.colorSlot ||
                       (previous.identityContext == assignment.identityContext &&
                        previous.identityProgram == assignment.identityProgram &&
                        previous.identityDigest == assignment.identityDigest);
            })) {
                request.error = "each assignment needs a unique identity and a unique color_slot";
                return request;
            }
            request.assignments.push_back(std::move(assignment));
        }
        request.errorCode.clear();
        request.valid = true;
        return request;
    }
    if (request.action == "program-id-flash") {
        // One bounded alternating pulse for an exact identity. The existing `highlight` action keeps
        // its continuous behavior; this action never carries shader source either.
        auto& target = request.programTarget;
        bool quotedIdentity = false;
        if (!Field(text, "identity", target.identity, &quotedIdentity) || !quotedIdentity || CarriesShaderSource(text) ||
            !ParseIdentity(target.identity, target.identityContext, target.identityProgram, target.identityDigest) ||
            !target.identityContext || target.identityDigest == "0000000000000000") {
            request.errorCode = "invalid_request";
            request.error = "program-id-flash requires a full identity with a resolved fragment digest";
            return request;
        }
        target.enabled = true;
        target.hasIdentity = true;
        request.flash = true;
        if (ValueAt(text, "draw_fbo") != std::string::npos) {
            std::string digits;
            uint32_t framebuffer = 0;
            bool quoted = false;
            if (!Field(text, "draw_fbo", digits, &quoted) || quoted || digits.empty()) {
                request.errorCode = "invalid_request";
                request.error = "Invalid flash framebuffer";
                return request;
            }
            const auto end = digits.data() + digits.size();
            const auto parsed = std::from_chars(digits.data(), end, framebuffer);
            if (parsed.ec != std::errc{} || parsed.ptr != end) {
                request.errorCode = "invalid_request";
                request.error = "Invalid flash framebuffer";
                return request;
            }
            target.drawFbo = framebuffer;
        }
        if (ValueAt(text, "lease_id") != std::string::npos) {
            bool quoted = false;
            if (!Field(text, "lease_id", request.leaseId, &quoted) || !quoted || !SafeLeaseId(request.leaseId)) {
                request.errorCode = "invalid_request";
                request.error = "Invalid flash lease_id";
                return request;
            }
        }
        request.valid = true;
        return request;
    }
    if (request.action == "list") {
        const auto flag = [&](const char* key, bool& target) {
            if (ValueAt(text, key) == std::string::npos) return true;
            std::string value;
            bool quoted = false;
            target = Field(text, key, value, &quoted) && !quoted && value == "true";
            return target;
        };
        const auto number = [&](const char* key, unsigned& target, unsigned limit) {
            if (ValueAt(text, key) == std::string::npos) return true;
            std::string value;
            bool quoted = false;
            if (!Field(text, key, value, &quoted) || quoted || value.empty()) return false;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, target);
            return parsed.ec == std::errc{} && parsed.ptr == end && target && target <= limit;
        };
        bool quoted = false;
        const bool cursor = ValueAt(text, "inventory_cursor") != std::string::npos;
        if (!flag("inventory_drawn", request.inventoryDrawn) || !flag("inventory_unlisted", request.inventoryUnlisted) ||
            !number("inventory_frames", request.inventoryFrames, 1000000) ||
            !number("inventory_limit", request.inventoryLimit, 512) ||
            (cursor && (!Field(text, "inventory_cursor", request.inventoryCursor, &quoted) || !quoted ||
                        request.inventoryCursor.empty() || request.inventoryCursor.size() > 96 || request.inventoryDrawn ||
                        request.inventoryUnlisted || request.inventoryFrames || request.inventoryLimit))) {
            request.errorCode = "invalid_request";
            request.error = "Invalid inventory filters, page size or cursor";
            return request;
        }
    }
    if (request.action == "density" || request.action == "inspect" || request.action == "highlight") {
        auto& target = request.programTarget;
        bool quotedIdentity = false;
        if (!Field(text, "identity", target.identity, &quotedIdentity) || !quotedIdentity || CarriesShaderSource(text) ||
            !ParseIdentity(target.identity, target.identityContext, target.identityProgram, target.identityDigest) ||
            !target.identityContext || target.identityDigest == "0000000000000000") {
            request.errorCode = "invalid_request";
            request.error = "live-" + request.action + " requires a full identity with a resolved fragment digest";
            return request;
        }
        if (request.action == "highlight") {
            target.enabled = true;
            target.hasIdentity = true;
            if (ValueAt(text, "draw_fbo") != std::string::npos) {
                std::string digits;
                uint32_t framebuffer = 0;
                bool quoted = false;
                if (!Field(text, "draw_fbo", digits, &quoted) || quoted || digits.empty()) {
                    request.errorCode = "invalid_request";
                    request.error = "Invalid highlight framebuffer";
                    return request;
                }
                const auto end = digits.data() + digits.size();
                const auto parsed = std::from_chars(digits.data(), end, framebuffer);
                if (parsed.ec != std::errc{} || parsed.ptr != end) {
                    request.errorCode = "invalid_request";
                    request.error = "Invalid highlight framebuffer";
                    return request;
                }
                target.drawFbo = framebuffer;
            }
        }
        if (request.action == "inspect") {
            bool quoted = false;
            const bool hasTexture = Field(text, "texture_sampler", request.textureSampler, &quoted);
            const auto index = [&](const char* key, unsigned& value, unsigned max) {
                if (ValueAt(text, key) == std::string::npos) return true;
                std::string digits;
                if (!hasTexture || !Field(text, key, digits, &quoted) || quoted || digits.empty()) return false;
                const auto end = digits.data() + digits.size();
                const auto parsed = std::from_chars(digits.data(), end, value);
                return parsed.ec == std::errc{} && parsed.ptr == end && value <= max;
            };
            unsigned mip = 0;
            if ((ValueAt(text, "texture_sampler") != std::string::npos &&
                 (!hasTexture || !quoted || request.textureSampler.empty() || request.textureSampler.size() > 1023)) ||
                !index("texture_mip", mip, 31) ||
                !index("texture_layer", request.textureLayer, 65535) ||
                !index("texture_face", request.textureFace, 5)) {
                request.errorCode = "invalid_request";
                request.error = "Invalid texture sampler or subresource address";
                return request;
            }
            if (ValueAt(text, "texture_mip") != std::string::npos) request.textureMip = mip;
            if (ValueAt(text, "texture_full_size") != std::string::npos) {
                std::string fullSize;
                if (!hasTexture || !Field(text, "texture_full_size", fullSize, &quoted) || quoted || fullSize != "true") {
                    request.errorCode = "invalid_request";
                    request.error = "texture_full_size requires a texture sampler";
                    return request;
                }
                request.textureFullSize = true;
            }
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
        request.error = "shader source belongs inside an explicit custom rule";
        return request;
    }
    std::vector<std::string> elements;
    if (!Elements(array, elements)) {
        request.errorCode = "invalid_rules";
        request.error = "rules must be a well-formed array of objects";
        return request;
    }
    if (elements.size() > kMaxRules) {
        request.errorCode = "invalid_rules";
        request.error = "a rule set is limited to " + std::to_string(kMaxRules) + " rules";
        return request;
    }
    bool anyEnabled = false;
    std::bitset<kProgramIdColors> usedSlots;
    for (const auto& element : elements) {
        Rule rule;
        std::string enabled, scale;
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
        const bool custom = rule.view == "custom";
        if (CarriesShaderSource(element, custom)) {
            request.errorCode = "shader_source_not_supported";
            request.error = "shader source requires an explicit custom rule";
            return request;
        }
        Field(element, "match", rule.match);
        Field(element, "identity", rule.identity);
        Field(element, "varying", rule.varying);
        if (ValueAt(element, "draw_fbo") != std::string::npos) {
            std::string value;
            bool quoted = false;
            uint32_t framebuffer = 0;
            const bool present = Field(element, "draw_fbo", value, &quoted);
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, framebuffer);
            if (!present || quoted || parsed.ec != std::errc{} || parsed.ptr != end) {
                request.errorCode = "invalid_rules";
                request.error = "draw_fbo must be an unsigned 32-bit framebuffer name";
                return request;
            }
            rule.drawFbo = framebuffer;
        }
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
        std::string autoScale, inheritInputs;
        bool flagQuoted = false;
        if (Field(element, "auto_scale", autoScale, &flagQuoted)) {
            if (flagQuoted || autoScale != "true" || rule.view != "uv_density" || rule.scaleGiven) {
                request.errorCode = "invalid_rules";
                request.error = "auto_scale requires uv_density without a fixed scale";
                return request;
            }
            rule.autoScale = true;
        }
        if (Field(element, "inherit_inputs", inheritInputs, &flagQuoted)) {
            if (flagQuoted || (inheritInputs != "true" && inheritInputs != "false") || !custom) {
                request.errorCode = "invalid_rules";
                request.error = "inherit_inputs must be a boolean and requires a custom fragment stage";
                return request;
            }
            rule.inheritInputs = inheritInputs == "true";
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
        std::string color, strength, slot;
        bool quoted = false;
        if (Field(element, "color", color, &quoted) && (!ColorView(rule.view) || !quoted || !ParseColor(color, rule.color))) {
            request.errorCode = "invalid_rules";
            request.error = "color must be #RRGGBB and is only used by solid or tint";
            return request;
        }
        if (Field(element, "strength", strength, &quoted)) {
            char* end = nullptr;
            const auto value = std::strtod(strength.c_str(), &end);
            if (rule.view != "tint" || quoted || end == strength.c_str() || *end != 0 || !(value >= 0.0 && value <= 1.0)) {
                request.errorCode = "invalid_rules";
                request.error = "strength must be a number in [0, 1] and is only used by tint";
                return request;
            }
            rule.strength = value;
        }
        const bool hasSlot = Field(element, "color_slot", slot, &quoted);
        if (rule.view == "program_id") {
            size_t parsedSlot = !quoted && slot.size() <= 2 && !slot.empty() && slot.find_first_not_of("0123456789") == std::string::npos
                ? size_t(std::strtoul(slot.c_str(), nullptr, 10)) : 0;
            if (!rule.hasIdentity || !rule.identityContext || rule.all || !rule.match.empty() || !rule.varying.empty() ||
                rule.scaleGiven || !hasSlot || parsedSlot == 0 || parsedSlot > kProgramIdColors) {
                request.errorCode = "invalid_rules";
                request.error = "program_id requires one full context:program:digest identity and color_slot in [1, " + std::to_string(kProgramIdColors) + "]";
                return request;
            }
            rule.colorSlot = parsedSlot;
            if (rule.enabled && usedSlots.test(parsedSlot - 1)) {
                request.errorCode = "invalid_rules";
                request.error = "each enabled program_id rule needs a unique color_slot";
                return request;
            }
            if (rule.enabled) usedSlots.set(parsedSlot - 1);
        } else if (hasSlot) {
            request.errorCode = "invalid_rules";
            request.error = "color_slot is only used by program_id";
            return request;
        }
        if (custom) {
            std::string vertex, fragment;
            bool vertexQuoted = false, fragmentQuoted = false;
            const bool hasVertex = Field(element, "vertex_source", vertex, &vertexQuoted);
            const bool hasFragment = Field(element, "fragment_source", fragment, &fragmentQuoted);
            if (!inheritInputs.empty() && !hasFragment) {
                request.errorCode = "invalid_rules";
                request.error = "inherit_inputs requires a custom fragment stage";
                return request;
            }
            if (!rule.identityContext || rule.identityDigest == "0000000000000000" || rule.all || !rule.match.empty() ||
                !rule.varying.empty() || rule.scaleGiven || hasVertex == hasFragment ||
                (hasVertex && (!vertexQuoted || !ValidShaderSource(vertex))) ||
                (hasFragment && (!fragmentQuoted || !ValidShaderSource(fragment)))) {
                request.errorCode = "invalid_rules";
                request.error = "custom requires a full program identity and one vertex or fragment source of at most 128 KiB";
                return request;
            }
            if (hasVertex) rule.vertexSource = std::make_shared<const std::string>(std::move(vertex));
            else rule.fragmentSource = std::make_shared<const std::string>(std::move(fragment));
        }
        anyEnabled = anyEnabled || rule.enabled;
        request.rules.push_back(rule);
    }
    if ((request.ruleEdit == "prepend" && (request.rules.size() != 1 || !request.rules.front().enabled ||
             !request.rules.front().hasIdentity || !request.rules.front().identityContext ||
             request.rules.front().identityDigest == "0000000000000000" || request.rules.front().all || !request.rules.front().match.empty())) ||
        (request.ruleEdit == "revert" && !request.rules.empty())) {
        request.errorCode = "invalid_rules";
        request.error = "prepend requires one enabled exact-identity rule and revert requires no rules";
        return request;
    }
    request.clear = !anyEnabled;
    request.valid = true;
    return request;
}

} // namespace gfx::gles_live::rules
