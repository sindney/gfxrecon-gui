/*
 * Owned frame stream writer.
 *
 * Frame bytes go to the original stdout, which is duplicated once and made
 * non-inheritable; the process stdout is then repointed at stderr so upstream
 * logging, device-side server logs and any inherited adb/app_process stdout
 * can never corrupt the frame stream.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_STREAM_H
#define GFXRECON_STREAM_H

#include <stdbool.h>
#include <stdint.h>

#include "gfxrecon_frame_sink.h"

struct gfxrecon_stream {
    /* File descriptor used only for frame records. Never inheritable. */
    int frame_fd;
    bool installed;
    bool write_failed;
};

/* Split the streams: take the real stdout for frames, send process stdout to
 * stderr. Returns false if stdout and stderr are the same object, in which
 * case emitting frames would corrupt the caller's log pipe. */
bool
gfxrecon_stream_install(struct gfxrecon_stream *stream);

/* Write one GFX1 record. Synchronous: a slow reader backpressures the decoder
 * and therefore the device encoder. */
bool
gfxrecon_stream_write_frame(struct gfxrecon_stream *stream, uint32_t width,
                            uint32_t height, const uint8_t *rgba);

/* Emit a single-line stderr event. Never touches the frame stream. */
void
gfxrecon_stream_emit_event(const char *event, const char *fmt, ...);

void
gfxrecon_stream_emit_error(struct gfxrecon_stream *stream, const char *code,
                           const char *message);

void
gfxrecon_stream_close(struct gfxrecon_stream *stream);

#endif
