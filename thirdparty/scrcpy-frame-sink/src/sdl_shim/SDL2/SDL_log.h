/*
 * Owned stand-in for <SDL2/SDL_log.h>.
 *
 * Upstream util/log.h maps LOGV/LOGD/LOGI/LOGW/LOGE and sc_log() onto
 * SDL_Log*. The adapter routes every one of them to stderr through the owned
 * logger in sc_log_shim.c. Upstream's own sc_sdl_log_print() writes INFO and
 * DEBUG to *stdout*, which would corrupt the frame stream, so this shim never
 * reproduces that behaviour.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_SDL_LOG_SHIM_H
#define GFXRECON_SDL_LOG_SHIM_H

#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Upstream uses SDLCALL on function-pointer typedefs. */
#define SDLCALL

typedef enum SDL_LogPriority {
    SDL_LOG_PRIORITY_INVALID,
    SDL_LOG_PRIORITY_TRACE,
    SDL_LOG_PRIORITY_VERBOSE,
    SDL_LOG_PRIORITY_DEBUG,
    SDL_LOG_PRIORITY_INFO,
    SDL_LOG_PRIORITY_WARN,
    SDL_LOG_PRIORITY_ERROR,
    SDL_LOG_PRIORITY_CRITICAL,
    SDL_NUM_LOG_PRIORITIES
} SDL_LogPriority;

#define SDL_LOG_CATEGORY_APPLICATION 0
#define SDL_LOG_CATEGORY_CUSTOM 19

void SDL_LogSetPriority(int category, SDL_LogPriority priority);
SDL_LogPriority SDL_LogGetPriority(int category);
/* Takes a real va_list, like SDL's own SDL_LogMessageV(). Upstream
 * util/log.c passes one by value here; it must not be declared void*, because
 * MSVC's va_list is char* and the owned wrappers below would then pass a
 * pointer to the pointer. */
void SDL_LogMessageV(int category, SDL_LogPriority priority,
                     const char *fmt, va_list ap);

/* Upstream log.h maps LOGV/LOGD/LOGI/LOGW/LOGE onto these. */
void SDL_LogVerbose(int category, const char *fmt, ...);
void SDL_LogDebug(int category, const char *fmt, ...);
void SDL_LogInfo(int category, const char *fmt, ...);
void SDL_LogWarn(int category, const char *fmt, ...);
void SDL_LogError(int category, const char *fmt, ...);

/* Upstream log.c declares and defines an output function and installs it from
 * sc_log_configure(). The adapter never calls sc_log_configure(), but log.c
 * must still compile and link, so the hook exists and is inert. */
typedef void (*SDL_LogOutputFunction) (void *userdata, int category,
                                       SDL_LogPriority priority,
                                       const char *message);

void SDL_LogSetOutputFunction(SDL_LogOutputFunction callback, void *userdata);

#ifdef __cplusplus
}
#endif

#endif
