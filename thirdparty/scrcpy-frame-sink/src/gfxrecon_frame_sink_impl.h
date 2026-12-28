/*
 * Owned frame sink for pinned scrcpy v3.3.4.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_FRAME_SINK_IMPL_H
#define GFXRECON_FRAME_SINK_IMPL_H

#include <stdbool.h>
#include <stdint.h>

#include "gfxrecon_frame_sink.h"
#include "gfxrecon_stream.h"
#include "options.h"
#include "trait/frame_sink.h"

struct gfxrecon_frame_sink {
    struct sc_frame_sink frame_sink; // upstream frame sink trait

    struct gfxrecon_stream *stream;

    uint8_t *rgba;
    size_t rgba_capacity;

    uint32_t max_dimension;
    uint64_t max_pixels;

    uint64_t frames_written;
    uint64_t frames_dropped;
    uint64_t bytes_written;

    int64_t last_pts;
    bool failed;
};

void
gfxrecon_frame_sink_init(struct gfxrecon_frame_sink *fs,
                         struct gfxrecon_stream *stream,
                         uint32_t max_dimension, uint64_t max_pixels);

void
gfxrecon_frame_sink_destroy(struct gfxrecon_frame_sink *fs);

bool
gfxrecon_frame_sink_failed(const struct gfxrecon_frame_sink *fs);

uint64_t
gfxrecon_frame_sink_frames(const struct gfxrecon_frame_sink *fs);

#endif
