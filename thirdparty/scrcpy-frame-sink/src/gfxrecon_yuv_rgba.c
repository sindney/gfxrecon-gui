/*
 * Owned YUV 4:2:0 -> RGBA8888 conversion.
 *
 * BT.601 coefficients, matching the Android MediaCodec default the scrcpy
 * server encodes with. Full-range (JPEG) input is handled separately.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gfxrecon_yuv_rgba.h"

#include <stddef.h>

/* Range-expanded, 128-centred chroma and expanded luma, indexed by the raw
 * byte value. Built once on first use. */
static int16_t g_luma_limited[256];
static int16_t g_luma_full[256];
static int16_t g_chroma_limited[256];
static int16_t g_chroma_full[256];
static int g_tables_ready;

static void
build_tables(void) {
    for (int i = 0; i < 256; ++i) {
        /* Limited range: Y 16..235 -> 0..255, C 16..240 -> -128..127 scaled by
         * 255/224. Full range: pass through. */
        int y = (i - 16) * 255 / 219;
        g_luma_limited[i] = (int16_t) (y < 0 ? 0 : y > 255 ? 255 : y);
        g_luma_full[i] = (int16_t) i;

        int c = (i - 128) * 255 / 224;
        g_chroma_limited[i] = (int16_t) (c < -128 ? -128 : c > 127 ? 127 : c);
        g_chroma_full[i] = (int16_t) (i - 128);
    }
    g_tables_ready = 1;
}

static inline void
store_rgba(uint8_t *out, int luma, int cb, int cr) {
    /* BT.601: R = Y + 1.402*Cr, G = Y - 0.344*Cb - 0.714*Cr,
     * B = Y + 1.772*Cb, in fixed point 16.16. */
    int r = luma + ((91881 * cr) >> 16);
    int g = luma - ((22554 * cb + 46802 * cr) >> 16);
    int b = luma + ((116130 * cb) >> 16);
    out[0] = (uint8_t) (r < 0 ? 0 : r > 255 ? 255 : r);
    out[1] = (uint8_t) (g < 0 ? 0 : g > 255 ? 255 : g);
    out[2] = (uint8_t) (b < 0 ? 0 : b > 255 ? 255 : b);
    out[3] = 255;
}

bool
gfxrecon_yuv_to_rgba(int pix_fmt, const uint8_t *const data[4],
                     const int linesize[4], uint32_t width, uint32_t height,
                     uint8_t *out) {
    if (!g_tables_ready) {
        build_tables();
    }
    if (!out || !data[0] || !data[1] || width == 0 || height == 0) {
        return false;
    }

    const int16_t *luma_table;
    const int16_t *chroma_table;
    bool semi_planar;

    switch (pix_fmt) {
        case AV_PIX_FMT_YUV420P:
            luma_table = g_luma_limited;
            chroma_table = g_chroma_limited;
            semi_planar = false;
            if (!data[2]) {
                return false;
            }
            break;
        case AV_PIX_FMT_YUVJ420P:
            luma_table = g_luma_full;
            chroma_table = g_chroma_full;
            semi_planar = false;
            if (!data[2]) {
                return false;
            }
            break;
        case AV_PIX_FMT_NV12:
            luma_table = g_luma_limited;
            chroma_table = g_chroma_limited;
            semi_planar = true;
            break;
        default:
            return false;
    }

    const uint8_t *luma_plane = data[0];
    const int luma_stride = linesize[0];
    const uint8_t *cb_plane = data[1];
    const uint8_t *cr_plane = semi_planar ? data[1] + 1 : data[2];
    const int cb_stride = linesize[1];
    const int cr_stride = semi_planar ? linesize[1] : linesize[2];
    const uint32_t chroma_step = semi_planar ? 2u : 1u;

    for (uint32_t row = 0; row < height; ++row) {
        const uint8_t *luma_row =
            luma_plane + (size_t) row * (size_t) luma_stride;
        const size_t chroma_offset =
            (size_t) (row / 2) * (size_t) cb_stride;
        const uint8_t *cb_row = cb_plane + chroma_offset;
        const uint8_t *cr_row =
            semi_planar ? cr_plane + chroma_offset
                        : cr_plane + (size_t) (row / 2) * (size_t) cr_stride;
        uint8_t *dst = out + (size_t) row * (size_t) width * 4u;

        for (uint32_t col = 0; col < width; ++col) {
            uint32_t chroma_index = (col / 2) * chroma_step;
            store_rgba(dst, luma_table[luma_row[col]],
                       chroma_table[cb_row[chroma_index]],
                       chroma_table[cr_row[chroma_index]]);
            dst += 4;
        }
    }

    return true;
}
