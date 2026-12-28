// Minimal, deterministic GLES2 NativeActivity fixture for capture acceptance tests.
//
// Design goals:
//   * One native shared library, no Java/Kotlin, no Gradle or network dependencies.
//   * A normal EGL context and window surface, created once per native window.
//   * Explicit GL state (clear color, viewport, scissor, depth, blend, program/VBO).
//   * Multiple glDrawArrays calls every frame; eglSwapBuffers every frame.
//   * Continuous animation while the activity is visible, with a hard floor of
//     >= 10 seconds when launched without user interaction. The loop continues
//     indefinitely while visible, so capture windows longer than 10 s work too.
//   * Verbose logcat breadcrumbs for EGL/GL failures and frame/draw counters.
//
// The fixture intentionally uses fixed-function-free GLES2 calls that work on
// all Android GLES2 devices. Debug logging is compiled into the .so.

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>

#include <android/log.h>
#include <android/native_window.h>
#include <android/window.h>
#include <android_native_app_glue.h>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <array>
#include <algorithm>
#include <vector>
#include <cstddef>
#include <string>

namespace {

const char* kLogTag = "GlesFixture";

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kLogTag, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, kLogTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kLogTag, __VA_ARGS__)

constexpr int kFrameIntervalMs = 16;       // ~60 frames/s
constexpr int kMinimumRunSeconds = 10;     // uninterrupted animation floor
constexpr int kStatusIntervalSeconds = 2;
constexpr int kDrawCallsPerFrame = 3;
constexpr int kFrameResetThreshold = 1000000000;

// Simple RGB triangle; GLES2 shaders animate it by vertex index and time.
const GLfloat kTriangleVertices[] = {
    -0.60f, -0.45f, 0.0f,
     0.60f, -0.45f, 0.0f,
     0.00f,  0.65f, 0.0f,
};

const char* kVertexShaderSource =
    "attribute vec4 a_position;\n"
    "uniform float u_phase;\n"
    "varying float v_height;\n"
    "void main() {\n"
    "  float wobble = 0.08 * sin(u_phase + a_position.x * 4.0);\n"
    "  gl_Position = vec4(a_position.x, a_position.y + wobble,\n"
    "                     a_position.z, 1.0);\n"
    "  v_height = a_position.y + 0.45;\n"
    "}\n";

const char* kFragmentShaderSource =
    "precision mediump float;\n"
    "uniform vec3 u_color;\n"
    "varying float v_height;\n"
    "void main() {\n"
    "  gl_FragColor = vec4(u_color * (0.55 + 0.45 * v_height), 1.0);\n"
    "}\n";

constexpr GLfloat ClipX(float x) { return x / 32.0f - 1.0f; }
constexpr GLfloat ClipY(float y) { return 1.0f - y / 32.0f; }
const GLfloat kDensityVertices[] = {
    ClipX(8), ClipY(8), 0, ClipX(44), ClipY(8), 0, ClipX(8), ClipY(44), 0,
    ClipX(47.75f), ClipY(48.125f), 0, ClipX(48.25f), ClipY(48.125f), 0, ClipX(48), ClipY(48.375f), 0,
};
const char* kDensityVertexSource = R"(#version 300 es
in vec4 a_position;
out vec2 v_uv;
uniform vec4 u_clip[2];
void main() { gl_Position = a_position * u_clip[1] + u_clip[0]; v_uv = a_position.xy * 0.5 + 0.5; }
)";
const char* kDensityFragmentSource = R"(#version 300 es
precision mediump float;
in vec2 v_uv;
out vec4 color;
void main() { color = vec4(v_uv, 0.2, 1.0); }
)";

constexpr size_t kPalettePrograms = 32;
constexpr size_t kCoveragePrograms = 320;
const GLfloat kPaletteQuad[] = {
    -0.92f, -0.87f, 0, 0.92f, -0.87f, 0, 0.92f, 0.87f, 0,
    -0.92f, -0.87f, 0, 0.92f, 0.87f, 0, -0.92f, 0.87f, 0,
};
const char* kPaletteVertexSource = R"(#version 300 es
in vec4 a_position;
uniform vec2 u_uv_scale;
out vec2 v_uv1;
out vec2 v_uv0;
void main() {
    gl_Position = a_position;
    v_uv1 = a_position.yx * 0.5 + 0.5;
    v_uv0 = (a_position.xy * 0.5 + 0.5) * u_uv_scale;
}
)";
const char* kPaletteFragmentSource = R"(#version 300 es
precision mediump float;
in vec2 v_uv1;
in vec2 v_uv0;
uniform float u_gain;
out vec4 color;
void main() { color = vec4(vec3(fract(v_uv0.x * 0.85 + v_uv1.x * 0.15)) * u_gain, 1.0); }
)";

struct Fixture {
    android_app* app = nullptr;
    bool window_ready = false;
    bool paused = false;
    bool initialized = false;
    bool inspection = false, inspection_checked = false;
    bool inspection_multidraw=false,inspection_multi_direct=false;
    bool inspection_native_multi=false;
    bool inspection_pipeline=false;
    bool inspection_occluded=false;
    bool inspection_astc=false;
    bool inspection_texture_replace=false;
    bool inspection_texture_batch = false;
    GLuint batch_second_program = 0, batch_textures[2]{};
    bool draw_fbo_fixture = false;
    GLuint pass_fbos[2]{}, pass_textures[2]{};
    GLint pass_uniform = -1;
    GLuint inspection_vertex_program=0,inspection_program_pipeline=0;
    GLuint inspection_commands=0,inspection_compute=0;
    void (*inspection_multi)(GLenum,const void*,GLsizei,GLsizei)=nullptr;
    void (*inspection_direct)(GLenum,const GLint*,const GLsizei*,GLsizei)=nullptr;
    GLuint inspection_vao=0,inspection_index=0,inspection_instances=0,inspection_fbo=0,inspection_color=0,inspection_depth=0,inspection_textures[4]{};

    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLint width = 0;
    EGLint height = 0;

    GLuint program = 0;
    GLuint vertex_buffer = 0;
    GLuint density_indices = 0;
    bool density = false, density_indexed = false;
    bool palette = false;
    bool inventory = false;
    std::vector<GLuint> palette_programs;
    GLuint inventory_indirect = 0;
    GLint position_attribute = -1;
    GLint phase_uniform = -1;
    GLint color_uniform = -1;

    int64_t frame_count = 0;
    int64_t draw_count = 0;
    int64_t swap_count = 0;
    timespec start_time{};
};

int64_t monotonic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

void sleep_ms(int milliseconds) {
    timespec requested{};
    requested.tv_sec = milliseconds / 1000;
    requested.tv_nsec = static_cast<long>(milliseconds % 1000) * 1000000L;
    while (nanosleep(&requested, &requested) == -1 && errno == EINTR) {
    }
}

void log_egl_error(const char* operation) {
    EGLint error = eglGetError();
    LOGE("%s failed: EGL error 0x%04x", operation, static_cast<unsigned>(error));
}

const char* egl_error_string(EGLint error) {
    switch (error) {
        case EGL_SUCCESS: return "EGL_SUCCESS";
        case EGL_NOT_INITIALIZED: return "EGL_NOT_INITIALIZED";
        case EGL_BAD_ACCESS: return "EGL_BAD_ACCESS";
        case EGL_BAD_ALLOC: return "EGL_BAD_ALLOC";
        case EGL_BAD_ATTRIBUTE: return "EGL_BAD_ATTRIBUTE";
        case EGL_BAD_CONFIG: return "EGL_BAD_CONFIG";
        case EGL_BAD_CONTEXT: return "EGL_BAD_CONTEXT";
        case EGL_BAD_CURRENT_SURFACE: return "EGL_BAD_CURRENT_SURFACE";
        case EGL_BAD_DISPLAY: return "EGL_BAD_DISPLAY";
        case EGL_BAD_MATCH: return "EGL_BAD_MATCH";
        case EGL_BAD_NATIVE_PIXMAP: return "EGL_BAD_NATIVE_PIXMAP";
        case EGL_BAD_NATIVE_WINDOW: return "EGL_BAD_NATIVE_WINDOW";
        case EGL_BAD_PARAMETER: return "EGL_BAD_PARAMETER";
        case EGL_BAD_SURFACE: return "EGL_BAD_SURFACE";
        case EGL_CONTEXT_LOST: return "EGL_CONTEXT_LOST";
        default: return "unknown EGL error";
    }
}

GLuint compile_shader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        LOGE("glCreateShader(0x%x) failed: 0x%04x", type, glGetError());
        return 0;
    }
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        char log[512] = {};
        GLsizei length = 0;
        glGetShaderInfoLog(shader, sizeof(log) - 1, &length, log);
        LOGE("Shader compile failed: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

GLuint link_program(const char* vertex, const char* fragment) {
    GLuint vertex_shader = compile_shader(GL_VERTEX_SHADER, vertex);
    GLuint fragment_shader = compile_shader(GL_FRAGMENT_SHADER, fragment);
    if (vertex_shader == 0 || fragment_shader == 0) {
        if (vertex_shader != 0) glDeleteShader(vertex_shader);
        if (fragment_shader != 0) glDeleteShader(fragment_shader);
        return 0;
    }

    GLuint program = glCreateProgram();
    glAttachShader(program, vertex_shader);
    glAttachShader(program, fragment_shader);
    glBindAttribLocation(program, 0, "a_position");
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char log[512] = {};
        GLsizei length = 0;
        glGetProgramInfoLog(program, sizeof(log) - 1, &length, log);
        LOGE("Program link failed: %s", log);
        glDeleteProgram(program);
        program = 0;
    }
    glDeleteShader(vertex_shader);
    glDeleteShader(fragment_shader);
    return program;
}

#include "inspection.hpp"

bool create_program(Fixture* fixture) {
    fixture->program = link_program(fixture->density ? kDensityVertexSource : kVertexShaderSource,
                                    fixture->density ? kDensityFragmentSource : kFragmentShaderSource);
    if (fixture->program == 0) return false;

    fixture->position_attribute = glGetAttribLocation(fixture->program, "a_position");
    fixture->phase_uniform = glGetUniformLocation(fixture->program, "u_phase");
    fixture->color_uniform = glGetUniformLocation(fixture->program, "u_color");
    LOGI("GL program=%u a_position=%d u_phase=%d u_color=%d",
         fixture->program, fixture->position_attribute,
         fixture->phase_uniform, fixture->color_uniform);
    return fixture->position_attribute >= 0 && (fixture->density || (fixture->phase_uniform >= 0 && fixture->color_uniform >= 0));
}

bool initialize_egl(Fixture* fixture) {
    fixture->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (fixture->display == EGL_NO_DISPLAY) {
        log_egl_error("eglGetDisplay");
        return false;
    }
    EGLint major = 0;
    EGLint minor = 0;
    if (eglInitialize(fixture->display, &major, &minor) != EGL_TRUE) {
        log_egl_error("eglInitialize");
        return false;
    }
    LOGI("EGL initialized: version %d.%d", major, minor);

    const EGLint config_attributes[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, (fixture->inspection || fixture->density || fixture->palette) ? EGL_OPENGL_ES3_BIT_KHR : EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, 16,
        EGL_STENCIL_SIZE, 0,
        EGL_NONE,
    };
    EGLint config_count = 0;
    if (eglChooseConfig(fixture->display, config_attributes, &fixture->config,
                        1, &config_count) != EGL_TRUE || config_count == 0) {
        log_egl_error("eglChooseConfig");
        return false;
    }

    const EGLint context_attributes[] = {
        EGL_CONTEXT_CLIENT_VERSION, (fixture->inspection || fixture->density || fixture->palette) ? 3 : 2,
        EGL_NONE,
    };
    fixture->context = eglCreateContext(fixture->display, fixture->config,
                                        EGL_NO_CONTEXT, context_attributes);
    if (fixture->context == EGL_NO_CONTEXT) {
        log_egl_error("eglCreateContext");
        return false;
    }
    return true;
}

bool create_surface(Fixture* fixture) {
    ANativeWindow* window = fixture->app->window;
    if (window == nullptr) {
        LOGE("Cannot create EGLSurface: native window is null");
        return false;
    }

    EGLint format = 0;
    if (eglGetConfigAttrib(fixture->display, fixture->config,
                           EGL_NATIVE_VISUAL_ID, &format) != EGL_TRUE) {
        log_egl_error("eglGetConfigAttrib(EGL_NATIVE_VISUAL_ID)");
    }
    if (format != 0) {
        ANativeWindow_setBuffersGeometry(window, 0, 0, format);
    }

    const EGLint surface_attributes[] = {EGL_NONE};
    fixture->surface = eglCreateWindowSurface(fixture->display, fixture->config,
                                              window, surface_attributes);
    if (fixture->surface == EGL_NO_SURFACE) {
        log_egl_error("eglCreateWindowSurface");
        return false;
    }
    if (eglMakeCurrent(fixture->display, fixture->surface, fixture->surface,
                       fixture->context) != EGL_TRUE) {
        log_egl_error("eglMakeCurrent");
        return false;
    }

    fixture->width = ANativeWindow_getWidth(window);
    fixture->height = ANativeWindow_getHeight(window);
    LOGI("EGL surface ready: window=%dx%d nativeVisual=%d",
         fixture->width, fixture->height, format);
    return true;
}

void destroy_surface(Fixture* fixture) {
    if (fixture->display == EGL_NO_DISPLAY) return;
    eglMakeCurrent(fixture->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    if (fixture->surface != EGL_NO_SURFACE) {
        eglDestroySurface(fixture->display, fixture->surface);
        fixture->surface = EGL_NO_SURFACE;
    }
}

void destroy_gl(Fixture* fixture) {
    // Only delete GL objects while a context is still current. After a failed
    // eglMakeCurrent or a lost window, the driver may already own no objects.
    if (fixture->context == EGL_NO_CONTEXT ||
        eglGetCurrentContext() == EGL_NO_CONTEXT) {
        fixture->program = 0;
        fixture->vertex_buffer = 0;
        fixture->density_indices = 0;
        fixture->palette_programs.clear();
        fixture->inventory_indirect = 0;
        return;
    }
    if (fixture->program != 0) {
        glDeleteProgram(fixture->program);
        fixture->program = 0;
    }
    for (auto& program : fixture->palette_programs) {
        if (program) glDeleteProgram(program);
        program = 0;
    }
    fixture->palette_programs.clear();
    if (fixture->inventory_indirect) {
        glDeleteBuffers(1, &fixture->inventory_indirect);
        fixture->inventory_indirect = 0;
    }
    if(fixture->inspection)destroy_inspection(fixture);
    if (fixture->vertex_buffer != 0) {
        glDeleteBuffers(1, &fixture->vertex_buffer);
        fixture->vertex_buffer = 0;
    }
    if (fixture->density_indices) {
        glDeleteBuffers(1, &fixture->density_indices);
        fixture->density_indices = 0;
    }
}

void destroy_egl(Fixture* fixture) {
    destroy_surface(fixture);
    if (fixture->context != EGL_NO_CONTEXT) {
        eglDestroyContext(fixture->display, fixture->context);
        fixture->context = EGL_NO_CONTEXT;
    }
    if (fixture->display != EGL_NO_DISPLAY) {
        eglTerminate(fixture->display);
        fixture->display = EGL_NO_DISPLAY;
    }
    fixture->initialized = false;
}

bool initialize_gl(Fixture* fixture) {
    LOGI("GL vendor=%s renderer=%s version=%s",
         reinterpret_cast<const char*>(glGetString(GL_VENDOR)),
         reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
         reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    if(fixture->inspection)return initialize_inspection(fixture);
    if (fixture->palette) {
        fixture->palette_programs.resize(fixture->inventory ? kCoveragePrograms + 2 : kPalettePrograms);
        constexpr GLfloat uvScales[][2] = {{1.0f, 1.0f}, {2.0f, 0.5f}, {0.75f, 1.5f}, {0.018f, 0.012f}, {0.0f, 0.0f}};
        for (size_t slot = 0; slot < fixture->palette_programs.size(); ++slot) {
            const auto label = !fixture->inventory ? "fixture slot " + std::to_string(slot + 1) :
                slot == kCoveragePrograms ? "inventory one-shot" : slot > kCoveragePrograms ? "inventory bind-only" :
                slot == 0 ? "inventory indirect" : "inventory slot " + std::to_string(slot + 1);
            const auto source = std::string(kPaletteFragmentSource) + "// " + label + "\n";
            const auto program = link_program(kPaletteVertexSource, source.c_str());
            if (!program) return false;
            fixture->palette_programs[slot] = program;
            glUseProgram(program);
            glUniform1f(glGetUniformLocation(program, "u_gain"), 0.8f);
            const auto& uvScale = uvScales[slot < std::size(uvScales) ? slot : 0];
            glUniform2fv(glGetUniformLocation(program, "u_uv_scale"), 1, uvScale);
        }
        fixture->position_attribute = 0;
        if (fixture->inventory) {
            const GLuint command[] = {6, 1, 0, 0};
            glGenBuffers(1, &fixture->inventory_indirect);
            glBindBuffer(GL_DRAW_INDIRECT_BUFFER, fixture->inventory_indirect);
            glBufferData(GL_DRAW_INDIRECT_BUFFER, sizeof command, command, GL_STATIC_DRAW);
        }
    } else if (!create_program(fixture)) return false;

    glGenBuffers(1, &fixture->vertex_buffer);
    glBindBuffer(GL_ARRAY_BUFFER, fixture->vertex_buffer);
    if (fixture->palette) glBufferData(GL_ARRAY_BUFFER, sizeof kPaletteQuad, kPaletteQuad, GL_STATIC_DRAW);
    else glBufferData(GL_ARRAY_BUFFER, fixture->density ? sizeof(kDensityVertices) : sizeof(kTriangleVertices),
                      fixture->density ? kDensityVertices : kTriangleVertices, GL_STATIC_DRAW);
    if (fixture->density_indexed) {
        const GLushort indices[] = {0, 2, 1, 3, 5, 4};
        glGenBuffers(1, &fixture->density_indices);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, fixture->density_indices);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof indices, indices, GL_STATIC_DRAW);
    }

    // Deliberately explicit, easily recognizable state for capture inspection.
    glUseProgram(fixture->palette ? fixture->palette_programs.front() : fixture->program);
    if (fixture->density) {
        const GLfloat clip[] = {0, 0, 0, 0, 1, 1, 1, 1};
        glUniform4fv(glGetUniformLocation(fixture->program, "u_clip[0]"), 2, clip);
    }
    glBindBuffer(GL_ARRAY_BUFFER, fixture->vertex_buffer);
    glEnableVertexAttribArray(static_cast<GLuint>(fixture->position_attribute));
    glVertexAttribPointer(static_cast<GLuint>(fixture->position_attribute), 3,
                          GL_FLOAT, GL_FALSE, 3 * sizeof(GLfloat), nullptr);
    glViewport(0, 0, fixture->width, fixture->height);
    glDisable(GL_SCISSOR_TEST);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glClearColor(0.04f, 0.06f, 0.11f, 1.0f);
    glClearDepthf(1.0f);

    GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        LOGE("GL state setup failed: 0x%04x", error);
        return false;
    }
    LOGI("GL state set: viewport=%dx%d depth+blend enabled, VBO=%u",
         fixture->width, fixture->height, fixture->vertex_buffer);
    return true;
}

bool ensure_initialized(Fixture* fixture) {
    if (fixture->initialized) return true;
    if(!fixture->inspection_checked){fixture->inspection=inspection_requested(fixture);fixture->inspection_checked=true;}
    if (!initialize_egl(fixture) || !create_surface(fixture)) {
        destroy_gl(fixture);
        destroy_egl(fixture);
        return false;
    }
    if (!initialize_gl(fixture)) {
        destroy_gl(fixture);
        destroy_egl(fixture);
        return false;
    }
    fixture->initialized = true;
    clock_gettime(CLOCK_MONOTONIC, &fixture->start_time);
    LOGI("Fixture ready: package=com.gfxrecon.glesfixture, drawing %d calls/frame",
         fixture->palette ? int(kPalettePrograms) : fixture->inspection || fixture->density ? 1 : kDrawCallsPerFrame);
    return true;
}

void render_frame(Fixture* fixture) {
    if (!fixture->initialized || !fixture->window_ready ||
        fixture->surface == EGL_NO_SURFACE || fixture->paused) {
        return;
    }
    if(fixture->inspection){render_inspection(fixture);return;}

    const float phase = static_cast<float>(fixture->frame_count) * 0.035f;
    glViewport(0, 0, fixture->density ? 64 : fixture->width, fixture->density ? 64 : fixture->height);
    glClearColor(fixture->density || fixture->palette ? 0.04f : 0.04f + 0.025f * std::sin(phase * 0.5f), 0.06f, 0.11f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    if (!fixture->palette) glUseProgram(fixture->program);
    glBindBuffer(GL_ARRAY_BUFFER, fixture->vertex_buffer);
    glEnableVertexAttribArray(static_cast<GLuint>(fixture->position_attribute));
    glVertexAttribPointer(static_cast<GLuint>(fixture->position_attribute), 3,
                          GL_FLOAT, GL_FALSE, 3 * sizeof(GLfloat), nullptr);
    if (fixture->palette) {
        if (fixture->inventory && fixture->frame_count == 0) {
            glUseProgram(fixture->palette_programs[kCoveragePrograms]);
            glDrawArrays(GL_TRIANGLES, 0, 6);
            ++fixture->draw_count;
        }
        const int columns = fixture->inventory ? 20 : 8, rows = fixture->inventory ? 16 : 4;
        const auto programs = fixture->inventory ? kCoveragePrograms : kPalettePrograms;
        for (size_t slot = 0; slot < programs; ++slot) {
            const int column = int(slot % columns), row = rows - 1 - int(slot / columns);
            const int x = column * fixture->width / columns, y = row * fixture->height / rows;
            glViewport(x, y, (column + 1) * fixture->width / columns - x, (row + 1) * fixture->height / rows - y);
            glUseProgram(fixture->palette_programs[slot]);
            if (fixture->inventory && slot == 0) glDrawArraysIndirect(GL_TRIANGLES, nullptr);
            else glDrawArrays(GL_TRIANGLES, 0, 6);
            ++fixture->draw_count;
        }
    } else if (fixture->density) {
        if (fixture->density_indexed) glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, nullptr);
        else glDrawArrays(GL_TRIANGLES, 0, 6);
        ++fixture->draw_count;
    } else {
        // Three visible draw calls per frame with separate uniform values.
        const GLfloat colors[kDrawCallsPerFrame][3] = {
            {0.95f, 0.28f, 0.22f}, {0.20f, 0.85f, 0.38f}, {0.28f, 0.50f, 0.98f},
        };
        for (int i = 0; i < kDrawCallsPerFrame; ++i) {
            glUniform3f(fixture->color_uniform, colors[i][0], colors[i][1], colors[i][2]);
            glUniform1f(fixture->phase_uniform, phase + i * 0.65f);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            ++fixture->draw_count;
        }
    }

    if (eglSwapBuffers(fixture->display, fixture->surface) != EGL_TRUE) {
        EGLint error = eglGetError();
        LOGE("eglSwapBuffers failed: 0x%04x (%s)", static_cast<unsigned>(error),
             egl_error_string(error));
        fixture->window_ready = false;
        destroy_gl(fixture);
        destroy_egl(fixture);
        return;
    }
    ++fixture->swap_count;
    ++fixture->frame_count;

    if (fixture->frame_count == 1 || fixture->frame_count % 120 == 0) {
        const int64_t elapsed_ms = monotonic_ms() -
            (static_cast<int64_t>(fixture->start_time.tv_sec) * 1000 +
             fixture->start_time.tv_nsec / 1000000);
        LOGI("frame=%lld draws=%lld swaps=%lld elapsed=%lldms",
             static_cast<long long>(fixture->frame_count),
             static_cast<long long>(fixture->draw_count),
             static_cast<long long>(fixture->swap_count),
             static_cast<long long>(elapsed_ms));
    }

    if (fixture->frame_count >= kFrameResetThreshold) {
        LOGW("Frame counter reset after %lld frames to avoid float overflow",
             static_cast<long long>(fixture->frame_count));
        fixture->frame_count = 0;
        fixture->draw_count = 0;
        fixture->swap_count = 0;
    }
}

void handle_command(android_app* app, int32_t command) {
    Fixture* fixture = static_cast<Fixture*>(app->userData);
    switch (command) {
        case APP_CMD_INIT_WINDOW:
            LOGI("APP_CMD_INIT_WINDOW");
            fixture->window_ready = true;
            if (!ensure_initialized(fixture)) {
                LOGE("Fixture initialization failed; will retry");
            }
            break;
        case APP_CMD_TERM_WINDOW:
            LOGI("APP_CMD_TERM_WINDOW");
            fixture->window_ready = false;
            destroy_gl(fixture);
            destroy_egl(fixture);
            break;
        case APP_CMD_RESUME:
            LOGI("APP_CMD_RESUME");
            fixture->paused = false;
            break;
        case APP_CMD_PAUSE:
            LOGI("APP_CMD_PAUSE");
            fixture->paused = true;
            break;
        case APP_CMD_DESTROY:
            LOGI("APP_CMD_DESTROY");
            fixture->window_ready = false;
            destroy_gl(fixture);
            destroy_egl(fixture);
            break;
        case APP_CMD_GAINED_FOCUS:
            LOGI("APP_CMD_GAINED_FOCUS");
            break;
        case APP_CMD_LOST_FOCUS:
            LOGI("APP_CMD_LOST_FOCUS");
            break;
        default:
            break;
    }
}

int32_t handle_input(android_app*, AInputEvent*) {
    // Do not exit on touch: acceptance tests must keep getting fresh frames.
    return 0;
}

}  // namespace

extern "C" void android_main(android_app* app) {
    LOGI("android_main entered; NativeActivity=%s", "android.app.NativeActivity");
    Fixture fixture;
    fixture.app = app;
    app->userData = &fixture;
    app->onAppCmd = handle_command;
    app->onInputEvent = handle_input;

    // Prevent display sleep from ending an unattended acceptance capture.
    ANativeActivity_setWindowFlags(app->activity,
                                   AWINDOW_FLAG_KEEP_SCREEN_ON, 0);

    int64_t next_status_ms = 0;
    int64_t next_frame_ms = 0;
    while (true) {
        int events = 0;
        android_poll_source* source = nullptr;
        while (ALooper_pollAll(0, nullptr, &events,
                               reinterpret_cast<void**>(&source)) >= 0) {
            if (source != nullptr) source->process(app, source);
            if (app->destroyRequested != 0) break;
        }
        if (app->destroyRequested != 0) {
            LOGI("Destroy requested after %lld frames, %lld draws, %lld swaps",
                 static_cast<long long>(fixture.frame_count),
                 static_cast<long long>(fixture.draw_count),
                 static_cast<long long>(fixture.swap_count));
            break;
        }

        const int64_t now_ms = monotonic_ms();
        if (fixture.initialized && !fixture.paused && now_ms >= next_frame_ms) {
            render_frame(&fixture);
            next_frame_ms = now_ms + kFrameIntervalMs;
        }
        if (fixture.initialized && now_ms >= next_status_ms) {
            const int64_t elapsed_ms = now_ms -
                (static_cast<int64_t>(fixture.start_time.tv_sec) * 1000 +
                 fixture.start_time.tv_nsec / 1000000);
            LOGI("status: elapsed=%lldms frames=%lld draws=%lld swaps=%lld "
                 "paused=%d",
                 static_cast<long long>(elapsed_ms),
                 static_cast<long long>(fixture.frame_count),
                 static_cast<long long>(fixture.draw_count),
                 static_cast<long long>(fixture.swap_count),
                 fixture.paused ? 1 : 0);
            next_status_ms = now_ms + kStatusIntervalSeconds * 1000;
            if (elapsed_ms >= kMinimumRunSeconds * 1000) {
                LOGI("Minimum %d-second animation window passed; continuing",
                     kMinimumRunSeconds);
            }
        }
        // Keep the process alive even before/without EGL initialization.
        sleep_ms(kFrameIntervalMs);
    }

    destroy_gl(&fixture);
    destroy_egl(&fixture);
    app->userData = nullptr;
    app->onAppCmd = nullptr;
    app->onInputEvent = nullptr;
    LOGI("android_main exited");
}
