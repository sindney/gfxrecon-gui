/*
 * Owned frame-sink adapter for pinned scrcpy v3.3.4.
 *
 * Exposes decoded device frames to the Live Inspection GUI without a window,
 * audio, control, recording or any other scrcpy playback path.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef GFXRECON_FRAME_SINK_H
#define GFXRECON_FRAME_SINK_H

#include <stdbool.h>
#include <stdint.h>

/* Wire protocol marker for the stdout frame stream. */
#define GFXRECON_FRAME_SINK_TOKEN "gfxrecon-frame-sink/1"
#define GFXRECON_FRAME_MAGIC "GFX1"
#define GFXRECON_FRAME_HEADER_SIZE 12

/* Hard bounds. The server is asked for <= max_size, but a device may ignore
 * that, so both a pre-open decoder limit and a post-decode check apply. */
#define GFXRECON_DEFAULT_MAX_SIZE 1280
#define GFXRECON_HARD_MAX_DIMENSION 1920
#define GFXRECON_HARD_MAX_PIXELS 2073600 /* 1920 x 1080 */

/* Exit codes reported to the controller. */
enum gfxrecon_exit_code {
    GFXRECON_EXIT_OK = 0,
    GFXRECON_EXIT_USAGE = 2,
    GFXRECON_EXIT_STARTUP_TIMEOUT = 3,
    GFXRECON_EXIT_DISCONNECTED = 4,
    GFXRECON_EXIT_CONNECTION_FAILED = 5,
    GFXRECON_EXIT_STREAM_ERROR = 6,
    GFXRECON_EXIT_ENVIRONMENT = 7,
};

#endif
