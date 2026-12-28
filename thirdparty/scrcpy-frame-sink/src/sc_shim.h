/*
 * Owned build-time compatibility layer for the pinned scrcpy v3.3.4 subset.
 *
 * The upstream client sources are compiled unmodified (or with the owned
 * generated patches in ../patches). This directory supplies what the upstream
 * sources expect from their build environment:
 *
 *   - mingw-w64 POSIX extensions that MSVC lacks: ssize_t, S_ISREG
 *   - the <SDL2/...> headers, because the subset we link needs SDL only for
 *     threads, mutexes, condition variables, logging and events. The adapter
 *     does not link SDL and never creates a window, so those traits are
 *     implemented in owned code instead (see sc_sdl_shim.c).
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_SC_SHIM_H
#define GFXRECON_SC_SHIM_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) && !defined(__MINGW32__)
/* MSVC: mingw-w64 provides ssize_t; upstream relies on it in net.h,
 * process.h and str.h. */
# ifndef SSIZE_T_DEFINED
#  define SSIZE_T_DEFINED
#  include <BaseTsd.h>
typedef SSIZE_T ssize_t;
# endif
#endif

/* The owned version query used by the adapter's --version output. It reports
 * the shim, never an actual SDL runtime, because no SDL is linked. */
const char *
gfxrecon_sc_sdl_shim_version(void);

#endif
