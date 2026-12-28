/*
 * Owned MSVC-compatible replacement for upstream util/vector.h.
 *
 * Upstream implements sc_vector_push() and sc_vector_init() as GCC statement
 * expressions, which MSVC cannot parse even though the header itself compiles.
 * The adapter only needs SC_VECTOR, SC_VECTOR_INITIALIZER, sc_vector_init(),
 * sc_vector_destroy() and sc_vector_push() (see adb/adb.c, adb/adb_parser.c and
 * adb/adb_device.c), so this header provides those with the same layout and
 * semantics, using ordinary functions instead of statement expressions.
 *
 * The struct layout is identical to upstream's, so the pinned sources see no
 * behavioural difference.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_SC_VECTOR_SHIM_H
#define GFXRECON_SC_VECTOR_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Identical to upstream: every vector is {cap, size, data}. */
#define SC_VECTOR(type) \
{ \
    size_t cap; \
    size_t size; \
    type *data; \
}

#define SC_VECTOR_INITIALIZER { 0, 0, NULL }

#define SC_VECTOR_MINCAP_ ((size_t) 10)

struct gfxrecon_vector_head {
    size_t cap;
    size_t size;
    void *data;
};

static inline void
gfxrecon_vector_init_(void *pv) {
    struct gfxrecon_vector_head *vec = pv;
    vec->cap = 0;
    vec->size = 0;
    vec->data = NULL;
}

static inline bool
gfxrecon_vector_reserve_(void *pv, size_t item_size, size_t mincap) {
    struct gfxrecon_vector_head *vec = pv;

    if (vec->cap >= mincap) {
        return true;
    }

    size_t newcap = vec->cap < SC_VECTOR_MINCAP_ ? SC_VECTOR_MINCAP_ : vec->cap;
    while (newcap < mincap) {
        if (newcap > (size_t) -1 / 2) {
            return false;
        }
        newcap *= 2;
    }

    void *data = realloc(vec->data, newcap * item_size);
    if (!data) {
        return false;
    }

    vec->data = data;
    vec->cap = newcap;
    return true;
}

static inline bool
gfxrecon_vector_push_(void *pv, const void *item, size_t item_size) {
    struct gfxrecon_vector_head *vec = pv;

    if (!gfxrecon_vector_reserve_(pv, item_size, vec->size + 1)) {
        return false;
    }

    memcpy((char *) vec->data + vec->size * item_size, item, item_size);
    ++vec->size;
    return true;
}

#define sc_vector_init(pv) gfxrecon_vector_init_((pv))
#define sc_vector_destroy(pv) free((pv)->data)

/* Upstream passes the item by value; taking its address keeps the same
 * caller-side syntax without a statement expression. */
#define sc_vector_push(pv, item) \
    gfxrecon_vector_push_((pv), &(item), sizeof(*(pv)->data))

#endif
