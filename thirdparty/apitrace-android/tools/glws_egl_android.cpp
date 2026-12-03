// Owned Android offscreen platform for pinned apitrace replay. No X11, Activity, or RenderDoc.
#include "glws.hpp"
#include "glproc.hpp"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace glws {
namespace {
EGLDisplay display = EGL_NO_DISPLAY;
std::mutex platformMutex;
[[noreturn]] void Failed(const char* what) {
    fprintf(stderr, "android_egl_failed: %s (EGL error 0x%x)\n", what, eglGetError());
    exit(1);
}
struct AndroidVisual final : Visual {
    EGLConfig config = nullptr;
    AndroidVisual(Profile p) : Visual(p) {}
};
struct AndroidDrawable final : Drawable {
    EGLSurface surface = EGL_NO_SURFACE;
    AndroidDrawable(const AndroidVisual* v, int w, int h, bool logicalPbuffer)
        : Drawable(v, w, h, logicalPbuffer) { Create(); }
    void Create() {
        const EGLint attrs[]{EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
        surface = eglCreatePbufferSurface(display, static_cast<const AndroidVisual*>(visual)->config, attrs);
        if (surface == EGL_NO_SURFACE) Failed("eglCreatePbufferSurface");
    }
    ~AndroidDrawable() override { if (surface != EGL_NO_SURFACE) eglDestroySurface(display, surface); }
    void resize(int w, int h) override {
        if (w == width && h == height) return;
        std::lock_guard<std::mutex> guard(platformMutex);
        const auto ctx = eglGetCurrentContext();
        auto draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
        const auto old = surface;
        Drawable::resize(w, h); Create();
        if (draw == old || read == old) {
            if (draw == old) draw = surface;
            if (read == old) read = surface;
            if (!eglMakeCurrent(display, draw, read, ctx)) Failed("eglMakeCurrent after resize");
        }
        eglDestroySurface(display, old);
    }
    void show() override { visible = true; }
    void swapBuffers() override { glFlush(); /* Preserve eglSwapBuffers' implicit submission without discarding the pbuffer. */ }
    void swapBuffersWithDamage(int*, int) override { swapBuffers(); }
};
struct AndroidContext final : Context {
    EGLContext context = EGL_NO_CONTEXT;
    AndroidContext(const AndroidVisual* v, AndroidContext* share) : Context(v) {
        if (profile.api != glfeatures::API_GLES) Failed("only OpenGL ES profiles are supported");
        if (!eglBindAPI(EGL_OPENGL_ES_API)) Failed("eglBindAPI");
        const EGLint attrs[]{EGL_CONTEXT_MAJOR_VERSION_KHR, profile.major,
                             EGL_CONTEXT_MINOR_VERSION_KHR, profile.minor, EGL_NONE};
        context = eglCreateContext(display, v->config, share ? share->context : EGL_NO_CONTEXT, attrs);
        if (context == EGL_NO_CONTEXT) Failed("eglCreateContext (requested GLES version/share group)");
    }
    ~AndroidContext() override { if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context); }
};
}
void init() {
    display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, &major, &minor)) Failed("eglInitialize");
    fprintf(stderr, "android_egl: EGL %d.%d / %s\n", major, minor, eglQueryString(display, EGL_VENDOR));
}
void cleanup() { if (display != EGL_NO_DISPLAY) eglTerminate(display); display = EGL_NO_DISPLAY; }
Visual* createVisual(bool doubleBuffer, unsigned samples, Profile profile) {
    if (profile.api != glfeatures::API_GLES) Failed("non-GLES visual requested");
    auto* visual = new AndroidVisual(profile);
    visual->doubleBuffer = doubleBuffer;
    const EGLint attrs[]{EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                         EGL_RENDERABLE_TYPE, profile.major >= 3 ? EGL_OPENGL_ES3_BIT_KHR : EGL_OPENGL_ES2_BIT,
                         EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                         EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
                         EGL_SAMPLE_BUFFERS, samples > 1 ? 1 : 0, EGL_SAMPLES, samples > 1 ? EGLint(samples) : 0, EGL_NONE};
    EGLint count = 0;
    if (!eglChooseConfig(display, attrs, &visual->config, 1, &count) || count != 1) Failed("eglChooseConfig");
    return visual;
}
Drawable* createDrawable(const Visual* v, int w, int h, const pbuffer_info* pb) {
    // A recorded logical window is physically a pbuffer but remains resizeable in glretrace_ws.
    return new AndroidDrawable(static_cast<const AndroidVisual*>(v), w, h, pb != nullptr);
}
Context* createContext(const Visual* v, Context* share, bool) {
    std::lock_guard<std::mutex> guard(platformMutex);
    return new AndroidContext(static_cast<const AndroidVisual*>(v), static_cast<AndroidContext*>(share));
}
bool makeCurrentInternal(Drawable* drawable, Drawable* readable, Context* context) {
    std::lock_guard<std::mutex> guard(platformMutex);
    return eglMakeCurrent(display,
        drawable ? static_cast<AndroidDrawable*>(drawable)->surface : EGL_NO_SURFACE,
        readable ? static_cast<AndroidDrawable*>(readable)->surface : EGL_NO_SURFACE,
        context ? static_cast<AndroidContext*>(context)->context : EGL_NO_CONTEXT) == EGL_TRUE;
}
bool processEvents() { return false; }
bool bindTexImage(Drawable*, int) { return false; }
bool releaseTexImage(Drawable*, int) { return false; }
bool setPbufferAttrib(Drawable*, const int*) { return false; }
} // namespace glws
