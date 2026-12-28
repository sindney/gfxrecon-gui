/*
 * Owned forced-include prologue for the pinned scrcpy v3.3.4 subset.
 *
 * Upstream relies on mingw-w64 headers providing ssize_t and on <stdarg.h>
 * being pulled in before compat.h declares vasprintf(). MSVC does neither, and
 * the pinned sources must not be edited to accommodate it, so this prologue is
 * force-included ahead of every translation unit.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_SC_PROLOGUE_H
#define GFXRECON_SC_PROLOGUE_H

/* compat.h declares `int vasprintf(char **, const char *, va_list);` without
 * including <stdarg.h> itself, and compat.c uses uint32_t/int32_t without
 * including <stdint.h>. */
#include <stdarg.h>
#include <stdint.h>

/* sys/win/process.c and sys/win/file.c call malloc()/free() without including
 * <stdlib.h>; mingw-w64's headers pull it in transitively and MSVC's do not.
 * Without this the compiler assumes `int malloc()`, truncates the returned
 * pointer to 32 bits and the next write faults. The compiler flags must keep
 * treating this as an error (see /we4013 in the build helper), so it can
 * never silently regress. */
#include <stdlib.h>

#if defined(_WIN32) && !defined(__MINGW32__)
/* compat.c and util/memory.c call GCC's __builtin_mul_overflow(), which
 * sc_msvc_compat.c defines for MSVC but no header declares. Declare it here so
 * the call is not an implicit int-returning declaration. */
int __builtin_mul_overflow(size_t a, size_t b, size_t *result);
#endif

#if defined(_WIN32) && !defined(__MINGW32__)
# ifndef SSIZE_T_DEFINED
#  define SSIZE_T_DEFINED
#  include <BaseTsd.h>
typedef SSIZE_T ssize_t;
# endif

/* sys/win/file.c uses S_ISREG on the result of _wstat(); mingw-w64 provides
 * the macro, MSVC does not. */
# ifndef S_ISREG
#  include <sys/stat.h>
#  define S_ISREG(mode) (((mode) & _S_IFMT) == _S_IFREG)
# endif
#endif

#endif
