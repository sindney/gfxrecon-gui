// Live shader diagnostics for the Android GLES agent. See gles_live_diagnostics.hpp for the contract.
//
// Interception works at the private driver pointers (`_gl*`) the Android dispatch shims bind. The
// application's modules are hooked to the apitrace wrappers, and those wrappers call through these
// pointers, so swapping a pointer here sees every call of that entry point from the application,
// however it resolved the symbol. The agent's own calls use the saved real pointers.
//
// Locking. g_mutex is only ever held for a short, GL-free section, by the render threads and by the
// agent's own thread alike, so neither ever waits on the other. An entry is immutable once it is
// published except for its atomics: a rule change publishes a new entry, and a thread that still
// holds the old one keeps a consistent view (and keeps the old replacement program alive, because
// the driver defers deleting a program that is current). Builds run on the calling thread under a
// try-locked g_buildMutex; when it is held the original program is bound for that call.
#include "gles_live_diagnostics.hpp"
#include "gles_live_rules.hpp"
#include "gles_agent.hpp"
#include "glproc.hpp"

#include <android/log.h>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace gfx::gles_live {
namespace {

constexpr GLint kDrop = INT32_MIN;
enum State { kUnknown = 0, kNoMatch = 1, kReplaced = 2, kFailed = 3, kSkipped = 4 };
constexpr const char* kStatusFile = "diag-status.json";
constexpr const char* kControlFile = "diag-control.json";
constexpr const char* kDensityFile = "diag-density.bin";
constexpr uint64_t kMaxInventorySourceReads = 4096;
constexpr uint64_t kMaxRuleSourceReads = 4096;
constexpr auto kInventorySampleTime = std::chrono::milliseconds(1500);

struct Entry {
    std::shared_ptr<std::atomic<uint64_t>> binds = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> draws = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<std::atomic<uint64_t>> sample = std::make_shared<std::atomic<uint64_t>>(0);
    uintptr_t context = 0;
    GLuint program = 0;
    uint64_t generation = 0;            // rule generation this entry was decided for
    std::atomic<int> state{kUnknown};
    std::atomic<GLuint> replacement{0}; // 0: the original program is bound
    std::atomic<bool> seeded{false};
    int rule = -1;
    std::string view;                   // view of the built replacement
    std::string failure;                // driver message, for a failed build
    size_t sourceBytes = 0;
    uint64_t sourceDigest = 0;
    std::atomic<bool> sourceRead{false}, sourceFailed{false};
    std::string preview;
    std::atomic<uint64_t> lastBind{0};  // bind sequence number, for eviction
    std::vector<GLint> locations;       // original location -> replacement location (-1: drop)
    bool directUniformWrites = false;  // glProgramUniform* is core in GLES 3.1+
};

using Key = std::pair<uintptr_t, GLuint>;

// A fresh entry carrying the inventory facts of `from` (its counters are shared, so the counts
// survive a rebuild). The atomics make Entry non-copyable, hence the explicit function.
std::shared_ptr<Entry> CloneFor(const Entry& from) {
    auto entry = std::make_shared<Entry>();
    entry->binds = from.binds;
    entry->draws = from.draws;
    entry->sample = from.sample;
    entry->context = from.context;
    entry->program = from.program;
    entry->generation = from.generation;
    entry->state.store(from.state.load());
    entry->replacement.store(0);
    entry->seeded.store(false);
    entry->rule = from.rule;
    entry->view = from.view;
    entry->failure = from.failure;
    entry->sourceBytes = from.sourceBytes;
    entry->sourceDigest = from.sourceDigest;
    entry->sourceRead.store(from.sourceRead.load());
    entry->sourceFailed.store(from.sourceFailed.load());
    entry->preview = from.preview;
    entry->lastBind.store(from.lastBind.load());
    return entry;
}

std::mutex g_mutex;       // rules, entry map, pending deletes. Never held across a GL call.
std::mutex g_buildMutex;  // one replacement build at a time; only ever try-locked.
std::map<Key, std::shared_ptr<Entry>> g_entries;
std::vector<rules::Rule> g_rules;
std::vector<std::pair<uintptr_t, GLuint>> g_pendingDeletes;
std::string g_directory;
std::string g_handledRequest;
std::string g_lastFailure;
struct PendingStatus { std::string id, action; std::chrono::steady_clock::time_point due; };
PendingStatus g_pendingStatus;
struct DensitySample {
    std::string id;
    rules::Rule target;
    std::chrono::steady_clock::time_point deadline;
    std::atomic<bool> started{false}, done{false};
    std::array<GLint, 4> viewport{};
    std::vector<float> positions;
    std::string error;
    bool indexed = false;
};
std::shared_ptr<DensitySample> g_density;
std::atomic<bool> g_densityArmed{false};
bool g_installed = false;
bool g_drawsIntercepted = false;
unsigned g_uniformHooks = 0; // uniform entry points whose wrapper is installed
std::atomic<uint64_t> g_generation{1};
std::atomic<bool> g_active{false};   // a rule set with at least one enabled rule
std::atomic<uint64_t> g_sequence{0};

std::atomic<uint64_t> g_programsSeen{0}, g_bindsOriginal{0}, g_bindsReplacement{0}, g_drawsReplacement{0},
    g_builds{0}, g_deleted{0}, g_failures{0}, g_errorsDrained{0}, g_uniformsTranslated{0},
    g_uniformsSeeded{0}, g_uniformsDropped{0}, g_uniformsUnmapped{0}, g_lockSkips{0}, g_sourceReads{0},
    g_buildsThisGeneration{0}, g_boundHit{0}, g_droppedEntries{0}, g_ruleSourceReads{0};
std::atomic<size_t> g_live{0};
// A list request samples on the render path; the control thread never owns a GL context.
std::atomic<uint32_t> g_sampleEpoch{0};
uint32_t g_nextSampleEpoch = 0; // control thread only
auto g_sampleBucket = std::chrono::steady_clock::time_point{}; // guarded by g_buildMutex
unsigned g_samplesThisPoll = 0; // guarded by g_buildMutex
std::atomic<uint64_t> g_inventorySourceReads{0};
thread_local std::shared_ptr<Entry> t_entry;
thread_local GLuint t_boundReplacement = 0;

void CountSample(Entry& entry, uint32_t epoch) {
    auto previous = entry.sample->load(std::memory_order_relaxed);
    for (;;) {
        const auto recorded = uint32_t(previous >> 32);
        if (recorded > epoch) return; // an old render callback racing a newer list request
        const uint32_t count = recorded == epoch ? uint32_t(previous) : 0;
        if (count == UINT32_MAX) return;
        const auto next = (uint64_t(epoch) << 32) | (uint64_t(count) + 1);
        if (entry.sample->compare_exchange_weak(previous, next, std::memory_order_relaxed)) return;
    }
}

// `Real` is the driver pointer's own name (e.g. _glUniformMatrix2x3fv); `Var` names it without
// the leading underscore.
#define LIVE_REAL(Var, Real) static decltype(Real) real_##Var = nullptr
LIVE_REAL(UseProgram, _glUseProgram); LIVE_REAL(GetProgramiv, _glGetProgramiv);
LIVE_REAL(GetAttachedShaders, _glGetAttachedShaders); LIVE_REAL(GetShaderiv, _glGetShaderiv);
LIVE_REAL(GetShaderSource, _glGetShaderSource); LIVE_REAL(GetShaderInfoLog, _glGetShaderInfoLog);
LIVE_REAL(CreateProgram, _glCreateProgram); LIVE_REAL(CreateShader, _glCreateShader);
LIVE_REAL(ShaderSource, _glShaderSource); LIVE_REAL(CompileShader, _glCompileShader);
LIVE_REAL(AttachShader, _glAttachShader); LIVE_REAL(DetachShader, _glDetachShader);
LIVE_REAL(DeleteShader, _glDeleteShader); LIVE_REAL(DeleteProgram, _glDeleteProgram);
LIVE_REAL(BindAttribLocation, _glBindAttribLocation); LIVE_REAL(GetActiveAttrib, _glGetActiveAttrib);
LIVE_REAL(GetAttribLocation, _glGetAttribLocation); LIVE_REAL(LinkProgram, _glLinkProgram);
LIVE_REAL(GetProgramInfoLog, _glGetProgramInfoLog); LIVE_REAL(GetActiveUniform, _glGetActiveUniform);
LIVE_REAL(GetUniformLocation, _glGetUniformLocation); LIVE_REAL(GetUniformfv, _glGetUniformfv);
LIVE_REAL(GetUniformiv, _glGetUniformiv); LIVE_REAL(GetUniformuiv, _glGetUniformuiv);
LIVE_REAL(GetError, _glGetError); LIVE_REAL(IsProgram, _glIsProgram);
LIVE_REAL(GetCurrentContext, _eglGetCurrentContext);
LIVE_REAL(GetActiveUniformBlockiv, _glGetActiveUniformBlockiv);
LIVE_REAL(GetActiveUniformBlockName, _glGetActiveUniformBlockName);
LIVE_REAL(GetUniformBlockIndex, _glGetUniformBlockIndex);
LIVE_REAL(UniformBlockBinding, _glUniformBlockBinding);
LIVE_REAL(DrawArrays, _glDrawArrays); LIVE_REAL(DrawElements, _glDrawElements);
LIVE_REAL(DrawRangeElements, _glDrawRangeElements); LIVE_REAL(DrawArraysInstanced, _glDrawArraysInstanced);
LIVE_REAL(DrawElementsInstanced, _glDrawElementsInstanced);
#undef LIVE_REAL

bool Ready() {
    return real_UseProgram && real_GetProgramiv && real_GetAttachedShaders && real_GetShaderiv && real_GetShaderSource &&
           real_GetShaderInfoLog && real_CreateProgram && real_CreateShader && real_ShaderSource && real_CompileShader &&
           real_AttachShader && real_DetachShader && real_DeleteShader && real_DeleteProgram && real_BindAttribLocation &&
           real_GetActiveAttrib && real_GetAttribLocation && real_LinkProgram && real_GetProgramInfoLog &&
           real_GetActiveUniform && real_GetUniformLocation && real_GetUniformfv && real_GetUniformiv &&
           real_GetUniformuiv && real_GetError && real_GetCurrentContext && real_IsProgram &&
           real_GetActiveUniformBlockiv && real_GetActiveUniformBlockName && real_GetUniformBlockIndex &&
           real_UniformBlockBinding;
}

uint64_t Digest(const std::string& text) {
    uint64_t hash = 1469598103934665603ull; // FNV-1a; identity is per session only
    for (unsigned char c : text) { hash ^= c; hash *= 1099511628211ull; }
    return hash;
}
std::string Hex16(uint64_t value) {
    char text[17];
    snprintf(text, sizeof text, "%016llx", (unsigned long long)value);
    return text;
}
bool WordChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }
bool ContainsIdentifier(const std::string& source, const std::string& name) {
    for (size_t at = source.find(name); at != std::string::npos; at = source.find(name, at + name.size())) {
        const auto end = at + name.size();
        if ((!at || !WordChar(source[at - 1])) && (end == source.size() || !WordChar(source[end]))) return true;
    }
    return false;
}
bool Identifier(const std::string& value) {
    if (value.empty() || value.size() > 64 || std::isdigit((unsigned char)value[0])) return false;
    for (unsigned char c : value)
        if (!std::isalnum(c) && c != '_') return false;
    return true;
}

// The offset of the definition `void main(...)`, or npos.
size_t FindMain(const std::string& text) {
    size_t at = text.find("void main");
    while (at != std::string::npos) {
        size_t next = at + 9;
        while (next < text.size() && (text[next] == ' ' || text[next] == '\t' || text[next] == '\n' || text[next] == '\r')) ++next;
        if (next < text.size() && text[next] == '(') return at;
        at = text.find("void main", at + 1);
    }
    return std::string::npos;
}

// Diagnostic builds (GLES_LIVE_DIAG) log the stage of the replacement path so a crash names it.
#ifdef GLES_LIVE_DIAG
#define LIVE_STAGE(name) __android_log_print(ANDROID_LOG_INFO, "GLES_LIVE", "stage %s", name)
#define LIVE_LOG(...) __android_log_print(ANDROID_LOG_INFO, "GLES_LIVE", __VA_ARGS__)
#else
#define LIVE_STAGE(name) ((void)0)
#define LIVE_LOG(...) ((void)0)
#endif

void DrainErrors() {
    if (!real_GetError) return;
    for (int i = 0; i < 16 && real_GetError() != GL_NO_ERROR; ++i) ++g_errorsDrained;
}
std::string InfoLog(GLuint object, bool shader) {
    GLint length = 0;
    if (shader) real_GetShaderiv(object, GL_INFO_LOG_LENGTH, &length);
    else real_GetProgramiv(object, GL_INFO_LOG_LENGTH, &length);
    if (length <= 1 || length > 65536) return "(no driver message)";
    std::string log(length, '\0');
    GLsizei written = 0;
    if (shader) real_GetShaderInfoLog(object, length, &written, &log[0]);
    else real_GetProgramInfoLog(object, length, &written, &log[0]);
    log.resize(written > 0 ? written : 0);
    for (char& c : log) if (c == '\n' || c == '\r') c = ' ';
    return log.substr(0, 400);
}
void Fail(Entry& entry, GLuint program, const std::string& message) {
    entry.failure = message;
    ++g_failures;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        g_lastFailure = "program " + std::to_string(program) + " (" + Hex16(uint64_t(entry.context)) + "): " + message;
    }
    gles_agent::Note("live diagnostics: " + message);
}

std::string ReadShaderSource(GLuint shader, bool& ok) {
    ok = false;
    GLint length = 0;
    real_GetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &length);
    if (length <= 1 || size_t(length) > kMaxSourceBytes) return {};
    std::string source(length, '\0');
    GLsizei written = 0;
    real_GetShaderSource(shader, length, &written, &source[0]);
    if (written <= 0) return {};
    source.resize(written);
    ok = true;
    return source;
}

// --- Source analysis and view generation ------------------------------------------------------------------

struct Declaration { std::string type, name; };

// Declarations of one storage qualifier ("in" or "out") of the given scalar/vector types, in source order.
std::vector<Declaration> Declarations(const std::string& source, const char* qualifier) {
    std::vector<Declaration> result;
    const std::string needle = std::string(qualifier) + " ";
    size_t at = 0;
    while ((at = source.find(needle, at)) != std::string::npos) {
        const bool left = at == 0 || !WordChar(source[at - 1]);
        const size_t lineEnd = source.find('\n', at);
        if (left && lineEnd != std::string::npos) {
            // "<qualifiers> <type> <name>;", with an optional layout(...) prefix.
            std::istringstream words(source.substr(at + needle.size(), lineEnd - at - needle.size()));
            std::string word, type, name;
            while (words >> word) {
                if (word == "layout" || word.rfind("layout(", 0) == 0) continue;
                if (word == "highp" || word == "mediump" || word == "lowp" || word == "flat" || word == "smooth" ||
                    word == "centroid" || word == "invariant" || word == "precise") continue;
                if (type.empty()) type = word;
                else { name = word; break; }
            }
            if (!name.empty() && name.back() == ';') name.pop_back();
            if ((type == "float" || type == "vec2" || type == "vec3" || type == "vec4") && Identifier(name))
                result.push_back({type, name});
        }
        at += needle.size();
    }
    return result;
}
int TypeSize(const std::string& type) { return type == "float" ? 1 : type == "vec2" ? 2 : type == "vec3" ? 3 : 4; }

bool UvVarying(const std::string& source, const std::string& requested, std::string& name, std::string& type, std::string& error) {
    auto inputs = Declarations(source, "in");
    if (inputs.empty()) inputs = Declarations(source, "varying");
    if (!requested.empty()) {
        for (const auto& input : inputs)
            if (input.name == requested) {
                if (TypeSize(input.type) < 2) { error = "input " + requested + " is not a vector"; return false; }
                name = input.name; type = input.type;
                return true;
            }
        error = "the fragment shader has no input named " + requested;
        return false;
    }
    // Default: the first vector input whose name mentions a UV/texcoord semantic, else the first vector input.
    const Declaration* first = nullptr;
    for (const auto& input : inputs) {
        if (TypeSize(input.type) < 2) continue;
        if (!first) first = &input;
        std::string lower = input.name;
        for (char& c : lower) c = char(std::tolower((unsigned char)c));
        if (lower.find("uv") != std::string::npos || lower.find("texcoord") != std::string::npos) {
            name = input.name; type = input.type;
            return true;
        }
    }
    if (first) { name = first->name; type = first->type; return true; }
    error = "the fragment shader has no vector input to read UVs from";
    return false;
}

std::string Number(double value) {
    char text[64];
    snprintf(text, sizeof text, "%.6f", value);
    return text;
}

// Writes a vec3 RGB expression to a colour output of any supported shape. An output that carries
// alpha keeps the original value so blending and alpha test behave as the application set them.
std::string Assign(const Declaration& output, const std::string& rgb) {
    if (output.type == "float") return output.name + " = (" + rgb + ").x;\n";
    if (output.type == "vec2") return output.name + " = (" + rgb + ").xy;\n";
    if (output.type == "vec3") return output.name + " = " + rgb + ";\n";
    return output.name + " = vec4(" + rgb + ", " + output.name + ".a);\n";
}

struct ViewCode {
    bool ok = false;
    std::string error;          // why the view cannot be generated for this shader
    std::string source;         // the modified shader text
};

// Wraps the original fragment shader: main is renamed and called from a new main that writes the view.
ViewCode FragmentView(const std::string& source, const rules::Rule& rule) {
    ViewCode code;
    const size_t main = FindMain(source);
    if (main == std::string::npos) { code.error = "the fragment shader has no main function"; return code; }
    if (source.find("gfx_live_orig_main") != std::string::npos) { code.error = "the fragment shader uses the wrapper's reserved name"; return code; }
    auto outputs = Declarations(source, "out");
    if (outputs.empty() && ContainsIdentifier(source, "gl_FragColor")) outputs.push_back({"vec4", "gl_FragColor"});
    if (outputs.empty()) { code.error = "the fragment shader declares no float/vec2/vec3/vec4 colour output"; return code; }
    // A shader with several colour outputs gets the view on the first; the others keep the original value.
    const Declaration& out = outputs.front();
    std::string body;
    if (rule.view == "program_id") {
        if (out.type != "vec4" && out.type != "vec3") { code.error = "program_id requires an RGB or RGBA output"; return code; }
        const auto rgb = rules::kProgramIdPalette[rule.colorSlot - 1];
        body = Assign(out, "vec3(" + Number((rgb >> 16) / 255.0) + ", " + Number(((rgb >> 8) & 255) / 255.0) +
                      ", " + Number((rgb & 255) / 255.0) + ")");
    } else if (rule.view == "solid") {
        body = Assign(out, "vec3(1.0, 0.0, 1.0)");
    } else if (rule.view == "tint") {
        if (out.type == "float") body = out.name + " = mix(" + out.name + ", 1.0, 0.6);\n";
        else if (out.type == "vec2") body = out.name + " = mix(" + out.name + ", vec2(1.0, 0.0), 0.6);\n";
        else body = out.name + ".rgb = mix(" + out.name + ".rgb, vec3(1.0, 0.0, 1.0), 0.6);\n";
    } else if (rule.view == "uv" || rule.view == "uv_density") {
        std::string name, type, error;
        if (!UvVarying(source, rule.varying, name, type, error)) { code.error = error; return code; }
        const std::string xy = type == "vec2" ? name : name + ".xy";
        if (rule.view == "uv") {
            const double scale = rule.scaleGiven ? rule.scale : 8.0;
            body = Assign(out, "vec3(fract(" + xy + " * " + Number(scale) + "), 0.0)");
        } else {
            // UV area covered by one screen pixel; red is fast UV change, not primitive density.
            const double gain = rule.scaleGiven ? rule.scale : 400.0;
            const std::string measure = "sqrt(abs(dFdx(" + xy + ").x * dFdy(" + xy + ").y - dFdx(" + xy + ").y * dFdy(" + xy + ").x))";
            const std::string d = "clamp(" + measure + " * " + Number(gain) + ", 0.0, 1.0)";
            body = Assign(out, "vec3(" + d + ", 1.0 - " + d + ", 0.0)");
        }
    } else {
        code.error = "view " + rule.view + " is not a fragment-stage view";
        return code;
    }
    code.source = source;
    code.source.replace(main, 9, "void gfx_live_orig_main");
    code.source += "\nvoid main()\n{\n\tgfx_live_orig_main();\n\t" + body + "}\n";
    code.ok = true;
    return code;
}

// --- Uniforms -----------------------------------------------------------------------------------------------

// GL uniform type values (the enum names differ between header sets).
bool SamplerType(GLenum type) {
    switch (type) {
    case 0x8B5E: case 0x8B5F: case 0x8B60: case 0x8B62: case 0x8D66: case 0x8DC1: case 0x8DC2: case 0x8DC3:
    case 0x8DC4: case 0x8DC5: case 0x8DC9: case 0x8DCA: case 0x8DCB: case 0x8DCC: case 0x8DCF: case 0x8DD0:
    case 0x8DD1: case 0x8DD2: case 0x8DD3: case 0x8DD4: case 0x8DD7: case 0x8DD8:
        return true;
    default: return false;
    }
}

GLint MapLocation(const Entry& entry, GLint location);

void RestoreWithdrawnProgram(uintptr_t context) {
    if (!t_boundReplacement || t_entry->context != context || t_entry->replacement.load() == t_boundReplacement) return;
    real_UseProgram(t_entry->program);
    t_boundReplacement = 0;
}

static void APIENTRY LiveUniformBlockBinding(GLuint program, GLuint block, GLuint binding) {
    real_UniformBlockBinding(program, block, binding);
    if (!g_active.load()) return;
    const auto context = (uintptr_t)real_GetCurrentContext();
    GLuint replacement = 0;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto found = g_entries.find({context, program});
        if (found != g_entries.end()) replacement = found->second->replacement.load();
    }
    if (!replacement) return;
    char name[256] = {};
    GLsizei length = 0;
    real_GetActiveUniformBlockName(program, block, sizeof name, &length, name);
    if (length <= 0 || length >= GLsizei(sizeof name) - 1) return;
    const GLuint mapped = real_GetUniformBlockIndex(replacement, name);
    if (mapped != GL_INVALID_INDEX) real_UniformBlockBinding(replacement, mapped, binding);
}

template <class Setter, class DirectSetter, class... Values>
void WriteUniform(Setter setter, DirectSetter directSetter, GLint location, Values... values) {
    if (t_boundReplacement && location >= 0) {
        const auto context = (uintptr_t)real_GetCurrentContext();
        RestoreWithdrawnProgram(context);
        if (t_boundReplacement && t_entry->context == context) {
            // The application may cache this value and never send it again after live-clear.
            if (directSetter && t_entry->directUniformWrites) {
                directSetter(t_entry->program, location, values...);
            } else {
                real_UseProgram(t_entry->program);
                setter(location, values...);
                real_UseProgram(t_boundReplacement);
            }
            location = MapLocation(*t_entry, location);
        }
    }
    if (location != kDrop) setter(location, values...);
}

#define LIVE_UNIFORM(Name, Signature, ...) \
    static decltype(_gl##Name) real_gl##Name = nullptr; \
    static void APIENTRY Live##Name Signature { WriteUniform(real_gl##Name, _glProgram##Name, location, __VA_ARGS__); }
#define LIVE_UNIFORMS(T, Suffix) \
    LIVE_UNIFORM(Uniform1##Suffix, (GLint location, T a), a) \
    LIVE_UNIFORM(Uniform2##Suffix, (GLint location, T a, T b), a, b) \
    LIVE_UNIFORM(Uniform3##Suffix, (GLint location, T a, T b, T c), a, b, c) \
    LIVE_UNIFORM(Uniform4##Suffix, (GLint location, T a, T b, T c, T d), a, b, c, d) \
    LIVE_UNIFORM(Uniform1##Suffix##v, (GLint location, GLsizei count, const T* data), count, data) \
    LIVE_UNIFORM(Uniform2##Suffix##v, (GLint location, GLsizei count, const T* data), count, data) \
    LIVE_UNIFORM(Uniform3##Suffix##v, (GLint location, GLsizei count, const T* data), count, data) \
    LIVE_UNIFORM(Uniform4##Suffix##v, (GLint location, GLsizei count, const T* data), count, data)
#define LIVE_MATRIX(Size) \
    LIVE_UNIFORM(UniformMatrix##Size##fv, (GLint location, GLsizei count, GLboolean transpose, const GLfloat* data), count, transpose, data)
LIVE_UNIFORMS(GLfloat, f)
LIVE_UNIFORMS(GLint, i)
LIVE_UNIFORMS(GLuint, ui)
LIVE_MATRIX(2) LIVE_MATRIX(3) LIVE_MATRIX(4)
LIVE_MATRIX(2x3) LIVE_MATRIX(2x4) LIVE_MATRIX(3x2) LIVE_MATRIX(3x4) LIVE_MATRIX(4x2) LIVE_MATRIX(4x3)
#undef LIVE_MATRIX
#undef LIVE_UNIFORMS
#undef LIVE_UNIFORM

struct UniformInfo { std::string name; GLenum type; GLint size; };
std::vector<UniformInfo> ActiveUniforms(GLuint program) {
    std::vector<UniformInfo> result;
    GLint uniforms = 0;
    real_GetProgramiv(program, GL_ACTIVE_UNIFORMS, &uniforms);
    for (GLint i = 0; i < uniforms && i < 4096; ++i) {
        GLint size = 0; GLenum type = 0; GLsizei nameLength = 0; char name[1024] = {};
        real_GetActiveUniform(program, i, sizeof name, &nameLength, &size, &type, name);
        if (nameLength <= 0 || nameLength >= GLsizei(sizeof name) || size <= 0) continue; // truncated or invalid
        result.push_back({std::string(name, size_t(nameLength)), type, size});
    }
    return result;
}
// Element names of an active uniform: "foo" or "foo[0]" -> {foo[0]} for scalars, foo[0..size-1] for arrays.
std::vector<std::string> ElementNames(const UniformInfo& info) {
    std::vector<std::string> names;
    const bool array = info.size > 1 && info.name.size() > 3 && info.name.compare(info.name.size() - 3, 3, "[0]") == 0;
    for (GLint j = 0; j < (array ? info.size : 1); ++j)
        names.push_back(array ? info.name.substr(0, info.name.size() - 3) + "[" + std::to_string(j) + "]" : info.name);
    return names;
}

// Components one uniform type holds, or 0 for a type that is not copied by value.
int TypeComponents(GLenum type) {
    switch (type) {
    case 0x1406: case 0x1404: case 0x8B56: case 0x1405: return 1; // float, int, bool, uint
    case 0x8B50: case 0x8B53: case 0x8B57: case 0x8DC6: return 2;
    case 0x8B51: case 0x8B54: case 0x8B58: case 0x8DC7: return 3;
    case 0x8B52: case 0x8B55: case 0x8B59: case 0x8DC8: return 4;
    case GL_FLOAT_MAT2: return 4;
    case GL_FLOAT_MAT2x3: case GL_FLOAT_MAT3x2: return 6;
    case GL_FLOAT_MAT2x4: case GL_FLOAT_MAT4x2: return 8;
    case GL_FLOAT_MAT3: return 9;
    case GL_FLOAT_MAT3x4: case GL_FLOAT_MAT4x3: return 12;
    case GL_FLOAT_MAT4: return 16;
    default: return 0;
    }
}

// Copies one active uniform, or a run of `count` consecutive elements of it, from the original program
// into the currently bound replacement. The whole run is read in one call into a heap buffer sized for
// the entire declared array: a driver may return every element for any of an array's locations, which
// would overrun a one-element buffer.
bool CopyUniform(GLenum type, GLint arraySize, GLint count, GLuint original, GLint from, GLint to) {
    const int components = SamplerType(type) ? 1 : TypeComponents(type); // a sampler holds a texture unit
    if (!components || count <= 0) return false;
    const size_t declared = size_t(components) * size_t(arraySize > 0 ? arraySize : 1);
    if (declared > 4096) return false; // beyond any sane active uniform
    // Slack past the declared size: a driver may return std140 padding or the whole array for any
    // of an array's locations, and the read must never run past the buffer.
    const size_t capacity = declared + 64;
    const GLsizei n = GLsizei(count);
    // A setter the driver did not provide is skipped rather than called.
    const auto usable = [](const void* setter) { return setter != nullptr; };
    switch (type) {
    case GL_FLOAT_MAT2x3: if (!real_glUniformMatrix2x3fv) return false; break;
    case GL_FLOAT_MAT2x4: if (!real_glUniformMatrix2x4fv) return false; break;
    case GL_FLOAT_MAT3x2: if (!real_glUniformMatrix3x2fv) return false; break;
    case GL_FLOAT_MAT3x4: if (!real_glUniformMatrix3x4fv) return false; break;
    case GL_FLOAT_MAT4x2: if (!real_glUniformMatrix4x2fv) return false; break;
    case GL_FLOAT_MAT4x3: if (!real_glUniformMatrix4x3fv) return false; break;
    default: break;
    }
    std::vector<GLfloat> f(capacity);
    std::vector<GLint> i(capacity);
    std::vector<GLuint> u(capacity);
    if (SamplerType(type)) {
        if (!usable(reinterpret_cast<const void*>(real_glUniform1iv))) return false;
        real_GetUniformiv(original, from, i.data()); real_glUniform1iv(to, n, i.data()); return true;
    }
    switch (type) {
    case 0x1404: case 0x8B56: { real_GetUniformiv(original, from, i.data()); real_glUniform1iv(to, n, i.data()); return true; }
    case 0x8B53: case 0x8B57: { real_GetUniformiv(original, from, i.data()); real_glUniform2iv(to, n, i.data()); return true; }
    case 0x8B54: case 0x8B58: { real_GetUniformiv(original, from, i.data()); real_glUniform3iv(to, n, i.data()); return true; }
    case 0x8B55: case 0x8B59: { real_GetUniformiv(original, from, i.data()); real_glUniform4iv(to, n, i.data()); return true; }
    case 0x1405: { real_GetUniformuiv(original, from, u.data()); real_glUniform1uiv(to, n, u.data()); return true; }
    case 0x8DC6: { real_GetUniformuiv(original, from, u.data()); real_glUniform2uiv(to, n, u.data()); return true; }
    case 0x8DC7: { real_GetUniformuiv(original, from, u.data()); real_glUniform3uiv(to, n, u.data()); return true; }
    case 0x8DC8: { real_GetUniformuiv(original, from, u.data()); real_glUniform4uiv(to, n, u.data()); return true; }
    case 0x1406: { real_GetUniformfv(original, from, f.data()); real_glUniform1fv(to, n, f.data()); return true; }
    case 0x8B50: { real_GetUniformfv(original, from, f.data()); real_glUniform2fv(to, n, f.data()); return true; }
    case 0x8B51: { real_GetUniformfv(original, from, f.data()); real_glUniform3fv(to, n, f.data()); return true; }
    case 0x8B52: { real_GetUniformfv(original, from, f.data()); real_glUniform4fv(to, n, f.data()); return true; }
    case 0x8B5A: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix2fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B5B: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix3fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B5C: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix4fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B65: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix2x3fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B66: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix2x4fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B67: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix3x2fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B68: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix3x4fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B69: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix4x2fv(to, n, GL_FALSE, f.data()); return true; }
    case 0x8B6A: { real_GetUniformfv(original, from, f.data()); real_glUniformMatrix4x3fv(to, n, GL_FALSE, f.data()); return true; }
    default: return false;
    }
}

// Called with the replacement bound and the program's own context current. The replacement's
// locations for one array are consecutive from its base location, so the longest run that maps
// one-to-one is copied in one call.
void SeedUniforms(const Entry& entry, GLuint original) {
    const auto uniforms = ActiveUniforms(original);
    LIVE_LOG("seed program %u uniforms %zu", original, uniforms.size());
    for (const UniformInfo& info : uniforms) {
        const auto names = ElementNames(info);
        LIVE_LOG("seed uniform %s type 0x%x size %d", info.name.c_str(), info.type, info.size);
        for (size_t at = 0; at < names.size();) {
            const GLint from = real_GetUniformLocation(original, names[at].c_str());
            if (from < 0 || size_t(from) >= entry.locations.size()) { ++at; continue; }
            const GLint to = entry.locations[size_t(from)];
            if (to < 0) { ++at; continue; }
            GLint count = 1;
            while (at + size_t(count) < names.size() && from + count >= 0 && size_t(from + count) < entry.locations.size() &&
                   entry.locations[size_t(from + count)] == to + count)
                ++count;
            LIVE_LOG("seed copy %s from %d to %d count %d", names[at].c_str(), from, to, count);
            if (CopyUniform(info.type, info.size, count, original, from, to)) g_uniformsSeeded += uint64_t(count);
            at += size_t(count);
        }
    }
    LIVE_STAGE("seed:copied");
    DrainErrors();
}

// --- Replacement --------------------------------------------------------------------------------------------

bool ShaderStages(GLuint program, GLuint& vertex, GLuint& fragment) {
    GLint attached = 0;
    real_GetProgramiv(program, GL_ATTACHED_SHADERS, &attached);
    if (attached < 1 || attached > 8) return false;
    GLuint shaders[8] = {};
    GLsizei count = 0;
    real_GetAttachedShaders(program, 8, &count, shaders);
    int others = 0;
    for (GLsizei i = 0; i < count && i < 8; ++i) {
        GLint type = 0;
        real_GetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
        if (type == GL_VERTEX_SHADER && !vertex) vertex = shaders[i];
        else if (type == GL_FRAGMENT_SHADER && !fragment) fragment = shaders[i];
        else ++others;
    }
    return vertex && fragment && !others;
}

void StoreSource(Entry& entry, const std::string& source, bool ok) {
    entry.sourceFailed = !ok;
    entry.sourceRead = ok;
    entry.sourceBytes = source.size();
    entry.sourceDigest = ok ? Digest(source) : 0;
    entry.preview = source.substr(0, kMaxSourcePreviewBytes);
}

void CopyAttributeLocations(GLuint original, GLuint clone) {
    GLint attributes = 0;
    real_GetProgramiv(original, GL_ACTIVE_ATTRIBUTES, &attributes);
    for (GLint i = 0; i < attributes && i < 256; ++i) {
        GLint size = 0; GLenum type = 0; GLsizei length = 0; char name[256] = {};
        real_GetActiveAttrib(original, i, sizeof name, &length, &size, &type, name);
        if (length <= 0 || std::strncmp(name, "gl_", 3) == 0) continue;
        const GLint location = real_GetAttribLocation(original, name);
        if (location >= 0) real_BindAttribLocation(clone, location, name);
    }
}

void CopyBlockBindings(GLuint original, GLuint clone) {
    GLint blocks = 0;
    real_GetProgramiv(original, GL_ACTIVE_UNIFORM_BLOCKS, &blocks);
    for (GLint i = 0; i < blocks && i < 64; ++i) {
        GLint binding = 0;
        real_GetActiveUniformBlockiv(original, i, GL_UNIFORM_BLOCK_BINDING, &binding);
        char name[256] = {};
        GLsizei length = 0;
        real_GetActiveUniformBlockName(original, i, sizeof name, &length, name);
        const GLuint index = real_GetUniformBlockIndex(clone, name);
        if (index != GL_INVALID_INDEX) real_UniformBlockBinding(clone, index, GLuint(binding));
    }
}

// Decides `entry` for the current generation. The caller owns the current GL context and
// build lock, and the rebuilt entry is not published yet.
void BuildInto(Entry& entry, GLuint program, uintptr_t context, const std::vector<rules::Rule>& ruleSet) {
    const auto candidate = [=](const rules::Rule& rule) {
        return rule.enabled && (rule.all || !rule.hasIdentity ||
               (rule.identityProgram == program && (!rule.identityContext || rule.identityContext == context)));
    };
    if (!std::any_of(ruleSet.begin(), ruleSet.end(), candidate)) { entry.state.store(kNoMatch); return; }
    if (g_ruleSourceReads.load() >= kMaxRuleSourceReads) { entry.state.store(kSkipped); ++g_boundHit; return; }

    GLuint vertex = 0, fragment = 0;
    ++g_ruleSourceReads;
    if (!ShaderStages(program, vertex, fragment)) { entry.state.store(kSkipped); return; }
    bool sourceOk = false;
    const std::string fragmentSource = ReadShaderSource(fragment, sourceOk);
    ++g_sourceReads;
    StoreSource(entry, fragmentSource, sourceOk);
    if (!sourceOk) { entry.state.store(kSkipped); return; }
    LIVE_STAGE("build:source");

    // First enabled rule that selects the program.
    const rules::Rule* selected = nullptr;
    for (const auto& rule : ruleSet) {
        if (!rule.enabled) continue;
        if (rule.all) { selected = &rule; break; }
        if (!rule.match.empty() && fragmentSource.find(rule.match) == std::string::npos) continue;
        if (rule.hasIdentity) {
            if (rule.identityProgram != program) continue;
            if (rule.identityContext && rule.identityContext != uint64_t(context)) continue;
            if (rule.identityDigest != Hex16(entry.sourceDigest)) continue;
        }
        selected = &rule;
        break;
    }
    if (!selected) { entry.state.store(kNoMatch); return; }
    entry.rule = int(selected - ruleSet.data());
    entry.view = selected->view;
    int major = 0, minor = 0;
    const auto* version = reinterpret_cast<const char*>(_glGetString(GL_VERSION));
    if (version && sscanf(version, "OpenGL ES %d.%d", &major, &minor) == 2)
        entry.directUniformWrites = major > 3 || (major == 3 && minor >= 1);

    if (g_buildsThisGeneration.load() >= kMaxBuildsPerGeneration || g_live.load() >= kMaxLiveReplacements) {
        ++g_boundHit;
        entry.state.store(kSkipped);
        return;
    }

    const ViewCode code = FragmentView(fragmentSource, *selected);
    if (!code.ok) {
        entry.state.store(kFailed);
        Fail(entry, program, "view " + selected->view + " cannot be generated: " + code.error);
        return;
    }

    ++g_buildsThisGeneration;
    LIVE_STAGE("build:generate");
    const GLuint replacement = real_CreateProgram();
    const GLuint modified = real_CreateShader(GL_FRAGMENT_SHADER);
    const char* text = code.source.c_str();
    const GLint textLength = GLint(code.source.size());
    real_ShaderSource(modified, 1, &text, &textLength);
    real_CompileShader(modified);
    GLint status = 0;
    real_GetShaderiv(modified, GL_COMPILE_STATUS, &status);
    if (status != GL_TRUE) {
        entry.state.store(kFailed);
        Fail(entry, program, "fragment compile failed for view " + selected->view + ": " + InfoLog(modified, true));
        real_DeleteShader(modified);
        real_DeleteProgram(replacement);
        DrainErrors();
        return;
    }
    real_AttachShader(replacement, vertex);
    real_AttachShader(replacement, modified);
    CopyAttributeLocations(program, replacement);
    real_LinkProgram(replacement);
    status = 0;
    real_GetProgramiv(replacement, GL_LINK_STATUS, &status);
    if (status != GL_TRUE) {
        entry.state.store(kFailed);
        Fail(entry, program, "link failed for view " + selected->view + ": " + InfoLog(replacement, false));
        real_DetachShader(replacement, modified);
        real_DeleteShader(modified);
        real_DeleteProgram(replacement);
        DrainErrors();
        return;
    }
    real_DetachShader(replacement, modified);
    real_DeleteShader(modified);
    LIVE_STAGE("build:linked");

    // The application sets uniform-block bindings on the original only when its cached value changes.
    if (major >= 3) CopyBlockBindings(program, replacement);

    // Map every original uniform location to the replacement's location for the same name.
    for (const UniformInfo& info : ActiveUniforms(program)) {
        for (const std::string& name : ElementNames(info)) {
            const GLint from = real_GetUniformLocation(program, name.c_str());
            if (from < 0) continue;
            const GLint to = real_GetUniformLocation(replacement, name.c_str());
            if (size_t(from) >= entry.locations.size()) entry.locations.resize(size_t(from) + 1, -1);
            entry.locations[size_t(from)] = to;
        }
    }
    DrainErrors(); // leave no GL error for the application's own checks
    LIVE_STAGE("build:mapped");

    entry.replacement.store(replacement);
    entry.state.store(kReplaced);
    ++g_builds;
    ++g_live;
}

// Sample source on the owning render thread, only when the host asks for an inventory.
// Unknown entries stay eligible when the per-interval budget or build lock is busy.
void ResolveInventorySource(const std::shared_ptr<Entry>& entry) {
    // Live counts are a bounded sample, so give a never-resolved program one attempt
    // per residency rather than re-querying a driver that returns no retained source.
    if (entry->sourceRead || entry->sourceFailed || g_inventorySourceReads >= kMaxInventorySourceReads) return;
    std::unique_lock<std::mutex> build(g_buildMutex, std::try_to_lock);
    if (!build.owns_lock()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - g_sampleBucket >= std::chrono::milliseconds(125)) {
        g_sampleBucket = now;
        g_samplesThisPoll = 0;
    }
    if (g_inventorySourceReads >= kMaxInventorySourceReads || g_samplesThisPoll >= kMaxSourcesPerPoll) return;
    const Key key{entry->context, entry->program};
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto found = g_entries.find(key);
        if (found == g_entries.end() || found->second != entry) return;
    }
    ++g_samplesThisPoll;
    ++g_inventorySourceReads;
    GLuint vertex = 0, fragment = 0;
    bool ok = false;
    std::string source;
    if (ShaderStages(entry->program, vertex, fragment)) {
        source = ReadShaderSource(fragment, ok);
        ++g_sourceReads;
    }
    std::lock_guard<std::mutex> guard(g_mutex);
    StoreSource(*entry, source, ok);
}

// Deletes replacement programs the application no longer has bound. The context must be current.
void Reap(uintptr_t context) {
    std::vector<GLuint> ids;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        if (g_pendingDeletes.empty()) return;
        auto keep = g_pendingDeletes.begin();
        for (auto it = g_pendingDeletes.begin(); it != g_pendingDeletes.end(); ++it) {
            if (it->first == context) ids.push_back(it->second);
            else *keep++ = *it;
        }
        g_pendingDeletes.erase(keep, g_pendingDeletes.end());
    }
    for (const GLuint id : ids) {
        real_DeleteProgram(id);
        ++g_deleted;
        --g_live;
    }
}

// Drops entries whose program the application deleted, and keeps the inventory bounded. Called from a
// render thread with its context current, at most once a second per thread.
void Sweep(uintptr_t context) {
    thread_local std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(1)) return;
    last = now;
    std::vector<std::pair<Key, std::shared_ptr<Entry>>> candidates;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        for (const auto& item : g_entries)
            if (item.first.first == context) candidates.push_back(item);
    }
    size_t checked = 0;
    for (const auto& candidate : candidates) {
        if (checked >= 8) break;
        ++checked;
        if (real_IsProgram(candidate.first.second)) continue;
        GLuint orphan = 0;
        {
            std::lock_guard<std::mutex> guard(g_mutex);
            const auto found = g_entries.find(candidate.first);
            if (found == g_entries.end() || found->second != candidate.second) continue;
            orphan = candidate.second->replacement.exchange(0);
            candidate.second->state.store(kSkipped);
            g_entries.erase(found);
            ++g_droppedEntries;
        }
        if (orphan) { real_DeleteProgram(orphan); ++g_deleted; --g_live; }
    }
    DrainErrors();
    std::lock_guard<std::mutex> guard(g_mutex);
    if (g_entries.size() <= kMaxInventoryEntries) return;
    // Evict the least recently bound entries that hold no replacement.
    std::vector<std::pair<uint64_t, Key>> victims;
    for (const auto& item : g_entries)
        if (!item.second->replacement.load()) victims.push_back({item.second->lastBind, item.first});
    std::sort(victims.begin(), victims.end());
    for (const auto& victim : victims) {
        if (g_entries.size() <= kMaxInventoryEntries) break;
        g_entries.erase(victim.second);
        ++g_droppedEntries;
    }
}

static void APIENTRY LiveUseProgram(GLuint program) {
    t_entry.reset();
    t_boundReplacement = 0;
    if (!program) { real_UseProgram(program); return; }
    const uintptr_t context = (uintptr_t)real_GetCurrentContext();
    if (!context) { real_UseProgram(program); return; }
    Reap(context);
    Sweep(context);

    const Key key{context, program};
    std::shared_ptr<Entry> entry;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        const auto found = g_entries.find(key);
        if (found == g_entries.end()) {
            if (!real_IsProgram(program)) { DrainErrors(); real_UseProgram(program); return; } // stale name; not an inventory entry
            entry = std::make_shared<Entry>();
            entry->context = context;
            entry->program = program;
            g_entries[key] = entry;
            ++g_programsSeen;
        } else {
            entry = found->second;
        }
        entry->lastBind = ++g_sequence;
        ++*entry->binds;
    }

    t_entry = entry;
    if (!g_drawsIntercepted) {
        if (const auto epoch = g_sampleEpoch.load()) {
            CountSample(*entry, epoch);
            ResolveInventorySource(entry);
        }
    }
    if (g_active.load() && entry->generation != g_generation.load()) {
        // Never block another GL thread on a compile: bind the original for this call and retry later.
        std::unique_lock<std::mutex> build(g_buildMutex, std::try_to_lock);
        if (!build.owns_lock()) {
            ++g_lockSkips;
            ++g_bindsOriginal;
            real_UseProgram(program);
            return;
        }
        std::vector<rules::Rule> ruleSet;
        uint64_t generation;
        {
            std::lock_guard<std::mutex> guard(g_mutex);
            ruleSet = g_rules;
            generation = g_generation.load();
            const auto found = g_entries.find(key);
            if (found != g_entries.end()) entry = found->second;
        }
        if (entry->generation != generation) {
            // The previous replacement for this program goes first; the driver keeps it alive for any
            // thread that still has it bound.
            if (const GLuint stale = entry->replacement.exchange(0)) { real_DeleteProgram(stale); ++g_deleted; --g_live; }
            auto rebuilt = CloneFor(*entry);
            rebuilt->generation = generation;
            rebuilt->state.store(kUnknown);
            rebuilt->rule = -1;
            rebuilt->view.clear();
            rebuilt->failure.clear();
            rebuilt->locations.clear();
            BuildInto(*rebuilt, program, context, ruleSet);
            GLuint discard = 0;
            {
                std::lock_guard<std::mutex> guard(g_mutex);
                const auto found = g_entries.find(key);
                if (g_generation.load() != generation || !g_active.load()) {
                    discard = rebuilt->replacement.exchange(0);
                } else if (found != g_entries.end() && found->second->generation == generation) {
                    entry = found->second;
                    discard = rebuilt->replacement.exchange(0);
                } else {
                    g_entries[key] = rebuilt;
                    entry = rebuilt;
                }
            }
            if (discard) { real_DeleteProgram(discard); ++g_deleted; --g_live; }
        }
    }

    t_entry = entry;
    const auto replacement = entry->replacement.load();
    if (g_active.load() && entry->generation == g_generation.load() && replacement) {
        t_boundReplacement = replacement;
        ++g_bindsReplacement;
        LIVE_STAGE("bind:replacement");
        real_UseProgram(replacement);
        if (!entry->seeded.load()) {
            LIVE_STAGE("seed:begin");
            SeedUniforms(*entry, program);
            LIVE_STAGE("seed:end");
            entry->seeded.store(true);
        }
        return;
    }
    ++g_bindsOriginal;
    real_UseProgram(program);
}

GLint MapLocation(const Entry& entry, GLint location) {
    if (size_t(location) >= entry.locations.size()) { ++g_uniformsUnmapped; return kDrop; }
    const GLint mapped = entry.locations[size_t(location)];
    if (mapped < 0) { ++g_uniformsDropped; return kDrop; }
    ++g_uniformsTranslated;
    return mapped;
}

// Draw interception is optional: without it per-program draw counts are reported as unavailable.
void CountDraw() {
    const uintptr_t context = (uintptr_t)real_GetCurrentContext();
    if (!context) return;
    RestoreWithdrawnProgram(context);
    Reap(context);
    const auto& entry = t_entry;
    if (!entry || entry->context != context) return;
    ++*entry->draws;
    if (t_boundReplacement) ++g_drawsReplacement;
    if (const auto epoch = g_sampleEpoch.load()) {
        CountSample(*entry, epoch);
        ResolveInventorySource(entry);
    }
}

struct DensityFeedback {
    GLint original = 0, oldFeedback = 0, oldBuffer = 0;
    GLuint program = 0, feedback = 0, buffer = 0, query = 0;
    GLsync fence = nullptr;
    bool bound = false;

    ~DensityFeedback() {
        if (bound) {
            _glDisable(GL_RASTERIZER_DISCARD);
            real_UseProgram(GLuint(original));
            _glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, GLuint(oldFeedback));
            _glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, GLuint(oldBuffer));
        }
        if (fence) _glDeleteSync(fence);
        if (query) _glDeleteQueries(1, &query);
        if (buffer) _glDeleteBuffers(1, &buffer);
        if (feedback) _glDeleteTransformFeedbacks(1, &feedback);
        if (program) real_DeleteProgram(program);
        DrainErrors();
    }
};

template <class Draw>
std::string CaptureDensity(DensitySample& sample, GLsizei count, bool indexed, const Draw& draw) {
    int major = 0, minor = 0;
    const auto* version = reinterpret_cast<const char*>(_glGetString(GL_VERSION));
    if (!version || sscanf(version, "OpenGL ES %d.%d", &major, &minor) != 2 || major < 3 || (major == 3 && minor < 1))
        return "live-density requires an OpenGL ES 3.1 or newer context";
    const bool es32 = major > 3 || minor >= 2;
    if (indexed && !es32) return "indexed live-density requires OpenGL ES 3.2";
    if (indexed && _glIsEnabled(GL_PRIMITIVE_RESTART_FIXED_INDEX)) return "primitive restart is unsupported by live-density";
    if (_glIsEnabled(GL_RASTERIZER_DISCARD)) return "rasterizer discard is already enabled";
    const auto* extensions = reinterpret_cast<const char*>(_glGetString(GL_EXTENSIONS));
    if (extensions && std::strstr(extensions, "GL_EXT_clip_control")) {
        GLint origin = 0, depth = 0;
        _glGetIntegerv(0x935C, &origin); // GL_CLIP_ORIGIN
        _glGetIntegerv(0x935D, &depth);  // GL_CLIP_DEPTH_MODE
        if (origin != 0x8CA1 || depth != 0x935E) return "live-density requires the canonical GLES clip volume and origin";
    }
    GLboolean feedbackActive = GL_FALSE;
    _glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &feedbackActive);
    if (feedbackActive) return "the application already has active transform feedback";
    for (const GLenum target : {GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, GL_ANY_SAMPLES_PASSED,
                               GL_ANY_SAMPLES_PASSED_CONSERVATIVE, GL_PRIMITIVES_GENERATED}) {
        if (target == GL_PRIMITIVES_GENERATED && !es32) continue;
        GLint query = 0;
        _glGetQueryiv(target, GL_CURRENT_QUERY, &query);
        if (query) return "the application has an active primitive or occlusion query";
    }
    DensityFeedback scratch;
    _glGetIntegerv(GL_CURRENT_PROGRAM, &scratch.original);
    const auto original = GLuint(scratch.original);
    if (original != sample.target.identityProgram) return "the selected program is no longer bound";
    GLuint vertex = 0, fragment = 0;
    if (!ShaderStages(original, vertex, fragment)) return "the selected program needs one attached vertex and fragment shader";
    bool hasSource = false;
    const auto source = ReadShaderSource(fragment, hasSource);
    if (!hasSource || Hex16(Digest(source)) != sample.target.identityDigest) return "fragment source no longer matches the selected identity";
    GLint storage = 0, atomic = 0, separable = 0;
    _glGetProgramInterfaceiv(original, GL_SHADER_STORAGE_BLOCK, GL_ACTIVE_RESOURCES, &storage);
    real_GetProgramiv(original, GL_ACTIVE_ATOMIC_COUNTER_BUFFERS, &atomic);
    real_GetProgramiv(original, GL_PROGRAM_SEPARABLE, &separable);
    if (storage || atomic || separable) return "live-density requires a monolithic program without storage blocks or atomic counters";
    const auto uniforms = ActiveUniforms(original);
    for (const auto& uniform : uniforms) {
        if (!TypeComponents(uniform.type) && !SamplerType(uniform.type)) return "live-density cannot copy an active uniform type";
    }
    _glGetIntegerv(GL_VIEWPORT, sample.viewport.data());
    if (sample.viewport[2] < 1 || sample.viewport[3] < 1) return "the selected draw has an empty viewport";
    if (real_GetError() != GL_NO_ERROR) return "could not read the selected draw state";

    scratch.program = real_CreateProgram();
    if (!scratch.program) return "could not allocate a feedback program";
    real_AttachShader(scratch.program, vertex);
    real_AttachShader(scratch.program, fragment);
    CopyAttributeLocations(original, scratch.program);
    const char* position = "gl_Position";
    _glTransformFeedbackVaryings(scratch.program, 1, &position, GL_INTERLEAVED_ATTRIBS);
    real_LinkProgram(scratch.program);
    GLint linked = 0;
    real_GetProgramiv(scratch.program, GL_LINK_STATUS, &linked);
    if (!linked) return "feedback link failed: " + InfoLog(scratch.program, false);
    CopyBlockBindings(original, scratch.program);

    _glGetIntegerv(GL_TRANSFORM_FEEDBACK_BINDING, &scratch.oldFeedback);
    _glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &scratch.oldBuffer);
    scratch.bound = true;
    real_UseProgram(scratch.program);
    for (const auto& uniform : uniforms) {
        const auto names = ElementNames(uniform);
        for (size_t i = 0; i < names.size();) {
            const GLint to = real_GetUniformLocation(scratch.program, names[i].c_str());
            if (to < 0) { ++i; continue; }
            const GLint from = real_GetUniformLocation(original, names[i].c_str());
            GLint adjacent = 1;
            while (i + adjacent < names.size() &&
                real_GetUniformLocation(original, names[i + adjacent].c_str()) == from + adjacent &&
                real_GetUniformLocation(scratch.program, names[i + adjacent].c_str()) == to + adjacent) ++adjacent;
            if (from < 0 || !CopyUniform(uniform.type, uniform.size, adjacent, original, from, to))
                return "could not copy the selected draw's vertex program state";
            i += adjacent;
        }
    }

    const GLsizeiptr bytes = GLsizeiptr(count / 3 * 3) * 4 * sizeof(float);
    _glGenTransformFeedbacks(1, &scratch.feedback);
    _glGenBuffers(1, &scratch.buffer);
    _glGenQueries(1, &scratch.query);
    if (!scratch.feedback || !scratch.buffer || !scratch.query) return "could not allocate transform feedback resources";
    _glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, scratch.feedback);
    _glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, scratch.buffer);
    _glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
    _glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, scratch.buffer);
    _glEnable(GL_RASTERIZER_DISCARD);
    if (real_GetError() != GL_NO_ERROR) return "could not prepare the transform feedback buffer";
    _glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, scratch.query);
    if (real_GetError() != GL_NO_ERROR) return "could not start the feedback query";
    _glBeginTransformFeedback(GL_TRIANGLES);
    const bool active = real_GetError() == GL_NO_ERROR;
    if (active) {
        draw();
        _glEndTransformFeedback();
    }
    _glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
    if (!active || real_GetError() != GL_NO_ERROR) return "the driver refused transform feedback for the selected draw";
    scratch.fence = _glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!scratch.fence) return "could not create a feedback fence";
    const GLenum waited = _glClientWaitSync(scratch.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000);
    if (waited != GL_ALREADY_SIGNALED && waited != GL_CONDITION_SATISFIED) return "the transform feedback fence did not signal within 100 ms";
    GLuint written = 0;
    _glGetQueryObjectuiv(scratch.query, GL_QUERY_RESULT, &written);
    if (written != GLuint(count / 3)) return "the driver did not return every assembled triangle";
    const auto* positions = static_cast<const float*>(_glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, bytes, GL_MAP_READ_BIT));
    if (!positions) return "could not read transform feedback positions";
    sample.positions.assign(positions, positions + written * 12);
    if (!_glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER) ||
        !std::all_of(sample.positions.begin(), sample.positions.end(), [](float value) { return std::isfinite(value); }))
        return "transform feedback returned invalid clip positions";
    sample.indexed = indexed;
    return {};
}

template <class Draw>
void MaybeSampleDensity(GLenum mode, GLsizei count, bool indexed, const Draw& draw) {
    if (!g_densityArmed.load() || mode != GL_TRIANGLES || count < 3 || !t_entry) return;
    const auto sample = std::atomic_load(&g_density);
    if (!sample || t_entry->program != sample->target.identityProgram ||
        (uintptr_t)real_GetCurrentContext() != sample->target.identityContext ||
        std::chrono::steady_clock::now() >= sample->deadline || sample->started.exchange(true)) return;
    if (g_active.load() || t_boundReplacement) sample->error = "clear the live shader rules before sampling triangle density";
    else if (size_t(count) > kMaxDensityVertices) sample->error = "the selected draw exceeds the live triangle density vertex limit";
    else sample->error = CaptureDensity(*sample, count, indexed, draw);
    sample->done.store(true);
}

static void APIENTRY LiveDrawArrays(GLenum mode, GLint first, GLsizei count) {
    CountDraw();
    const auto draw = [&] { real_DrawArrays(mode, first, count); };
    MaybeSampleDensity(mode, count, false, draw);
    draw();
}
static void APIENTRY LiveDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    CountDraw();
    const auto draw = [&] { real_DrawElements(mode, count, type, indices); };
    MaybeSampleDensity(mode, count, true, draw);
    draw();
}
static void APIENTRY LiveDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void* indices) { CountDraw(); real_DrawRangeElements(mode, start, end, count, type, indices); }
static void APIENTRY LiveDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instances) { CountDraw(); real_DrawArraysInstanced(mode, first, count, instances); }
static void APIENTRY LiveDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instances) { CountDraw(); real_DrawElementsInstanced(mode, count, type, indices, instances); }

// --- Status -------------------------------------------------------------------------------------------------

std::string Json(const std::string& value) { return gles_agent::JsonEscape(value); }

struct Row {
    uintptr_t context; GLuint program; uint64_t binds, draws; uint32_t recent; int state; size_t bytes; uint64_t digest;
    bool sourceRead, sourceFailed, current; std::string view, preview, failure;
};

void WriteStatus(const std::string& requestId, const std::string& action, const std::string& errorCode, const std::string& error,
                 uint32_t inventoryEpoch = 0, const DensitySample* density = nullptr) {
    std::vector<Row> rows;
    std::vector<rules::Rule> active;
    size_t pendingDeletes = 0, live = 0, retained = 0;
    const auto published = [&](size_t count) { return std::min(count, inventoryEpoch ? kMaxInventoryEntries : kMaxPublishedEntries); };
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        for (const auto& item : g_entries) {
            const auto& entry = *item.second;
            if (entry.replacement.load()) ++live;
            const auto sample = entry.sample->load();
            const auto recent = inventoryEpoch && uint32_t(sample >> 32) == inventoryEpoch ? uint32_t(sample) : 0;
            if (inventoryEpoch && recent == 0) continue;
            rows.push_back({item.first.first, item.first.second, entry.binds->load(), entry.draws->load(), recent,
                            entry.state.load(), entry.sourceBytes, entry.sourceDigest, entry.sourceRead.load(),
                            entry.sourceFailed.load(), entry.generation == g_generation.load(), entry.view, entry.preview, entry.failure});
        }
        retained = g_entries.size();
        active = g_rules;
        pendingDeletes = g_pendingDeletes.size();
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.recent != b.recent) return a.recent > b.recent;
        const auto aUse = g_drawsIntercepted ? a.draws : a.binds;
        const auto bUse = g_drawsIntercepted ? b.draws : b.binds;
        if (aUse != bUse) return aUse > bUse;
        return a.program < b.program;
    });

    std::ostringstream out;
    out << std::setprecision(17);
    out << "{\"schema\":\"" << kStatusSchema << "\",\"protocol_version\":" << kProtocolVersion
        << ",\"request_id\":\"" << Json(requestId) << "\",\"action\":\"" << Json(action) << "\""
        << ",\"ok\":" << (errorCode.empty() ? "true" : "false")
        << ",\"error_code\":\"" << Json(errorCode) << "\",\"error\":\"" << Json(error) << "\""
        << ",\"generation\":" << g_generation.load()
        << ",\"hook_profile\":\"" << Json(gles_agent::HookProfileName()) << "\""
        << ",\"draw_counts_available\":" << (g_drawsIntercepted ? "true" : "false")
        << ",\"draw_counts_reason\":\"" << (g_drawsIntercepted ? "" : "the session's hook profile does not intercept draw calls") << "\""
        << ",\"views\":[";
    const auto views = rules::AvailableViews();
    for (size_t i = 0; i < rules::AvailableViewCount(); ++i) out << (i ? "," : "") << "\"" << views[i] << "\"";
    out << "],\"rules\":[";
    for (size_t i = 0; i < active.size(); ++i) {
        const auto& rule = active[i];
        out << (i ? "," : "") << "{\"enabled\":" << (rule.enabled ? "true" : "false") << ",\"view\":\"" << Json(rule.view) << "\""
            << ",\"all\":" << (rule.all ? "true" : "false")
            << ",\"match\":\"" << Json(rule.match) << "\",\"identity\":\"" << Json(rule.identity) << "\""
            << ",\"varying\":\"" << Json(rule.varying) << "\",\"scale\":" << rule.scale;
        if (rule.colorSlot) {
            char color[8];
            snprintf(color, sizeof color, "#%06x", unsigned(rules::kProgramIdPalette[rule.colorSlot - 1]));
            out << ",\"color_slot\":" << rule.colorSlot << ",\"diagnostic_rgb\":\"" << color << "\"";
        }
        out << '}';
    }
    out << "],\"inventory_sample\":";
    if (inventoryEpoch) out << "{\"duration_ms\":" << kInventorySampleTime.count()
        << ",\"counted\":\"" << (g_drawsIntercepted ? "draws" : "binds") << "\",\"entries\":" << published(rows.size())
        << ",\"truncated\":" << (rows.size() > published(rows.size()) ? "true" : "false") << "}";
    else out << "null";
    if (density) {
        out << ",\"density_sample\":{\"schema\":\"gles-live-density-sample/1\",\"identity\":\"" << Json(density->target.identity)
            << "\",\"function\":\"" << (density->indexed ? "glDrawElements" : "glDrawArrays")
            << "\",\"vertices\":" << density->positions.size() / 4 << ",\"viewport\":[";
        for (size_t i = 0; i < density->viewport.size(); ++i) out << (i ? "," : "") << density->viewport[i];
        out << "]}";
    }
    out << ",\"counters\":{"
        << "\"programs_seen\":" << g_programsSeen.load() << ",\"inventory_entries\":" << retained
        << ",\"inventory_dropped\":" << g_droppedEntries.load()
        << ",\"binds_original\":" << g_bindsOriginal.load() << ",\"binds_replacement\":" << g_bindsReplacement.load()
        << ",\"draws_replacement\":";
    if (g_drawsIntercepted) out << g_drawsReplacement.load(); else out << "null";
    out << ",\"replacements_built\":" << g_builds.load() << ",\"replacements_deleted\":" << g_deleted.load()
        << ",\"replacements_live\":" << live << ",\"replacements_pending_delete\":" << pendingDeletes
        << ",\"uniforms_translated\":" << g_uniformsTranslated.load() << ",\"uniforms_seeded\":" << g_uniformsSeeded.load()
        << ",\"uniforms_dropped\":" << g_uniformsDropped.load() << ",\"uniforms_unmapped\":" << g_uniformsUnmapped.load()
        << ",\"build_failures\":" << g_failures.load() << ",\"gl_errors_drained\":" << g_errorsDrained.load()
        << ",\"build_lock_skips\":" << g_lockSkips.load() << ",\"builds_this_generation\":" << g_buildsThisGeneration.load()
        << ",\"bounds_hit\":" << g_boundHit.load() << ",\"sources_read\":" << g_sourceReads.load()
        << ",\"rule_sources_read\":" << g_ruleSourceReads.load()
        << ",\"inventory_source_attempts\":" << g_inventorySourceReads.load()
        << "},\"last_failure\":\"" << Json(g_lastFailure) << "\",\"programs\":[";
    for (size_t i = 0; i < published(rows.size()); ++i) {
        const Row& row = rows[i];
        const std::string identity = Hex16(uint64_t(row.context)) + ":" + std::to_string(row.program) + ":" + Hex16(row.digest);
        out << (i ? "," : "") << "{\"identity\":\"" << identity << "\",\"context\":\"" << Hex16(uint64_t(row.context)) << "\""
            << ",\"program\":" << row.program << ",\"binds\":" << row.binds << ",\"draws\":";
        if (g_drawsIntercepted) out << row.draws; else out << "null";
        if (inventoryEpoch) out << ",\"sample_count\":" << row.recent;
        out << ",\"replaced\":" << (row.state == kReplaced ? "true" : "false")
            << ",\"view\":\"" << Json(row.view) << "\",\"state\":\""
            << (row.state == kReplaced ? "replaced" : row.state == kFailed ? "failed" : row.state == kSkipped ? "skipped" : "original") << "\""
            << ",\"fragment_bytes\":" << row.bytes << ",\"fragment_digest\":\"" << Hex16(row.digest) << "\""
            << ",\"preview\":";
        if (row.sourceRead) out << "\"" << Json(row.preview) << "\""; else out << "null";
        const char* reason = row.sourceRead ? "" : row.sourceFailed ? "fragment source unavailable from driver" :
            g_inventorySourceReads >= kMaxInventorySourceReads ? "session inventory source budget exhausted" : "not resolved in this sample";
        out << ",\"preview_reason\":\"" << reason << "\"";
        if (!row.failure.empty() && row.current) out << ",\"failure\":\"" << Json(row.failure) << "\"";
        out << "}";
    }
    out << "],\"failures\":[";
    size_t failures = 0;
    for (const Row& row : rows) {
        if (row.failure.empty() || !row.current || failures >= kMaxFailuresPublished) continue;
        out << (failures++ ? "," : "") << "{\"identity\":\"" << Hex16(uint64_t(row.context)) << ":" << row.program << ":" << Hex16(row.digest)
            << "\",\"program\":" << row.program << ",\"view\":\"" << Json(row.view) << "\",\"message\":\"" << Json(row.failure) << "\"}";
    }
    out << "]}";
    const std::string path = g_directory + "/" + kStatusFile;
    {
        std::ofstream file(path + ".partial", std::ios::binary | std::ios::trunc);
        file << out.str();
        if (!file) return;
    }
    rename((path + ".partial").c_str(), path.c_str());
}

void PublishDensity() {
    const auto sample = std::atomic_load(&g_density);
    if (!sample) return;
    const bool done = sample->done.load();
    if (!done && std::chrono::steady_clock::now() < sample->deadline) return;
    g_densityArmed.store(false);
    std::atomic_store(&g_density, std::shared_ptr<DensitySample>{});
    if (!done) {
        WriteStatus(sample->id, "density", "density_unavailable", "No supported draw matched the program within 5 seconds");
        return;
    }
    if (!sample->error.empty()) {
        WriteStatus(sample->id, "density", "density_unavailable", sample->error);
        return;
    }
    const auto path = g_directory + "/" + kDensityFile;
    const auto pending = path + ".partial";
    std::ofstream file(pending, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(sample->positions.data()), sample->positions.size() * sizeof(float));
    file.close();
    if (!file || rename(pending.c_str(), path.c_str()) != 0) {
        unlink(pending.c_str());
        WriteStatus(sample->id, "density", "density_unavailable", "Could not publish transform feedback positions");
        return;
    }
    WriteStatus(sample->id, "density", "", "", 0, sample.get());
}

void ApplyRequest(const rules::Request& request) {
    size_t reaped = 0;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        g_rules = request.rules;
        g_buildsThisGeneration.store(0);
        if (request.clear) {
            // Clearing must leave no replacement program: take every one out of its entry now and
            // delete it on the owning context's next GL call, which also binds originals again.
            for (auto& item : g_entries) {
                if (const GLuint id = item.second->replacement.exchange(0)) {
                    item.second->state.store(kNoMatch);
                    g_pendingDeletes.push_back({item.first.first, id});
                    ++reaped;
                }
            }
        }
        g_generation.fetch_add(1);
        g_active.store(!request.clear);
    }
    gles_agent::Note("live diagnostics: " + (request.clear ? std::string("rule set cleared, ")
                         : std::to_string(request.rules.size()) + " rule(s), ") +
                     std::to_string(reaped) + " replacement(s) withdrawn, generation " + std::to_string(g_generation.load()));
}

} // namespace

void Install(const std::string& jobDirectory) {
    if (g_installed) return;
    g_installed = true;
    g_directory = jobDirectory;
#define LIVE_BIND(Var, Real) real_##Var = Real
    LIVE_BIND(UseProgram, _glUseProgram); LIVE_BIND(GetProgramiv, _glGetProgramiv);
    LIVE_BIND(GetAttachedShaders, _glGetAttachedShaders); LIVE_BIND(GetShaderiv, _glGetShaderiv);
    LIVE_BIND(GetShaderSource, _glGetShaderSource); LIVE_BIND(GetShaderInfoLog, _glGetShaderInfoLog);
    LIVE_BIND(CreateProgram, _glCreateProgram); LIVE_BIND(CreateShader, _glCreateShader);
    LIVE_BIND(ShaderSource, _glShaderSource); LIVE_BIND(CompileShader, _glCompileShader);
    LIVE_BIND(AttachShader, _glAttachShader); LIVE_BIND(DetachShader, _glDetachShader);
    LIVE_BIND(DeleteShader, _glDeleteShader); LIVE_BIND(DeleteProgram, _glDeleteProgram);
    LIVE_BIND(BindAttribLocation, _glBindAttribLocation); LIVE_BIND(GetActiveAttrib, _glGetActiveAttrib);
    LIVE_BIND(GetAttribLocation, _glGetAttribLocation); LIVE_BIND(LinkProgram, _glLinkProgram);
    LIVE_BIND(GetProgramInfoLog, _glGetProgramInfoLog); LIVE_BIND(GetActiveUniform, _glGetActiveUniform);
    LIVE_BIND(GetUniformLocation, _glGetUniformLocation); LIVE_BIND(GetUniformfv, _glGetUniformfv);
    LIVE_BIND(GetUniformiv, _glGetUniformiv); LIVE_BIND(GetUniformuiv, _glGetUniformuiv);
    LIVE_BIND(GetError, _glGetError); LIVE_BIND(IsProgram, _glIsProgram);
    LIVE_BIND(GetCurrentContext, _eglGetCurrentContext);
    LIVE_BIND(GetActiveUniformBlockiv, _glGetActiveUniformBlockiv);
    LIVE_BIND(GetActiveUniformBlockName, _glGetActiveUniformBlockName);
    LIVE_BIND(GetUniformBlockIndex, _glGetUniformBlockIndex);
    LIVE_BIND(UniformBlockBinding, _glUniformBlockBinding);
    LIVE_BIND(DrawArrays, _glDrawArrays); LIVE_BIND(DrawElements, _glDrawElements);
    LIVE_BIND(DrawRangeElements, _glDrawRangeElements); LIVE_BIND(DrawArraysInstanced, _glDrawArraysInstanced);
    LIVE_BIND(DrawElementsInstanced, _glDrawElementsInstanced);
#undef LIVE_BIND
    if (!Ready()) {
        gles_agent::Note("live diagnostics disabled: a required GL entry point is missing");
        return;
    }
// The driver pointer is the one to test: the saved pointer starts null by definition.
    unsigned installedUniformHooks = 0;
#define LIVE_SWAP(Name) do { if (_gl##Name) { real_gl##Name = _gl##Name; _gl##Name = Live##Name; ++installedUniformHooks; } } while (0)
    LIVE_SWAP(Uniform1f); LIVE_SWAP(Uniform2f); LIVE_SWAP(Uniform3f); LIVE_SWAP(Uniform4f);
    LIVE_SWAP(Uniform1i); LIVE_SWAP(Uniform2i); LIVE_SWAP(Uniform3i); LIVE_SWAP(Uniform4i);
    LIVE_SWAP(Uniform1ui); LIVE_SWAP(Uniform2ui); LIVE_SWAP(Uniform3ui); LIVE_SWAP(Uniform4ui);
    LIVE_SWAP(Uniform1fv); LIVE_SWAP(Uniform2fv); LIVE_SWAP(Uniform3fv); LIVE_SWAP(Uniform4fv);
    LIVE_SWAP(Uniform1iv); LIVE_SWAP(Uniform2iv); LIVE_SWAP(Uniform3iv); LIVE_SWAP(Uniform4iv);
    LIVE_SWAP(Uniform1uiv); LIVE_SWAP(Uniform2uiv); LIVE_SWAP(Uniform3uiv); LIVE_SWAP(Uniform4uiv);
    LIVE_SWAP(UniformMatrix2fv); LIVE_SWAP(UniformMatrix3fv); LIVE_SWAP(UniformMatrix4fv);
    LIVE_SWAP(UniformMatrix2x3fv); LIVE_SWAP(UniformMatrix2x4fv); LIVE_SWAP(UniformMatrix3x2fv);
    LIVE_SWAP(UniformMatrix3x4fv); LIVE_SWAP(UniformMatrix4x2fv); LIVE_SWAP(UniformMatrix4x3fv);
#undef LIVE_SWAP
    _glUseProgram = LiveUseProgram;
    _glUniformBlockBinding = LiveUniformBlockBinding;
    // Draw counts exist only when the profile hooked the draw entry points in the application.
    const auto& config = gles_agent::CurrentConfig();
    g_drawsIntercepted = gles_agent::HookProfileSelects(config, "glDrawElements") &&
                         gles_agent::HookProfileSelects(config, "glDrawArrays");
    if (g_drawsIntercepted) {
        if (real_DrawArrays) _glDrawArrays = LiveDrawArrays;
        if (real_DrawElements) _glDrawElements = LiveDrawElements;
        if (real_DrawRangeElements) _glDrawRangeElements = LiveDrawRangeElements;
        if (real_DrawArraysInstanced) _glDrawArraysInstanced = LiveDrawArraysInstanced;
        if (real_DrawElementsInstanced) _glDrawElementsInstanced = LiveDrawElementsInstanced;
    }
    g_uniformHooks = installedUniformHooks;
    gles_agent::Note("live diagnostics installed, draw interception " + std::string(g_drawsIntercepted ? "on" : "off") +
                     ", uniform wrappers " + std::to_string(installedUniformHooks));
}

void Poll() {
    if (!g_installed || !Ready()) return;
    PublishDensity();
    std::string text;
    {
        std::ifstream input(g_directory + "/" + kControlFile);
        if (input) text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    if (!g_pendingStatus.id.empty() && std::chrono::steady_clock::now() >= g_pendingStatus.due) {
        const auto epoch = g_pendingStatus.action == "list" ? g_sampleEpoch.exchange(0) : 0;
        WriteStatus(g_pendingStatus.id, g_pendingStatus.action, "", "", epoch);
        g_pendingStatus.id.clear();
    }
    if (text.empty()) {
        // Publish one initial record so the host can tell a capable agent from an old one.
        if (g_handledRequest.empty()) {
            g_handledRequest = "-";
            WriteStatus("", "status", "", "");
        }
        return;
    }
    const auto request = rules::Parse(text, kControlSchema, kProtocolVersion);
    // A request with no usable ID still needs an explicit answer; it is named by its error.
    const std::string id = request.requestId.empty() ? "-" : request.requestId;
    if (id == g_handledRequest) return;
    g_handledRequest = id;
    if (g_densityArmed.exchange(false)) std::atomic_store(&g_density, std::shared_ptr<DensitySample>{});
    if (!request.valid) {
        gles_agent::Note("live diagnostics: rejected request " + id + ": " + request.error);
        WriteStatus(id, "", request.errorCode, request.error);
        return;
    }
    if (request.action == "list") {
        if (++g_nextSampleEpoch == 0) ++g_nextSampleEpoch;
        g_sampleEpoch.store(g_nextSampleEpoch);
        g_pendingStatus = {id, "list", std::chrono::steady_clock::now() + kInventorySampleTime};
        return;
    }
    if (g_pendingStatus.action == "list" && !g_pendingStatus.id.empty()) {
        g_sampleEpoch.store(0);
        g_pendingStatus.id.clear();
    }
    if (request.action == "density") {
        if (!g_drawsIntercepted) {
            WriteStatus(id, "density", "density_unavailable", "Triangle density requires a session with draw interception");
        } else if (g_active.load()) {
            WriteStatus(id, "density", "density_unavailable", "Clear the live shader rules before sampling triangle density");
        } else {
            auto sample = std::make_shared<DensitySample>();
            sample->id = id;
            sample->target = request.densityTarget;
            sample->deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            std::atomic_store(&g_density, sample);
            g_densityArmed.store(true);
        }
        return;
    }
    if (request.action == "apply" || request.action == "clear") {
        ApplyRequest(request);
        // The answer waits for the frames that follow: the next binds build (or withdraw) the
        // replacements, and the status should already show them.
        g_pendingStatus = {id, request.action, std::chrono::steady_clock::now() + std::chrono::milliseconds(request.clear ? 600 : 2500)};
        return;
    }
    WriteStatus(id, request.action, "", "");
}

void Shutdown() {
    if (!g_installed) return;
    {
        std::lock_guard<std::mutex> guard(g_mutex);
        g_rules.clear();
        g_active.store(false);
        g_generation.fetch_add(1);
    }
    // Replacement programs die with the application's contexts when it exits; a render thread that
    // is still bound to one keeps it alive until then. The session's own files are removed here, and
    // the host removes the whole job directory when the session ends.
    unlink((g_directory + "/" + kControlFile).c_str());
    unlink((g_directory + "/" + kStatusFile).c_str());
    unlink((g_directory + "/" + kStatusFile + ".partial").c_str());
    unlink((g_directory + "/" + kDensityFile).c_str());
    unlink((g_directory + "/" + kDensityFile + ".partial").c_str());
}

} // namespace gfx::gles_live
