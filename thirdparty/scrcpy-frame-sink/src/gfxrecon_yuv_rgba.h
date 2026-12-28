/*
 * Owned YUV 4:2:0 -> RGBA8888 conversion.
 *
 * The pinned Windows FFmpeg is built with --disable-swscale (see upstream
 * app/deps/ffmpeg.sh), so the adapter converts in owned code. Only the pixel
 * formats the scrcpy server actually produces are handled; anything else is
 * refused rather than guessed at.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_YUV_RGBA_H
#define GFXRECON_YUV_RGBA_H

#include <stdbool.h>
#include <stdint.h>

#include <libavutil/pixfmt.h>

/* Convert a decoded frame to tightly packed RGBA8888, top-left origin.
 *
 * `out` must hold width * height * 4 bytes. Alpha is always 255.
 * Returns false if the pixel format is not supported. */
bool
gfxrecon_yuv_to_rgba(int pix_fmt, const uint8_t *const data[4],
                     const int linesize[4], uint32_t width, uint32_t height,
                     uint8_t *out);

#endif
