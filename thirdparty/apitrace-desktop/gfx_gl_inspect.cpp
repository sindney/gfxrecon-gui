#include "gfx_gl_inspect.hpp"

#include "gfx_gles_clone.hpp"
#include "gfx_gles_state.hpp"
#include "glstate_internal.hpp"
#include "glretrace.hpp"
#include "glstate.hpp"
#include "trace_model.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace gfxgl {
namespace {
using Json = nlohmann::json;

constexpr uint64_t imageBudget = 128ull * 1024 * 1024;
constexpr uint64_t outputReserve = 32ull * 1024 * 1024;
constexpr uint64_t sourceBudget = 32ull * 1024 * 1024;
uint64_t retainedSourceBytes = 0;
std::map<std::pair<uint64_t, GLuint>, Json> linkedPrograms;
Json state;
struct ShaderOverride {
    GLuint original = 0;
    GLuint replacement = 0;
    GLenum drawError = GL_NO_ERROR;
    Json provenance;
};
ShaderOverride shaderOverride;

struct Selection {
    const char* directory = std::getenv("GFXRECON_GL_INSPECTION_DIR");
    unsigned long long call = 0;

    Selection() {
        const auto* value = std::getenv("GFXRECON_GL_INSPECTION_CALL");
        char* end = nullptr;
        if (value) call = std::strtoull(value, &end, 10);
        if (!value || end == value || *end) directory = nullptr;
    }
};

const Selection& selection() {
    static const Selection selected;
    return selected;
}

GLint integer(GLenum property) {
    GLint value = 0;
    glGetIntegerv(property, &value);
    return value;
}

uint64_t shareGroup() {
    return glretrace::getCurrentContext()->inspectionShareGroup;
}

const char* stageName(GLenum type) {
    switch (type) {
    case GL_VERTEX_SHADER: return "vertex";
    case GL_FRAGMENT_SHADER: return "fragment";
    case GL_GEOMETRY_SHADER: return "geometry";
    case GL_TESS_CONTROL_SHADER: return "tessellationControl";
    case GL_TESS_EVALUATION_SHADER: return "tessellationEvaluation";
    case GL_COMPUTE_SHADER: return "compute";
    default: return nullptr;
    }
}

void writeJson(const std::string& path, const Json& data) {
    std::ofstream output(path, std::ios::binary);
    output << data.dump(-1, ' ', false, Json::error_handler_t::replace);
    output.close();
    if (!output) throw std::runtime_error("Could not write selected OpenGL inspection file " + path);
}

struct ImageExport {
    std::string directory;
    Json resources = Json::array();
    Json unavailable = Json::array();
    std::string primary;
    uint64_t remaining = imageBudget;

    void failure(const Json& metadata, const char* reason) {
        auto row = metadata;
        row["reason"] = reason;
        unavailable.push_back(std::move(row));
    }

    void save(const image::Image& image, Json metadata) {
        if (image.sizeInBytes() > remaining) {
            failure(metadata, "Selected draw exceeds the image readback budget");
            return;
        }
        const auto file = "image-" + std::to_string(resources.size()) + ".png";
        if (!image.writePNG((directory + "/" + file).c_str())) {
            failure(metadata, "Could not write the OpenGL preview");
            return;
        }
        const auto aspect = metadata.value("aspect", std::string{});
        if (aspect == "DEPTH" && image.channelType == image::TYPE_FLOAT) {
            // PNG is a preview. Keep full precision samples in display row order.
            std::ofstream out(directory + "/" + file + ".depth.bin", std::ios::binary);
            const auto rowBytes = image.width * image.bytesPerPixel;
            for (unsigned row = 0; row < image.height; ++row) {
                const auto sourceRow = image.flipped ? image.height - 1 - row : row;
                out.write(reinterpret_cast<const char*>(image.pixels + sourceRow * rowBytes), rowBytes);
            }
            out.close();
            if (out) metadata["readback_format"] = "D32_FLOAT";
        }
        metadata["api"] = "opengl";
        metadata["file"] = file;
        metadata["dimensions"] = {image.width, image.height};
        remaining -= image.sizeInBytes();
        if (primary.empty() && metadata.value("category", "") == "output" && aspect != "STENCIL") primary = file;
        resources.push_back(std::move(metadata));
    }
};

void readTexture(ImageExport& images, GLenum target, GLint level, Json metadata) {
    GLint width = 0, height = 1, layers = 1, format = 0, depthBits = 0, redType = 0;
    glstate::flushErrors();
    glGetTexLevelParameteriv(target, level, GL_TEXTURE_WIDTH, &width);
    if (target != GL_TEXTURE_1D) glGetTexLevelParameteriv(target, level, GL_TEXTURE_HEIGHT, &height);
    if (target == GL_TEXTURE_3D || target == GL_TEXTURE_2D_ARRAY || target == GL_TEXTURE_CUBE_MAP_ARRAY)
        glGetTexLevelParameteriv(target, level, GL_TEXTURE_DEPTH, &layers);
    if (target == GL_TEXTURE_1D_ARRAY) { layers = height; height = 1; }
    glGetTexLevelParameteriv(target, level, GL_TEXTURE_INTERNAL_FORMAT, &format);
    glGetTexLevelParameteriv(target, level, GL_TEXTURE_DEPTH_SIZE, &depthBits);
    glGetTexLevelParameteriv(target, level, GL_TEXTURE_RED_TYPE, &redType);
    metadata["format"] = glstate::enumToString(format);
    metadata["aspect"] = depthBits ? "DEPTH" : "COLOR";
    if (glGetError() != GL_NO_ERROR || width <= 0 || height <= 0 || layers <= 0) {
        images.failure(metadata, "Texture level is undefined on the replay driver");
        return;
    }
    if (redType == GL_INT || redType == GL_UNSIGNED_INT || target == GL_TEXTURE_2D_MULTISAMPLE ||
        target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY) {
        images.failure(metadata, "Integer and multisample sampled textures require a specialized preview");
        return;
    }
    const unsigned channels = depthBits ? 1 : 4;
    const uint64_t sliceBytes = uint64_t(width) * height * channels;
    // Read the base image and show the first slice of array and 3D textures.
    if (sliceBytes > images.remaining || uint64_t(layers) > images.remaining / sliceBytes) {
        images.failure(metadata, "Texture level exceeds the readback budget");
        return;
    }
    const bool floatDepth = depthBits && uint64_t(layers) <= images.remaining / sliceBytes / sizeof(float);
    const auto formatType = depthBits ? GL_DEPTH_COMPONENT : GL_RGBA;
    const auto sampleType = floatDepth ? GL_FLOAT : GL_UNSIGNED_BYTE;
    const auto channelType = floatDepth ? image::TYPE_FLOAT : image::TYPE_UNORM8;
    image::Image image(width, height, channels, true, channelType);
    const glstate::Context context;
    glstate::PixelPackState pack(context);
    if (layers == 1) {
        glGetTexImage(target, level, formatType, sampleType, image.pixels);
    } else {
        std::vector<unsigned char> samples(uint64_t(image.sizeInBytes()) * layers);
        glGetTexImage(target, level, formatType, sampleType, samples.data());
        std::copy_n(samples.data(), image.sizeInBytes(), image.pixels);
        metadata["arrayLayer"] = 0;
        metadata["arrayLayers"] = layers;
    }
    if (glGetError() == GL_NO_ERROR) images.save(image, std::move(metadata));
    else images.failure(metadata, "The replay driver could not read this texture level");
}

void readInputs(ImageExport& images) {
    const auto active = integer(GL_ACTIVE_TEXTURE);
    for (const auto& texture : state.at("textures")) {
        const auto object = texture.at("replay_texture");
        if (!object.is_number_unsigned() && !object.is_number_integer()) continue;
        if (object == 0) continue;
        const auto target = texture.at("texture_target").get<GLenum>();
        const auto base = texture.value("base_level", Json(0));
        const auto unit = texture.at("unit").get<GLint>();
        const auto level = base.is_number_integer() ? base.get<GLint>() : 0;
        Json metadata{{"category","input"},{"role","sampledImage"},{"uniform",texture.at("uniform")},
            {"binding",unit},{"arrayIndex",texture.at("array_index")},{"imageId",object},{"replay_texture",object},
            {"textureTarget",target},{"mipLevel",level},{"referenced_by",texture.at("referenced_by")}};
        // Unassigned stage ownership on GL 4.1 is represented by an empty list.
        glActiveTexture(GL_TEXTURE0 + unit);
        if (target == GL_TEXTURE_CUBE_MAP) {
            for (unsigned face = 0; face < 6; ++face) {
                metadata["cubeFace"] = face;
                readTexture(images, GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, level, metadata);
            }
        } else {
            readTexture(images, target, level, std::move(metadata));
        }
    }
    glActiveTexture(active);
}

void readOutputs(ImageExport& images) {
    const auto& framebuffer = state.at("framebuffer");
    const auto object = framebuffer.at("draw").get<GLint>();
    const auto slots = object ? std::min(glstate::getDrawBufferImageCount(), 16) : 1;
    const auto read = [&](int slot, const char* aspect, GLenum attachment) {
        Json metadata{{"category","output"},{"role","attachment"},{"aspect",aspect},{"framebuffer",object},
            {"location",std::max(slot,0)},{"imageId",0},{"mipLevel",0},{"stage","fragment"}};
        bool attached = false;
        for (const auto& row : framebuffer.at("attachments")) {
            if (row.at("aspect") != aspect) continue;
            if (slot >= 0 && row.at("location") != attachment - GL_COLOR_ATTACHMENT0) continue;
            attached = true;
            metadata["imageId"] = row.at("replay_object");
            metadata["mipLevel"] = row.value("mip", 0);
            if (row.contains("layer")) metadata["arrayLayer"] = row.at("layer");
            break;
        }
        if (object && slot < 0 && !attached) return;
        GLenum format = GL_NONE;
        std::unique_ptr<image::Image> image(glstate::getDrawBufferImage(slot, false, images.remaining, &format));
        if (format != GL_NONE) metadata["format"] = glstate::formatToString(format);
        if (image) images.save(*image, std::move(metadata));
        else if (attached || slot >= 0)
            images.failure(metadata, "The replay driver could not read this framebuffer attachment");
    };
    for (int slot = 0; slot < slots; ++slot) {
        const auto attachment = integer(object ? GL_DRAW_BUFFER0 + slot : GL_DRAW_BUFFER);
        if (attachment != GL_NONE) read(slot, "COLOR", attachment);
    }
    read(-1, "DEPTH", GL_DEPTH_ATTACHMENT);
    read(-2, "STENCIL", GL_STENCIL_ATTACHMENT);
}
void writeInspection(const trace::Call& call, const ImageExport& images) {
    writeJson(images.directory + "/pipeline.json", state);
    writeJson(images.directory + "/inspection.json", {{"schema","gfx-gles-inspection/1"},{"api","opengl"},
        {"call",call.no},{"primary",images.primary},{"resources",images.resources},{"unavailable",images.unavailable}});
}

void restoreShader() {
    if (!shaderOverride.replacement) return;
    glUseProgram(shaderOverride.original);
    glretrace::getCurrentContext()->currentProgram = shaderOverride.original;
    glDeleteProgram(shaderOverride.replacement);
    shaderOverride = {};
}

bool preservesRows(const Json& captured, const Json& effective, const char* section,
                   std::initializer_list<const char*> fields, std::string& error) {
    const auto original = captured.value(section,Json::array());
    for (const auto& row : effective.value(section,Json::array())) {
        const auto same = [&](const Json& prior) {
            if (prior.at("name") != row.at("name")) return false;
            return std::all_of(fields.begin(), fields.end(), [&](const char* field) {
                return prior.value(field,Json{}) == row.value(field,Json{});
            });
        };
        if (std::none_of(original.begin(),original.end(),same)) {
            error = std::string("Edited shader introduces an incompatible ") + section + " binding for "
                + row.at("name").get<std::string>();
            return false;
        }
    }
    return true;
}

bool applyShaderOverride(const trace::Call& call, const char* file, const char* directory) {
    auto& report = state["shader_override"];
    report = {{"success",false},{"applied",false},{"scope","selected native draw"}};
    const auto fail = [&](const char* code, const std::string& error) {
        restoreShader();
        report["code"] = code;
        report["error"] = error;
        return false;
    };

    std::ifstream input(file, std::ios::binary);
    const auto request = Json::parse(input,nullptr,false);
    if (!request.is_object() || request.value("schema",std::string{}) != "gfx-gl-shader-override/1")
        return fail("shader_override_invalid", "Invalid desktop OpenGL shader override request");
    const bool compileOnly = request.value("compile_only",false);
    report["compile_only"] = compileOnly;
    const std::string function = call.name();
    if (function.rfind("glDraw",0) != 0 && function.rfind("glMultiDraw",0) != 0)
        return fail("shader_override_unavailable", "Shader replacement requires a graphics draw");
    auto& program = state.at("program");
    if (!program.value("trace_program",0u) || !program.contains("link_call"))
        return fail("shader_override_unavailable", "The draw has no source-backed monolithic program identity");
    if (request.at("call") != state.at("call") || request.at("trace_program") != program.at("trace_program") ||
        request.at("share_group") != program.at("share_group") || request.at("link_call") != program.at("link_call"))
        return fail("shader_override_mismatch", "The request belongs to another native call or linked program");
    const auto native = program.at("replay_program").get<GLuint>();
    if (!native || program.value("separable",false))
        return fail("shader_override_unavailable", "Shader replacement requires one linked monolithic program");

    auto sources = Json::object();
    for (const auto& stage : program.at("stages")) {
        const auto name = stage.at("stage").get<std::string>();
        sources[name] = stage.value("source",std::string{});
    }
    if (sources.size() != 2 || sources.value("vertex",std::string{}).empty() ||
        sources.value("fragment",std::string{}).empty())
        return fail("shader_override_unavailable", "Complete retained vertex and fragment GLSL is required");
    const auto& edits = request.at("stages");
    if (!edits.is_object() || edits.empty()) return fail("shader_override_invalid", "No edited stage source supplied");
    GLboolean transformFeedback = GL_FALSE;
    if (versionAtLeast(4,0)) glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE,&transformFeedback);
    if (transformFeedback) return fail("shader_override_unavailable", "The draw has active transform feedback");
    program["outputs"] = fragmentOutputs(native, sources.at("fragment").get_ref<const std::string&>());
    if (program["outputs"].empty() && integer(GL_DRAW_BUFFER0) != GL_NONE)
        return fail("shader_override_unavailable", "The captured fragment outputs could not be identified by name");

    std::string error;
    const auto replacement = gfxgles::cloneProgram(program,edits,false,error);
    if (!replacement) return fail("shader_compile_failed",error);
    shaderOverride.original = native;
    shaderOverride.replacement = replacement;
    shaderOverride.provenance = programProvenance(native);
    shaderOverride.provenance["origin"] = "Source override for the selected native draw";
    for (auto& stage : shaderOverride.provenance.at("stages")) {
        const auto name = stage.at("stage").get<std::string>();
        if (!edits.contains(name)) continue;
        stage["source"] = edits.at(name);
        stage["source_origin"] = "user override";
    }

    glUseProgram(replacement);
    const GLenum bindError = glGetError();
    if (bindError != GL_NO_ERROR) return fail("shader_replay_failed",glstate::enumToString(bindError));
    glretrace::getCurrentContext()->currentProgram = replacement;
    glValidateProgram(replacement);
    GLint valid = GL_FALSE;
    glGetProgramiv(replacement,GL_VALIDATE_STATUS,&valid);
    if (!valid) {
        char log[4096]{};
        glGetProgramInfoLog(replacement,sizeof(log),nullptr,log);
        return fail("shader_replay_failed",std::string("Program validation: ") + log);
    }

    auto effective = gfxgles::pipelineState(call);
    auto& executable = effective.at("program");
    const auto fragment = edits.value("fragment",sources.at("fragment").get<std::string>());
    executable["outputs"] = fragmentOutputs(replacement,fragment);
    if (executable["outputs"] != program["outputs"]) {
        const auto sort = [](Json outputs) {
            std::sort(outputs.begin(),outputs.end(),[](const auto& a,const auto& b){return a.at("name") < b.at("name");});
            return outputs;
        };
        if (sort(executable["outputs"]) != sort(program["outputs"]))
            return fail("shader_interface_changed", "Edited GLSL changed the active fragment output names or locations");
    }
    if (!executable.value("storage_blocks",Json::array()).empty())
        return fail("shader_interface_changed", "Storage-block programs need explicit binding and layout validation");
    if (!preservesRows(program,executable,"attributes",{"location","shader_type","array_element","matrix_column"},error) ||
        !preservesRows(program,executable,"uniforms",{"type","array_size","block_index","offset","array_stride","matrix_stride","row_major"},error) ||
        !preservesRows(program,executable,"uniform_blocks",{"layout_bytes","binding"},error))
        return fail("shader_interface_changed",error);

    if (compileOnly) {
        restoreShader();
    } else {
        gfxgles::captureBuffers(call,effective,directory);
        for (const auto* key : {"mesh","buffers","buffer_readback_bytes","textures"})
            state[key] = std::move(effective.at(key));
        state["effective_program"] = std::move(executable);
        report["replacement_replay_program"] = replacement;
    }
    report["success"] = true;
    return true;
}

}

bool enabled() { return selection().directory != nullptr; }

bool versionAtLeast(int major, int minor) {
    const auto actual = integer(GL_MAJOR_VERSION);
    return actual > major || (actual == major && integer(GL_MINOR_VERSION) >= minor);
}

uint64_t contextIdentity() { return glretrace::getCurrentContext()->inspectionContext; }

Json programProvenance(unsigned nativeProgram) {
    if (shaderOverride.replacement && nativeProgram == shaderOverride.replacement)
        return shaderOverride.provenance;
    const auto found = linkedPrograms.find({shareGroup(),nativeProgram});
    Json info = found != linkedPrograms.end() ? found->second : Json{{"trace_program",0},{"stages",Json::array()},
        {"source_reason","No GLSL was retained for the linked replay program"}};
    info["trace_context"] = contextIdentity();
    info["share_group"] = shareGroup();
    return info;
}

void retainLinkedProgram(const trace::Call& call, unsigned nativeProgram) {
    if (!enabled() || !nativeProgram || !glretrace::getCurrentContext()) return;
    GLint linked = 0;
    glGetProgramiv(nativeProgram, GL_LINK_STATUS, &linked);
    if (!linked) return;
    const bool createdWithSource = std::string(call.name()).find("glCreateShaderProgram") == 0;
    Json stages = Json::array();
    const auto retain = [&](GLenum type, std::string source) {
        const auto* name = stageName(type);
        if (!name || source.empty() || source.size() > sourceBudget - retainedSourceBytes) return;
        retainedSourceBytes += source.size();
        for (auto& existing : stages) {
            if (existing.at("stage") != name) continue;
            existing["source"].get_ref<std::string&>() += "\n\n" + source;
            return;
        }
        stages.push_back({{"stage",name},{"source",std::move(source)},{"source_origin","linked_replay_glsl"}});
    };
    if (createdWithSource && call.args.size() >= 3) {
        if (const auto* strings = call.arg(2).toArray()) {
            std::string source;
            for (const auto* value : strings->values) {
                const char* part = value->toString();
                if (!part) continue;
                if (std::strlen(part) > sourceBudget - source.size()) { source.clear(); break; }
                source += part;
            }
            retain(call.arg(0).toUInt(), std::move(source));
        }
    } else if (std::string(call.name()) == "glLinkProgram") {
        GLuint shaders[64]{};
        GLsizei count = 0;
        glGetAttachedShaders(nativeProgram, 64, &count, shaders);
        for (GLsizei i = 0; i < count; ++i) {
            GLint size = 0, type = 0;
            glGetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &size);
            if (size <= 1 || uint64_t(size) > sourceBudget - retainedSourceBytes) continue;
            glGetShaderiv(shaders[i], GL_SHADER_TYPE, &type);
            std::string source(size, '\0');
            GLsizei written = 0;
            glGetShaderSource(shaders[i], size, &written, source.data());
            source.resize(written);
            retain(type, std::move(source));
        }
    }
    const auto original = createdWithSource && call.ret ? call.ret->toUInt() : call.arg(0).toUInt();
    linkedPrograms[{shareGroup(),nativeProgram}] = {{"trace_program",original},{"link_call",call.no},
        {"stages",std::move(stages)}};
}

// Diagnostic passes are terminal, just like selected-call snapshots. The
// original draw is replayed separately and supplies the inspector resources.
void exportDiagnostic(const trace::Call& call, ImageExport& images, const char* mode) {
    const auto& capability = state.at("diagnostic_capabilities");
    if (!capability.value("supported",false)) {
        state["diagnostic"] = {{"mode",mode},{"available",false},{"unavailable",capability.at("unavailable")}};
    } else if (gfxgles::renderDiagnostic(call,state,images.directory.c_str(),mode)) {
        std::unique_ptr<image::Image> mask(glstate::getDrawBufferImage(0,false,images.remaining));
        if (mask) images.save(*mask,{{"category","output"},{"aspect","COLOR"},{"imageId",0},{"role","diagnostic"}});
        if (images.primary.empty()) {
            state["diagnostic"]["available"] = false;
            state["diagnostic"]["unavailable"] = "The replay driver returned no diagnostic mask";
        }
    }
    gfxgles::finishDiagnostic();
    writeInspection(call,images);
    std::exit(0);
}

void recordOverrideDrawError(unsigned call, unsigned error) {
    if (shaderOverride.replacement && selection().call == call && shaderOverride.drawError == GL_NO_ERROR)
        shaderOverride.drawError = error;
}

void inspectCall(const trace::Call& call, bool after) {
    const auto& selected = selection();
    if (!enabled() || call.no != selected.call || !glretrace::getCurrentContext() ||
        glretrace::getCurrentContext()->insideBeginEnd || !versionAtLeast(3,3)) return;
    try {
        ImageExport images{selected.directory};
        if (!after) {
            state = gfxgles::pipelineState(call);
            if (const char* file = std::getenv("GFXRECON_GL_SHADER_OVERRIDE"); file && *file) {
                if (!applyShaderOverride(call,file,selected.directory)) {
                    writeInspection(call,images);
                    std::exit(0);
                }
            }
            // Inputs must reflect their contents before the selected draw.
            if (!state.contains("effective_program")) gfxgles::captureBuffers(call,state,selected.directory);
            state["diagnostic_capabilities"] = gfxgles::diagnosticCapabilities(state);
            if (const char* mode = std::getenv("GFXRECON_GL_DIAGNOSTIC"); mode && *mode && std::strcmp(mode,"original") != 0)
                exportDiagnostic(call, images, mode);
            images.remaining -= outputReserve;
            readInputs(images);
            state["input_preview_assets"] = std::move(images.resources);
            state["input_preview_unavailable"] = std::move(images.unavailable);
            state["image_readback_remaining"] = images.remaining + outputReserve;
            return;
        }
        if (state.empty()) return;
        if (shaderOverride.replacement) {
            const GLenum error = shaderOverride.drawError != GL_NO_ERROR ? shaderOverride.drawError : glGetError();
            restoreShader();
            auto& report = state.at("shader_override");
            if (error != GL_NO_ERROR) {
                report["success"] = false;
                report["code"] = "shader_replay_failed";
                report["error"] = std::string("The selected draw returned ") + glstate::enumToString(error);
                state.erase("effective_program");
                writeInspection(call,images);
                std::exit(0);
            }
            report["applied"] = true;
        }
        images.resources = std::move(state["input_preview_assets"]);
        images.unavailable = std::move(state["input_preview_unavailable"]);
        images.remaining = state.at("image_readback_remaining").get<uint64_t>();
        state.erase("input_preview_assets");
        state.erase("input_preview_unavailable");
        state.erase("image_readback_remaining");
        readOutputs(images);
        writeInspection(call,images);
    } catch (const std::exception& error) {
        restoreShader();
        state.clear();
        std::cerr << call.no << ": warning: OpenGL draw inspection: " << error.what() << '\n';
    }
}
}
