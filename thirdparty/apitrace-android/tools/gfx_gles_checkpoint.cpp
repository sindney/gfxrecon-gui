// Portable checkpoint component probe. Full replay stays disabled for this
// schema until every live dependency has a reconstruction record.
#include "gfx_gles_checkpoint.hpp"
#include "gfx_gles_checkpoint_draw.hpp"
#include "gfx_gles_checkpoint_images.hpp"
#include "gfx_gles_replay.hpp"
#include "gfx_gles_state.hpp"
#include "glproc.hpp"
#include "glws.hpp"
#include "sha256.h"
#include "trace_parser.hpp"
#include "trace_writer.hpp"

#include <EGL/egl.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

#define MAPPED(Name) unsigned gfxGlesCheckpoint_##Name(unsigned);
MAPPED(buffer)
MAPPED(texture)
MAPPED(renderbuffer)
MAPPED(framebuffer)
MAPPED(sampler)
MAPPED(shader)
MAPPED(program)
MAPPED(pipeline)
MAPPED(query)
MAPPED(feedback)
MAPPED(array)
#undef MAPPED
void gfxGlesCheckpointBindBufferName(unsigned original, unsigned reconstructed);
void gfxGlesCheckpointBindTextureName(unsigned original, unsigned reconstructed);
void gfxGlesCheckpointBindProgramName(unsigned original, unsigned reconstructed);

namespace gfxgles {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

constexpr auto schema = "gfx-gles-checkpoint-components/4";
constexpr uint64_t maxBufferBytes = 256ull << 20;
constexpr uint64_t maxProgramBytes = 8ull << 20;
constexpr uint64_t maxStorageBytes = 1ull << 30;
constexpr uint64_t maxWindowBytes = 128ull << 20;
constexpr uint64_t maxManifestBytes = 32ull << 20;
constexpr unsigned maxWindowCalls = 100000;
constexpr size_t maxObjects = 65536;
constexpr size_t maxImages = 262144;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void checkGl(const char* operation) {
    const auto error = glGetError();
    if (error != GL_NO_ERROR)
        throw std::runtime_error(std::string(operation) + " GL error " + std::to_string(error));
}

unsigned callNumber(const char* text) {
    require(text && *text, "Missing checkpoint call number");
    unsigned number = 0;
    const std::string_view value(text);
    const auto parsed = std::from_chars(value.begin(), value.end(), number);
    require(parsed.ec == std::errc{} && parsed.ptr == value.end(), "Invalid checkpoint call number");
    return number;
}

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

class Hash {
    gles_sha256_ctx state;
public:
    Hash() { gles_sha256_init(&state); }
    void add(const void* data, size_t size) {
        gles_sha256_update(&state, static_cast<const uint8_t*>(data), size);
    }
    std::string finish() {
        std::array<uint8_t, 32> bytes;
        gles_sha256_final(&state, bytes.data());
        std::array<char, 65> hex;
        for (size_t i = 0; i < bytes.size(); ++i) std::snprintf(hex.data() + 2 * i, 3, "%02x", bytes[i]);
        return hex.data();
    }
};

std::string hashBytes(const void* data, size_t size) {
    Hash hash;
    if (size) hash.add(data, size);
    return hash.finish();
}

std::string hashFile(const fs::path& path, uint64_t limit) {
    std::ifstream input(path, std::ios::binary);
    require(bool(input), "Cannot open checkpoint input");
    Hash hash;
    std::array<char, 65536> block;
    uint64_t bytes = 0;
    while (input.read(block.data(), block.size()) || input.gcount()) {
        bytes += input.gcount();
        require(bytes <= limit, "Checkpoint input exceeds byte limit");
        hash.add(block.data(), input.gcount());
    }
    require(input.eof() && !input.bad(), "Checkpoint input read failed");
    return hash.finish();
}

Json driverIdentity() {
    auto glString = [](GLenum field) {
        const auto* text = glGetString(field);
        require(text != nullptr, "Cannot identify checkpoint GL driver");
        return std::string(reinterpret_cast<const char*>(text));
    };
    auto eglString = [](EGLint field) {
        const auto* text = eglQueryString(eglGetCurrentDisplay(), field);
        require(text != nullptr, "Cannot identify checkpoint EGL driver");
        return std::string(text);
    };
    char build[PROP_VALUE_MAX]{};
    __system_property_get("ro.build.fingerprint", build);
    const std::string extensions = glString(GL_EXTENSIONS);
    return {{"build", build}, {"egl_vendor", eglString(EGL_VENDOR)},
            {"egl_version", eglString(EGL_VERSION)}, {"gl_vendor", glString(GL_VENDOR)},
            {"gl_renderer", glString(GL_RENDERER)}, {"gl_version", glString(GL_VERSION)},
            {"gl_extensions_sha256", hashBytes(extensions.data(), extensions.size())}};
}

enum ObjectType {
    Buffer, Texture, Renderbuffer, Framebuffer, Sampler, Shader, Program,
    Pipeline, Query, Feedback, VertexArray, TypeCount
};
struct ObjectClass {
    const char* name;
    bool shared;
    unsigned (*mapped)(unsigned);
    bool (*live)(unsigned);
};
const std::array<ObjectClass, TypeCount> objectClasses{{
    {"buffer", true, gfxGlesCheckpoint_buffer, [](unsigned n) { return glIsBuffer(n) == GL_TRUE; }},
    {"texture", true, gfxGlesCheckpoint_texture, [](unsigned n) { return glIsTexture(n) == GL_TRUE; }},
    {"renderbuffer", true, gfxGlesCheckpoint_renderbuffer, [](unsigned n) { return glIsRenderbuffer(n) == GL_TRUE; }},
    {"framebuffer", false, gfxGlesCheckpoint_framebuffer, [](unsigned n) { return glIsFramebuffer(n) == GL_TRUE; }},
    {"sampler", true, gfxGlesCheckpoint_sampler, [](unsigned n) { return glIsSampler(n) == GL_TRUE; }},
    {"shader", true, gfxGlesCheckpoint_shader, [](unsigned n) { return glIsShader(n) == GL_TRUE; }},
    {"program", true, gfxGlesCheckpoint_program, [](unsigned n) { return glIsProgram(n) == GL_TRUE; }},
    {"pipeline", false, gfxGlesCheckpoint_pipeline, [](unsigned n) { return glIsProgramPipeline(n) == GL_TRUE; }},
    {"query", false, gfxGlesCheckpoint_query, [](unsigned n) { return glIsQuery(n) == GL_TRUE; }},
    {"transform_feedback", false, gfxGlesCheckpoint_feedback, [](unsigned n) { return glIsTransformFeedback(n) == GL_TRUE; }},
    {"vertex_array", false, gfxGlesCheckpoint_array, [](unsigned n) { return glIsVertexArray(n) == GL_TRUE; }},
}};

struct Context {
    unsigned generation, group;
    uint64_t share;
};
struct Binding {
    uint64_t context, draw, read;
};
struct ObjectKey {
    ObjectType type;
    unsigned scope;
    unsigned name;
    bool operator<(const ObjectKey& other) const {
        return std::tie(type, scope, name) < std::tie(other.type, other.scope, other.name);
    }
};
enum Operation { Ignore, CreateContext, MakeCurrent, DestroyContext, GenNames, DeleteNames, CreateName, Unresolved };
struct Observation { Operation operation; ObjectType type = TypeCount; };
struct ObjectName {
    unsigned generation, native;
};

Observation classify(std::string_view name) {
    static const std::map<std::string_view, Observation> operations{
        {"eglCreateContext", {CreateContext}}, {"eglMakeCurrent", {MakeCurrent}},
        {"eglDestroyContext", {DestroyContext}},
        {"glGenBuffers", {GenNames, Buffer}}, {"glDeleteBuffers", {DeleteNames, Buffer}},
        {"glGenTextures", {GenNames, Texture}}, {"glDeleteTextures", {DeleteNames, Texture}},
        {"glGenRenderbuffers", {GenNames, Renderbuffer}}, {"glDeleteRenderbuffers", {DeleteNames, Renderbuffer}},
        {"glGenFramebuffers", {GenNames, Framebuffer}}, {"glDeleteFramebuffers", {DeleteNames, Framebuffer}},
        {"glGenSamplers", {GenNames, Sampler}}, {"glDeleteSamplers", {DeleteNames, Sampler}},
        {"glCreateShader", {CreateName, Shader}}, {"glCreateProgram", {CreateName, Program}},
        {"glCreateShaderProgramv", {CreateName, Program}},
        {"glGenProgramPipelines", {GenNames, Pipeline}}, {"glDeleteProgramPipelines", {DeleteNames, Pipeline}},
        {"glGenQueries", {GenNames, Query}}, {"glDeleteQueries", {DeleteNames, Query}},
        {"glGenTransformFeedbacks", {GenNames, Feedback}}, {"glDeleteTransformFeedbacks", {DeleteNames, Feedback}},
        {"glGenVertexArrays", {GenNames, VertexArray}}, {"glDeleteVertexArrays", {DeleteNames, VertexArray}},
    };
    const auto entry = operations.find(name);
    if (entry != operations.end()) return entry->second;
    // GL retains delete-pending shaders/programs. Their generation is kept in
    // the inventory and GL liveness is checked at the boundary.
    if (name == "glDeleteShader" || name == "glDeleteProgram") return {Ignore};
    if (name.substr(0, 5) == "glGen" || name.substr(0, 8) == "glCreate" ||
        name.substr(0, 8) == "glDelete" || name.find("EGLImage") != std::string_view::npos ||
        name == "glFenceSync") return {Unresolved};
    return {Ignore};
}

struct Inventory {
    std::map<uint64_t, Context> contexts;
    std::map<unsigned, Binding> current;
    std::map<ObjectKey, ObjectName> objects;
    std::map<std::string, uint64_t> unresolved;
    std::vector<std::optional<Observation>> signatures;
    unsigned nextContext = 0;
    uint64_t prefixCalls = 0, prefixSwaps = 0;

    void record(const trace::Call& call) {
        ++prefixCalls;
        prefixSwaps += bool(call.flags & trace::CALL_FLAG_END_FRAME);
        require(call.sig->id < maxObjects, "Checkpoint signature inventory exceeds limit");
        if (call.sig->id >= signatures.size()) signatures.resize(call.sig->id + 1);
        auto& cached = signatures[call.sig->id];
        if (!cached) cached = classify(call.name());
        const auto operation = cached->operation;
        if (operation == Ignore) return;
        if (operation == Unresolved) {
            ++unresolved[call.name()];
            return;
        }
        if (operation == MakeCurrent) {
            if (call.ret && call.ret->toBool()) {
                current[call.thread_id] = {call.arg(3).toUInt(), call.arg(1).toUInt(), call.arg(2).toUInt()};
                require(current.size() <= 1024, "Checkpoint thread inventory exceeds limit");
            }
            return;
        }
        if (operation == CreateContext) {
            if (call.ret && call.ret->toBool()) {
                const auto share = call.arg(2).toUInt();
                const auto parent = contexts.find(share);
                if (share && parent == contexts.end()) ++unresolved["unknown EGL share parent"];
                const auto id = ++nextContext;
                require(id <= 1024, "Checkpoint context inventory exceeds limit");
                const auto handle = call.ret->toUInt();
                if (contexts.count(handle)) ++unresolved["reused EGL context handle"];
                contexts.insert_or_assign(handle, Context{id, parent == contexts.end() ? id : parent->second.group, share});
            }
            return;
        }
        if (operation == DestroyContext) {
            // Retain destroyed identities because a thread can still have the
            // context current. Reuse of a recorded EGL handle is unresolved.
            ++unresolved["eglDestroyContext"];
            return;
        }
        const auto context = forThread(call.thread_id);
        if (!context) {
            ++unresolved["GL name operation without tracked context"];
            return;
        }
        const auto type = cached->type;
        const auto scope = objectClasses[type].shared ? context->group : context->generation;
        auto recordName = [&](unsigned name) {
            if (!name) return;
            const ObjectKey key{type, scope, name};
            if (operation == DeleteNames) objects.erase(key);
            else objects.insert_or_assign(key, ObjectName{call.no, objectClasses[type].mapped(name)});
        };
        if (operation == CreateName) {
            if (call.ret) recordName(call.ret->toUInt());
        } else if (const auto* names = call.arg(1).toArray()) {
            for (auto* value : names->values) if (value) recordName(value->toUInt());
        }
        require(objects.size() <= maxObjects, "Checkpoint object inventory exceeds limit");
    }

    const Context* forThread(unsigned thread) const {
        const auto threadContext = current.find(thread);
        if (threadContext == current.end()) return nullptr;
        const auto known = contexts.find(threadContext->second.context);
        return known == contexts.end() ? nullptr : &known->second;
    }
};

struct Preparation {
    fs::path input;
    fs::path output;
    unsigned first = 0, last = 0;
    bool terminal = false;
    struct stat source{};
    Clock::time_point started = Clock::now();
    trace::AbstractParser* parser = nullptr;
    Inventory inventory;
};
std::unique_ptr<Preparation> preparation;

struct Staging {
    fs::path path;
    explicit Staging(const fs::path& output) : path(output.string() + ".partial") {
        require(!fs::exists(output) && fs::create_directory(path), "Checkpoint output or staging already exists");
    }
    ~Staging() {
        if (path.empty()) return;
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    void publish(const fs::path& output) {
        const auto sync = [](const fs::path& file, bool directory = false) {
            const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (directory ? O_DIRECTORY : 0);
            const int fd = open(file.c_str(), flags);
            require(fd >= 0, "Cannot open checkpoint payload for synchronization");
            const bool synced = fsync(fd) == 0;
            close(fd);
            require(synced, "Cannot synchronize checkpoint payload");
        };
        for (const auto& entry : fs::directory_iterator(path)) {
            if (entry.path().filename() != "manifest.json") sync(entry.path());
        }
        sync(path / "manifest.json");
        sync(path, true);
        // Keep publication atomic even if another process creates the target
        // after the initial existence check.
        require(syscall(SYS_renameat2, AT_FDCWD, path.c_str(), AT_FDCWD, output.c_str(), RENAME_NOREPLACE) == 0,
                "Cannot publish checkpoint without replacing an existing target");
        path = output;
        sync(output.has_parent_path() ? output.parent_path() : fs::path("."), true);
        path.clear();
    }
};

Json writeWindow(const Preparation& config, trace::Call& first, const fs::path& path) {
    auto properties = config.parser->getProperties();
    properties["gfxrecon.checkpoint_component"] = schema;
    trace::Writer writer;
    require(writer.open(path.c_str(), config.parser->getVersion(), properties), "Cannot open checkpoint window output");
    Json ids = Json::array();
    Json swaps = Json::array();
    unsigned previous = first.no;
    auto write = [&](trace::Call& call) {
        if (config.terminal)
            require(call.thread_id == first.thread_id && terminalDrawCall(call, ids.empty(), call.no == config.last),
                    "Unsupported command in terminal draw window");
        ids.push_back(call.no);
        if (call.flags & trace::CALL_FLAG_END_FRAME) swaps.push_back(call.no);
        writer.writeCall(&call);
    };
    write(first);
    while (previous < config.last) {
        std::unique_ptr<trace::Call> call(config.parser->parse_call());
        require(call && call->no > previous && call->no <= config.last, "Checkpoint window ended before its expected last call");
        require(ids.size() < maxWindowCalls, "Checkpoint window exceeds call limit");
        previous = call->no;
        write(*call);
        require(fs::file_size(path) <= maxWindowBytes, "Checkpoint window exceeds byte limit");
    }
    writer.close();
    return {{"before_call", first.no}, {"last_call", config.last}, {"calls", std::move(ids)},
            {"frame_ends", std::move(swaps)}, {"bytes", fs::file_size(path)}, {"sha256", hashFile(path, maxWindowBytes)}};
}

void validateWindow(const fs::path& path, const Json& window) {
    require(fs::file_size(path) == window.at("bytes").get<uint64_t>() &&
            hashFile(path, maxWindowBytes) == window.at("sha256"), "Checkpoint window checksum mismatch");
    const auto& ids = window.at("calls");
    const auto& swaps = window.at("frame_ends");
    require(ids.is_array() && !ids.empty() && ids.size() <= maxWindowCalls &&
            ids.front() == window.at("before_call") && ids.back() == window.at("last_call"),
            "Invalid checkpoint window call IDs");
    trace::Parser parser;
    require(parser.open(path.c_str()), "Invalid checkpoint window trace");
    const auto& properties = parser.getProperties();
    const auto component = properties.find("gfxrecon.checkpoint_component");
    require(component != properties.end() && component->second == schema, "Invalid checkpoint window schema");
    unsigned previous = 0;
    size_t frames = 0;
    for (size_t index = 0; index < ids.size(); ++index) {
        const auto id = ids.at(index).get<unsigned>();
        require(!index || id > previous, "Checkpoint call IDs are not increasing");
        std::unique_ptr<trace::Call> call(parser.parse_call());
        require(call && call->no == index, "Checkpoint window call count differs from its index");
        call->no = id;
        if (call->flags & trace::CALL_FLAG_END_FRAME)
            require(frames < swaps.size() && swaps.at(frames++) == call->no, "Checkpoint frame boundary mismatch");
        previous = id;
    }
    std::unique_ptr<trace::Call> tail(parser.parse_call());
    require(!tail && frames == swaps.size(), "Extra calls or frames in checkpoint window");
}

class BufferStaging {
    GLuint temporary = 0;
public:
    BufferStaging() { glGenBuffers(1, &temporary); }
    ~BufferStaging() { glDeleteBuffers(1, &temporary); }

    // A separate readback buffer can be mapped even when the original was
    // allocated without GL_MAP_READ_BIT.
    template <typename Consume>
    void read(GLuint object, uint64_t bytes, Consume consume) {
        if (!bytes) {
            consume(nullptr, 0);
            return;
        }
        glBindBuffer(GL_COPY_READ_BUFFER, object);
        glBindBuffer(GL_COPY_WRITE_BUFFER, temporary);
        glBufferData(GL_COPY_WRITE_BUFFER, bytes, nullptr, GL_STREAM_READ);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, bytes);
        checkGl("Stage checkpoint buffer");
        glBindBuffer(GL_COPY_READ_BUFFER, temporary);
        const auto* data = glMapBufferRange(GL_COPY_READ_BUFFER, 0, bytes, GL_MAP_READ_BIT);
        require(data != nullptr, "Cannot map checkpoint staging buffer");
        try {
            consume(data, bytes);
        } catch (...) {
            glUnmapBuffer(GL_COPY_READ_BUFFER);
            throw;
        }
        require(glUnmapBuffer(GL_COPY_READ_BUFFER) == GL_TRUE, "Checkpoint staging data invalidated");
        checkGl("Read checkpoint buffer");
    }
};

void describeTexture(Json& record, GLuint object, uint64_t group) {
    const auto target = recordedTextureTarget(group, object);
    if (!target) {
        record["allocation"] = "unresolved";
        return;
    }
    record["target"] = target;
    auto subresources = Json::array();
    glBindTexture(target, object);
    GLint immutableLevels = 0;
    glGetTexParameteriv(target, GL_TEXTURE_IMMUTABLE_LEVELS, &immutableLevels);
    record["immutable_levels"] = immutableLevels;
    const auto faces = target == GL_TEXTURE_CUBE_MAP ? 6u : 1u;
    for (unsigned face = 0; face < faces; ++face) {
        const auto image = faces == 6 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : target;
        const auto levels = recordedTextureLevels(group, object, target, face);
        for (auto it = levels.begin(); it != levels.end(); ++it) {
            const auto level = std::stoi(it.key());
            GLint format = 0, compressed = 0;
            glGetTexLevelParameteriv(image, level, GL_TEXTURE_INTERNAL_FORMAT, &format);
            glGetTexLevelParameteriv(image, level, GL_TEXTURE_COMPRESSED, &compressed);
            subresources.push_back({{"face", face}, {"level", level}, {"extent", it.value()},
                                    {"internal_format", format}, {"compressed", bool(compressed)}});
        }
    }
    checkGl("Inventory texture subresources");
    record["allocation"] = subresources.empty() ? "unresolved" : "observed_levels";
    record["subresources"] = std::move(subresources);
}

void describeRenderbuffer(Json& record, GLuint object) {
    glBindRenderbuffer(GL_RENDERBUFFER, object);
    for (const auto& [field, param] : {std::pair{"width", GL_RENDERBUFFER_WIDTH},
                                     {"height", GL_RENDERBUFFER_HEIGHT}, {"samples", GL_RENDERBUFFER_SAMPLES},
                                     {"internal_format", GL_RENDERBUFFER_INTERNAL_FORMAT}}) {
        GLint value = 0;
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, param, &value);
        record[field] = value;
    }
    checkGl("Inventory renderbuffer storage");
}

CheckpointImage imageDescriptor(const Json& record) {
    return {record.at("internal_format").get<GLenum>(), record.at("width").get<int>(),
            record.at("height").get<int>(), record.at("level").get<int>(), record.at("slice").get<int>(),
            record.at("compressed").get<bool>()};
}

constexpr GLenum textureIntegerParameters[]{
    GL_TEXTURE_BASE_LEVEL, GL_TEXTURE_MAX_LEVEL, GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER,
    GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R, GL_TEXTURE_COMPARE_MODE, GL_TEXTURE_COMPARE_FUNC,
    GL_TEXTURE_SWIZZLE_R, GL_TEXTURE_SWIZZLE_G, GL_TEXTURE_SWIZZLE_B, GL_TEXTURE_SWIZZLE_A
};
constexpr GLenum textureFloatParameters[]{GL_TEXTURE_MIN_LOD, GL_TEXTURE_MAX_LOD};

void textureCopyParameters(GLenum target) {
    glTexParameteri(target, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, 1000);
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

class ImagePayload {
    CheckpointImageReadback readback;
    std::ofstream output;
    std::vector<uint8_t> pixels, verified;
    Json records = Json::array();
    uint64_t storedBytes = 0;
public:
    explicit ImagePayload(const fs::path& path) : output(path, std::ios::binary) {
        require(bool(output), "Cannot open checkpoint image payload");
        checkGl("Initialize checkpoint image readback");
    }

    void append(Json& texture, GLuint name) {
        if (!texture.contains("target")) return;
        const auto target = texture.at("target").get<GLenum>();
        glBindTexture(target, name);
        auto parameters = Json::object();
        for (auto param : textureIntegerParameters) {
            GLint value = 0;
            glGetTexParameteriv(target, param, &value);
            parameters[std::to_string(param)] = value;
        }
        for (auto param : textureFloatParameters) {
            GLfloat value = 0;
            glGetTexParameterfv(target, param, &value);
            parameters[std::to_string(param)] = value;
        }
        texture["parameters"] = std::move(parameters);
        // Completeness for copy is independent of the original draw sampler.
        // This is the last consumer of the preparing context's state.
        textureCopyParameters(target);
        checkGl("Prepare texture checkpoint copy");
        for (auto& subresource : texture.at("subresources")) {
            const auto extent = subresource.at("extent").get<std::array<int, 3>>();
            const auto face = subresource.at("face").get<int>();
            const auto level = subresource.at("level").get<int>();
            const auto format = subresource.at("internal_format").get<GLenum>();
            const auto compressed = subresource.at("compressed").get<bool>();
            const int slices = target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_3D ? extent[2] : 1;
            require(slices > 0 && slices <= 2048, "Checkpoint texture slice count exceeds limit");
            unsigned written = 0;
            for (int slice = 0; slice < slices; ++slice) {
                const auto z = target == GL_TEXTURE_CUBE_MAP ? face : slice;
                const CheckpointImage image{format, extent[0], extent[1], level, z, compressed};
                const auto size = CheckpointImageReadback::bytes(image);
                if (!size) {
                    subresource["serialization"] = "unsupported_format_or_block_extent";
                    break;
                }
                require(size <= maxStorageBytes - storedBytes && records.size() < maxImages,
                        "Checkpoint image payload exceeds limit");
                if (!readback.read(name, target, image, pixels)) {
                    subresource["serialization"] = "driver_readback_failed";
                    continue;
                }
                require(size == pixels.size(), "Checkpoint image byte count mismatch");
                if (!readback.verify(image, pixels, verified)) {
                    subresource["serialization"] = "driver_round_trip_failed";
                    continue;
                }
                output.write(reinterpret_cast<const char*>(pixels.data()), pixels.size());
                require(bool(output), "Cannot write checkpoint image bytes");
                records.push_back({{"trace_name", texture.at("trace_name")},
                                   {"generation_call", texture.at("generation_call")},
                                   {"share_group", texture.at("share_group")}, {"target", target},
                                   {"internal_format", format}, {"compressed", compressed},
                                   {"level", level}, {"slice", z}, {"width", extent[0]}, {"height", extent[1]},
                                   {"offset", storedBytes}, {"bytes", size}, {"sha256", hashBytes(pixels.data(), pixels.size())}});
                storedBytes += size;
                ++written;
            }
            subresource["serialized_slices"] = written;
        }
    }

    Json finish(const fs::path& path) {
        output.close();
        require(bool(output) && fs::file_size(path) == storedBytes, "Checkpoint image payload length mismatch");
        return {{"bytes", storedBytes}, {"sha256", hashFile(path, maxStorageBytes)}, {"records", std::move(records)}};
    }
};

class SurfaceImages {
    GLuint framebuffer = 0;
    std::array<GLuint, 2> textures{};
    int width, height;
public:
    SurfaceImages(int w, int h) : width(w), height(h) {
        glGenFramebuffers(1, &framebuffer);
        glGenTextures(textures.size(), textures.data());
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        for (size_t i = 0; i < textures.size(); ++i) {
            glBindTexture(GL_TEXTURE_2D, textures[i]);
            textureCopyParameters(GL_TEXTURE_2D);
            glTexStorage2D(GL_TEXTURE_2D, 1, descriptor(i).format, width, height);
            glFramebufferTexture2D(GL_FRAMEBUFFER, i == 0 ? GL_COLOR_ATTACHMENT0 : GL_DEPTH_STENCIL_ATTACHMENT,
                                   GL_TEXTURE_2D, textures[i], 0);
        }
    }
    ~SurfaceImages() {
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(textures.size(), textures.data());
    }
    CheckpointImage descriptor(size_t index) const {
        return {index == 0 ? GLenum(GL_RGBA8) : GLenum(GL_DEPTH24_STENCIL8), width, height, 0, 0, false};
    }
    GLuint texture(size_t index) const { return textures[index]; }
    void blit(bool toDefault) const {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "Incomplete checkpoint surface staging framebuffer");
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, toDefault ? framebuffer : 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, toDefault ? 0 : framebuffer);
        glReadBuffer(toDefault ? GL_COLOR_ATTACHMENT0 : GL_BACK);
        constexpr GLenum back = GL_BACK;
        if (toDefault) glDrawBuffers(1, &back);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                          GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
        checkGl("Copy default framebuffer checkpoint");
    }
};

Json saveSurface(const fs::path& path, GLint minor) {
    const auto display = eglGetCurrentDisplay();
    const auto draw = eglGetCurrentSurface(EGL_DRAW);
    if (minor < 2 || draw == EGL_NO_SURFACE || draw != eglGetCurrentSurface(EGL_READ))
        return {{"status", "unsupported_surface_binding"}};
    EGLint width = 0, height = 0;
    if (!eglQuerySurface(display, draw, EGL_WIDTH, &width) || !eglQuerySurface(display, draw, EGL_HEIGHT, &height) ||
        !CheckpointImageReadback::bytes({GL_DEPTH24_STENCIL8, width, height, 0, 0, false}))
        return {{"status", "unsupported_surface_extent"}};
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (const auto& [field, expected] : {std::pair{GL_RED_BITS, 8}, {GL_GREEN_BITS, 8}, {GL_BLUE_BITS, 8},
                                         {GL_ALPHA_BITS, 8}, {GL_DEPTH_BITS, 24}, {GL_STENCIL_BITS, 8}, {GL_SAMPLES, 0}}) {
        GLint value = -1;
        glGetIntegerv(field, &value);
        checkGl("Query default framebuffer checkpoint format");
        if (value != expected) return {{"status", "unsupported_surface_format"}};
    }
    SurfaceImages staging(width, height);
    staging.blit(false);
    CheckpointImageReadback readback;
    std::array<std::vector<uint8_t>, 2> data;
    for (size_t i = 0; i < data.size(); ++i) {
        if (!readback.read(staging.texture(i), GL_TEXTURE_2D, staging.descriptor(i), data[i]))
            return {{"status", "surface_readback_failed"}};
    }
    std::ofstream output(path, std::ios::binary);
    uint64_t bytes = 0;
    for (const auto& plane : data) {
        output.write(reinterpret_cast<const char*>(plane.data()), plane.size());
        bytes += plane.size();
    }
    output.close();
    require(bool(output), "Cannot write checkpoint surface bytes");
    return {{"status", "serialized"}, {"width", width}, {"height", height}, {"bytes", bytes},
            {"sha256", hashFile(path, maxStorageBytes)}};
}

using ProgramInterface = std::array<GLint, 3>;

ProgramInterface programInterface(GLuint program) {
    ProgramInterface result{};
    glGetProgramiv(program, GL_ACTIVE_ATTRIBUTES, &result[0]);
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &result[1]);
    glGetProgramiv(program, GL_ACTIVE_UNIFORM_BLOCKS, &result[2]);
    return result;
}

class ProgramPayload {
    const fs::path path_;
    std::ofstream output_;
    std::vector<uint8_t> binary_;
    Json records_ = Json::array();
    uint64_t storedBytes_ = 0;
public:
    explicit ProgramPayload(fs::path path) : path_(std::move(path)), output_(path_, std::ios::binary) {
        require(bool(output_), "Cannot open checkpoint program payload");
    }

    void append(Json& record, GLuint program, bool mappingConflict) {
        GLint linked = 0, deleted = 0, separable = 0, capacity = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        glGetProgramiv(program, GL_DELETE_STATUS, &deleted);
        glGetProgramiv(program, GL_PROGRAM_SEPARABLE, &separable);
        glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &capacity);
        checkGl("Query checkpoint program executable");
        if (!linked || deleted || mappingConflict || capacity <= 0 || uint64_t(capacity) > maxProgramBytes) {
            record["executable"] = !linked ? "unlinked" : deleted ? "delete_pending" :
                                   mappingConflict ? "mapping_conflict" : "binary_unavailable";
            return;
        }
        require(uint64_t(capacity) <= maxStorageBytes - storedBytes_, "Checkpoint program payload exceeds limit");
        binary_.resize(capacity);
        GLsizei size = 0;
        GLenum format = 0;
        glGetProgramBinary(program, capacity, &size, &format, binary_.data());
        if (glGetError() != GL_NO_ERROR || size <= 0 || size > capacity || !format) {
            record["executable"] = "binary_readback_failed";
            return;
        }
        const auto interface = programInterface(program);
        checkGl("Query checkpoint program interface");
        output_.write(reinterpret_cast<const char*>(binary_.data()), size);
        require(bool(output_), "Cannot write checkpoint program executable");
        records_.push_back({{"trace_name", record.at("trace_name")}, {"share_group", record.at("share_group")},
                            {"generation_call", record.at("generation_call")}, {"format", format},
                            {"separable", separable != 0}, {"interface_counts", interface},
                            {"offset", storedBytes_}, {"bytes", size}, {"sha256", hashBytes(binary_.data(), size)}});
        storedBytes_ += size;
        record["executable"] = "serialized";
    }

    Json finish() {
        output_.close();
        require(bool(output_) && fs::file_size(path_) == storedBytes_, "Checkpoint program payload length mismatch");
        return {{"bytes", storedBytes_}, {"sha256", hashFile(path_, maxStorageBytes)}, {"records", std::move(records_)}};
    }
};

void exportComponents(Preparation& config, trace::Call& first) {
    const auto boundaryStarted = Clock::now();
    const auto* context = config.inventory.forThread(first.thread_id);
    require(context && eglGetCurrentContext() != EGL_NO_CONTEXT, "No tracked EGL context at checkpoint boundary");
    Staging staging(config.output);
    while (glGetError() != GL_NO_ERROR) {}
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    require(major == 3 && minor >= 1, "Checkpoint component probe requires GLES 3.1+");
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    glFinish();
    checkGl("Synchronize checkpoint context");
    const auto driver = driverIdentity();
    Json terminal;
    if (config.terminal) {
        std::map<unsigned, unsigned> bufferNames, textureNames;
        unsigned program = 0;
        GLint currentProgram = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &currentProgram);
        for (const auto& [key, identity] : config.inventory.objects) {
            if (key.scope != context->group || !identity.native) continue;
            if (key.type == Buffer && identity.native == gfxGlesCheckpoint_buffer(key.name))
                bufferNames.emplace(identity.native, key.name);
            if (key.type == Texture && identity.native == gfxGlesCheckpoint_texture(key.name))
                textureNames.emplace(identity.native, key.name);
            if (key.type == Program && identity.native == GLuint(currentProgram) &&
                identity.native == gfxGlesCheckpoint_program(key.name)) program = key.name;
        }
        terminal = captureTerminalDraw(first, program, bufferNames, textureNames);
    }
    auto inventory = Json::object();
    auto contexts = Json::array();
    auto bindings = Json::array();
    auto buffers = Json::array();
    for (const auto& [handle, entry] : config.inventory.contexts)
        contexts.push_back({{"trace_context", handle}, {"generation", entry.generation},
                            {"share_group", entry.group}, {"trace_share_parent", entry.share}});
    for (const auto& [thread, binding] : config.inventory.current)
        bindings.push_back({{"thread", thread}, {"trace_context", binding.context},
                            {"trace_draw_surface", binding.draw}, {"trace_read_surface", binding.read}});
    const auto surface = saveSurface(staging.path / "surface.bin", minor);
    if (config.terminal)
        require(surface.at("status") == "serialized", "Terminal draw requires an exact default framebuffer");
    const auto bufferPath = staging.path / "buffers.bin";
    const auto imagePath = staging.path / "images.bin";
    std::ofstream output(bufferPath, std::ios::binary);
    require(bool(output), "Cannot open checkpoint buffer payload");
    BufferStaging readback;
    ImagePayload images(imagePath);
    std::optional<ProgramPayload> programs;
    if (!config.terminal) programs.emplace(staging.path / "programs.bin");
    uint64_t storedBytes = 0;
    double imageMs = 0;
    for (const auto& [key, identity] : config.inventory.objects) {
        const auto& type = objectClasses[key.type];
        Json record{{"trace_name", key.name}, {"generation_call", identity.generation},
                    {type.shared ? "share_group" : "context_generation", key.scope}};
        if (key.scope != (type.shared ? context->group : context->generation)) {
            record["status"] = "different_context_or_share_group";
        } else {
            const GLuint object = identity.native;
            const bool live = object && type.live(object);
            record["status"] = live ? "live" : object ? "reserved_or_deleted" : "unmapped";
            const bool mappingConflict = live && object != type.mapped(key.name);
            if (mappingConflict) record["trace_mapping_conflict"] = true;
            if (live && key.type == Program && programs) programs->append(record, object, mappingConflict);
            if (live && key.type == Texture) {
                const auto imageStart = Clock::now();
                describeTexture(record, object, context->group);
                if (minor >= 2) images.append(record, object);
                imageMs += elapsed(imageStart);
            }
            if (live && key.type == Renderbuffer) describeRenderbuffer(record, object);
            if (key.type == Buffer && live) {
                glBindBuffer(GL_COPY_READ_BUFFER, object);
                GLint64 bytes = 0;
                GLint usage = 0, mapped = 0, immutable = 0, flags = 0;
                glGetBufferParameteri64v(GL_COPY_READ_BUFFER, GL_BUFFER_SIZE, &bytes);
                glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_USAGE, &usage);
                glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_MAPPED, &mapped);
                glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_IMMUTABLE_STORAGE, &immutable);
                const auto storageError = glGetError();
                require(storageError == GL_NO_ERROR || storageError == GL_INVALID_ENUM, "Buffer storage query failed");
                if (immutable) glGetBufferParameteriv(GL_COPY_READ_BUFFER, GL_BUFFER_STORAGE_FLAGS, &flags);
                checkGl("Query checkpoint buffer");
                require(bytes >= 0 && uint64_t(bytes) <= maxBufferBytes &&
                        uint64_t(bytes) <= maxStorageBytes - storedBytes, "Checkpoint buffer payload exceeds limit");
                if (mapped) {
                    record["status"] = "mapped_buffer_unsupported";
                } else {
                    Json storage = record;
                    storage.update({{"offset", storedBytes}, {"bytes", bytes}, {"usage", usage},
                                    {"immutable", bool(immutable)}, {"storage_flags", flags}});
                    readback.read(object, bytes, [&](const void* data, size_t size) {
                        storage["sha256"] = hashBytes(data, size);
                        if (size) output.write(static_cast<const char*>(data), size);
                        require(bool(output), "Cannot write checkpoint buffer payload");
                    });
                    buffers.push_back(std::move(storage));
                    storedBytes += bytes;
                }
            }
        }
        inventory[type.name].push_back(std::move(record));
    }
    checkGl("Inventory checkpoint object names");
    output.close();
    require(bool(output) && fs::file_size(bufferPath) == storedBytes, "Checkpoint buffer payload length mismatch");
    const double bufferMs = elapsed(boundaryStarted);
    const auto imagePayload = images.finish(imagePath);
    const auto window = writeWindow(config, first, staging.path / "window.trace");
    validateWindow(staging.path / "window.trace", window);
    const auto bufferHash = hashFile(bufferPath, maxStorageBytes);
    const auto sourceHash = hashFile(config.input, 16ull << 30);
    struct stat source{};
    require(stat(config.input.c_str(), &source) == 0 && source.st_dev == config.source.st_dev &&
            source.st_ino == config.source.st_ino && source.st_size == config.source.st_size &&
            source.st_ctim.tv_sec == config.source.st_ctim.tv_sec && source.st_ctim.tv_nsec == config.source.st_ctim.tv_nsec,
            "Checkpoint source changed during export");
    if (const auto* expected = std::getenv("GFX_GLES_TRACE_SHA")) {
        require(sourceHash == expected, "Checkpoint source checksum mismatch");
    }
    Json manifest{
        {"schema", schema}, {"restorable", false}, {"fallback", "full_history"},
        {"driver", driver}, {"major", major}, {"minor", minor},
        {"runner_sha256", hashFile("/proc/self/exe", maxWindowBytes)},
        {"source_trace_sha256", sourceHash},
        {"thread", first.thread_id}, {"contexts", std::move(contexts)}, {"bindings", std::move(bindings)},
        {"objects", std::move(inventory)},
        {"unresolved_operations", config.inventory.unresolved},
        {"components", {{"window", window}, {"images", imagePayload}, {"surface", surface}, {"buffers", {{"bytes", storedBytes},
                                                           {"sha256", bufferHash}, {"records", std::move(buffers)}}}}},
        {"preparation", {{"prefix_calls", config.inventory.prefixCalls},
                         {"prefix_frames", config.inventory.prefixSwaps}, {"inventory_and_storage_ms", bufferMs},
                         {"image_readback_ms", imageMs},
                         {"elapsed_ms", elapsed(config.started)}}}
    };
    if (programs) manifest["components"]["programs"] = programs->finish();
    if (config.terminal) manifest["terminal_draw"] = std::move(terminal);
    const auto content = manifest.dump();
    manifest["manifest_sha256"] = hashBytes(content.data(), content.size());
    const auto serialized = manifest.dump(2);
    require(serialized.size() < maxManifestBytes, "Checkpoint manifest exceeds byte limit");
    std::ofstream manifestFile(staging.path / "manifest.json", std::ios::binary);
    manifestFile << serialized << '\n';
    manifestFile.close();
    require(bool(manifestFile), "Cannot write checkpoint component manifest");
    staging.publish(config.output);
}

void validateObjectPayload(const fs::path& path, const Json& payload, uint64_t entryLimit) {
    const auto bytes = payload.at("bytes").get<uint64_t>();
    if (fs::file_size(path) != bytes || hashFile(path, maxStorageBytes) != payload.at("sha256"))
        throw std::runtime_error("Checkpoint payload checksum mismatch for " + path.filename().string());
    const auto& records = payload.at("records");
    require(records.is_array() && records.size() <= maxObjects, "Invalid checkpoint object records");
    uint64_t offset = 0;
    std::set<unsigned> names;
    for (const auto& record : records) {
        const auto size = record.at("bytes").get<uint64_t>();
        const auto name = record.at("trace_name").get<unsigned>();
        require(record.at("offset") == offset && size <= entryLimit && size <= bytes - offset &&
                name && names.insert(name).second, "Invalid checkpoint object extent or identity");
        offset += size;
    }
    require(offset == bytes, "Checkpoint object records do not cover payload");
}

unsigned restorePrograms(const fs::path& path, const Json& records) {
    std::ifstream input(path, std::ios::binary);
    std::vector<uint8_t> binary;
    unsigned restored = 0;
    for (const auto& record : records) {
        binary.resize(record.at("bytes").get<size_t>());
        require(!binary.empty(), "Empty checkpoint program executable");
        input.read(reinterpret_cast<char*>(binary.data()), binary.size());
        require(bool(input) && hashBytes(binary.data(), binary.size()) == record.at("sha256"),
                "Checkpoint program executable checksum mismatch");
        const auto program = glCreateProgram();
        glProgramParameteri(program, GL_PROGRAM_SEPARABLE, record.at("separable").get<bool>());
        glProgramBinary(program, record.at("format").get<GLenum>(), binary.data(), GLsizei(binary.size()));
        GLint linked = 0, separable = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        glGetProgramiv(program, GL_PROGRAM_SEPARABLE, &separable);
        const auto original = record.at("trace_name").get<GLuint>();
        if (!linked || (separable != 0) != record.at("separable").get<bool>() ||
            programInterface(program) != record.at("interface_counts").get<ProgramInterface>())
            throw std::runtime_error("Reconstructed program executable or interface differs for trace program " +
                                     std::to_string(original));
        checkGl("Load reconstructed program executable");
        gfxGlesCheckpointBindProgramName(original, program);
        ++restored;
    }
    return restored;
}

void validateImages(const fs::path& path, const Json& images) {
    const auto bytes = images.at("bytes").get<uint64_t>();
    require(fs::file_size(path) == bytes && hashFile(path, maxStorageBytes) == images.at("sha256"),
            "Checkpoint image payload checksum mismatch");
    const auto& records = images.at("records");
    require(records.is_array() && records.size() <= maxImages, "Invalid checkpoint image records");
    uint64_t offset = 0;
    std::set<std::tuple<unsigned, int, int>> subresources;
    for (const auto& record : records) {
        const auto image = imageDescriptor(record);
        const auto size = record.at("bytes").get<uint64_t>();
        const auto name = record.at("trace_name").get<unsigned>();
        require(name && record.at("offset") == offset && size && size <= bytes - offset &&
                size == CheckpointImageReadback::bytes(image) && image.level >= 0 && image.slice >= 0 &&
                subresources.emplace(name, image.level, image.slice).second, "Invalid checkpoint image extent or identity");
        offset += size;
    }
    require(offset == bytes, "Checkpoint image records do not cover payload");
}

struct WholeTexture {
    GLenum target;
    int levels;
    std::array<int, 3> extent;
    GLenum format;
    const Json* parameters;
    GLuint name = 0;
};

std::map<unsigned, WholeTexture> wholeTextures(const Json& textures, const Json& records) {
    std::map<unsigned, std::vector<const Json*>> images;
    for (const auto& record : records) images[record.at("trace_name").get<unsigned>()].push_back(&record);
    std::map<unsigned, WholeTexture> result;
    for (const auto& texture : textures) {
        const auto name = texture.at("trace_name").get<unsigned>();
        const auto found = images.find(name);
        const auto levels = texture.value("immutable_levels", 0);
        if (found == images.end() || levels < 1 || levels > 32 || texture.value("trace_mapping_conflict", false)) continue;
        const auto target = texture.at("target").get<GLenum>();
        const auto& subresources = texture.at("subresources");
        const unsigned faces = target == GL_TEXTURE_CUBE_MAP ? 6 : 1;
        if (subresources.size() != size_t(levels) * faces || !texture.contains("parameters")) continue;
        const auto base = std::find_if(subresources.begin(), subresources.end(), [](const Json& level) {
            return level.at("level") == 0 && level.at("face") == 0;
        });
        if (base == subresources.end()) continue;
        const auto extent = base->at("extent").get<std::array<int, 3>>();
        const auto format = base->at("internal_format").get<GLenum>();
        const bool volume = target == GL_TEXTURE_3D;
        const bool layered = volume || target == GL_TEXTURE_2D_ARRAY;
        size_t slices = 0;
        bool covered = true;
        for (const auto& subresource : subresources) {
            const auto level = subresource.at("level").get<int>();
            if (level < 0 || level >= levels) {
                covered = false;
                break;
            }
            const std::array<int, 3> dims{std::max(1, extent[0] >> level), std::max(1, extent[1] >> level),
                                         volume ? std::max(1, extent[2] >> level) : extent[2]};
            const auto count = layered ? dims[2] : 1;
            covered &= subresource.at("internal_format") == format && subresource.at("extent") == Json(dims) &&
                       subresource.value("serialized_slices", 0) == count;
            slices += count;
        }
        if (!covered || slices != found->second.size()) continue;
        for (const auto* image : found->second) {
            const auto info = imageDescriptor(*image);
            const auto count = volume ? std::max(1, extent[2] >> std::min(info.level, 31)) : layered ? extent[2] : int(faces);
            covered &= info.level < levels && info.slice < count && image->at("target") == target &&
                       image->at("generation_call") == texture.at("generation_call") &&
                       image->at("share_group") == texture.at("share_group") && info.format == format &&
                       info.width == std::max(1, extent[0] >> std::min(info.level, 31)) &&
                       info.height == std::max(1, extent[1] >> std::min(info.level, 31));
        }
        if (covered) result.emplace(name, WholeTexture{target, levels, extent, format, &texture.at("parameters")});
    }
    return result;
}

size_t verifyImages(const fs::path& path, const Json& records, const Json& textures) {
    CheckpointImageReadback readback;
    std::ifstream input(path, std::ios::binary);
    std::vector<uint8_t> expected, actual;
    auto whole = wholeTextures(textures, records);
    auto read = [&](const Json& record) {
        expected.resize(record.at("bytes").get<size_t>());
        input.read(reinterpret_cast<char*>(expected.data()), expected.size());
        require(bool(input) && hashBytes(expected.data(), expected.size()) == record.at("sha256"),
                "Checkpoint image record checksum mismatch");
    };
    auto mismatch = [](const Json& record) {
            throw std::runtime_error("Reconstructed texture bytes differ for trace name " +
                                     std::to_string(record.at("trace_name").get<unsigned>()) +
                                     ", format " + std::to_string(record.at("internal_format").get<unsigned>()) +
                                     ", level " + std::to_string(record.at("level").get<int>()) +
                                     ", slice " + std::to_string(record.at("slice").get<int>()));
    };
    for (const auto& record : records) {
        read(record);
        const auto original = record.at("trace_name").get<unsigned>();
        const auto found = whole.find(original);
        auto image = imageDescriptor(record);
        if (found == whole.end()) {
            if (!readback.verify(image, expected, actual)) mismatch(record);
            continue;
        }
        auto& texture = found->second;
        if (!texture.name) {
            glGenTextures(1, &texture.name);
            glBindTexture(texture.target, texture.name);
            textureCopyParameters(texture.target);
            const auto [width, height, depth] = texture.extent;
            if (texture.target == GL_TEXTURE_2D_ARRAY || texture.target == GL_TEXTURE_3D)
                glTexStorage3D(texture.target, texture.levels, texture.format, width, height, depth);
            else
                glTexStorage2D(texture.target, texture.levels, texture.format, width, height);
            checkGl("Allocate reconstructed texture");
        }
        if (!readback.upload(texture.name, texture.target, image, expected)) mismatch(record);
    }
    // Read all levels after upload so a write to the wrong mip/layer/face is
    // detected even if another record subsequently overwrote that storage.
    for (const auto& record : records) {
        const auto original = record.at("trace_name").get<unsigned>();
        const auto found = whole.find(original);
        if (found == whole.end()) continue;
        const auto& texture = found->second;
        input.seekg(record.at("offset").get<uint64_t>());
        read(record);
        if (!readback.read(texture.name, texture.target, imageDescriptor(record), actual) || actual != expected) mismatch(record);
    }
    for (const auto& [original, texture] : whole) {
        glBindTexture(texture.target, texture.name);
        for (auto param : textureIntegerParameters)
            glTexParameteri(texture.target, param, texture.parameters->at(std::to_string(param)).get<GLint>());
        for (auto param : textureFloatParameters)
            glTexParameterf(texture.target, param, texture.parameters->at(std::to_string(param)).get<GLfloat>());
        checkGl("Restore reconstructed texture parameters");
        gfxGlesCheckpointBindTextureName(original, texture.name);
    }
    return whole.size();
}

std::array<int, 2> validateSurface(const fs::path& path, const Json& surface) {
    if (surface.at("status") != "serialized") return {0, 0};
    const auto width = surface.at("width").get<int>();
    const auto height = surface.at("height").get<int>();
    const auto bytes = CheckpointImageReadback::bytes({GL_RGBA8, width, height, 0, 0, false});
    require(bytes && surface.at("bytes") == 2 * bytes && fs::file_size(path) == 2 * bytes &&
            hashFile(path, maxStorageBytes) == surface.at("sha256"), "Checkpoint surface checksum or extent mismatch");
    return {width, height};
}

void verifySurface(const fs::path& path, int width, int height) {
    CheckpointImageReadback readback;
    std::array<std::vector<uint8_t>, 2> expected;
    std::ifstream input(path, std::ios::binary);
    {
        SurfaceImages upload(width, height);
        for (size_t i = 0; i < expected.size(); ++i) {
            const auto descriptor = upload.descriptor(i);
            expected[i].resize(CheckpointImageReadback::bytes(descriptor));
            input.read(reinterpret_cast<char*>(expected[i].data()), expected[i].size());
            require(bool(input) && readback.upload(upload.texture(i), GL_TEXTURE_2D, descriptor, expected[i]),
                    "Cannot upload checkpoint default framebuffer plane");
        }
        upload.blit(true);
    }
    SurfaceImages rebuilt(width, height);
    rebuilt.blit(false);
    std::vector<uint8_t> actual;
    for (size_t i = 0; i < expected.size(); ++i)
        require(readback.read(rebuilt.texture(i), GL_TEXTURE_2D, rebuilt.descriptor(i), actual) && actual == expected[i],
                i == 0 ? "Reconstructed default framebuffer color differs" : "Reconstructed default framebuffer depth/stencil differs");
}

unsigned replayTerminalWindow(const fs::path& input, const Json& window, glws::Drawable& drawable,
                              const fs::path& output) {
    trace::Parser parser;
    require(parser.open(input.c_str()), "Cannot reopen terminal draw window");
    const auto& calls = window.at("calls");
    require(calls.size() >= 2 && calls.size() <= 64, "Invalid terminal draw window count");
    require(fs::create_directory(output) && fs::create_directory(output / "draw") && fs::create_directory(output / "frame"),
            "Terminal draw output directory must be new");
    for (size_t i = 0; i < calls.size(); ++i) {
        const bool first = i == 0;
        const bool last = i + 1 == calls.size();
        std::unique_ptr<trace::Call> call(parser.parse_call());
        require(call && terminalDrawCall(*call, first, last), "Uncovered recorded terminal draw command");
        call->no = calls.at(i).get<unsigned>();
        if (first) {
            auto state = pipelineState(*call);
            captureBuffers(*call, state, (output / "draw").c_str());
            glDrawElements(call->arg(0).toUInt(), call->arg(1).toUInt(), call->arg(2).toUInt(),
                           reinterpret_cast<const void*>(call->arg(3).toUInt()));
            checkGl("Execute reconstructed terminal draw");
            setenv("GFX_GLES_RESOURCES", "1", 1);
            inspect(*call, (output / "draw").c_str());
            std::ofstream metadata(output / "draw" / "pipeline.json");
            metadata << state.dump(2);
        } else if (last) {
            drawable.swapBuffers();
            setenv("GFX_GLES_RESOURCES", "0", 1);
            inspect(*call, (output / "frame").c_str());
        } else if (std::strcmp(call->name(), "glDisable") == 0) {
            glDisable(call->arg(0).toUInt());
        } else if (std::strcmp(call->name(), "glFlush") == 0) {
            glFlush();
        } else {
            require(eglGetCurrentContext() != EGL_NO_CONTEXT, "Reconstructed EGL context is missing");
        }
    }
    require(std::unique_ptr<trace::Call>(parser.parse_call()) == nullptr, "Extra commands in terminal draw window");
    return calls.size();
}

void restoreComponents(const fs::path& root, const fs::path& replayOutput = {}) {
    const auto started = Clock::now();
    require(fs::canonical(root).extension() != ".partial", "Checkpoint staging directories cannot be restored");
    const auto path = root / "manifest.json";
    require(fs::file_size(path) <= maxManifestBytes, "Checkpoint manifest exceeds limit");
    std::ifstream manifestFile(path, std::ios::binary);
    auto manifest = Json::parse(manifestFile);
    const auto checksum = manifest.at("manifest_sha256");
    manifest.erase("manifest_sha256");
    const auto content = manifest.dump();
    require(hashBytes(content.data(), content.size()) == checksum, "Checkpoint manifest checksum mismatch");
    require(manifest.at("schema") == schema && manifest.at("restorable") == false &&
            manifest.at("runner_sha256") == hashFile("/proc/self/exe", maxWindowBytes),
            "Incompatible checkpoint component schema or runner");
    if (!replayOutput.empty()) require(manifest.contains("terminal_draw"), "Checkpoint lacks runnable terminal draw state");
    const auto& components = manifest.at("components");
    const auto& buffers = components.at("buffers");
    const auto& images = components.at("images");
    const auto bufferPath = root / "buffers.bin";
    const auto imagePath = root / "images.bin";
    const auto surfacePath = root / "surface.bin";
    validateWindow(root / "window.trace", components.at("window"));
    validateObjectPayload(bufferPath, buffers, maxBufferBytes);
    validateImages(imagePath, images);
    const auto programs = components.find("programs");
    const auto programPath = root / "programs.bin";
    if (programs != components.end()) validateObjectPayload(programPath, *programs, maxProgramBytes);
    const auto [surfaceWidth, surfaceHeight] = validateSurface(surfacePath, components.at("surface"));
    const auto minor = manifest.at("minor").get<unsigned>();
    require(manifest.at("major") == 3 && minor >= 1 && minor <= 2, "Unsupported checkpoint GLES version");
    const auto validated = Clock::now();
    glws::init();
    const glws::Profile profile(glfeatures::API_GLES, 3, minor);
    std::unique_ptr<glws::Visual> visual(glws::createVisual(false, 0, profile));
    std::unique_ptr<glws::Drawable> drawable(glws::createDrawable(visual.get(), std::max(1, surfaceWidth), std::max(1, surfaceHeight)));
    std::unique_ptr<glws::Context> context(glws::createContext(visual.get()));
    require(glws::makeCurrent(drawable.get(), context.get()), "Cannot make checkpoint EGL context current");
    require(driverIdentity() == manifest.at("driver"), "Checkpoint driver identity mismatch");
    unsigned restored = 0;
    {
        BufferStaging readback;
        std::ifstream input(bufferPath, std::ios::binary);
        std::vector<uint8_t> bytes;
        for (const auto& record : buffers.at("records")) {
            bytes.resize(record.at("bytes").get<size_t>());
            if (!bytes.empty()) input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
            require(bool(input) && hashBytes(bytes.data(), bytes.size()) == record.at("sha256"),
                    "Checkpoint buffer record checksum mismatch");
            GLuint object = 0;
            glGenBuffers(1, &object);
            glBindBuffer(GL_COPY_WRITE_BUFFER, object);
            if (record.at("immutable").get<bool>())
                glBufferStorageEXT(GL_COPY_WRITE_BUFFER, bytes.size(), bytes.data(), record.at("storage_flags").get<GLbitfield>());
            else
                glBufferData(GL_COPY_WRITE_BUFFER, bytes.size(), bytes.data(), record.at("usage").get<GLenum>());
            checkGl("Allocate reconstructed buffer");
            const auto original = record.at("trace_name").get<unsigned>();
            gfxGlesCheckpointBindBufferName(original, object);
            readback.read(gfxGlesCheckpoint_buffer(original), bytes.size(), [&](const void* data, size_t size) {
                require(hashBytes(data, size) == record.at("sha256"), "Reconstructed buffer bytes differ");
            });
            ++restored;
        }
    }
    const auto imageRestoreStart = Clock::now();
    const auto rebuiltTextures = verifyImages(imagePath, images.at("records"), manifest.at("objects").value("texture", Json::array()));
    if (surfaceWidth) verifySurface(surfacePath, surfaceWidth, surfaceHeight);
    const auto imageRestoreMs = elapsed(imageRestoreStart);
    const auto programRestoreStart = Clock::now();
    const auto rebuiltPrograms = programs == components.end() ? 0u : restorePrograms(programPath, programs->at("records"));
    const auto programRestoreMs = elapsed(programRestoreStart);
    unsigned executed = 0;
    if (!replayOutput.empty()) {
        require(surfaceWidth, "Terminal draw replay lacks the default framebuffer");
        restoreTerminalDraw(manifest.at("terminal_draw"));
        executed = replayTerminalWindow(root / "window.trace", components.at("window"), *drawable, replayOutput);
    }
    glws::makeCurrent(nullptr, nullptr);
    context.reset();
    drawable.reset();
    visual.reset();
    glws::cleanup();
    const Json result{{"schema", schema}, {"pid", getpid()}, {"buffers_reconstructed", restored},
                      {"buffer_bytes_verified", buffers.at("bytes")}, {"window_calls_validated", components.at("window").at("calls").size()},
                      {"texture_slices_reconstructed", images.at("records").size()}, {"texture_bytes_verified", images.at("bytes")},
                      {"texture_objects_reconstructed", rebuiltTextures}, {"default_framebuffer_verified", surfaceWidth != 0},
                      {"default_framebuffer_bytes", components.at("surface").value("bytes", uint64_t{0})},
                      {"texture_verification_ms", imageRestoreMs},
                      {"programs_reconstructed", rebuiltPrograms}, {"program_restore_ms", programRestoreMs},
                      {"startup_calls_executed", 0}, {"window_calls_executed", executed},
                      {"validation_ms", std::chrono::duration<double, std::milli>(validated - started).count()},
                      {"restore_ms", elapsed(validated)}};
    std::puts(result.dump().c_str());
}
}

int checkpointMain(int& argc, char** argv) {
    if (argc < 2) return -1;
    const std::string_view command(argv[1]);
    try {
        if (command == "--checkpoint-verify-components") {
            require(argc == 3, "Usage: --checkpoint-verify-components BUNDLE");
            restoreComponents(argv[2]);
            return 0;
        }
        if (command == "--checkpoint-replay-terminal-draw") {
            require(argc == 4, "Usage: --checkpoint-replay-terminal-draw BUNDLE OUTPUT");
            restoreComponents(argv[2], argv[3]);
            return 0;
        }
        if (command == "--checkpoint-export-components" || command == "--checkpoint-export-terminal-draw") {
            require(argc == 6, "Usage: --checkpoint-export-components TRACE BEFORE LAST BUNDLE");
            fs::path input(argv[2]);
            const auto first = callNumber(argv[3]);
            const auto last = callNumber(argv[4]);
            require(first <= last && fs::is_regular_file(input), "Invalid checkpoint input or window");
            preparation = std::make_unique<Preparation>();
            preparation->input = std::move(input);
            require(stat(preparation->input.c_str(), &preparation->source) == 0, "Cannot stat checkpoint input");
            preparation->output = fs::weakly_canonical(fs::path(argv[5]));
            require(preparation->output.extension() != ".partial",
                    "Checkpoint output cannot use the staging directory suffix");
            require(!fs::exists(preparation->output) && !fs::exists(preparation->output.string() + ".partial"),
                    "Checkpoint output or staging already exists");
            preparation->first = first;
            preparation->last = last;
            preparation->terminal = command == "--checkpoint-export-terminal-draw";
            require(!preparation->terminal || (first < last && last - first < 64), "Invalid terminal draw window bounds");
            unsetenv("GFX_GLES_SESSION");
            unsetenv("GFX_GLES_SELECT_CALL");
            static char headless[] = "--headless";
            argv[1] = headless;
            argv[3] = nullptr;
            argc = 3;
            // The compiler and retracer must see the same canonical invocation.
            return -1;
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "checkpoint_components_failed: %s\n", error.what());
        return 2;
    }
    return -1;
}

bool checkpointTracking() {
    return bool(preparation);
}

unsigned checkpointShareGroup(unsigned thread) {
    if (!preparation) return 0;
    const auto* context = preparation->inventory.forThread(thread);
    return context ? context->group : 0;
}

void checkpointParser(trace::AbstractParser* parser) {
    if (preparation) preparation->parser = parser;
}

void checkpointObserve(const trace::Call& call) {
    if (!preparation) return;
    try {
        preparation->inventory.record(call);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "checkpoint_components_failed: %s\n", error.what());
        std::exit(2);
    }
}

void checkpointBoundary(trace::Call& call) {
    if (!preparation) return;
    if (call.no < preparation->first) {
        // A later boundary may reference storage last written by this context.
        if ((std::strcmp(call.name(), "eglMakeCurrent") == 0 ||
             std::strcmp(call.name(), "eglDestroyContext") == 0) &&
            eglGetCurrentContext() != EGL_NO_CONTEXT) glFinish();
        return;
    }
    try {
        require(call.no == preparation->first && preparation->parser, "Checkpoint boundary call is absent");
        exportComponents(*preparation, call);
        std::exit(0);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "checkpoint_components_failed: %s\n", error.what());
        std::exit(2);
    }
}

void checkpointFinish() {
    if (!preparation) return;
    std::fprintf(stderr, "checkpoint_components_failed: Trace ended before the checkpoint boundary\n");
    std::exit(2);
}
}
