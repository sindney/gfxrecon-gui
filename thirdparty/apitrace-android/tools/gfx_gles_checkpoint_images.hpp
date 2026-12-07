#pragma once

#include "glproc.hpp"
#include <cstdint>
#include <vector>

namespace gfxgles {
struct CheckpointImage {
    GLenum format;
    int width, height;
    // The z coordinate is a cube face, array layer or volume slice.
    int level, slice;
    bool compressed;
};

// Copies compatible image storage into an unsigned integer texture before
// reading, preserving compressed blocks and packed/float color bit patterns.
class CheckpointImageReadback {
    GLuint framebuffer = 0, carrier = 0;
    GLenum carrierFormat = 0;
    int carrierWidth = 0, carrierHeight = 0;
    std::vector<uint32_t> pixels;
    GLuint depthTexture = 0, depthOutput = 0, depthProgram = 0, stencilProgram = 0;
    GLenum depthFormat = 0;
    int depthWidth = 0, depthHeight = 0;
    bool readDepth(GLuint name, GLenum target, const CheckpointImage& image, std::vector<uint8_t>& output);
public:
    CheckpointImageReadback();
    ~CheckpointImageReadback();
    CheckpointImageReadback(const CheckpointImageReadback&) = delete;
    CheckpointImageReadback& operator=(const CheckpointImageReadback&) = delete;
    static uint64_t bytes(const CheckpointImage& image);
    bool read(GLuint name, GLenum target, const CheckpointImage& image, std::vector<uint8_t>& output);
    bool upload(GLuint name, GLenum target, const CheckpointImage& image, const std::vector<uint8_t>& data);
    // Component verification recreates one image at a time and reads back the
    // result. The full checkpoint must later group images into whole textures.
    bool verify(const CheckpointImage& image, const std::vector<uint8_t>& expected, std::vector<uint8_t>& actual);
};
}
