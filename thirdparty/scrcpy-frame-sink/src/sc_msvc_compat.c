/*
 * Owned MSVC compatibility for the pinned scrcpy v3.3.4 subset.
 *
 * Upstream targets mingw-w64, whose headers and libgcc provide a few things
 * MSVC lacks. The adapter supplies them here so the pinned sources compile
 * unmodified:
 *
 *   - ssize_t                (net.h, process.h, str.h)
 *   - S_ISREG                (sys/win/file.c uses _stat)
 *   - __builtin_mul_overflow (compat.c, util/memory.c)
 *
 * Nothing in this file changes upstream behaviour.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sc_shim.h"

#if defined(_WIN32) && !defined(__MINGW32__)

#include <windows.h>

/* GCC/Clang builtin used by upstream compat.c and util/memory.c. MSVC has no
 * equivalent intrinsic in C, so this is a portable checked multiply. */
int
__builtin_mul_overflow(size_t a, size_t b, size_t *result) {
    if (a != 0 && b > (size_t) -1 / a) {
        return 1; // overflow
    }
    *result = a * b;
    return 0;
}

#endif
