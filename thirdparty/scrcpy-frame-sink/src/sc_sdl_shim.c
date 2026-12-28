/*
 * Owned implementation of the SDL subset the pinned upstream sources expect.
 *
 * Replaces SDL threads, mutexes, condition variables and logging with Win32 /
 * POSIX primitives so the frame-sink adapter links no SDL runtime and can
 * never open a window. Everything here writes diagnostics to stderr only.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sc_shim.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL2/SDL_log.h>
#include <SDL2/SDL_thread.h>

#if defined(_WIN32)
# include <windows.h>
#else
# include <errno.h>
# include <pthread.h>
# include <time.h>
# include <unistd.h>
#endif

#include "gfxrecon_frame_sink.h"

/* ------------------------------------------------------------------ logging */

static SDL_LogPriority g_priorities[32];
static SDL_LogOutputFunction g_output_fn;
static void *g_output_userdata;
static int g_log_lock_init;
#if defined(_WIN32)
static CRITICAL_SECTION g_log_lock;
#else
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static void
log_lock(void) {
#if defined(_WIN32)
    if (!g_log_lock_init) {
        InitializeCriticalSection(&g_log_lock);
        g_log_lock_init = 1;
    }
    EnterCriticalSection(&g_log_lock);
#else
    (void) g_log_lock_init;
    pthread_mutex_lock(&g_log_lock);
#endif
}

static void
log_unlock(void) {
#if defined(_WIN32)
    LeaveCriticalSection(&g_log_lock);
#else
    pthread_mutex_unlock(&g_log_lock);
#endif
}

static const char *
priority_name(SDL_LogPriority priority) {
    switch (priority) {
        case SDL_LOG_PRIORITY_VERBOSE: return "VERBOSE";
        case SDL_LOG_PRIORITY_DEBUG:   return "DEBUG";
        case SDL_LOG_PRIORITY_INFO:    return "INFO";
        case SDL_LOG_PRIORITY_WARN:    return "WARN";
        case SDL_LOG_PRIORITY_ERROR:   return "ERROR";
        case SDL_LOG_PRIORITY_CRITICAL:return "CRITICAL";
        default:                       return "LOG";
    }
}

void
SDL_LogSetPriority(int category, SDL_LogPriority priority) {
    if (category < 0 || category >= 32) {
        return;
    }
    g_priorities[category] = priority;
}

SDL_LogPriority
SDL_LogGetPriority(int category) {
    if (category < 0 || category >= 32) {
        return SDL_LOG_PRIORITY_INFO;
    }
    return g_priorities[category] ? g_priorities[category]
                                  : SDL_LOG_PRIORITY_INFO;
}

void
SDL_LogSetOutputFunction(SDL_LogOutputFunction callback, void *userdata) {
    g_output_fn = callback;
    g_output_userdata = userdata;
}

void
SDL_LogMessageV(int category, SDL_LogPriority priority, const char *fmt,
                va_list ap) {
    /* The owned logger never writes to stdout. */
    if (priority < SDL_LogGetPriority(category)) {
        return;
    }

    char buf[2048];
    vsnprintf(buf, sizeof(buf), fmt, ap);

    log_lock();
    if (g_output_fn) {
        g_output_fn(g_output_userdata, category, priority, buf);
    } else {
        fprintf(stderr, "%s: %s\n", priority_name(priority), buf);
    }
    fflush(stderr);
    log_unlock();
}

const char *
gfxrecon_sc_sdl_shim_version(void) {
    return "none (owned shim, no SDL runtime linked)";
}

/* Upstream log.h maps its LOGx macros onto these wrappers. */
#define DEFINE_SDL_LOG(NAME, PRIORITY) \
    void \
    NAME(int category, const char *fmt, ...) { \
        va_list ap; \
        va_start(ap, fmt); \
        SDL_LogMessageV(category, PRIORITY, fmt, ap); \
        va_end(ap); \
    }

DEFINE_SDL_LOG(SDL_LogVerbose, SDL_LOG_PRIORITY_VERBOSE)
DEFINE_SDL_LOG(SDL_LogDebug, SDL_LOG_PRIORITY_DEBUG)
DEFINE_SDL_LOG(SDL_LogInfo, SDL_LOG_PRIORITY_INFO)
DEFINE_SDL_LOG(SDL_LogWarn, SDL_LOG_PRIORITY_WARN)
DEFINE_SDL_LOG(SDL_LogError, SDL_LOG_PRIORITY_ERROR)

#undef DEFINE_SDL_LOG

const char *
SDL_GetError(void) {
    return "gfxrecon scrcpy frame sink (owned shim)";
}

/* ----------------------------------------------------------------- threads */

struct SDL_Thread {
    SDL_ThreadFunction fn;
    void *data;
    int status;
#if defined(_WIN32)
    HANDLE handle;
    DWORD id;
#else
    pthread_t handle;
#endif
};

#if defined(_WIN32)
static DWORD WINAPI
thread_trampoline(LPVOID param) {
    SDL_Thread *thread = param;
    thread->status = thread->fn(thread->data);
    return 0;
}
#else
static void *
thread_trampoline(void *param) {
    SDL_Thread *thread = param;
    thread->status = thread->fn(thread->data);
    return NULL;
}
#endif

SDL_Thread *
SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data) {
    (void) name;
    SDL_Thread *thread = calloc(1, sizeof(*thread));
    if (!thread) {
        return NULL;
    }
    thread->fn = fn;
    thread->data = data;

#if defined(_WIN32)
    thread->handle = CreateThread(NULL, 0, thread_trampoline, thread, 0,
                                  &thread->id);
    if (!thread->handle) {
        free(thread);
        return NULL;
    }
#else
    if (pthread_create(&thread->handle, NULL, thread_trampoline, thread)) {
        free(thread);
        return NULL;
    }
#endif
    return thread;
}

void
SDL_WaitThread(SDL_Thread *thread, int *status) {
    if (!thread) {
        return;
    }
#if defined(_WIN32)
    WaitForSingleObject(thread->handle, INFINITE);
    CloseHandle(thread->handle);
#else
    pthread_join(thread->handle, NULL);
#endif
    if (status) {
        *status = thread->status;
    }
    free(thread);
}

uint32_t
SDL_ThreadID(void) {
#if defined(_WIN32)
    return (uint32_t) GetCurrentThreadId();
#else
    return (uint32_t) (uintptr_t) pthread_self();
#endif
}

int
SDL_SetThreadPriority(SDL_ThreadPriority priority) {
    (void) priority;
    /* The adapter never raises thread priority; keep the host undisturbed. */
    return 0;
}

/* ------------------------------------------------------ mutex and condition */

struct SDL_mutex {
#if defined(_WIN32)
    CRITICAL_SECTION cs;
#else
    pthread_mutex_t mutex;
#endif
};

SDL_mutex *
SDL_CreateMutex(void) {
    SDL_mutex *mutex = calloc(1, sizeof(*mutex));
    if (!mutex) {
        return NULL;
    }
#if defined(_WIN32)
    InitializeCriticalSection(&mutex->cs);
#else
    if (pthread_mutex_init(&mutex->mutex, NULL)) {
        free(mutex);
        return NULL;
    }
#endif
    return mutex;
}

void
SDL_DestroyMutex(SDL_mutex *mutex) {
    if (!mutex) {
        return;
    }
#if defined(_WIN32)
    DeleteCriticalSection(&mutex->cs);
#else
    pthread_mutex_destroy(&mutex->mutex);
#endif
    free(mutex);
}

int
SDL_LockMutex(SDL_mutex *mutex) {
    if (!mutex) {
        return -1;
    }
#if defined(_WIN32)
    EnterCriticalSection(&mutex->cs);
#else
    if (pthread_mutex_lock(&mutex->mutex)) {
        return -1;
    }
#endif
    return 0;
}

int
SDL_UnlockMutex(SDL_mutex *mutex) {
    if (!mutex) {
        return -1;
    }
#if defined(_WIN32)
    LeaveCriticalSection(&mutex->cs);
#else
    if (pthread_mutex_unlock(&mutex->mutex)) {
        return -1;
    }
#endif
    return 0;
}

struct SDL_cond {
#if defined(_WIN32)
    CONDITION_VARIABLE cond;
#else
    pthread_cond_t cond;
#endif
};

SDL_cond *
SDL_CreateCond(void) {
    SDL_cond *cond = calloc(1, sizeof(*cond));
    if (!cond) {
        return NULL;
    }
#if defined(_WIN32)
    InitializeConditionVariable(&cond->cond);
#else
    if (pthread_cond_init(&cond->cond, NULL)) {
        free(cond);
        return NULL;
    }
#endif
    return cond;
}

void
SDL_DestroyCond(SDL_cond *cond) {
    if (!cond) {
        return;
    }
#if !defined(_WIN32)
    pthread_cond_destroy(&cond->cond);
#endif
    free(cond);
}

int
SDL_CondWait(SDL_cond *cond, SDL_mutex *mutex) {
    if (!cond || !mutex) {
        return -1;
    }
#if defined(_WIN32)
    SleepConditionVariableCS(&cond->cond, &mutex->cs, INFINITE);
    return 0;
#else
    return pthread_cond_wait(&cond->cond, &mutex->mutex) ? -1 : 0;
#endif
}

int
SDL_CondWaitTimeout(SDL_cond *cond, SDL_mutex *mutex, int ms) {
    if (!cond || !mutex) {
        return -1;
    }
#if defined(_WIN32)
    if (!SleepConditionVariableCS(&cond->cond, &mutex->cs, (DWORD) ms)) {
        return GetLastError() == ERROR_TIMEOUT ? SDL_MUTEX_TIMEDOUT : -1;
    }
    return 0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long) (ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    int r = pthread_cond_timedwait(&cond->cond, &mutex->mutex, &ts);
    if (r == ETIMEDOUT) {
        return SDL_MUTEX_TIMEDOUT;
    }
    return r ? -1 : 0;
#endif
}

int
SDL_CondSignal(SDL_cond *cond) {
    if (!cond) {
        return -1;
    }
#if defined(_WIN32)
    WakeConditionVariable(&cond->cond);
    return 0;
#else
    return pthread_cond_signal(&cond->cond) ? -1 : 0;
#endif
}

int
SDL_CondBroadcast(SDL_cond *cond) {
    if (!cond) {
        return -1;
    }
#if defined(_WIN32)
    WakeAllConditionVariable(&cond->cond);
    return 0;
#else
    return pthread_cond_broadcast(&cond->cond) ? -1 : 0;
#endif
}
