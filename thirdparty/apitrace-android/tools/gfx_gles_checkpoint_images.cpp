#include "gfx_gles_checkpoint_images.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace gfxgles {
namespace {
struct Encoding {
    GLenum carrier = 0;
    GLenum uploadFormat = 0, uploadType = 0;
    unsigned bytes = 0, blockWidth = 1, blockHeight = 1;
    unsigned components = 1;
};

Encoding encoding(const CheckpointImage& image) {
    // OpenGL ES 3.2 tables 16.3 and 16.4 define the compatible sizes and formats.
    if (image.compressed) {
        constexpr std::array<std::array<unsigned, 2>, 14> astc{{
            {4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
            {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}
        }};
        if ((image.format >= GL_COMPRESSED_RGBA_ASTC_4x4_KHR && image.format <= GL_COMPRESSED_RGBA_ASTC_12x12_KHR) ||
            (image.format >= GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4_KHR && image.format <= GL_COMPRESSED_SRGB8_ALPHA8_ASTC_12x12_KHR)) {
            const auto& dims = astc.at(image.format & 15);
            return {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 16, dims[0], dims[1], 4};
        }
        switch (image.format) {
        case GL_COMPRESSED_RGBA8_ETC2_EAC:
        case GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC:
        case GL_COMPRESSED_RG11_EAC:
        case GL_COMPRESSED_SIGNED_RG11_EAC:
            return {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 16, 4, 4, 4};
        case GL_COMPRESSED_RGB8_ETC2:
        case GL_COMPRESSED_SRGB8_ETC2:
        case GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2:
        case GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2:
        case GL_COMPRESSED_R11_EAC:
        case GL_COMPRESSED_SIGNED_R11_EAC:
            return {GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT, 8, 4, 4, 2};
        default:
            return {};
        }
    }
    switch (image.format) {
    case GL_R8:
    case GL_R8UI:
        return {GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE, 1};
    case GL_RG8:
    case GL_R16F:
    case GL_R16UI:
        return {GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT, 2};
    case GL_RGBA8:
    case GL_RGBA8UI:
    case GL_SRGB8_ALPHA8:
    case GL_R32F:
    case GL_R32UI:
    case GL_RGB10_A2:
    case GL_R11F_G11F_B10F:
        return {GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, 4};
    case GL_RGBA16F:
        return {GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT, 8, 1, 1, 2};
    case GL_RGBA32F:
    case GL_RGBA32UI:
        return {GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT, 16, 1, 1, 4};
    default:
        return {};
    }
}
constexpr uint64_t maxImagePixels = 8ull * 1024 * 1024;

std::array<int, 2> carrierSize(const CheckpointImage& image, const Encoding& format) {
    return {int((uint64_t(image.width) + format.blockWidth - 1) / format.blockWidth),
            int((uint64_t(image.height) + format.blockHeight - 1) / format.blockHeight)};
}

bool okay() {
    bool success = true;
    while (glGetError() != GL_NO_ERROR) success = false;
    return success;
}

bool depth24(GLenum format) {
    return format == GL_DEPTH_COMPONENT24 || format == GL_DEPTH24_STENCIL8;
}

GLuint makeTexture(GLenum format, int width, int height) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexStorage2D(GL_TEXTURE_2D, 1, format, width, height);
    return texture;
}

GLuint makeDepthProgram(bool stencil) {
    const char* prefix = stencil ? "#version 320 es\n#define STENCIL 1\n" : "#version 320 es\n";
    const char* body = R"(
        precision highp float;
        precision highp int;
        #ifdef STENCIL
        uniform highp usampler2D inputTexture;
        #else
        uniform highp sampler2D inputTexture;
        #endif
        layout(local_size_x=8, local_size_y=8) in;
        layout(std430, binding=0) buffer Output { uint texels[]; };
        void main() {
            ivec2 point = ivec2(gl_GlobalInvocationID.xy);
            ivec2 extent = textureSize(inputTexture, 0);
            if (any(greaterThanEqual(point, extent))) return;
            int index = point.y * extent.x + point.x;
            #ifdef STENCIL
            texels[index] |= texelFetch(inputTexture, point, 0).r;
            #else
            // Undo the normalized binary32 conversion for a 24-bit depth.
            // Scaling by the power of two avoids a second rounding step.
            float depth = texelFetch(inputTexture, point, 0).r;
            uint bits = uint(depth * 16777216.0) - uint(depth >= 0.5);
            texels[index] = bits << 8;
            #endif
        })";
    const char* sources[]{prefix, body};
    const auto shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 2, sources, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    GLuint program = 0;
    if (compiled) {
        program = glCreateProgram();
        glAttachShader(program, shader);
        glLinkProgram(program);
        GLint linked = GL_FALSE;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            glDeleteProgram(program);
            program = 0;
        }
    }
    glDeleteShader(shader);
    return program;
}
}

CheckpointImageReadback::CheckpointImageReadback() {
    glGenFramebuffers(1, &framebuffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    for (auto name : {GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS,
                      GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_PIXELS,
                      GL_UNPACK_IMAGE_HEIGHT, GL_UNPACK_SKIP_IMAGES}) glPixelStorei(name, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
}

CheckpointImageReadback::~CheckpointImageReadback() {
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &carrier);
    glDeleteTextures(1, &depthTexture);
    glDeleteBuffers(1, &depthOutput);
    glDeleteProgram(depthProgram);
    glDeleteProgram(stencilProgram);
}

uint64_t CheckpointImageReadback::bytes(const CheckpointImage& image) {
    if (image.width <= 0 || image.height <= 0) return 0;
    if (!image.compressed && depth24(image.format)) {
        const auto count = uint64_t(image.width) * image.height;
        return count <= maxImagePixels ? count * 4 : 0;
    }
    const auto format = encoding(image);
    if (!format.carrier) return 0;
    // The tested Adreno driver silently leaves partial edge blocks uncopied.
    // Retain original upload provenance before covering those subresources.
    if (image.width % format.blockWidth || image.height % format.blockHeight) return 0;
    const auto [width, height] = carrierSize(image, format);
    const auto count = uint64_t(width) * height;
    return count <= maxImagePixels ? count * format.bytes : 0;
}

bool CheckpointImageReadback::readDepth(GLuint name, GLenum target, const CheckpointImage& image,
                                       std::vector<uint8_t>& output) {
    if (!depthProgram) depthProgram = makeDepthProgram(false);
    const bool hasStencil = image.format == GL_DEPTH24_STENCIL8;
    if (hasStencil && !stencilProgram) stencilProgram = makeDepthProgram(true);
    if (!depthProgram || (hasStencil && !stencilProgram)) {
        okay();
        return false;
    }
    glActiveTexture(GL_TEXTURE0);
    glBindSampler(0, 0);
    if (!depthTexture || depthFormat != image.format || depthWidth != image.width || depthHeight != image.height) {
        glDeleteTextures(1, &depthTexture);
        depthTexture = makeTexture(image.format, image.width, image.height);
        if (!okay()) {
            glDeleteTextures(1, &depthTexture);
            depthTexture = 0;
            return false;
        }
        depthFormat = image.format;
        depthWidth = image.width;
        depthHeight = image.height;
    }
    glCopyImageSubData(name, target, image.level, 0, 0, image.slice,
                       depthTexture, GL_TEXTURE_2D, 0, 0, 0, 0, image.width, image.height, 1);
    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT);
    glBindTexture(GL_TEXTURE_2D, depthTexture);
    if (hasStencil) glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
    const auto size = bytes(image);
    if (!depthOutput) glGenBuffers(1, &depthOutput);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, depthOutput);
    glBufferData(GL_SHADER_STORAGE_BUFFER, size, nullptr, GL_STREAM_READ);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, depthOutput);
    const auto groupsX = (image.width + 7) / 8;
    const auto groupsY = (image.height + 7) / 8;
    glUseProgram(depthProgram);
    glDispatchCompute(groupsX, groupsY, 1);
    if (hasStencil) {
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
        glUseProgram(stencilProgram);
        glDispatchCompute(groupsX, groupsY, 1);
    }
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    if (!okay()) return false;
    output.resize(size);
    const auto* mapped = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, size, GL_MAP_READ_BIT);
    if (!mapped) {
        okay();
        return false;
    }
    std::memcpy(output.data(), mapped, size);
    const bool valid = glUnmapBuffer(GL_SHADER_STORAGE_BUFFER) == GL_TRUE;
    return okay() && valid;
}

bool CheckpointImageReadback::read(GLuint name, GLenum target, const CheckpointImage& image, std::vector<uint8_t>& output) {
    if (!bytes(image)) return false;
    if (depth24(image.format)) return readDepth(name, target, image, output);
    const auto format = encoding(image);
    const auto dimensions = carrierSize(image, format);
    const int width = dimensions[0], height = dimensions[1];
    if (!carrier || carrierFormat != format.carrier || carrierWidth != width || carrierHeight != height) {
        glDeleteTextures(1, &carrier);
        glGenTextures(1, &carrier);
        glBindTexture(GL_TEXTURE_2D, carrier);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexStorage2D(GL_TEXTURE_2D, 1, format.carrier, width, height);
        if (!okay()) {
            glDeleteTextures(1, &carrier);
            carrier = 0;
            return false;
        }
        carrierFormat = format.carrier;
        carrierWidth = width;
        carrierHeight = height;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, carrier, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
    const auto count = size_t(width) * height;
    pixels.resize(count * 4);
    auto transfer = [&] {
        glCopyImageSubData(name, target, image.level, 0, 0, image.slice,
                           carrier, GL_TEXTURE_2D, 0, 0, 0, 0, image.width, image.height, 1);
        glReadPixels(0, 0, width, height, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels.data());
        return okay();
    };
    if (image.compressed) {
        // A successful API return need not mean every block was copied on
        // this driver. Prove any pixel equal to the clear pattern by reading
        // again with a different initial carrier value.
        constexpr GLuint first[]{0x1428c6e7, 0x64c02719, 0xa5e06eb3, 0x4cac383d};
        constexpr GLuint second[]{0xe7a21d99, 0x198827a4, 0xb36f2065, 0x3dc3ca40};
        glDisable(GL_SCISSOR_TEST);
        glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearBufferuiv(GL_COLOR, 0, first);
        if (!transfer()) return false;
        for (size_t i = 0; i < count; ++i) {
            if (!std::equal(first, first + format.components, pixels.data() + i * 4)) continue;
            const auto previous = pixels;
            glClearBufferuiv(GL_COLOR, 0, second);
            if (!transfer() || pixels != previous) return false;
            break;
        }
    } else if (!transfer()) {
        return false;
    }
    output.resize(count * format.bytes);
    for (size_t i = 0; i < count; ++i) {
        auto* destination = output.data() + i * format.bytes;
        const auto* pixel = pixels.data() + i * 4;
        if (format.bytes >= 4) std::memcpy(destination, pixel, format.bytes);
        else for (unsigned byte = 0; byte < format.bytes; ++byte) destination[byte] = *pixel >> (byte * 8);
    }
    return true;
}

bool CheckpointImageReadback::upload(GLuint name, GLenum target, const CheckpointImage& image,
                                     const std::vector<uint8_t>& data) {
    if (!bytes(image) || bytes(image) != data.size()) return false;
    if (depth24(image.format)) {
        const bool stencil = image.format == GL_DEPTH24_STENCIL8;
        const void* payload = data.data();
        if (!stencil) {
            // D24 uses normalized GL_UNSIGNED_INT uploads. Replicate the top
            // eight depth bits into the low bits to recover the same D24 value.
            pixels.resize(data.size() / sizeof(uint32_t));
            std::memcpy(pixels.data(), data.data(), data.size());
            for (auto& texel : pixels) texel |= texel >> 24;
            payload = pixels.data();
        }
        glBindTexture(target, name);
        const auto format = stencil ? GL_DEPTH_STENCIL : GL_DEPTH_COMPONENT;
        const auto type = stencil ? GL_UNSIGNED_INT_24_8 : GL_UNSIGNED_INT;
        if (target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_3D) {
            glTexSubImage3D(target, image.level, 0, 0, image.slice, image.width, image.height, 1, format, type, payload);
        } else {
            const auto face = target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + image.slice : target;
            glTexSubImage2D(face, image.level, 0, 0, image.width, image.height, format, type, payload);
        }
        return okay();
    }
    const auto format = encoding(image);
    const auto [width, height] = carrierSize(image, format);
    const auto upload = makeTexture(format.carrier, width, height);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format.uploadFormat, format.uploadType, data.data());
    glCopyImageSubData(upload, GL_TEXTURE_2D, 0, 0, 0, 0,
                       name, target, image.level, 0, 0, image.slice, width, height, 1);
    glDeleteTextures(1, &upload);
    return okay();
}

bool CheckpointImageReadback::verify(const CheckpointImage& image, const std::vector<uint8_t>& expected,
                                     std::vector<uint8_t>& actual) {
    if (!bytes(image) || bytes(image) != expected.size()) return false;
    const auto texture = makeTexture(image.format, image.width, image.height);
    const CheckpointImage rebuilt{image.format, image.width, image.height, 0, 0, image.compressed};
    const bool success = okay() && upload(texture, GL_TEXTURE_2D, rebuilt, expected) &&
                         read(texture, GL_TEXTURE_2D, rebuilt, actual) && actual == expected;
    glDeleteTextures(1, &texture);
    return success;
}
}
