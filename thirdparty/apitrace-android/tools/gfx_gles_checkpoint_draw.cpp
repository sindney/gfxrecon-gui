#include "gfx_gles_checkpoint_draw.hpp"

#include "gfx_gles_state.hpp"
#include "glproc.hpp"
#include "trace_model.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

unsigned gfxGlesCheckpoint_buffer(unsigned);
unsigned gfxGlesCheckpoint_texture(unsigned);
void gfxGlesCheckpointBindProgramName(unsigned, unsigned);

namespace gfxgles {
namespace {
using Json = nlohmann::json;
constexpr unsigned maxBinary = 256 * 1024;

void require(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}
void checkGl(const char* phase) {
    const auto error = glGetError();
    if (error != GL_NO_ERROR) throw std::runtime_error(std::string(phase) + " GL error " + std::to_string(error));
}
GLint integer(GLenum parameter) {
    GLint value = 0;
    glGetIntegerv(parameter, &value);
    return value;
}

template <size_t Count> std::array<GLfloat, Count> floats(GLenum parameter) {
    std::array<GLfloat, Count> values{};
    glGetFloatv(parameter, values.data());
    for (auto value : values) require(std::isfinite(value), "Non-finite terminal draw state");
    return values;
}
template <size_t Count> std::array<GLint, Count> integers(GLenum parameter) {
    std::array<GLint, Count> values{};
    glGetIntegerv(parameter, values.data());
    return values;
}
GLuint traceName(const std::map<unsigned, unsigned>& names, GLuint native) {
    const auto key = names.find(native);
    require(key != names.end(), "Terminal draw resource has no unambiguous recorded name");
    return key->second;
}
bool srgbControl() {
    const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    return extensions && std::strstr(extensions, "GL_EXT_sRGB_write_control");
}

Json uniforms(GLuint program) {
    GLint count = 0, nameBytes = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
    glGetProgramiv(program, GL_ACTIVE_UNIFORM_MAX_LENGTH, &nameBytes);
    require(count >= 0 && count <= 1024 && nameBytes >= 0 && nameBytes <= 4096,
            "Terminal draw uniform inventory exceeds coverage");
    std::vector<char> name(std::max(1, nameBytes));
    auto result = Json::array();
    for (int index = 0; index < count; ++index) {
        GLsizei length = 0;
        GLint size = 0;
        GLenum type = 0;
        glGetActiveUniform(program, index, nameBytes, &length, &size, &type, name.data());
        require((type == GL_FLOAT_VEC4 || type == GL_SAMPLER_2D) && size > 0 && size <= 1024 && length > 0,
                "Unsupported terminal draw uniform type or extent");
        for (int element = 0; element < size; ++element) {
            std::string label(name.data(), length);
            const auto marker = label.find("[0]");
            require(marker != std::string::npos || size == 1, "Terminal draw uniform array index is unresolved");
            if (marker != std::string::npos) label.replace(marker, 3, "[" + std::to_string(element) + "]");
            const auto location = glGetUniformLocation(program, label.c_str());
            require(location >= 0 && result.size() < 8192, "Terminal draw uniform location is unresolved");
            Json record{{"name", label}, {"type", type}};
            if (type == GL_FLOAT_VEC4) {
                std::array<GLfloat, 4> value{};
                glGetUniformfv(program, location, value.data());
                std::array<uint32_t, 4> bits{};
                std::memcpy(bits.data(), value.data(), sizeof(bits));
                record["bits"] = bits;
            } else {
                GLint value = 0;
                glGetUniformiv(program, location, &value);
                record["unit"] = value;
            }
            result.push_back(std::move(record));
        }
    }
    return result;
}

void enable(GLenum cap, bool value) {
    if (value) glEnable(cap);
    else glDisable(cap);
}
}

bool terminalDrawCall(const trace::Call& call, bool first, bool last) {
    const std::string_view name(call.name());
    if (first) return !last && name == "glDrawElements" && call.args.size() == 4 &&
        call.arg(0).toUInt() == GL_TRIANGLES && call.arg(1).toUInt() <= 1000000 &&
        (call.arg(2).toUInt() == GL_UNSIGNED_SHORT || call.arg(2).toUInt() == GL_UNSIGNED_INT) &&
        !call.arg(3).toBlob();
    if (last) return name == "eglSwapBuffers" && call.ret && call.ret->toBool();
    return name == "eglGetCurrentContext" || name == "glFlush" ||
        (name == "glDisable" && call.args.size() == 1 && call.arg(0).toUInt() == GL_SCISSOR_TEST);
}

Json captureTerminalDraw(const trace::Call& call, unsigned recordedProgram,
                         const std::map<unsigned, unsigned>& buffers,
                         const std::map<unsigned, unsigned>& textures) {
    require(terminalDrawCall(call, true, false) && recordedProgram, "Unsupported terminal draw boundary");
    const auto drawFramebuffer = integer(GL_DRAW_FRAMEBUFFER_BINDING);
    const auto readFramebuffer = integer(GL_READ_FRAMEBUFFER_BINDING);
    const auto drawBuffer = integer(GL_DRAW_BUFFER0);
    const auto samples = integer(GL_SAMPLES);
    const auto programBinding = integer(GL_CURRENT_PROGRAM);
    const auto feedback = integer(GL_TRANSFORM_FEEDBACK_ACTIVE);
    checkGl("Query terminal draw framebuffer and executable");
    // Reading attachments is handled separately by inspection. Only the draw
    // framebuffer contributes to the covered rasterization.
    // A current glUseProgram executable takes precedence over the bound pipeline.
    if (drawFramebuffer || drawBuffer != GL_BACK || samples || !programBinding || feedback)
        throw std::runtime_error("Unsupported terminal draw targets " +
            Json{{"draw_framebuffer", drawFramebuffer}, {"read_framebuffer", readFramebuffer},
                 {"draw_buffer", drawBuffer}, {"samples", samples}, {"current_program", programBinding},
                 {"transform_feedback", feedback}}.dump());
    for (auto cap : {GL_DEPTH_TEST, GL_STENCIL_TEST, GL_RASTERIZER_DISCARD, GL_POLYGON_OFFSET_FILL,
                     GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_COVERAGE, GL_SAMPLE_MASK, GL_SAMPLE_SHADING}) {
        require(!glIsEnabled(cap), "Unsupported enable at terminal draw boundary");
    }
    for (auto target : {GL_ANY_SAMPLES_PASSED, GL_ANY_SAMPLES_PASSED_CONSERVATIVE,
                        GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN}) {
        GLint query = 0;
        glGetQueryiv(target, GL_CURRENT_QUERY, &query);
        require(!query, "Terminal draw has an active query");
    }
    const auto inspected = pipelineState(call);
    const auto& executable = inspected.at("program");
    require(executable.at("linked") == true && executable.at("separable") == false &&
            executable.at("uniform_blocks").empty() && executable.at("storage_blocks").empty(),
            "Unsupported terminal draw executable interface");
    const auto program = GLuint(programBinding);
    GLint binaryLength = 0;
    glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &binaryLength);
    require(binaryLength > 0 && unsigned(binaryLength) <= maxBinary, "Terminal draw executable binary unavailable");
    std::vector<uint8_t> binary(binaryLength);
    GLenum binaryFormat = 0;
    GLsizei bytes = 0;
    glGetProgramBinary(program, binaryLength, &bytes, &binaryFormat, binary.data());
    require(bytes > 0 && bytes <= binaryLength && binaryFormat, "Cannot export terminal draw executable");
    binary.resize(bytes);

    auto attributes = Json::array();
    for (const auto& attribute : executable.at("attributes")) {
        require(attribute.at("enabled") == 1 && attribute.at("replay_buffer") != 0,
                "Terminal draw has an unsupported constant or client vertex attribute");
        attributes.push_back({{"location", attribute.at("location")}, {"name", attribute.at("name")},
                              {"binding", attribute.at("binding")}, {"divisor", attribute.at("binding_divisor")},
                              {"offset", attribute.at("binding_offset")}, {"stride", attribute.at("binding_stride")},
                              {"components", attribute.at("components")}, {"type", attribute.at("type")},
                              {"normalized", attribute.at("normalized")}, {"integer", attribute.at("integer")},
                              {"relative", attribute.at("relative_offset")},
                              {"buffer", traceName(buffers, attribute.at("replay_buffer").get<GLuint>())}});
    }
    auto samplers = Json::array();
    for (const auto& texture : inspected.at("textures")) {
        require(texture.at("target") == "GL_TEXTURE_2D" && texture.at("replay_sampler") == 0,
                "Terminal draw has an unsupported texture target or sampler object");
        samplers.push_back({{"unit", texture.at("unit")},
                            {"texture", traceName(textures, texture.at("replay_texture").get<GLuint>())}});
    }
    auto values = uniforms(program);
    for (const auto& uniform : values) {
        if (!uniform.contains("unit")) continue;
        bool represented = false;
        for (const auto& sampler : samplers) represented |= sampler.at("unit") == uniform.at("unit");
        require(represented, "Terminal draw sampled texture binding is unresolved");
    }
    std::array<GLint, 6> blend{};
    size_t index = 0;
    for (auto parameter : {GL_BLEND_SRC_RGB, GL_BLEND_DST_RGB, GL_BLEND_SRC_ALPHA,
                           GL_BLEND_DST_ALPHA, GL_BLEND_EQUATION_RGB, GL_BLEND_EQUATION_ALPHA})
        glGetIntegeri_v(parameter, 0, &blend[index++]);
    std::array<GLboolean, 4> colorMask{};
    glGetBooleani_v(GL_COLOR_WRITEMASK, 0, colorMask.data());
    Json result{{"trace_program", recordedProgram}, {"binary", binary}, {"binary_format", binaryFormat},
                {"uniforms", std::move(values)}, {"attributes", std::move(attributes)}, {"textures", std::move(samplers)},
                {"index_buffer", traceName(buffers, integer(GL_ELEMENT_ARRAY_BUFFER_BINDING))},
                {"viewport", integers<4>(GL_VIEWPORT)}, {"scissor", integers<4>(GL_SCISSOR_BOX)},
                {"scissor_enabled", bool(glIsEnabled(GL_SCISSOR_TEST))}, {"blend_enabled", bool(glIsEnabledi(GL_BLEND, 0))},
                {"blend", blend}, {"blend_color", floats<4>(GL_BLEND_COLOR)}, {"color_mask", colorMask},
                {"dither", bool(glIsEnabled(GL_DITHER))}, {"restart", bool(glIsEnabled(GL_PRIMITIVE_RESTART_FIXED_INDEX))},
                {"cull", bool(glIsEnabled(GL_CULL_FACE))}, {"cull_mode", integer(GL_CULL_FACE_MODE)}, {"front", integer(GL_FRONT_FACE)},
                {"depth_mask", integer(GL_DEPTH_WRITEMASK)}, {"depth_range", floats<2>(GL_DEPTH_RANGE)}};
    if (srgbControl()) result["srgb"] = bool(glIsEnabled(GL_FRAMEBUFFER_SRGB_EXT));
    checkGl("Capture terminal draw state");
    return result;
}

void restoreTerminalDraw(const Json& state) {
    const auto& blob = state.at("binary");
    require(blob.is_array() && !blob.empty() && blob.size() <= maxBinary, "Invalid terminal draw executable payload");
    const auto binary = blob.get<std::vector<uint8_t>>();
    const auto program = glCreateProgram();
    glProgramBinary(program, state.at("binary_format").get<GLenum>(), binary.data(), binary.size());
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    require(linked, "Driver rejected the reconstructed terminal draw program");
    gfxGlesCheckpointBindProgramName(state.at("trace_program").get<GLuint>(), program);
    glUseProgram(program);
    for (const auto& uniform : state.at("uniforms")) {
        const auto name = uniform.at("name").get<std::string>();
        const auto location = glGetUniformLocation(program, name.c_str());
        require(location >= 0, "Reconstructed terminal draw uniform was not found");
        if (uniform.at("type") == GL_FLOAT_VEC4) {
            const auto bits = uniform.at("bits").get<std::array<uint32_t, 4>>();
            std::array<GLfloat, 4> value;
            std::memcpy(value.data(), bits.data(), sizeof(bits));
            glUniform4fv(location, 1, value.data());
        } else {
            require(uniform.at("type") == GL_SAMPLER_2D, "Invalid terminal draw uniform type");
            glUniform1i(location, uniform.at("unit").get<GLint>());
        }
    }
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    const auto index = gfxGlesCheckpoint_buffer(state.at("index_buffer").get<GLuint>());
    require(index && glIsBuffer(index), "Terminal draw index buffer was not reconstructed");
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, index);
    for (const auto& attribute : state.at("attributes")) {
        const auto location = attribute.at("location").get<GLuint>();
        const auto name = attribute.at("name").get<std::string>();
        require(glGetAttribLocation(program, name.c_str()) == GLint(location),
                "Reconstructed executable vertex location differs");
        const auto binding = attribute.at("binding").get<GLuint>();
        const auto object = gfxGlesCheckpoint_buffer(attribute.at("buffer").get<GLuint>());
        require(object && glIsBuffer(object), "Terminal draw vertex buffer was not reconstructed");
        glBindVertexBuffer(binding, object, attribute.at("offset").get<GLintptr>(), attribute.at("stride").get<GLsizei>());
        glVertexBindingDivisor(binding, attribute.at("divisor").get<GLuint>());
        const auto components = attribute.at("components").get<GLint>();
        const auto type = attribute.at("type").get<GLenum>();
        const auto relative = attribute.at("relative").get<GLuint>();
        if (attribute.at("integer") == 1) glVertexAttribIFormat(location, components, type, relative);
        else glVertexAttribFormat(location, components, type, attribute.at("normalized") == 1, relative);
        glVertexAttribBinding(location, binding);
        glEnableVertexAttribArray(location);
    }
    for (const auto& view : state.at("textures")) {
        const auto object = gfxGlesCheckpoint_texture(view.at("texture").get<GLuint>());
        require(object && glIsTexture(object), "Terminal draw texture was not reconstructed with complete storage");
        const auto unit = view.at("unit").get<GLuint>();
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindSampler(unit, 0);
        glBindTexture(GL_TEXTURE_2D, object);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    const auto viewport = state.at("viewport").get<std::array<GLint, 4>>();
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    const auto scissor = state.at("scissor").get<std::array<GLint, 4>>();
    glScissor(scissor[0], scissor[1], scissor[2], scissor[3]);
    enable(GL_SCISSOR_TEST, state.at("scissor_enabled").get<bool>());
    const auto blend = state.at("blend").get<std::array<GLenum, 6>>();
    glBlendFuncSeparatei(0, blend[0], blend[1], blend[2], blend[3]);
    glBlendEquationSeparatei(0, blend[4], blend[5]);
    if (state.at("blend_enabled").get<bool>()) glEnablei(GL_BLEND, 0);
    else glDisablei(GL_BLEND, 0);
    const auto color = state.at("blend_color").get<std::array<GLfloat, 4>>();
    glBlendColor(color[0], color[1], color[2], color[3]);
    const auto mask = state.at("color_mask").get<std::array<GLboolean, 4>>();
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
    enable(GL_DITHER, state.at("dither").get<bool>());
    enable(GL_PRIMITIVE_RESTART_FIXED_INDEX, state.at("restart").get<bool>());
    enable(GL_CULL_FACE, state.at("cull").get<bool>());
    glCullFace(state.at("cull_mode").get<GLenum>());
    glFrontFace(state.at("front").get<GLenum>());
    glDepthMask(state.at("depth_mask").get<GLint>());
    const auto range = state.at("depth_range").get<std::array<GLfloat, 2>>();
    glDepthRangef(range[0], range[1]);
    if (state.contains("srgb")) enable(GL_FRAMEBUFFER_SRGB_EXT, state.at("srgb").get<bool>());
    checkGl("Reconstruct terminal draw bindings");
}
}
