/*
 * Owned stand-in for <SDL2/SDL_thread.h>.
 *
 * Only the subset used by upstream util/thread.{c,h} is provided:
 * SDL_CreateThread, SDL_WaitThread, SDL_ThreadID, SDL_SetThreadPriority,
 * SDL_CreateMutex/DestroyMutex/LockMutex/UnlockMutex and
 * SDL_CreateCond/DestroyCond/CondWait/CondWaitTimeout/CondSignal/CondBroadcast.
 *
 * Implementation: Win32 threads/CRITICAL_SECTION/CONDITION_VARIABLE on
 * Windows, pthreads elsewhere. No SDL runtime is linked.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_SDL_THREAD_SHIM_H
#define GFXRECON_SDL_THREAD_SHIM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque handles, mirroring the upstream forward declarations in thread.h. */
typedef struct SDL_Thread SDL_Thread;
typedef struct SDL_mutex SDL_mutex;
typedef struct SDL_cond SDL_cond;

typedef int (*SDL_ThreadFunction) (void *data);

#define SDL_MUTEX_TIMEDOUT 1

typedef enum SDL_ThreadPriority {
    SDL_THREAD_PRIORITY_LOW,
    SDL_THREAD_PRIORITY_NORMAL,
    SDL_THREAD_PRIORITY_HIGH,
    SDL_THREAD_PRIORITY_TIME_CRITICAL
} SDL_ThreadPriority;

SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name,
                             void *data);
void SDL_WaitThread(SDL_Thread *thread, int *status);
uint32_t SDL_ThreadID(void);
int SDL_SetThreadPriority(SDL_ThreadPriority priority);
const char *SDL_GetError(void);

SDL_mutex *SDL_CreateMutex(void);
void SDL_DestroyMutex(SDL_mutex *mutex);
int SDL_LockMutex(SDL_mutex *mutex);
int SDL_UnlockMutex(SDL_mutex *mutex);

SDL_cond *SDL_CreateCond(void);
void SDL_DestroyCond(SDL_cond *cond);
int SDL_CondWait(SDL_cond *cond, SDL_mutex *mutex);
int SDL_CondWaitTimeout(SDL_cond *cond, SDL_mutex *mutex, int ms);
int SDL_CondSignal(SDL_cond *cond);
int SDL_CondBroadcast(SDL_cond *cond);

#ifdef __cplusplus
}
#endif

#endif
