#pragma once
// Hook profile selection for the Android GLES agent. Pure and header-only so the same code runs in
// the injected agent and in device-free host tests.
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace gfx::gles_agent::hook_profile {

// The profile names the agent accepts in `hook_profile`.
inline bool Known(const std::string& name) { return name == "full" || name == "live" || name == "none"; }

// The base draw hooks also serve existing density and shader diagnostics. These generated GLES
// entry points use the same draw accounting without assuming direct draw parameters.
#define GFX_GLES_EXTRA_DRAW_SYMBOLS(X) \
    X(glDrawArraysIndirect) X(glDrawElementsIndirect) \
    X(glDrawElementsBaseVertex) X(glDrawRangeElementsBaseVertex) X(glDrawElementsInstancedBaseVertex) \
    X(glDrawArraysInstancedBaseInstance) X(glDrawElementsInstancedBaseInstance) X(glDrawElementsInstancedBaseVertexBaseInstance) \
    X(glDrawArraysInstancedANGLE) X(glDrawElementsInstancedANGLE) \
    X(glDrawArraysInstancedEXT) X(glDrawElementsInstancedEXT) X(glDrawRangeElementsEXT) \
    X(glDrawElementsBaseVertexEXT) X(glDrawRangeElementsBaseVertexEXT) X(glDrawElementsInstancedBaseVertexEXT) \
    X(glDrawArraysInstancedBaseInstanceEXT) X(glDrawElementsInstancedBaseInstanceEXT) X(glDrawElementsInstancedBaseVertexBaseInstanceEXT) \
    X(glMultiDrawArraysEXT) X(glMultiDrawElementsEXT) X(glMultiDrawElementsBaseVertexEXT) \
    X(glMultiDrawArraysIndirectEXT) X(glMultiDrawElementsIndirectEXT)

// Draw entry points a "live" profile adds when draw interception is requested. Only the entry
// points the game's drivers actually expose are registered; the rest are reported as unresolved.
inline const char* const kDrawSymbols[] = {
    "glDrawArrays", "glDrawElements", "glDrawRangeElements", "glDrawArraysInstanced", "glDrawElementsInstanced",
#define GFX_DRAW_NAME(name) #name,
    GFX_GLES_EXTRA_DRAW_SYMBOLS(GFX_DRAW_NAME)
#undef GFX_DRAW_NAME
};
inline const char* const* DrawSymbols() { return kDrawSymbols; }
inline size_t DrawSymbolCount() { return sizeof(kDrawSymbols) / sizeof(kDrawSymbols[0]); }

inline bool CoverageSupport(const char* symbol) {
    return !strcmp(symbol, "eglSwapBuffers") || !strcmp(symbol, "eglSwapBuffersWithDamageKHR") ||
           !strcmp(symbol, "eglSwapBuffersWithDamageEXT") || !strcmp(symbol, "glCreateProgram") ||
           !strcmp(symbol, "glDeleteProgram");
}

// Every generated EGL/GLES entry point (the agent default).
inline bool Full() { return true; }

// The entry points live shader diagnostics needs. Source retention filters the extension strings
// through glGet*, replacement binds through glUseProgram, and uniform translation through glUniform*.
inline bool LiveBase(const char* symbol) {
    return !strncmp(symbol, "glGet", 5) || !strcmp(symbol, "glUseProgram") || !strncmp(symbol, "glUniform", 9);
}
inline bool LiveDraw(const char* symbol) {
    const auto symbols = DrawSymbols();
    for (size_t i = 0; i < DrawSymbolCount(); ++i)
        if (!strcmp(symbol, symbols[i])) return true;
    return false;
}

struct Profile {
    std::string name = "full";
    bool draws = false;
    // Bring-up diagnostics: when non-empty, only symbols starting with one of these
    // comma-separated prefixes are registered, whatever the profile says.
    std::string symbolPrefixes;
};

inline bool PrefixSelected(const std::string& list, const char* symbol) {
    if (list.empty()) return true;
    size_t at = 0;
    while (at <= list.size()) {
        auto end = list.find(',', at);
        if (end == std::string::npos) end = list.size();
        const auto prefix = list.substr(at, end - at);
        if (!prefix.empty() && !strncmp(symbol, prefix.c_str(), prefix.size())) return true;
        at = end + 1;
    }
    return false;
}

// True when the profile selects `symbol`. The loader entry points (dlsym, dlopen,
// android_dlopen_ext) are always intercepted and are not decided here.
inline bool Selects(const Profile& profile, const char* symbol) {
    if (!symbol) return false;
    if (!profile.symbolPrefixes.empty()) return PrefixSelected(profile.symbolPrefixes, symbol);
    if (profile.name == "none") return false;
    if (profile.name == "live") return LiveBase(symbol) || (profile.draws && (LiveDraw(symbol) || CoverageSupport(symbol)));
    return Full();
}

// The entry points a session mode needs, in reporting order. `recording` is a capture session
// (oneshot, or an idle session that can be armed); otherwise it is a live diagnostics session.
inline std::vector<std::string> Requirements(bool recording, bool draws) {
    if (recording)
        return {"eglSwapBuffers", "eglMakeCurrent", "eglCreateContext", "glDrawArrays", "glDrawElements"};
    std::vector<std::string> required{"glUseProgram", "glUniform1f", "glUniform1i", "glUniform4fv", "glUniformMatrix4fv",
                                      "glUniformBlockBinding", "glGetString", "glGetStringi", "glGetIntegerv"};
    if (draws) {
        const auto symbols = DrawSymbols();
        for (size_t i = 0; i < DrawSymbolCount(); ++i) required.emplace_back(symbols[i]);
    }
    return required;
}

// The first required entry point the profile omits, or an empty string when it selects them all.
inline std::string FirstMissing(const Profile& profile, const std::vector<std::string>& required) {
    for (const auto& symbol : required)
        if (!Selects(profile, symbol.c_str())) return symbol;
    return {};
}

} // namespace gfx::gles_agent::hook_profile
