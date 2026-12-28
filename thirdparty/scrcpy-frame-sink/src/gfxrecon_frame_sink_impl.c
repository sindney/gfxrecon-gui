/*
 * Owned frame sink for pinned scrcpy v3.3.4.
 *
 * Attaches at the upstream decoder boundary through the sc_frame_sink trait,
 * converts each decoded AVFrame to RGBA8888 and writes a GFX1 record to the
 * frame stream. There is no window, audio, control, recording or playback.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gfxrecon_frame_sink.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
/* av_get_pix_fmt_name() lives here; without it the call is implicitly
 * int-returning and the name pointer is truncated. */
#include <libavutil/pixdesc.h>

#include "gfxrecon_stream.h"
#include "gfxrecon_yuv_rgba.h"
#include "trait/frame_sink.h"
#include "util/log.h"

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

#define DOWNCAST(SINK) \
    container_of(SINK, struct gfxrecon_frame_sink, frame_sink)

static bool
gfxrecon_frame_sink_open(struct sc_frame_sink *sink,
                         const AVCodecContext *ctx) {
    struct gfxrecon_frame_sink *fs = DOWNCAST(sink);

    /* The decoder has already been opened, so these values describe what the
     * device announced. The pre-open max_pixels guard lives in the demuxer
     * patch; this is the second, post-decode guard. */
    fs->rgba = NULL;
    fs->rgba_capacity = 0;
    fs->failed = false;
    fs->last_pts = AV_NOPTS_VALUE;

    LOGD("Frame sink open: codec=%s %dx%d pix_fmt=%d",
         ctx->codec ? ctx->codec->name : "?", ctx->width, ctx->height,
         ctx->pix_fmt);
    return true;
}

static void
gfxrecon_frame_sink_close(struct sc_frame_sink *sink) {
    struct gfxrecon_frame_sink *fs = DOWNCAST(sink);

    free(fs->rgba);
    fs->rgba = NULL;
    fs->rgba_capacity = 0;

    LOGI("Frame sink closed: frames=%" PRIu64 " dropped=%" PRIu64
         " bytes=%" PRIu64, fs->frames_written, fs->frames_dropped,
         fs->bytes_written);
}

static bool
gfxrecon_frame_sink_push(struct sc_frame_sink *sink, const AVFrame *frame) {
    struct gfxrecon_frame_sink *fs = DOWNCAST(sink);

    if (fs->failed) {
        return false;
    }

    if (frame->width <= 0 || frame->height <= 0) {
        LOGE("Frame sink: invalid decoded size %dx%d", frame->width,
             frame->height);
        fs->failed = true;
        gfxrecon_stream_emit_error(fs->stream, "invalid_frame_size",
                                   "decoded frame has non-positive size");
        return false;
    }

    uint32_t width = (uint32_t) frame->width;
    uint32_t height = (uint32_t) frame->height;
    uint64_t pixels = (uint64_t) width * (uint64_t) height;

    if (width > fs->max_dimension || height > fs->max_dimension
            || pixels > fs->max_pixels) {
        LOGE("Frame sink: frame %ux%u exceeds the hard bound "
             "(max dimension %u, max pixels %" PRIu64 ")", width, height,
             fs->max_dimension, fs->max_pixels);
        fs->failed = true;
        gfxrecon_stream_emit_error(fs->stream, "frame_too_large",
                                   "decoded frame exceeds the configured "
                                   "hard bound");
        return false;
    }

    size_t needed = (size_t) pixels * 4u;
    if (needed > fs->rgba_capacity) {
        uint8_t *rgba = malloc(needed);
        if (!rgba) {
            LOG_OOM();
            fs->failed = true;
            gfxrecon_stream_emit_error(fs->stream, "out_of_memory",
                                       "could not allocate the RGBA buffer");
            return false;
        }
        free(fs->rgba);
        fs->rgba = rgba;
        fs->rgba_capacity = needed;
    }

    const uint8_t *planes[4] = {
        frame->data[0], frame->data[1], frame->data[2], frame->data[3],
    };
    if (!gfxrecon_yuv_to_rgba(frame->format, planes, frame->linesize, width,
                              height, fs->rgba)) {
        LOGE("Frame sink: unsupported decoded pixel format %d (%s)",
             frame->format, av_get_pix_fmt_name(frame->format));
        fs->failed = true;
        gfxrecon_stream_emit_error(fs->stream, "unsupported_pixel_format",
                                   av_get_pix_fmt_name(frame->format)
                                       ? av_get_pix_fmt_name(frame->format)
                                       : "unknown");
        return false;
    }

    if (!gfxrecon_stream_write_frame(fs->stream, width, height, fs->rgba)) {
        fs->failed = true;
        return false;
    }

    ++fs->frames_written;
    fs->bytes_written += (uint64_t) needed;
    fs->last_pts = frame->pts;

    return true;
}

void
gfxrecon_frame_sink_init(struct gfxrecon_frame_sink *fs,
                         struct gfxrecon_stream *stream,
                         uint32_t max_dimension, uint64_t max_pixels) {
    static const struct sc_frame_sink_ops ops = {
        .open = gfxrecon_frame_sink_open,
        .close = gfxrecon_frame_sink_close,
        .push = gfxrecon_frame_sink_push,
    };

    fs->frame_sink.ops = &ops;
    fs->stream = stream;
    fs->rgba = NULL;
    fs->rgba_capacity = 0;
    fs->max_dimension = max_dimension;
    fs->max_pixels = max_pixels;
    fs->frames_written = 0;
    fs->frames_dropped = 0;
    fs->bytes_written = 0;
    fs->last_pts = AV_NOPTS_VALUE;
    fs->failed = false;
}

void
gfxrecon_frame_sink_destroy(struct gfxrecon_frame_sink *fs) {
    free(fs->rgba);
    fs->rgba = NULL;
    fs->rgba_capacity = 0;
}

bool
gfxrecon_frame_sink_failed(const struct gfxrecon_frame_sink *fs) {
    return fs->failed;
}

uint64_t
gfxrecon_frame_sink_frames(const struct gfxrecon_frame_sink *fs) {
    return fs->frames_written;
}
