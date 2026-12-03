// Resolve only public Android EGL/GLES dispatch, never vendor-private symbols.
#include "glproc.hpp"
#include "gfx_gles_state.hpp"
#include <dlfcn.h>
#include <cstring>
void* _libGlHandle = nullptr;
void* _getPublicProcAddress(const char* name) {
    if(void* emulated=gfxgles::multiDrawEmulationProc(name))return emulated;
    static void* egl = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    static void* es2 = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    static void* es1 = dlopen("libGLESv1_CM.so", RTLD_NOW | RTLD_LOCAL);
    if (!strncmp(name, "egl", 3)) return egl ? dlsym(egl, name) : nullptr;
    if (!strncmp(name, "gl", 2)) {
        if (es2) if (void* result = dlsym(es2, name)) return result;
        if (es1) if (void* result = dlsym(es1, name)) return result;
    }
    return nullptr;
}
void* _getPrivateProcAddress(const char* name) {
    if (void* result = _getPublicProcAddress(name)) return result;
    using Getter = void* (*)(const char*);
    static void* egl = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    static auto get = egl ? reinterpret_cast<Getter>(dlsym(egl, "eglGetProcAddress")) : nullptr;
    return get ? get(name) : nullptr;
}
