#include "convert/rdc_to_trace.h"
#include "convert/rdc_structured.h"
#include "core/rdc_decoder.h"
#include "core/log.h"
#include "trace_writer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <sstream>

namespace gfx {
namespace {
using namespace rdc;
using Id = uint32_t;
using Clock = std::chrono::steady_clock;
constexpr unsigned kArrayBuffer = 0x8892, kElementBuffer = 0x8893;
constexpr unsigned kFramebuffer = 0x8d40, kDrawFramebuffer = 0x8ca9, kReadFramebuffer = 0x8ca8;
constexpr unsigned kTexture2D = 0x0de1, kTexture3D = 0x806f, kTextureCube = 0x8513, kTextureArray = 0x8c1a;
constexpr unsigned kTextureBuffer = 0x8c2a, kCubePositiveX = 0x8515, kTexture0 = 0x84c0;
constexpr unsigned kMaxExtent = 16384;
constexpr uint64_t kUnboundVertexOffset = 0xdeadbeef;

enum class Object { Buffer, Texture, Framebuffer, VertexArray, Sampler, Shader, Program };

uint64_t UInt(const Element& node, std::string_view key) {
    return Unsigned(node.Field(key).text);
}
Id Name(const Element& node, std::string_view key) {
    const auto& field = node.Field(key);
    Require(field.tag == "ResourceId", "Expected RenderDoc resource ID for " + std::string(key));
    const auto number = Unsigned(field.text);
    Require(number <= UINT32_MAX, "Resource ID is outside the replay name range");
    return static_cast<Id>(number);
}
bool Enabled(const Element& node, std::string_view key) {
    const auto val = node.Field(key).Value();
    if (val.is_boolean()) return val.get<bool>();
    Require(val == 0 || val == 1, "Invalid GL Boolean");
    return val == 1;
}
Json Pointer(uint64_t value) { return {{"pointer", value}}; }
Json Array(std::initializer_list<Json> items) { return Json::array_t(items); }

class Calls {
public:
    explicit Calls(const std::filesystem::path& file) {
        Require(writer_.open(file.string().c_str(), 6, {}), "Could not open the staged apitrace");
    }
    void Close() { writer_.close(); }
    unsigned Count() const { return count_; }
    unsigned Write(const std::string& name, std::string_view argumentNames, const Json& arguments,
                   const Json& result = nullptr, std::unique_ptr<trace::Blob> blob = {}) {
        Require(count_ < 200000, "Native call limit exceeded");
        Require(arguments.is_array(), "Internal native call arguments must be an array");
        auto [it, inserted] = signatures_.try_emplace(name);
        auto& signature = it->second;
        if (inserted) {
            std::istringstream names{std::string(argumentNames)};
            for (std::string word; names >> word;) signature.names.push_back(std::move(word));
            for (const auto& word : signature.names) signature.pointers.push_back(word.c_str());
            signature.format = {static_cast<unsigned>(signatures_.size() + 1024), it->first.c_str(),
                                static_cast<unsigned>(signature.names.size()), signature.pointers.data()};
        }
        Require(arguments.size() == signature.names.size(), "Internal signature mismatch for " + name);
        trace::Call call(&signature.format, 0, 0);
        for (size_t i = 0; i < arguments.size(); ++i) {
            if (blob && (signature.names[i] == "data" || signature.names[i] == "pixels"))
                call.args[i].value = blob.release();
            else call.args[i].value = Value(arguments[i]);
        }
        Require(!blob, "Internal transfer signature is missing its blob argument");
        if (!result.is_null()) call.ret = Value(result);
        writer_.writeCall(&call);
        return count_++;
    }

private:
    static trace::Value* Value(const Json& value) {
        if (value.is_boolean()) return new trace::Bool(value.get<bool>());
        if (value.is_number_unsigned()) return new trace::UInt(value.get<uint64_t>());
        if (value.is_number_integer()) {
            const auto number = value.get<int64_t>();
            if (number < 0) return new trace::SInt(number);
            return new trace::UInt(static_cast<uint64_t>(number));
        }
        if (value.is_number_float()) {
            const auto number = value.get<double>();
            Require(!std::isfinite(number) || std::abs(number) <= std::numeric_limits<float>::max(),
                    "Trace float is out of range");
            return new trace::Float(static_cast<float>(number));
        }
        if (value.is_string()) {
            const auto& string = value.get_ref<const std::string&>();
            Require(string.find('\0') == std::string::npos, "Trace strings cannot contain NUL");
            auto buffer = std::make_unique<char[]>(string.size() + 1);
            std::memcpy(buffer.get(), string.c_str(), string.size() + 1);
            return new trace::String(buffer.release());
        }
        if (value.is_array()) {
            auto array = std::make_unique<trace::Array>(value.size());
            for (size_t i = 0; i < value.size(); ++i) array->values[i] = Value(value[i]);
            return array.release();
        }
        if (value.is_object()) return new trace::Pointer(value.at("pointer").get<uint64_t>());
        Require(value.is_null(), "Unsupported native call value");
        return new trace::Null();
    }
    struct Signature {
        std::vector<std::string> names;
        std::vector<const char*> pointers;
        trace::FunctionSig format{};
    };
    std::map<std::string, Signature> signatures_;
    trace::Writer writer_;
    unsigned count_ = 0;
};

class Frame {
public:
    Frame(const std::filesystem::path& directory, Clock::time_point deadline, const std::atomic_bool* cancel,
          const std::vector<RdcVertexLayoutRepair>& repairs)
        : blobs_(directory / "capture.zip", cancel), calls_(directory / "output.trace"),
          deadline_(deadline), cancel_(cancel) {
        for (const auto& repair : repairs)
            Require(repairs_.emplace(std::make_pair(repair.vao, repair.attribute), &repair).second,
                    "Duplicate vertex-layout repair");
    }
    Json Convert(const Element& root, const Json& profile);

private:
    struct Buffer {
        uint64_t size = 0;
        std::map<uint64_t, uint64_t> defined;
        void Mark(uint64_t begin, uint64_t bytes);
        bool Has(uint64_t begin, uint64_t bytes) const;
    };
    struct Texture { unsigned target, format, levels, width, height, depth; };
    struct BufferRange { uint64_t offset, bytes; };
    struct VertexFormat {
        uint64_t components, type, relativeOffset;
        bool normalized, integer;
        bool SameLayout(const VertexFormat& other) const {
            return components == other.components && type == other.type &&
                   normalized == other.normalized && integer == other.integer;
        }
    };
    struct RecordedFormat { VertexFormat format; unsigned chunk; };
    struct UnresolvedAttribute { VertexFormat format; uint64_t binding; bool enabled; };
    using VertexKey = std::pair<Id, uint64_t>;

    void LowerChunk(const Element& chunk, bool inFrame);
    void Restore(const Element& contents);
    void RestoreState(const Element& state);
    void RestoreTexture(Id id, const Element& contents);
    void RestoreProgram(Id id, const Element& contents);
    void RestoreSampler(Id id, const Element& state);
    void RestoreVao(Id id, const Element& state);
    void RestoreFbo(Id id, const Element& state);
    void AttachTextureBuffer(Id texture, uint64_t format, Id buffer, std::optional<BufferRange> range);
    void TextureCommand(const std::string& name, const Element& chunk, bool inFrame);
    void BufferCommand(const std::string& name, const Element& chunk, bool inFrame);
    void WriteBufferRange(Id id, uint64_t offset, uint64_t size, const Element& reference, bool inFrame);
    void VertexCommand(const std::string& name, const Element& chunk, bool inFrame);
    void EmitVertexFormat(uint64_t index, const VertexFormat& format);
    void ResolveDrawVertexFormats();
    void Draw(const std::string& name, const Element& chunk);
    void Bootstrap(const Element& init);

    void CheckDeadline() const {
        CheckCancelled(cancel_);
        Require(Clock::now() < deadline_, "RDC conversion timed out");
    }
    void Add(Object kind, Id id) {
        Require(id && objects_[kind].insert(id).second, "Invalid or duplicate resource " + std::to_string(id));
    }
    Id Resolve(Object kind, Id id, bool nullable = false) const {
        if (!id && nullable) return 0;
        const auto names = objects_.find(kind);
        Require(names != objects_.end() && names->second.count(id), "Missing live resource " + std::to_string(id));
        return id;
    }
    void Emit(const std::string& name, std::string_view signature, const Element& chunk);
    void Call(const std::string& name, std::string_view signature, std::initializer_list<Json> args) {
        calls_.Write(name, signature, Array(args));
    }
    void Toggle(unsigned capability, bool on) {
        Call(on ? "glEnable" : "glDisable", "cap", {capability});
    }
    std::unique_ptr<trace::Blob> Blob(const Element& reference, size_t expected, bool nullable = false);
    void ActiveTexture(unsigned unit);
    void BindTexture(unsigned target, Id id);
    void BindVao(Id id);
    void BindBuffer(unsigned target, Id id);
    void BindFbo(unsigned target, Id id);
    void Use(Id program);
    void SetDrawBuffers(Json values);
    Id Fbo(Id name) const { return defaultFramebuffers_.count(name) ? 0 : Resolve(Object::Framebuffer, name, true); }

    Blobs blobs_;
    Calls calls_;
    Clock::time_point deadline_;
    const std::atomic_bool* cancel_;
    std::map<Object, std::set<Id>> objects_;
    std::set<Id> defaultFramebuffers_;
    std::map<Id, const Element*> snapshots_;
    std::map<std::pair<Id, unsigned>, size_t> finalSetupVaoBindings_;
    std::map<Id, std::map<uint64_t, UnresolvedAttribute>> unresolvedAttributes_;
    std::map<VertexKey, RecordedFormat> recordedVertexFormats_;
    std::map<VertexKey, std::pair<Id, uint64_t>> vertexBuffers_;
    std::map<VertexKey, const RdcVertexLayoutRepair*> repairs_;
    Json appliedRepairs_ = Json::array();
    std::map<Id, Buffer> buffers_;
    std::map<Id, Texture> textures_;
    std::map<Id, unsigned> textureTargets_;
    std::map<Id, std::map<int64_t, unsigned>> uniforms_;
    std::map<Id, std::set<Id>> shaders_;
    std::set<Id> sourced_, compiled_, linked_;
    std::map<std::pair<unsigned, unsigned>, Id> boundTextures_;
    std::map<unsigned, Id> boundBuffers_;
    std::map<Id, Id> elementBindings_;
    Id program_ = 0, vao_ = 0, readFbo_ = 0, drawFbo_ = 0;
    unsigned schema_ = 0;
    std::map<Id, unsigned> drawBufferCounts_;
    unsigned textureUnit_ = kTexture0;
    unsigned currentChunk_ = 0;
    bool swapped_ = false;
    Json draws_ = Json::array(), commands_ = Json::array();
};

void Frame::Buffer::Mark(uint64_t begin, uint64_t bytes) {
    Require(begin <= size && bytes <= size - begin, "Buffer update exceeds allocation");
    if (!bytes) return;
    auto end = begin + bytes;
    auto it = defined.lower_bound(begin);
    if (it != defined.begin() && std::prev(it)->second >= begin) --it;
    while (it != defined.end() && it->first <= end) {
        begin = std::min(begin, it->first);
        end = std::max(end, it->second);
        it = defined.erase(it);
    }
    defined.emplace_hint(it, begin, end);
}
bool Frame::Buffer::Has(uint64_t begin, uint64_t bytes) const {
    if (begin > size || bytes > size - begin) return false;
    if (!bytes) return true;
    const auto it = defined.upper_bound(begin);
    return it != defined.begin() && std::prev(it)->second >= begin + bytes;
}

void Frame::Emit(const std::string& name, std::string_view signature, const Element& chunk) {
    auto args = Json::array();
    std::istringstream keys{std::string(signature)};
    for (std::string key; keys >> key;) args.push_back(chunk.Field(key).Value());
    calls_.Write(name, signature, args);
}
std::unique_ptr<trace::Blob> Frame::Blob(const Element& reference, size_t expected, bool nullable) {
    const auto bytes = blobs_.Size(reference);
    Require(bytes == expected || (!bytes && nullable), "Blob length does not match the GLES transfer");
    if (!bytes) return {};
    auto blob = std::make_unique<trace::Blob>(bytes);
    blobs_.Read(reference, blob->buf, bytes);
    return blob;
}

void Frame::ActiveTexture(unsigned unit) {
    Require(unit >= kTexture0 && unit < kTexture0 + 192, "Texture unit out of range");
    if (unit != textureUnit_) Call("glActiveTexture", "texture", {unit});
    textureUnit_ = unit;
}
void Frame::BindTexture(unsigned target, Id id) {
    if (target >= kCubePositiveX && target < kCubePositiveX + 6) target = kTextureCube;
    Require(target == kTexture2D || target == kTexture3D || target == kTextureCube || target == kTextureArray ||
            target == kTextureBuffer,
            "Unsupported GLES texture target");
    Resolve(Object::Texture, id, true);
    if (id) {
        const auto [it, inserted] = textureTargets_.emplace(id, target);
        Require(inserted || it->second == target, "Texture rebound with a different target");
    }
    auto& binding = boundTextures_[{textureUnit_, target}];
    if (binding != id) Call("glBindTexture", "target texture", {target, id});
    binding = id;
}
void Frame::BindVao(Id id) {
    Resolve(Object::VertexArray, id, true);
    if (vao_ != id) Call("glBindVertexArray", "array", {id});
    vao_ = id;
}
void Frame::BindBuffer(unsigned target, Id id) {
    Require(target == kArrayBuffer || target == kElementBuffer || target == kTextureBuffer, "Unsupported buffer binding target");
    Resolve(Object::Buffer, id, true);
    auto& binding = target == kElementBuffer ? elementBindings_[vao_] : boundBuffers_[target];
    if (id != binding) Call("glBindBuffer", "target buffer", {target, id});
    binding = id;
}
void Frame::BindFbo(unsigned target, Id id) {
    const auto framebuffer = Fbo(id);
    Require(target == kFramebuffer || target == kReadFramebuffer || target == kDrawFramebuffer,
            "Unsupported framebuffer binding target");
    if ((target != kReadFramebuffer && drawFbo_ != framebuffer) ||
        (target != kDrawFramebuffer && readFbo_ != framebuffer)) {
        Call("glBindFramebuffer", "target framebuffer", {target, framebuffer});
        if (target != kReadFramebuffer) drawFbo_ = framebuffer;
        if (target != kDrawFramebuffer) readFbo_ = framebuffer;
    }
}
void Frame::Use(Id program) {
    Require(!program || linked_.count(program), "Missing linked program " + std::to_string(program));
    if (program_ != program) Call("glUseProgram", "program", {program});
    program_ = program;
}
void Frame::SetDrawBuffers(Json values) {
    Require(values.is_array() && !values.empty() && values.size() <= 8, "Invalid framebuffer draw buffers");
    while (values.size() > 1 && values.back() == 0) values.erase(values.size() - 1);
    if (drawFbo_ == 0)
        Require(values.size() == 1 && (values[0] == 0 || values[0] == 1029), "Invalid default framebuffer draw buffer");
    else
        for (size_t i = 0; i < values.size(); ++i)
            Require(values[i] == 0 || values[i] == 36064 + i, "Unsupported framebuffer draw-buffer mapping");
    drawBufferCounts_[drawFbo_] = static_cast<unsigned>(values.size());
    Call("glDrawBuffers", "n bufs", {values.size(), values});
}

void Frame::Bootstrap(const Element& init) {
    const auto width = UInt(init, "width"), height = UInt(init, "height");
    Require(width && height && width <= kMaxExtent && height <= kMaxExtent &&
            UInt(init, "multiSamples") == 1 && UInt(init, "isSRGB") == 0 &&
            (schema_ < 0x1d || !Enabled(init, "isYFlipped")) &&
            UInt(init, "colorBits") == 24 && UInt(init, "depthBits") == 24 && UInt(init, "stencilBits") == 8,
            "Unsupported captured EGL surface");
    const auto display = Pointer(1), config = Pointer(2), context = Pointer(3), surface = Pointer(4);
    calls_.Write("eglGetDisplay", "display_id", Array({nullptr}), display);
    calls_.Write("eglInitialize", "dpy major minor", Array({display, Array({1}), Array({5})}), true);
    calls_.Write("eglBindAPI", "api", Array({0x30a0}), true);
    calls_.Write("eglChooseConfig", "dpy attrib_list configs config_size num_config",
                 Array({display, Array({0x3033, 1, 0x3040, 0x40, 0x3024, 8, 0x3023, 8, 0x3022, 8,
                                        0x3025, 24, 0x3026, 8, 0x3038}), Array({config}), 1, Array({1})}), true);
    calls_.Write("eglCreateContext", "dpy config share_context attrib_list",
                 Array({display, config, nullptr, Array({0x3098, 3, 0x30fb, 2, 0x3038})}), context);
    calls_.Write("eglCreatePbufferSurface", "dpy config attrib_list",
                 Array({display, config, Array({0x3057, width, 0x3056, height, 0x3038})}), surface);
    calls_.Write("eglMakeCurrent", "dpy draw read ctx", Array({display, surface, surface, context}), true);
}

struct PixelFormat { unsigned format, type, bytes; };
const std::map<unsigned, PixelFormat> kPixelFormats{
    {32856, {6408, 5121, 4}}, {35907, {6408, 5121, 4}}, {35898, {6407, 35899, 4}},
    {32857, {6408, 33640, 4}}, {35056, {34041, 34042, 4}}, {33190, {6402, 5125, 4}},
    {34842, {6408, 5131, 8}}, {33326, {6403, 5126, 4}}, {33321, {6403, 5121, 1}},
    {33323, {33319, 5121, 2}}, // GL_RG8, GL_RG, GL_UNSIGNED_BYTE
    {33325, {6403, 5131, 2}},  // GL_R16F, GL_RED, GL_HALF_FLOAT
};

uint64_t BlockBytes(unsigned format, uint64_t width, uint64_t height, uint64_t depth) {
    if (format >= 0x9270 && format <= 0x9279) {
        const auto bytes = format == 0x9272 || format == 0x9273 || format >= 0x9278 ? 16 : 8;
        return ((width + 3) / 4) * ((height + 3) / 4) * depth * bytes;
    }
    constexpr std::pair<unsigned, unsigned> blocks[] = {
        {4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6}, {8, 8},
        {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12},
    };
    const auto base = format >= 0x93d0 ? 0x93d0u : 0x93b0u;
    if (format < base || format - base >= std::size(blocks)) return 0;
    const auto [x, y] = blocks[format - base];
    return ((width + x - 1) / x) * ((height + y - 1) / y) * depth * 16;
}

void Frame::AttachTextureBuffer(Id texture, uint64_t format, Id buffer, std::optional<BufferRange> range) {
    // Sized color formats accepted by GLES 3.2 buffer textures.
    static const std::set<uint64_t> formats{
        0x8229, 0x822d, 0x822e, 0x8231, 0x8233, 0x8235, 0x8232, 0x8234, 0x8236, // R
        0x822b, 0x822f, 0x8230, 0x8237, 0x8239, 0x823b, 0x8238, 0x823a, 0x823c, // RG
        0x8815, 0x8d83, 0x8d71,                                                 // RGB
        0x8058, 0x881a, 0x8814, 0x8d8e, 0x8d88, 0x8d82, 0x8d7c, 0x8d76, 0x8d70, // RGBA
    };
    Require(formats.count(format), "Unsupported GLES buffer texture format");
    Resolve(Object::Buffer, buffer, true);
    if (range && buffer) {
        const auto allocation = buffers_.find(buffer);
        Require(allocation != buffers_.end() && range->bytes && range->offset <= allocation->second.size &&
                range->bytes <= allocation->second.size - range->offset, "Buffer texture range exceeds its backing allocation");
    }
    BindTexture(kTextureBuffer, texture);
    if (range && buffer)
        Call("glTexBufferRange", "target internalformat buffer offset size",
             {kTextureBuffer, format, buffer, range->offset, range->bytes});
    else
        Call("glTexBuffer", "target internalformat buffer", {kTextureBuffer, format, buffer});
}

void Frame::TextureCommand(const std::string& name, const Element& chunk, bool inFrame) {
    const auto id = Name(chunk, "texture");
    const auto target = UInt(chunk, "target");
    Require(id && target <= UINT32_MAX, "Invalid texture command target");
    const bool ranged = name == "glTexBufferRange" || name == "glTexBufferRangeEXT" || name == "glTexBufferRangeOES";
    if (ranged || name == "glTexBuffer" || name == "glTexBufferEXT" || name == "glTexBufferOES") {
        Require(target == kTextureBuffer, "Invalid target for buffer texture attachment");
        std::optional<BufferRange> range;
        if (ranged) range = BufferRange{UInt(chunk, "offs"), UInt(chunk, "size")};
        AttachTextureBuffer(id, UInt(chunk, "internalformat"), Name(chunk, "buffer"), range);
        return;
    }
    Require(target != kTextureBuffer, "Unsupported image command for a buffer texture");
    BindTexture(static_cast<unsigned>(target), id);
    if (name == "glTexParameteri") {
        Emit(name, "target pname param", chunk);
        return;
    }
    if (name == "glTexStorage2D" || name == "glTexStorage3D") {
        const bool volume = name == "glTexStorage3D";
        const auto width = UInt(chunk, "width"), height = UInt(chunk, "height");
        const auto depth = volume ? UInt(chunk, "depth") : 1;
        const auto levels = UInt(chunk, "levels"), format = UInt(chunk, "internalformat");
        Require(width && height && depth && std::max({width, height, depth}) <= kMaxExtent && levels &&
                levels <= 15 && format <= UINT32_MAX, "Invalid GLES texture storage extent");
        Require(volume ? (target == kTextureArray || target == kTexture3D) :
                         (target == kTexture2D || (target == kTextureCube && width == height)),
                "Texture storage command does not match its target");
        Require(kPixelFormats.count(static_cast<unsigned>(format)) || BlockBytes(static_cast<unsigned>(format), 1, 1, 1),
                "Unsupported GLES texture storage format");
        Require(textures_.emplace(id, Texture{static_cast<unsigned>(target), static_cast<unsigned>(format),
                static_cast<unsigned>(levels), static_cast<unsigned>(width), static_cast<unsigned>(height),
                static_cast<unsigned>(depth)}).second, "Texture storage already exists");
        Emit(name, volume ? "target levels internalformat width height depth" :
                           "target levels internalformat width height", chunk);
        return;
    }

    const bool volume = name == "glTexSubImage3D" || name == "glCompressedTexSubImage3D";
    const bool compressed = name == "glCompressedTexSubImage2D" || name == "glCompressedTexSubImage3D";
    Require(volume || compressed || name == "glTexSubImage2D", "Unsupported GLES texture command");
    Require(!Enabled(chunk, "UnpackBufBound"), "Pixel unpack buffers are outside this profile");
    const auto& storage = textures_.at(id);
    const auto level = UInt(chunk, "level"), format = UInt(chunk, "format");
    const auto x = UInt(chunk, "xoffset"), y = UInt(chunk, "yoffset"), z = volume ? UInt(chunk, "zoffset") : 0;
    const auto width = UInt(chunk, "width"), height = UInt(chunk, "height"), depth = volume ? UInt(chunk, "depth") : 1;
    Require(level < storage.levels && width && height && depth, "Invalid GLES upload level or dimensions");
    const auto mipWidth = std::max(1u, storage.width >> level), mipHeight = std::max(1u, storage.height >> level);
    const auto mipDepth = storage.target == kTextureArray ? storage.depth : std::max(1u, storage.depth >> level);
    Require(x <= mipWidth && width <= mipWidth - x && y <= mipHeight && height <= mipHeight - y &&
            z <= mipDepth && depth <= mipDepth - z, "GLES upload exceeds allocated texture");
    Require(storage.target == kTextureCube ? target >= kCubePositiveX && target < kCubePositiveX + 6 :
            (target == storage.target && volume == (target == kTextureArray || target == kTexture3D)),
            "Texture upload target does not match storage");
    uint64_t expected;
    bool needsTightUnpack = false;
    const auto transferType = UInt(chunk, compressed ? "imageSize" : "type");
    if (compressed) {
        Require(storage.format == format, "Compressed upload format does not match storage");
        expected = BlockBytes(storage.format, width, height, depth);
        Require(expected && expected == transferType, "Invalid compressed texture byte count");
    } else {
        const auto& pixel = kPixelFormats.at(storage.format);
        Require(pixel.format == format && pixel.type == transferType, "Unsupported uncompressed texture transfer format");
        expected = width * height * depth * pixel.bytes;
        needsTightUnpack = inFrame && (height > 1 || depth > 1) && (width * pixel.bytes) % 4 != 0;
    }
    auto blob = Blob(chunk.Field("pixels"), static_cast<size_t>(expected));
    // A complete texture snapshot supersedes the texture data captured during setup.
    if (!inFrame && snapshots_.count(id)) return;
    // RenderDoc stores compact rows even when frame-start GL unpack alignment is four.
    if (needsTightUnpack) Call("glPixelStorei", "pname param", {0x0cf5, 1});
    if (volume) {
        calls_.Write(name, compressed ? "target level xoffset yoffset zoffset width height depth format imageSize pixels" :
                                       "target level xoffset yoffset zoffset width height depth format type pixels",
                     Array({target, level, x, y, z, width, height, depth, format, transferType, nullptr}), nullptr, std::move(blob));
    } else {
        calls_.Write(name, compressed ? "target level xoffset yoffset width height format imageSize pixels" :
                                       "target level xoffset yoffset width height format type pixels",
                     Array({target, level, x, y, width, height, format, transferType, nullptr}), nullptr, std::move(blob));
    }
    if (needsTightUnpack) Call("glPixelStorei", "pname param", {0x0cf5, 4});
}

void Frame::RestoreTexture(Id id, const Element& contents) {
    const auto& texture = contents.Field("TextureState");
    if (UInt(texture, "type") == kTextureBuffer) {
        const auto buffer = Name(texture, "texBuffer");
        const auto format = UInt(texture, "internalformat");
        const auto offset = UInt(texture, "texBufOffs"), bytes = UInt(texture, "texBufSize");
        Require(!Enabled(texture, "isView") && UInt(texture, "samples") <= 1 &&
                std::none_of(contents.children.begin(), contents.children.end(),
                             [](const Element& field) { return field.tag == "buffer"; }),
                "Unsupported buffer texture snapshot");
        std::optional<BufferRange> range;
        if (offset || bytes) range = BufferRange{offset, bytes};
        AttachTextureBuffer(id, !buffer && !format ? 0x8229 : format, buffer, range);
        return;
    }
    const auto& storage = textures_.at(id);
    Require(!Enabled(texture, "isView") && UInt(texture, "samples") <= 1 && UInt(texture, "texBuffer") == 0 &&
            UInt(texture, "type") == storage.target && UInt(texture, "internalformat") == storage.format &&
            UInt(texture, "width") == storage.width && UInt(texture, "height") == storage.height &&
            UInt(texture, "depth") == storage.depth && UInt(texture, "mips") == storage.levels,
            "Texture snapshot does not match allocated storage");
    Require(texture.Field("minLod").Value() == -1000 && texture.Field("maxLod").Value() == 1000 &&
            UInt(texture, "srgbDecode") == 35401 &&
            (UInt(texture, "depthMode") == 0 ||
             (UInt(texture, "depthMode") == 6402 && (storage.format == 33190 || storage.format == 35056))) &&
            texture.Field("lodBias").Value() == 0 && UInt(texture, "seamless") == 0,
            "Unsupported texture snapshot parameters");
    BindTexture(storage.target, id);
    const std::pair<const char*, unsigned> parameters[] = {
        {"baseLevel", 33084}, {"maxLevel", 33085}, {"minFilter", 10241}, {"magFilter", 10240},
        {"compareFunc", 34893}, {"compareMode", 34892},
    };
    for (const auto& [field, parameter] : parameters)
        Call("glTexParameteri", "target pname param", {storage.target, parameter, texture.Field(field).Value()});
    for (const auto& [field, parameters] : {std::pair{"wrap", std::vector<unsigned>{10242, 10243, 32882}},
                                           std::pair{"swizzle", std::vector<unsigned>{36418, 36419, 36420, 36421}}}) {
        const auto values = texture.Field(field).Value();
        Require(values.size() == parameters.size(), "Invalid texture parameter vector");
        for (size_t i = 0; i < values.size(); ++i)
            if (values[i] != 0) Call("glTexParameteri", "target pname param", {storage.target, parameters[i], values[i]});
    }
    const auto anisotropy = schema_ < 0x23 ? Json(1.0) : texture.Field("maxAniso").Value();
    Call("glTexParameterf", "target pname param", {storage.target, 34046, anisotropy});

    std::vector<const Element*> images;
    for (const auto& field : contents.children)
        if (field.tag == "buffer") images.push_back(&field);
    const unsigned faces = storage.target == kTextureCube ? 6 : 1;
    Require(images.size() == storage.levels * faces, "Missing face or mip in texture snapshot");
    const bool volume = storage.target == kTexture3D || storage.target == kTextureArray;
    for (unsigned i = 0; i < images.size(); ++i) {
        CheckDeadline();
        const auto mip = i / faces;
        const auto target = faces == 6 ? kCubePositiveX + i % faces : storage.target;
        const auto width = std::max(1u, storage.width >> mip), height = std::max(1u, storage.height >> mip);
        const auto depth = storage.target == kTextureArray ? storage.depth : std::max(1u, storage.depth >> mip);
        const auto compressedBytes = BlockBytes(storage.format, width, height, depth);
        auto args = volume ? Array({target, mip, 0, 0, 0, width, height, depth}) : Array({target, mip, 0, 0, width, height});
        const char* dimension = volume ? "3D" : "2D";
        const std::string coords = volume ? "target level xoffset yoffset zoffset width height depth " :
                                            "target level xoffset yoffset width height ";
        uint64_t expected;
        std::string name, signature;
        if (compressedBytes) {
            name = std::string("glCompressedTexSubImage") + dimension;
            signature = coords + "format imageSize pixels";
            args.push_back(storage.format);
            args.push_back(compressedBytes);
            expected = compressedBytes;
        } else {
            const auto& pixel = kPixelFormats.at(storage.format);
            name = std::string("glTexSubImage") + dimension;
            signature = coords + "format type pixels";
            args.push_back(pixel.format);
            args.push_back(pixel.type);
            expected = uint64_t(width) * height * depth * pixel.bytes;
        }
        args.push_back(nullptr);
        calls_.Write(name, signature, args, nullptr, Blob(*images[i], static_cast<size_t>(expected)));
    }
}

void Frame::WriteBufferRange(Id id, uint64_t offset, uint64_t size, const Element& reference, bool inFrame) {
    auto& buffer = buffers_.at(id);
    buffer.Mark(offset, size);
    auto blob = Blob(reference, static_cast<size_t>(size));
    const auto priorArray = boundBuffers_[kArrayBuffer];
    const auto target = inFrame && elementBindings_[vao_] == id ? kElementBuffer : kArrayBuffer;
    if (target == kArrayBuffer) BindBuffer(target, id);
    calls_.Write("glBufferSubData", "target offset size data", Array({target, offset, size, nullptr}), nullptr, std::move(blob));
    if (target == kArrayBuffer) BindBuffer(target, priorArray);
}

void Frame::BufferCommand(const std::string& name, const Element& chunk, bool inFrame) {
    const auto id = Resolve(Object::Buffer, Name(chunk, "buffer"));
    if (name == "glUnmapBuffer") {
        // RenderDoc removes the live map and records the modified slice relative to its start.
        const auto offset = UInt(chunk, "offset"), length = UInt(chunk, "length");
        const auto first = UInt(chunk, "diffStart"), end = UInt(chunk, "diffEnd");
        const auto allocation = buffers_.find(id);
        Require(allocation != buffers_.end() && offset <= allocation->second.size &&
                length <= allocation->second.size - offset && first <= end && end <= length,
                "Mapped buffer write exceeds its recorded range or allocation");
        if (first != end)
            WriteBufferRange(id, offset + first, end - first, chunk.Field("MapWrittenData"), inFrame);
        return;
    }
    const auto size = UInt(chunk, "bytesize");
    const auto& reference = chunk.Field("data");
    Require(size <= 64 * 1024 * 1024, "Buffer allocation or update exceeds 64 MiB");
    if (name == "glBufferSubData") {
        WriteBufferRange(id, UInt(chunk, "offset"), size, reference, inFrame);
        return;
    }
    auto& buffer = buffers_[id];
    buffer = Buffer{size, {}};
    auto blob = Blob(reference, static_cast<size_t>(size), true);
    if (blob) buffer.Mark(0, size);
    const auto priorArray = boundBuffers_[kArrayBuffer];
    const auto target = inFrame && elementBindings_[vao_] == id ? kElementBuffer : kArrayBuffer;
    if (target == kArrayBuffer) BindBuffer(target, id);
    calls_.Write(name, "target size data usage", Array({target, size, nullptr, UInt(chunk, "usage")}), nullptr, std::move(blob));
    if (target == kArrayBuffer) BindBuffer(target, priorArray);
}

void Frame::VertexCommand(const std::string& name, const Element& chunk, bool inFrame) {
    const auto array = Resolve(Object::VertexArray, Name(chunk, "vaobj"), true);
    const bool integerFormat = name == "glVertexAttribIFormat";
    const bool formatCommand = integerFormat || name == "glVertexAttribFormat";
    if (!inFrame) {
        const auto snapshot = snapshots_.find(array);
        if (snapshot != snapshots_.end() && UInt(*snapshot->second, "Type") == 7) {
            // The snapshot has precedence, except where RenderDoc discarded an offset.
            if (formatCommand) {
                const VertexFormat format{UInt(chunk, "size"), UInt(chunk, "type"), UInt(chunk, "relativeoffset"),
                                          !integerFormat && Enabled(chunk, "normalized"), integerFormat};
                recordedVertexFormats_[{array, UInt(chunk, "attribindex")}] = {format, currentChunk_};
            }
            return;
        }
        // During setup these writes only update the named VAO. No draw can observe
        // the value when the same slot is overwritten before the frame starts.
        if (name == "glVertexArrayElementBuffer" || name == "glBindVertexBuffer") {
            const auto slot = name == "glVertexArrayElementBuffer" ? UINT32_MAX :
                              static_cast<unsigned>(UInt(chunk, "bindingindex"));
            if (finalSetupVaoBindings_.at({array, slot}) != currentChunk_) return;
        }
    }
    if (inFrame) Require(array == vao_, "Frame vertex command targets an unbound VAO");
    BindVao(array);
    if (name == "glVertexArrayElementBuffer") {
        BindBuffer(kElementBuffer, Name(chunk, "buffer"));
        return;
    }
    if (name == "glBindVertexBuffer") {
        const auto buffer = Resolve(Object::Buffer, Name(chunk, "buffer"), true);
        const auto offset = UInt(chunk, "offset");
        Require(!buffer || (buffers_.count(buffer) && offset <= buffers_.at(buffer).size),
                "Vertex buffer binding exceeds allocation");
        vertexBuffers_[{array, UInt(chunk, "bindingindex")}] = {buffer, UInt(chunk, "stride")};
    }
    if (const auto attributes = unresolvedAttributes_.find(array); attributes != unresolvedAttributes_.end()) {
        if (formatCommand) {
            attributes->second.erase(UInt(chunk, "attribindex"));
        } else if (name == "glVertexAttribBinding") {
            const auto attribute = attributes->second.find(UInt(chunk, "attribindex"));
            if (attribute != attributes->second.end()) attribute->second.binding = UInt(chunk, "bindingindex");
        } else if (name == "glEnableVertexAttribArray" || name == "glDisableVertexAttribArray") {
            const auto attribute = attributes->second.find(UInt(chunk, "index"));
            if (attribute != attributes->second.end()) attribute->second.enabled = name == "glEnableVertexAttribArray";
        }
    }
    const std::map<std::string, const char*> signatures{
        {"glVertexAttribFormat", "attribindex size type normalized relativeoffset"},
        {"glVertexAttribIFormat", "attribindex size type relativeoffset"},
        {"glVertexAttribBinding", "attribindex bindingindex"},
        {"glBindVertexBuffer", "bindingindex buffer offset stride"},
        {"glVertexBindingDivisor", "bindingindex divisor"},
        {"glEnableVertexAttribArray", "index"}, {"glDisableVertexAttribArray", "index"},
    };
    Emit(name, signatures.at(name), chunk);
}

void Frame::EmitVertexFormat(uint64_t index, const VertexFormat& format) {
    if (format.integer)
        Call("glVertexAttribIFormat", "attribindex size type relativeoffset",
             {index, format.components, format.type, format.relativeOffset});
    else
        Call("glVertexAttribFormat", "attribindex size type normalized relativeoffset",
             {index, format.components, format.type, format.normalized, format.relativeOffset});
}

void Frame::ResolveDrawVertexFormats() {
    const auto vao = unresolvedAttributes_.find(vao_);
    if (vao == unresolvedAttributes_.end()) return;
    for (auto it = vao->second.begin(); it != vao->second.end();) {
        const auto& [index, attribute] = *it;
        if (!attribute.enabled) {
            ++it;
            continue;
        }

        const auto key = std::make_pair(vao_, index);
        const std::string label = "VAO " + std::to_string(vao_) + " attribute " + std::to_string(index);
        const auto binding = vertexBuffers_.find({vao_, attribute.binding});
        Require(binding != vertexBuffers_.end() && binding->second.first, "Draw uses " + label +
                " with an unresolved captured offset and no backing vertex buffer");
        const auto stride = binding->second.second;
        auto format = attribute.format;
        Json provenance;
        const auto repair = repairs_.find(key);
        if (repair != repairs_.end()) {
            const auto& expected = *repair->second;
            const VertexFormat expectedFormat{expected.components, expected.type, expected.relativeOffset,
                                              expected.normalized, expected.integer};
            Require(format.SameLayout(expectedFormat) && attribute.binding == expected.binding && stride == expected.stride,
                    "Vertex-layout repair does not match the draw's format or binding for " + label);
            format.relativeOffset = expected.relativeOffset;
            provenance = {{"source", "repair_file"}, {"evidence", expected.evidence}};
            repairs_.erase(repair);
        } else {
            const auto recorded = recordedVertexFormats_.find(key);
            Require(recorded != recordedVertexFormats_.end() && format.SameLayout(recorded->second.format) &&
                    recorded->second.format.relativeOffset != kUnboundVertexOffset &&
                    recorded->second.format.relativeOffset <= UINT32_MAX,
                    "Draw uses " + label + " with an unresolved captured offset");
            format.relativeOffset = recorded->second.format.relativeOffset;
            provenance = {{"source", "recorded_format"}, {"format_chunk", recorded->second.chunk}};
        }
        provenance.update(Json{{"vao", vao_}, {"attribute", index}, {"binding", attribute.binding}, {"stride", stride},
                               {"components", format.components}, {"type", format.type}, {"normalized", format.normalized},
                               {"integer", format.integer}, {"relative_offset", format.relativeOffset},
                               {"draw_chunk", currentChunk_}, {"call", calls_.Count()}});
        EmitVertexFormat(index, format);
        const auto source = provenance.at("source").get<std::string>();
        LOGW("rdc-convert") << "Restored missing relative offset " << format.relativeOffset << " for " << label
                            << " before draw chunk " << currentChunk_ << " using "
                            << (source == "repair_file" ? "the vertex-layout repair file" : "a recorded format call");
        appliedRepairs_.push_back(std::move(provenance));
        it = vao->second.erase(it);
    }
}

// Before 0x1C RenderDoc serialized float uniform arrays through the double
// view of its value union. Recover the original float words, as native replay does.
Json LegacyFloatVector(const Element& data) {
    Require(data.tag == "array" && data.children.size() == 4, "Invalid legacy float uniform vector");
    auto floats = Json::array();
    for (size_t i = 0; i < 2; ++i) {
        Require(data.children[i].tag == "float" && data.children[i].Attribute("width") == "8",
                "Expected a legacy double-encoded float uniform");
        const auto value = data.children[i].Value().get<double>();
        uint64_t bits = 0;
        static_assert(sizeof(bits) == sizeof(value));
        std::memcpy(&bits, &value, sizeof(bits));
        for (unsigned shift : {0u, 32u}) {
            const auto word = static_cast<uint32_t>(bits >> shift);
            float scalar = 0;
            static_assert(sizeof(word) == sizeof(scalar));
            std::memcpy(&scalar, &word, sizeof(word));
            floats.push_back(scalar);
        }
    }
    return floats;
}

Json FloatUniformValues(const Element& field) {
    Require(field.tag == "array", "Expected an array of floating-point uniform values");
    auto values = Json::array();
    // Preserve non-finite values in shader data while keeping state metadata finite.
    for (const auto& entry : field.children) values.push_back(entry.FloatValue());
    return values;
}

void Frame::RestoreProgram(Id id, const Element& contents) {
    Use(id);
    const auto& state = contents.Field("ProgramUniforms");
    Require(state.Field("UBOBindings").children.empty() && state.Field("SSBOBindings").children.empty(),
            "Unsupported program block bindings");
    for (const auto& uniform : state.Field("ValueUniforms").children) {
        const auto& basename = uniform.Field("Basename").text;
        const auto& values = uniform.Field("Values").children;
        const auto array = Enabled(uniform, "IsArray");
        Require(!basename.empty() && (array || values.size() == 1), "Invalid program uniform snapshot");
        for (size_t i = 0; i < values.size(); ++i) {
            const auto location = values[i].Field("Location").Value().get<int64_t>();
            if (location == -1) continue;
            const auto type = UInt(values[i], "Type");
            const auto& field = values[i].Field("data");
            const auto data = type == 35666 ? (schema_ < 0x1c ? LegacyFloatVector(field) : FloatUniformValues(field))
                                           : field.Value();
            Require(location >= 0 && location <= INT32_MAX && data.is_array() && data.size() >= 1 &&
                    uniforms_[id].emplace(location, static_cast<unsigned>(type)).second, "Invalid uniform snapshot location");
            const auto name = array ? basename + "[" + std::to_string(i) + "]" : basename;
            calls_.Write("glGetUniformLocation", "program name", Array({id, name}), location);
            if (type == 35666 || type == 36296 || type == 35669) {
                Require(data.size() == 4, "Invalid vector uniform snapshot");
                const auto operation = type == 35666 ? "glUniform4fv" : type == 36296 ? "glUniform4uiv" : "glUniform4iv";
                Call(operation, "location count value", {location, 1, data});
            } else {
                Require(type == 35678 || type == 35679 || type == 35680 || type == 35682 || type == 36289 || type == 36290 ||
                        type == 0x8dd0 || type == 0x8dd8 ||
                        type == 35668 || type == 5124, "Unsupported uniform snapshot type");
                Call("glUniform1i", "location v0", {location, data[0]});
            }
        }
    }
}

void Frame::RestoreVao(Id id, const Element& state) {
    Require(Enabled(state, "valid"), "Invalid VAO snapshot");
    BindVao(id);
    BindBuffer(kElementBuffer, Name(state, "ElementArrayBuffer"));
    const auto& bindings = state.Field("VertexBuffers").children;
    const auto& attribs = state.Field("VertexAttribs").children;
    Require(bindings.size() == 16 && attribs.size() == 16, "Incomplete VAO snapshot");
    for (size_t i = 0; i < bindings.size(); ++i) {
        const auto& binding = bindings[i];
        const auto buffer = Resolve(Object::Buffer, Name(binding, "Buffer"), true);
        const auto offset = UInt(binding, "Offset"), stride = UInt(binding, "Stride");
        Require(!buffer || (buffers_.count(buffer) && offset <= buffers_.at(buffer).size),
                "VAO snapshot references a missing buffer range");
        vertexBuffers_[{id, i}] = {buffer, stride};
        Call("glBindVertexBuffer", "bindingindex buffer offset stride",
             {i, buffer, !buffer && offset == kUnboundVertexOffset ? 0 : offset, stride});
        Call("glVertexBindingDivisor", "bindingindex divisor", {i, UInt(binding, "Divisor")});
    }
    for (size_t i = 0; i < attribs.size(); ++i) {
        const auto& attrib = attribs[i];
        const auto size = UInt(attrib, "size"), type = UInt(attrib, "type"), offset = UInt(attrib, "offset");
        const auto slot = UInt(attrib, "vbslot");
        Require(size >= 1 && size <= 4 && slot < bindings.size(), "Invalid VAO attribute snapshot");
        const bool enabled = Enabled(attrib, "enabled"), integer = Enabled(attrib, "integer");
        const VertexFormat format{size, type, offset, !integer && Enabled(attrib, "normalized"), integer};
        // RenderDoc substitutes this marker for offsets it could not preserve on unbound inputs.
        if (offset == kUnboundVertexOffset && !Name(bindings[static_cast<size_t>(slot)], "Buffer")) {
            unresolvedAttributes_[id].emplace(i, UnresolvedAttribute{format, slot, enabled});
        } else {
            EmitVertexFormat(i, format);
        }
        Call("glVertexAttribBinding", "attribindex bindingindex", {i, slot});
        Call(enabled ? "glEnableVertexAttribArray" : "glDisableVertexAttribArray", "index", {i});
    }
}

void Frame::RestoreSampler(Id id, const Element& state) {
    Resolve(Object::Sampler, id);
    Require(schema_ >= 0x1f && Enabled(state, "valid"), "Invalid sampler snapshot");
    const auto border = state.Field("border").Value();
    Require(border.is_array() && border.size() == 4 &&
            std::all_of(border.begin(), border.end(), [](const Json& component) { return component == 0; }) &&
            state.Field("lodBias").Value() == 0, "Unsupported sampler border color or LOD bias");
    for (const auto& [field, parameter] : {std::pair{"compareFunc", 34893u}, std::pair{"compareMode", 34892u},
                                           std::pair{"minFilter", 10241u}, std::pair{"magFilter", 10240u}}) {
        Call("glSamplerParameteri", "sampler pname param", {id, parameter, UInt(state, field)});
    }
    const auto wrap = state.Field("wrap").Value();
    Require(wrap.is_array() && wrap.size() == 3, "Invalid sampler wrap state");
    const unsigned wrapModes[] = {32882, 10242, 10243}; // RenderDoc stores R, S, T.
    for (size_t i = 0; i < wrap.size(); ++i)
        Call("glSamplerParameteri", "sampler pname param", {id, wrapModes[i], wrap[i]});
    Call("glSamplerParameterf", "sampler pname param", {id, 33082, state.Field("minLod").Value()});
    Call("glSamplerParameterf", "sampler pname param", {id, 33083, state.Field("maxLod").Value()});
    const auto anisotropy = schema_ < 0x23 ? Json(1.0) : state.Field("maxAniso").Value();
    Call("glSamplerParameterf", "sampler pname param", {id, 34046, anisotropy});
}

void Frame::RestoreFbo(Id id, const Element& state) {
    Require(id && Fbo(id) && Enabled(state, "valid"), "Invalid framebuffer snapshot");
    BindFbo(kFramebuffer, id);
    const auto& attachments = state.Field("Attachments").children;
    Require(attachments.size() == 10, "Incomplete framebuffer snapshot");
    for (size_t i = 0; i < attachments.size(); ++i) {
        const auto& attachment = attachments[i];
        const auto texture = Name(attachment, "obj");
        if (!texture) continue;
        const auto level = UInt(attachment, "level");
        const bool ordinaryView = schema_ < 0x1b ||
            (UInt(attachment, "numVirtualSamples") == 0 && UInt(attachment, "numViews") <= 1 &&
             UInt(attachment, "startView") == 0);
        Require(ordinaryView && !Enabled(attachment, "layered") && UInt(attachment, "layer") == 0 &&
                textures_.count(texture) &&
                textures_.at(texture).target == kTexture2D && level < textures_.at(texture).levels,
                "Unsupported framebuffer attachment");
        const auto point = i < 8 ? 36064 + i : i == 8 ? 36096 : 36128;
        Call("glFramebufferTexture2D", "target attachment textarget texture level",
             {kFramebuffer, point, kTexture2D, texture, level});
    }
    SetDrawBuffers(state.Field("DrawBuffers").Value());
    Call("glReadBuffer", "mode", {UInt(state, "ReadBuffer")});
}

void Frame::Restore(const Element& contents) {
    const auto id = Name(contents, "id");
    switch (UInt(contents, "Type")) {
    case 2: RestoreTexture(id, contents); break;
    case 3: RestoreSampler(id, contents.Field("SamplerState")); break;
    case 4: RestoreFbo(id, contents.Field("FramebufferState")); break;
    case 6: {
        auto& buffer = buffers_.at(Resolve(Object::Buffer, id));
        const auto bytes = UInt(contents, "BufferContentsSize");
        Require(buffer.size == bytes, "Buffer allocation differs from frame-start snapshot");
        if (bytes)
            WriteBufferRange(id, 0, bytes, contents.Field("BufferContents"), false);
        break;
    }
    case 7: RestoreVao(id, contents.Field("VAOState")); break;
    case 9: RestoreProgram(id, contents); break;
    default: throw std::runtime_error("Unsupported initial contents resource type");
    }
}

void Frame::RestoreState(const Element& state) {
    Require(Enabled(state, "ContextPresent"), "Captured frame has no current GL context");
    for (const auto* field : {"GL_PROGRAM_PIPELINE_BINDING", "GL_TRANSFORM_FEEDBACK_BINDING", "GL_COPY_READ_BUFFER_BINDING",
                             "GL_COPY_WRITE_BUFFER_BINDING", "GL_PIXEL_PACK_BUFFER_BINDING", "GL_PIXEL_UNPACK_BUFFER_BINDING",
                             "GL_DRAW_INDIRECT_BUFFER_BINDING", "GL_DISPATCH_INDIRECT_BUFFER_BINDING",
                             "GL_QUERY_BUFFER_BINDING", "GL_PARAMETER_BUFFER_ARB_BINDING", "GL_UNPACK_SWAP_BYTES",
                             "GL_UNPACK_ROW_LENGTH", "GL_UNPACK_IMAGE_HEIGHT", "GL_UNPACK_SKIP_PIXELS", "GL_UNPACK_SKIP_ROWS",
                             "GL_UNPACK_SKIP_IMAGES", "GL_UNPACK_COMPRESSED_BLOCK_WIDTH", "GL_UNPACK_COMPRESSED_BLOCK_HEIGHT",
                             "GL_UNPACK_COMPRESSED_BLOCK_DEPTH", "GL_UNPACK_COMPRESSED_BLOCK_SIZE"}) {
        Require(UInt(state, field) == 0, std::string("Unsupported frame-start state ") + field);
    }
    const std::map<std::string, unsigned> textureTargets{
        {"GL_TEXTURE_BINDING_2D", kTexture2D}, {"GL_TEXTURE_BINDING_3D", kTexture3D},
        {"GL_TEXTURE_BINDING_2D_ARRAY", kTextureArray}, {"GL_TEXTURE_BINDING_CUBE_MAP", kTextureCube},
        {"GL_TEXTURE_BINDING_BUFFER", kTextureBuffer},
    };
    for (const auto& field : state.children) {
        const std::string key(field.Attribute("name"));
        if (key.compare(0, 19, "GL_TEXTURE_BINDING_") == 0) {
            const auto bindings = field.Value();
            Require(bindings.is_array() && bindings.size() <= 192, "Unsupported number of texture units");
            const auto target = textureTargets.find(key);
            for (size_t i = 0; i < bindings.size(); ++i) {
                const auto id = bindings[i].get<uint64_t>();
                Require(id <= UINT32_MAX && (!id || target != textureTargets.end()), "Unsupported frame-start texture binding");
                const auto unit = kTexture0 + static_cast<unsigned>(i);
                if (target != textureTargets.end() && (id || boundTextures_[{unit, target->second}])) {
                    ActiveTexture(unit);
                    BindTexture(target->second, static_cast<Id>(id));
                }
            }
        }
    }
    for (const auto* field : {"GL_IMAGE_BINDING", "GL_UNIFORM_BUFFER_BINDING", "GL_SHADER_STORAGE_BUFFER_BINDING",
                             "GL_ATOMIC_COUNTER_BUFFER_BINDING", "GL_TRANSFORM_FEEDBACK_BUFFER_BINDING"})
        for (const auto& binding : state.Field(field).children)
            Require(Name(binding, "res") == 0, std::string("Unsupported indexed frame-start binding ") + field);
    const auto samplers = state.Field("GL_SAMPLER_BINDING").Value();
    Require(samplers.is_array() && samplers.size() <= 192, "Unsupported number of sampler units");
    for (size_t i = 0; i < samplers.size(); ++i) {
        const auto sampler = samplers[i].get<uint64_t>();
        Require(sampler <= UINT32_MAX, "Invalid sampler resource");
        if (sampler) Call("glBindSampler", "unit sampler", {i, Resolve(Object::Sampler, static_cast<Id>(sampler))});
    }
    ActiveTexture(static_cast<unsigned>(UInt(state, "GL_ACTIVE_TEXTURE")));
    Use(Name(state, "GL_CURRENT_PROGRAM"));
    BindVao(Name(state, "GL_VERTEX_ARRAY_BINDING"));
    BindBuffer(kArrayBuffer, Name(state, "GL_ARRAY_BUFFER_BINDING"));
    BindBuffer(kTextureBuffer, Name(state, "GL_TEXTURE_BUFFER_BINDING"));
    BindFbo(kDrawFramebuffer, Name(state, "GL_DRAW_FRAMEBUFFER_BINDING"));
    BindFbo(kReadFramebuffer, Name(state, "GL_READ_FRAMEBUFFER_BINDING"));
    SetDrawBuffers(state.Field("GL_DRAW_BUFFERS").Value());
    Call("glReadBuffer", "mode", {UInt(state, "GL_READ_BUFFER")});

    const std::pair<const char*, unsigned> toggles[] = {
        {"GL_CULL_FACE", 2884}, {"GL_DEPTH_TEST", 2929}, {"GL_DITHER", 3024}, {"GL_POLYGON_OFFSET_FILL", 32823},
        {"GL_STENCIL_TEST", 2960}, {"GL_PRIMITIVE_RESTART_FIXED_INDEX", 36201}, {"GL_SAMPLE_ALPHA_TO_COVERAGE", 32926},
        {"GL_SAMPLE_COVERAGE", 32928}, {"GL_RASTERIZER_DISCARD", 35977},
    };
    for (const auto& [key, capability] : toggles) Toggle(capability, Enabled(state, key));
    for (const auto* field : {"GL_COLOR_LOGIC_OP", "GL_DEPTH_CLAMP", "GL_DEPTH_BOUNDS_TEST_EXT", "GL_LINE_SMOOTH",
                             "GL_POLYGON_SMOOTH", "GL_POLYGON_OFFSET_LINE", "GL_POLYGON_OFFSET_POINT",
                             "GL_PROGRAM_POINT_SIZE", "GL_PRIMITIVE_RESTART", "GL_SAMPLE_ALPHA_TO_ONE", "GL_SAMPLE_MASK",
                             "GL_SAMPLE_SHADING", "GL_RASTER_MULTISAMPLE_EXT", "GL_TEXTURE_CUBE_MAP_SEAMLESS"})
        Require(!Enabled(state, field), std::string("Unsupported frame-start enable ") + field);
    Call("glFrontFace", "mode", {UInt(state, "GL_FRONT_FACE")});
    Call("glCullFace", "mode", {UInt(state, "GL_CULL_FACE_MODE")});
    Call("glDepthFunc", "func", {UInt(state, "GL_DEPTH_FUNC")});
    Call("glDepthMask", "flag", {Enabled(state, "GL_DEPTH_WRITEMASK")});
    Call("glClearDepthf", "d", {state.Field("GL_DEPTH_CLEAR_VALUE").Value()});
    Call("glClearStencil", "s", {state.Field("GL_STENCIL_CLEAR_VALUE").Value()});
    Call("glPolygonOffset", "factor units", {state.Field("GL_POLYGON_OFFSET_FACTOR").Value(),
                                              state.Field("GL_POLYGON_OFFSET_UNITS").Value()});
    Call("glLineWidth", "width", {state.Field("GL_LINE_WIDTH").Value()});
    for (const auto& [face, suffix] : {std::pair{1028, std::string{}}, std::pair{1029, std::string{"BACK_"}}}) {
        const auto base = "GL_STENCIL_" + suffix;
        Call("glStencilMaskSeparate", "face mask", {face, UInt(state, base + "WRITEMASK")});
        Call("glStencilFuncSeparate", "face func ref mask",
             {face, UInt(state, base + "FUNC"), state.Field(base + "REF").Value(), UInt(state, base + "VALUE_MASK")});
        Call("glStencilOpSeparate", "face sfail dpfail dppass",
             {face, UInt(state, base + "FAIL"), UInt(state, base + "PASS_DEPTH_FAIL"), UInt(state, base + "PASS_DEPTH_PASS")});
    }
    Call("glSampleCoverage", "value invert", {state.Field("GL_SAMPLE_COVERAGE_VALUE").Value(),
                                               Enabled(state, "GL_SAMPLE_COVERAGE_INVERT")});
    Emit("glClearColor", "red green blue alpha", state.Field("GL_COLOR_CLEAR_VALUE"));
    const auto blendColor = state.Field("GL_BLEND_COLOR").Value();
    Require(blendColor.is_array() && blendColor.size() == 4, "Invalid GL blend color");
    calls_.Write("glBlendColor", "red green blue alpha", blendColor);
    const auto& depthRange = state.Field("GL_DEPTH_RANGE").children.at(0);
    Call("glDepthRangef", "nearVal farVal", {depthRange.Field("nearZ").Value(), depthRange.Field("farZ").Value()});
    const auto& viewport = state.Field("GL_VIEWPORT").children.at(0);
    auto dimensions = Json::array();
    for (const auto* field : {"x", "y", "width", "height"}) {
        const auto value = viewport.Field(field).Value().get<double>();
        Require(value >= INT32_MIN && value <= INT32_MAX && std::trunc(value) == value, "Invalid viewport dimension");
        dimensions.push_back(static_cast<int>(value));
    }
    calls_.Write("glViewport", "x y width height", dimensions);
    const auto& scissor = state.Field("GL_SCISSOR").children.at(0);
    Emit("glScissor", "x y width height", scissor);
    Toggle(3089, Enabled(scissor, "enabled"));
    const auto& blend = state.Field("GL_BLENDS").children;
    const auto& first = blend.at(0);
    Require(std::none_of(std::next(blend.begin()), blend.end(), [](const Element& item) { return Enabled(item, "Enabled"); }),
            "Unsupported multi-target blend state");
    Toggle(3042, Enabled(first, "Enabled"));
    Call("glBlendEquationSeparate", "modeRGB modeAlpha", {UInt(first, "EquationRGB"), UInt(first, "EquationAlpha")});
    Call("glBlendFuncSeparate", "sfactorRGB dfactorRGB sfactorAlpha dfactorAlpha",
         {UInt(first, "SourceRGB"), UInt(first, "DestinationRGB"), UInt(first, "SourceAlpha"), UInt(first, "DestinationAlpha")});
    const auto& masks = state.Field("GL_COLOR_WRITEMASK").children.at(0);
    Call("glColorMask", "red green blue alpha",
         {Enabled(masks, "red"), Enabled(masks, "green"), Enabled(masks, "blue"), Enabled(masks, "alpha")});
    Require(UInt(state, "GL_UNPACK_ALIGNMENT") == 4, "Unsupported frame-start unpack alignment");
    Call("glPixelStorei", "pname param", {0x0cf5, 4});
}

void Frame::Draw(const std::string& name, const Element& chunk) {
    Require(program_ && vao_, "Draw has no linked program or VAO");
    ResolveDrawVertexFormats();
    const auto indexBuffer = Resolve(Object::Buffer, elementBindings_[vao_]);
    const auto type = UInt(chunk, "type"), count = UInt(chunk, "count"), offset = UInt(chunk, "indices");
    const auto mode = UInt(chunk, "mode");
    const bool instanced = name == "glDrawElementsInstanced";
    const auto instances = instanced ? UInt(chunk, "instancecount") : 1;
    const unsigned elementBytes = type == 5121 ? 1 : type == 5123 ? 2 : type == 5125 ? 4 : 0;
    Require(elementBytes && count <= INT32_MAX && instances <= INT32_MAX && mode <= 6 &&
            offset % elementBytes == 0 && buffers_.at(indexBuffer).Has(offset, count * elementBytes),
            "Draw index range is outside defined buffer data");
    const auto arguments = instanced ? Array({mode, count, type, Pointer(offset), instances}) :
                                       Array({mode, count, type, Pointer(offset)});
    const auto call = calls_.Write(name, instanced ? "mode count type indices instancecount" : "mode count type indices",
                                   arguments);
    draws_.push_back({{"chunk", currentChunk_}, {"call", call}, {"name", name}, {"mode", mode}, {"count", count},
                      {"index_type", type}, {"index_offset", offset}, {"instances", instances}, {"framebuffer", drawFbo_}});
}

void Frame::LowerChunk(const Element& chunk, bool inFrame) {
    static const std::set<std::string> metadata{
        "Internal::Initial Contents", "Internal::Driver Initialisation Parameters", "Internal::List of Initial Contents Resources",
        "Internal::Frame Metadata", "Internal::Beginning of Capture", "Internal::Context Configuration", "Internal::End of Capture",
        "DeviceInitialisation", "glObjectLabel", "glLabelObjectEXT", "glPushGroupMarkerEXT", "glPopGroupMarkerEXT"
    };
    static const std::map<std::string, std::pair<Object, const char*>> generators{
        {"glGenVertexArrays", {Object::VertexArray, "array"}}, {"glGenFramebuffers", {Object::Framebuffer, "framebuffer"}},
        {"glGenBuffers", {Object::Buffer, "buffer"}}, {"glGenTextures", {Object::Texture, "texture"}},
        {"glGenSamplers", {Object::Sampler, "sampler"}},
    };
    static const std::map<std::string, const char*> indexedBlend{
        {"glBlendEquationSeparatei", "modeRGB modeAlpha"}, {"glBlendFuncSeparatei", "sfactorRGB dfactorRGB sfactorAlpha dfactorAlpha"},
        {"glBlendFunci", "src dst"}, {"glColorMaski", "red green blue alpha"},
    };
    static const std::map<std::string, const char*> direct{
        {"glViewport", "x y width height"}, {"glScissor", "x y width height"}, {"glDepthMask", "flag"},
        {"glDepthFunc", "func"}, {"glDepthRangef", "nearVal farVal"}, {"glEnable", "cap"}, {"glDisable", "cap"},
        {"glCullFace", "mode"}, {"glFlush", ""},
    };
    const std::string name(chunk.Attribute("name"));
    if ((schema_ < 0x1e && name == "Internal::Context Initialisation") ||
        (schema_ >= 0x24 && name == "Internal::SetCommandAnnotation")) return;
    if (metadata.count(name)) return;
    Require(!swapped_, "Executable command follows the frame swap");
    if (const auto entry = generators.find(name); entry != generators.end()) {
        const auto [kind, field] = entry->second;
        Require(!inFrame && UInt(chunk, "n") == 1, "Unsupported GLES resource creation");
        const auto id = Name(chunk, field);
        Add(kind, id);
        const auto name = std::string(field) + "s";
        Call(entry->first, "n " + name, {1, Array({id})});
    } else if (name == "glBindTexture") {
        BindTexture(static_cast<unsigned>(UInt(chunk, "target")), Name(chunk, "texture"));
    } else if (name == "glActiveTexture") {
        ActiveTexture(static_cast<unsigned>(UInt(chunk, "texture")));
    } else if (name.compare(0, 5, "glTex") == 0 || name.compare(0, 15, "glCompressedTex") == 0) {
        TextureCommand(name, chunk, inFrame);
    } else if (name == "glBindBuffer") {
        BindBuffer(static_cast<unsigned>(UInt(chunk, "target")), Name(chunk, "buffer"));
    } else if (name == "glBufferData" || name == "glBufferSubData" || name == "glUnmapBuffer") {
        BufferCommand(name, chunk, inFrame);
    } else if (name == "glClientWaitSync") {
        // A zero-timeout poll with no flush bit only queries host-side status.
        // The source application's decisions are already reflected in the recorded calls.
        Require(inFrame && Name(chunk, "sync") && UInt(chunk, "flags") == 0 && UInt(chunk, "timeout") == 0,
                "Unsupported sync wait that can block or flush");
    } else if (name.compare(0, 8, "glVertex") == 0 || name == "glBindVertexBuffer" ||
               name == "glEnableVertexAttribArray" || name == "glDisableVertexAttribArray") {
        VertexCommand(name, chunk, inFrame);
    } else if (name == "glCreateShader") {
        const auto id = Name(chunk, "Shader");
        const auto type = UInt(chunk, "type");
        Require(!inFrame && (type == 35632 || type == 35633), "Unsupported GLES shader stage");
        Add(Object::Shader, id);
        calls_.Write(name, "type", Array({type}), id);
    } else if (name == "glShaderSource") {
        const auto shader = Resolve(Object::Shader, Name(chunk, "shader"));
        const auto strings = chunk.Field("sources").Value(), lengths = chunk.Field("length").Value();
        Require(!inFrame && strings.is_array() && lengths.is_array() && strings.size() == lengths.size() &&
                !strings.empty() && strings.size() == UInt(chunk, "count"), "Invalid retained GLSL source");
        for (size_t i = 0; i < strings.size(); ++i)
            Require(strings[i].is_string() && strings[i].get_ref<const std::string&>().size() == lengths[i],
                    "Retained GLSL source and recorded length differ");
        sourced_.insert(shader);
        Call(name, "shader count string length", {shader, strings.size(), strings, lengths});
    } else if (name == "glCompileShader") {
        const auto shader = Resolve(Object::Shader, Name(chunk, "shader"));
        Require(!inFrame && sourced_.count(shader), "Shader has no retained GLSL");
        compiled_.insert(shader);
        Call(name, "shader", {shader});
    } else if (name == "glCreateProgram") {
        const auto program = Name(chunk, "Program");
        Require(!inFrame, "Unsupported frame-local program creation");
        Add(Object::Program, program);
        calls_.Write(name, "", Array({}), program);
    } else if (name == "glAttachShader") {
        const auto program = Resolve(Object::Program, Name(chunk, "program"));
        const auto shader = Resolve(Object::Shader, Name(chunk, "shader"));
        Require(!inFrame && compiled_.count(shader) && shaders_[program].insert(shader).second,
                "Missing compiled shader or duplicate program attachment");
        Call(name, "program shader", {program, shader});
    } else if (name == "glLinkProgram") {
        const auto program = Resolve(Object::Program, Name(chunk, "program"));
        Require(!inFrame && shaders_[program].size() == 2 && snapshots_.count(program) && linked_.insert(program).second,
                "Missing source-backed program link state");
        const auto& snapshot = *snapshots_.at(program);
        Require(UInt(snapshot, "Type") == 9, "Mismatched program snapshot");
        for (const auto& input : snapshot.Field("InputBindings").children) {
            const auto location = input.Field("Binding").Value();
            if (location == -1) continue; // The linker returned no user-bindable location, e.g. gl_VertexID.
            const auto index = UInt(input, "Binding");
            Require(index <= UINT32_MAX, "Attribute binding index is out of range");
            Call("glBindAttribLocation", "program index name", {program, index, input.Field("Name").Value()});
        }
        Call(name, "program", {program});
    } else if (name == "glUseProgram") {
        Use(Name(chunk, "program"));
    } else if (name == "glUniform4fv" || name == "glUniform4iv" || name == "glUniform4uiv") {
        const auto location = chunk.Field("location").Value().get<int64_t>();
        const auto count = UInt(chunk, "count");
        const auto& field = chunk.Field("values");
        const auto values = name == "glUniform4fv" ? FloatUniformValues(field) : field.Value();
        Require(inFrame && program_ && program_ == Name(chunk, "Program") && location >= -1 && location <= INT32_MAX &&
                count <= 16384 && values.is_array() && values.size() == count * 4, "Invalid frame uniform write");
        if (location >= 0) {
            const auto type = name == "glUniform4fv" ? 35666u : name == "glUniform4uiv" ? 36296u : 35669u;
            for (uint64_t i = 0; i < count; ++i)
                Require(uniforms_[program_].count(location + i) && uniforms_[program_].at(location + i) == type,
                        "No compatible location remap for a frame uniform");
        }
        Call(name, "location count value", {location, count, values});
    } else if (name == "glBindFramebuffer") {
        BindFbo(static_cast<unsigned>(UInt(chunk, "target")), Name(chunk, "framebuffer"));
    } else if (name == "glFramebufferTexture2D") {
        const auto framebuffer = Name(chunk, "framebuffer");
        const auto texture = Resolve(Object::Texture, Name(chunk, "texture"), true);
        const auto target = UInt(chunk, "textarget"), level = UInt(chunk, "level"), attachment = UInt(chunk, "attachment");
        Require(framebuffer && Fbo(framebuffer) && (!texture || (textures_.count(texture) &&
                textures_.at(texture).target == target && target == kTexture2D && level < textures_.at(texture).levels)),
                "Unsupported framebuffer texture attachment");
        Require(!inFrame, "Unsupported frame-local attachment mutation");
        BindFbo(kFramebuffer, framebuffer);
        Call(name, "target attachment textarget texture level", {kFramebuffer, attachment, target, texture, level});
    } else if (name == "glReadBuffer") {
        Require(readFbo_ == Fbo(Name(chunk, "framebuffer")), "Read buffer refers to an unbound framebuffer");
        Emit(name, "mode", chunk);
    } else if (name == "glDrawBuffers") {
        const auto values = chunk.Field("bufs").Value();
        Require(drawFbo_ == Fbo(Name(chunk, "framebuffer")) && values.size() == UInt(chunk, "n"),
                "Invalid framebuffer draw targets");
        SetDrawBuffers(values);
    } else if (name == "glClearBufferfv" || name == "glClearBufferiv" || name == "glClearBufferfi") {
        Require(drawFbo_ == Fbo(Name(chunk, "framebuffer")), "Clear refers to an unbound framebuffer");
        Emit(name, name == "glClearBufferfi" ? "buffer drawbuffer depth stencil" : "buffer drawbuffer value", chunk);
    } else if (name == "glInvalidateFramebuffer") {
        const auto attachments = chunk.Field("attachments").Value();
        Require(drawFbo_ == Fbo(Name(chunk, "framebuffer")) && attachments.size() == UInt(chunk, "numAttachments"),
                "Invalid framebuffer discard");
        Call(name, "target numAttachments attachments", {kDrawFramebuffer, attachments.size(), attachments});
    } else if (name == "glEnablei" || name == "glDisablei") {
        Require(UInt(chunk, "index") == 0 && UInt(chunk, "cap") == 3042 && drawBufferCounts_[drawFbo_] <= 1,
                "Cannot lower an indexed enable for a multi-target framebuffer");
        Toggle(3042, name == "glEnablei");
    } else if (const auto entry = indexedBlend.find(name); entry != indexedBlend.end()) {
        Require(UInt(chunk, "buf") == 0 && drawBufferCounts_[drawFbo_] <= 1,
                "Cannot lower indexed blend or mask state for a multi-target framebuffer");
        Emit(name.substr(0, name.size() - 1), entry->second, chunk);
    } else if (name == "glBindSampler") {
        Require(UInt(chunk, "unit") < 192, "Invalid sampler unit");
        Resolve(Object::Sampler, Name(chunk, "sampler"), true);
        Emit(name, "unit sampler", chunk);
    } else if (name == "glSamplerParameteri" || name == "glSamplerParameterf") {
        Resolve(Object::Sampler, Name(chunk, "sampler"));
        Emit(name, "sampler pname param", chunk);
    } else if (name == "glDrawElements" || name == "glDrawElementsInstanced") {
        Require(inFrame, "Draw found before the captured frame");
        Draw(name, chunk);
    } else if (name == "eglSwapBuffers") {
        Require(inFrame && drawFbo_ == 0, "Present found outside the frame or while a framebuffer object is bound");
        calls_.Write(name, "dpy surface", Array({Pointer(1), Pointer(4)}), true);
        swapped_ = true;
    } else if (const auto entry = direct.find(name); entry != direct.end()) {
        Emit(name, entry->second, chunk);
    } else {
        throw std::runtime_error("Unsupported executable command");
    }
}

Json Frame::Convert(const Element& root, const Json& profile) {
    const auto& header = root.Field("header");
    const auto& driver = header.Field("driver");
    const auto& chunks = root.Field("chunks");
    const auto schema = Unsigned(chunks.Attribute("version"));
    Require(driver.text == "OpenGLES" && Unsigned(driver.Attribute("id")) == 9 &&
            UInt(header, "machineIdent") == profile.at("machine_ident") &&
            IsSupportedRdcFrameSchema(schema) && schema == profile.at("frame_schema"),
            "Structured XML differs from the native RDC profile");
    schema_ = static_cast<unsigned>(schema);
    Require(chunks.children.size() <= 32768, "RenderDoc chunk limit exceeded");
    size_t start = chunks.children.size(), end = start;
    const Element* config = nullptr;
    const Element* driverInit = nullptr;
    const Element* deviceInit = nullptr;
    Id legacyContextFbo = 0;
    for (size_t i = 0; i < chunks.children.size(); ++i) {
        CheckDeadline();
        const auto& chunk = chunks.children[i];
        Require(chunk.tag == "chunk" && Unsigned(chunk.Attribute("chunkIndex")) == i, "Invalid RenderDoc chunk sequence");
        const auto name = chunk.Attribute("name");
        if (name == "Internal::Driver Initialisation Parameters") {
            Require(!driverInit && i < start, "Duplicate or misplaced driver initialization");
            driverInit = &chunk;
        } else if (name == "DeviceInitialisation") {
            Require(!deviceInit && i < start, "Duplicate or misplaced device initialization");
            deviceInit = &chunk;
        } else if (name == "Internal::Beginning of Capture") {
            Require(start == chunks.children.size(), "Multi-frame capture is outside this profile");
            start = i;
        } else if (name == "Internal::Context Configuration") {
            Require(schema_ >= 0x1e && !config && i == start + 1, "Expected exactly one frame EGL context");
            config = &chunk;
        } else if (name == "Internal::Context Initialisation") {
            const auto framebuffer = Name(chunk, "FBO0_ID");
            Require(schema_ < 0x1e && framebuffer && (!legacyContextFbo || framebuffer == legacyContextFbo),
                    "Expected a single legacy EGL context");
            legacyContextFbo = framebuffer;
        } else if (name == "Internal::End of Capture") {
            Require(start < i && i + 1 == chunks.children.size(), "Invalid end of capture boundary");
            end = i;
        } else if (name == "Internal::Initial Contents") {
            const auto id = Name(chunk, "id");
            Require(i < start && id && snapshots_.emplace(id, &chunk).second, "Duplicate or misplaced initial contents");
        } else if (start == chunks.children.size() && (name == "glVertexArrayElementBuffer" || name == "glBindVertexBuffer")) {
            const auto slot = name == "glVertexArrayElementBuffer" ? UINT32_MAX :
                              static_cast<unsigned>(UInt(chunk, "bindingindex"));
            finalSetupVaoBindings_[{Name(chunk, "vaobj"), slot}] = i;
        }
    }
    Require(driverInit && deviceInit && start < end && end < chunks.children.size(), "Missing captured frame or initialization");
    if (schema_ < 0x1e) {
        const auto globalFbo = Name(*deviceInit, "FBO 0 ID");
        Require(globalFbo, "Missing legacy default framebuffer");
        defaultFramebuffers_.insert(globalFbo);
        if (legacyContextFbo) defaultFramebuffers_.insert(legacyContextFbo);
        Bootstrap(driverInit->Field("InitParams"));
        const auto vao = Name(*deviceInit, "vao");
        if (vao) {
            Add(Object::VertexArray, vao);
            Call("glGenVertexArrays", "n arrays", {1, Array({vao})});
            BindVao(vao);
        }
    } else {
        Require(config && Name(*config, "FBO"), "Missing captured EGL context or default framebuffer");
        defaultFramebuffers_.insert(Name(*config, "FBO"));
        Bootstrap(config->Field("InitParams"));
    }
    // RenderDoc exports client upload blobs with tightly packed rows.
    Call("glPixelStorei", "pname param", {0x0cf5, 1});
    auto lower = [&](size_t i, bool inFrame) {
        CheckDeadline();
        const auto& chunk = chunks.children[i];
        currentChunk_ = static_cast<unsigned>(i);
        const auto before = calls_.Count();
        try {
            LowerChunk(chunk, inFrame);
        } catch (const std::exception& error) {
            throw std::runtime_error("Chunk " + std::to_string(i) + " (" + std::string(chunk.Attribute("name")) + "): " + error.what());
        }
        if (inFrame) commands_.push_back({{"chunk", i}, {"name", chunk.Attribute("name")},
                                         {"first_call", before}, {"call_count", calls_.Count() - before}});
    };
    for (size_t i = 0; i < start; ++i) lower(i, false);
    for (unsigned type : {6, 2, 3, 9, 4, 7}) {
        for (const auto& [id, snapshot] : snapshots_) {
            CheckDeadline();
            if (UInt(*snapshot, "Type") != type) continue;
            try {
                Restore(*snapshot);
            } catch (const std::exception& error) {
                throw std::runtime_error("Initial resource " + std::to_string(id) + " (chunk " +
                                         std::string(snapshot->Attribute("chunkIndex")) + "): " + error.what());
            }
        }
    }
    for (const auto& [id, snapshot] : snapshots_) {
        const auto type = UInt(*snapshot, "Type");
        Require(type == 2 || type == 3 || type == 4 || type == 6 || type == 7 || type == 9,
                "Unsupported snapshot type for resource " + std::to_string(id));
    }
    RestoreState(chunks.children[start].children.at(0));
    const auto firstCall = calls_.Count();
    for (size_t i = start; i <= end; ++i) lower(i, true);
    Require(swapped_ && !draws_.empty(), "Expected one presented frame with at least one draw");
    if (!repairs_.empty()) {
        const auto& [vao, index] = repairs_.begin()->first;
        throw std::runtime_error("Unused vertex-layout repair for VAO " + std::to_string(vao) +
                                 " attribute " + std::to_string(index));
    }
    calls_.Close();
    return {{"call_count", calls_.Count()}, {"frame_start_call", firstCall},
            {"frame_end_call", calls_.Count() - 1}, {"draws", std::move(draws_)}, {"chunks", std::move(commands_)},
            {"vertex_layout_repairs", std::move(appliedRepairs_)}};
}
} // namespace

std::vector<RdcVertexLayoutRepair> ReadRdcVertexLayoutRepairs(
    const std::filesystem::path& file, const std::string& inputSha256) {
    Require(std::filesystem::is_regular_file(file), "Vertex-layout repair must be a regular JSON file");
    const auto size = std::filesystem::file_size(file);
    Require(size > 0 && size <= 64 * 1024, "Vertex-layout repair JSON exceeds the 64 KiB file limit or is empty");
    std::ifstream input(file, std::ios::binary);
    std::string bytes(static_cast<size_t>(size), '\0');
    Require(bool(input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) &&
            input.peek() == std::char_traits<char>::eof(), "Could not read the complete vertex-layout repair JSON");
    const auto doc = Json::parse(bytes);
    Require(doc.is_object() && doc.at("schema") == "gfxrecon-rdc-vertex-layout-repair/1",
            "Unsupported vertex-layout repair schema");
    auto hash = doc.at("input_sha256").get<std::string>();
    Require(hash.size() == 64 && hash.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos,
            "Invalid vertex-layout repair input SHA-256");
    std::transform(hash.begin(), hash.end(), hash.begin(), [](unsigned char c) {
        return static_cast<char>(c >= 'A' && c <= 'F' ? c - 'A' + 'a' : c);
    });
    Require(hash == inputSha256, "Vertex-layout repair SHA-256 does not match the input RDC");
    const auto& entries = doc.at("repairs");
    Require(entries.is_array() && !entries.empty() && entries.size() <= 128, "Invalid vertex-layout repair list");
    const auto number = [](const Json& entry, const char* key) {
        const auto& value = entry.at(key);
        Require(value.is_number_unsigned() || (value.is_number_integer() && value.get<int64_t>() >= 0),
                std::string("Expected an unsigned integer for ") + key);
        const auto v = value.get<uint64_t>();
        Require(v <= UINT32_MAX, std::string("Vertex-layout repair value exceeds uint32 for ") + key);
        return static_cast<uint32_t>(v);
    };
    std::vector<RdcVertexLayoutRepair> repairs;
    std::set<std::pair<uint32_t, uint32_t>> keys;
    for (const auto& entry : entries) {
        RdcVertexLayoutRepair repair{number(entry, "vao"), number(entry, "attribute"), number(entry, "binding"),
                                     number(entry, "stride"), number(entry, "components"), number(entry, "type"),
                                     number(entry, "relative_offset"), entry.at("normalized").get<bool>(),
                                     entry.at("integer").get<bool>(), entry.at("evidence").get<std::string>()};
        Require(repair.vao && repair.attribute < 16 && repair.binding < 16 && repair.components >= 1 &&
                repair.components <= 4 && repair.type && repair.relativeOffset != kUnboundVertexOffset &&
                !repair.evidence.empty() && repair.evidence.size() <= 1024,
                "Invalid vertex-layout repair format or evidence");
        Require(keys.emplace(repair.vao, repair.attribute).second, "Duplicate vertex-layout repair");
        repairs.push_back(std::move(repair));
    }
    return repairs;
}

Json LowerRdcFrame(const std::filesystem::path& staging, const Json& profile,
                   Clock::time_point deadline, const std::atomic_bool* cancel,
                   const std::vector<RdcVertexLayoutRepair>& repairs) {
    auto document = ReadXml(staging / "capture.zip.xml", cancel);
    return Frame(staging, deadline, cancel, repairs).Convert(document, profile);
}
} // namespace gfx
