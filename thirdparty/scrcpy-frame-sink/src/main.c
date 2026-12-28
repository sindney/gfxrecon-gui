/*
 * Owned adapter main: pinned scrcpy v3.3.4 server + transport, owned frame
 * sink at the decoder boundary, GFX1 records on stdout.
 *
 * No window, audio, control, recording, playback or input injection.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gfxrecon_frame_sink.h"
#include "gfxrecon_frame_sink_impl.h"
#include "gfxrecon_stream.h"
#include "sc_shim.h"

#include <assert.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
# include <winsock2.h>
# include <windows.h>
#else
# include <signal.h>
# include <unistd.h>
#endif

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>

#include "adb/adb.h"
#include "decoder.h"
#include "demuxer.h"
#include "options.h"
#include "server.h"
#include "util/env.h"
#include "util/log.h"
#include "util/net.h"
#include "util/str.h"
#include "util/thread.h"
#include "util/tick.h"

/* util/thread.h only forward-declares SDL_Thread; the SDL_CreateThread() and
 * SDL_WaitThread() prototypes come from the owned shim header. Without it
 * they are implicitly int-returning and the thread pointer is truncated. */
#include <SDL2/SDL_thread.h>

#if defined(_WIN32)
/* _get_osfhandle() for closing fd 0 to unblock the stdin watcher. */
# include <io.h>
#endif

/* Supplied by the owned server.c patch: device-side jar path. */
const char *gfxrecon_sc_device_server_path =
    "/data/local/tmp/gfxrecon-scrcpy-frame-sink-server.jar";
/* Supplied by the owned demuxer.c patch: pre-open decoder bound. */
uint64_t gfxrecon_sc_decoder_max_pixels = GFXRECON_HARD_MAX_PIXELS;

#define GFXRECON_DEFAULT_DEVICE_SERVER_PATH \
    "/data/local/tmp/gfxrecon-scrcpy-frame-sink-server.jar"
#define GFXRECON_DEFAULT_STARTUP_TIMEOUT_MS 8000

/* ------------------------------------------------------------------- state */

struct gfxrecon_app {
    struct sc_server server;
    struct sc_demuxer video_demuxer;
    struct sc_decoder video_decoder;
    struct gfxrecon_frame_sink frame_sink;
    struct gfxrecon_stream stream;

    struct scrcpy_options options;

    const char *serial;
    const char *server_path;
    const char *adb_path;
    const char *device_server_path;

    uint16_t max_size;
    uint32_t max_pixels;
    uint32_t startup_timeout_ms;

    bool server_started;
    bool video_demuxer_started;

    /* Written from the upstream server thread, the demuxer thread, the stdin
     * watcher and the signal handler, and read from the main loop, so these
     * are real atomics rather than plain bools. */
    atomic_bool connected;
    atomic_bool stopped;
    atomic_bool connection_failed;
    atomic_bool first_frame;

    /* Guarded by exit_mutex: written from any of the threads above. */
    sc_mutex exit_mutex;
    int exit_code;
};

static void
app_set_exit_code(struct gfxrecon_app *app, int code) {
    sc_mutex_lock(&app->exit_mutex);
    if (!app->exit_code) {
        app->exit_code = code;
    }
    sc_mutex_unlock(&app->exit_mutex);
}

static int
app_get_exit_code(struct gfxrecon_app *app) {
    sc_mutex_lock(&app->exit_mutex);
    int code = app->exit_code;
    sc_mutex_unlock(&app->exit_mutex);
    return code;
}

/* Request a clean stop. Safe from a signal handler: it only stores to an
 * atomic and takes the exit mutex, and the mutex is never held across a
 * blocking call. */
static void
app_request_stop(struct gfxrecon_app *app, int code) {
    atomic_store_explicit(&app->stopped, true, memory_order_release);
    if (code) {
        app_set_exit_code(app, code);
    }
}

/* The upstream server callbacks run on the server thread. */
static void
on_connection_failed(struct sc_server *server, void *userdata) {
    (void) server;
    struct gfxrecon_app *app = userdata;
    atomic_store_explicit(&app->connection_failed, true, memory_order_release);
    app_request_stop(app, GFXRECON_EXIT_CONNECTION_FAILED);
}

static void
on_connected(struct sc_server *server, void *userdata) {
    (void) server;
    struct gfxrecon_app *app = userdata;
    atomic_store_explicit(&app->connected, true, memory_order_release);
}

static void
on_disconnected(struct sc_server *server, void *userdata) {
    (void) server;
    (void) userdata;
    LOGD("Server disconnected");
}

static void
on_video_demuxer_ended(struct sc_demuxer *demuxer,
                       enum sc_demuxer_status status, void *userdata) {
    (void) demuxer;
    struct gfxrecon_app *app = userdata;

    /* A stop that was already requested (stdin EOF, Ctrl+C, SIGTERM) tears
     * the sockets down, so the demuxer ends with EOS right afterwards. That
     * is the requested shutdown, not a disconnection, and must not turn a
     * clean stop into exit code 4. */
    if (atomic_load_explicit(&app->stopped, memory_order_acquire)) {
        return;
    }

    if (status == SC_DEMUXER_STATUS_EOS) {
        gfxrecon_stream_emit_event("stopped", "code=disconnected");
        app_request_stop(app, GFXRECON_EXIT_DISCONNECTED);
    } else {
        gfxrecon_stream_emit_event("stopped", "code=stream_error");
        app_request_stop(app, GFXRECON_EXIT_STREAM_ERROR);
    }
}

/* --------------------------------------------------------------------- CLI */

static void
print_usage(FILE *out, const char *argv0) {
    fprintf(out,
        "Usage: %s --serial <serial> [options]\n"
        "       %s --version\n"
        "\n"
        "Decodes the scrcpy v3.3.4 device stream and writes GFX1 frame records\n"
        "to stdout. No window, audio, control, recording or input injection.\n"
        "\n"
        "Options:\n"
        "  --serial <serial>            device serial (required)\n"
        "  --server <path>              scrcpy-server jar (default: next to "
        "the executable)\n"
        "  --adb <path>                 adb executable (default: $ADB or "
        "'adb')\n"
        "  --server-device-path <path>  device-side jar path\n"
        "                               (default: %s)\n"
        "  --max-size <n>               request the encoder to bound the long "
        "side (default: %d)\n"
        "  --max-pixels <n>             decoder bound applied before "
        "avcodec_open2 (default: %d)\n"
        "  --max-fps <n>                request a device frame-rate cap\n"
        "  --video-codec <h264|h265|av1>\n"
        "  --port-range <first:last>    local adb tunnel port range\n"
        "  --startup-timeout-ms <n>     fail if no frame arrives (default: "
        "%d)\n"
        "  --log-level <verbose|debug|info|warn|error>\n"
        "  --version                    print version lines to stdout and "
        "exit\n"
        "  --help                       print this help and exit\n",
        argv0, argv0, GFXRECON_DEFAULT_DEVICE_SERVER_PATH,
        GFXRECON_DEFAULT_MAX_SIZE, GFXRECON_HARD_MAX_PIXELS,
        GFXRECON_DEFAULT_STARTUP_TIMEOUT_MS);
}

static void
print_version(void) {
    /* stdout only, no stderr, and never installs the split-stream setup, so
     * both a stdout-only probe and a merged probe see the token. */
    printf("%s\n", GFXRECON_FRAME_SINK_TOKEN);
    printf("scrcpy %s (pinned source commit %s)\n", SCRCPY_VERSION,
           GFXRECON_SCRCPY_SOURCE_COMMIT);
    printf("ffmpeg avcodec %u.%u.%u avutil %u.%u.%u\n",
           LIBAVCODEC_VERSION_MAJOR, LIBAVCODEC_VERSION_MINOR,
           LIBAVCODEC_VERSION_MICRO, LIBAVUTIL_VERSION_MAJOR,
           LIBAVUTIL_VERSION_MINOR, LIBAVUTIL_VERSION_MICRO);
    printf("sdl %s\n", gfxrecon_sc_sdl_shim_version());
    printf("frame-record %s header=%d bytes rgba8888\n",
           GFXRECON_FRAME_MAGIC, GFXRECON_FRAME_HEADER_SIZE);
    printf("limits max-dimension=%d max-pixels=%d\n",
           GFXRECON_HARD_MAX_DIMENSION, GFXRECON_HARD_MAX_PIXELS);
}

static bool
parse_u32(const char *s, uint32_t *out) {
    char *end = NULL;
    unsigned long value = strtoul(s, &end, 10);
    if (!s[0] || (end && *end) || value > 0xFFFFFFFFul) {
        return false;
    }
    *out = (uint32_t) value;
    return true;
}

static bool
parse_u16(const char *s, uint16_t *out) {
    uint32_t value;
    if (!parse_u32(s, &value) || value > 0xFFFFu) {
        return false;
    }
    *out = (uint16_t) value;
    return true;
}

static bool
parse_port_range(const char *s, struct sc_port_range *out) {
    uint16_t first;
    uint16_t last;
    const char *colon = strchr(s, ':');
    if (colon) {
        char head[16];
        size_t len = (size_t) (colon - s);
        if (!len || len >= sizeof(head)) {
            return false;
        }
        memcpy(head, s, len);
        head[len] = '\0';
        if (!parse_u16(head, &first) || !parse_u16(colon + 1, &last)) {
            return false;
        }
    } else {
        if (!parse_u16(s, &first)) {
            return false;
        }
        last = first;
    }
    if (!first || !last || first > last) {
        return false;
    }
    out->first = first;
    out->last = last;
    return true;
}

static bool
parse_codec(const char *s, enum sc_codec *out) {
    if (!strcmp(s, "h264")) {
        *out = SC_CODEC_H264;
    } else if (!strcmp(s, "h265")) {
        *out = SC_CODEC_H265;
    } else if (!strcmp(s, "av1")) {
        *out = SC_CODEC_AV1;
    } else {
        return false;
    }
    return true;
}

static bool
parse_log_level(const char *s, enum sc_log_level *out) {
    if (!strcmp(s, "verbose")) {
        *out = SC_LOG_LEVEL_VERBOSE;
    } else if (!strcmp(s, "debug")) {
        *out = SC_LOG_LEVEL_DEBUG;
    } else if (!strcmp(s, "info")) {
        *out = SC_LOG_LEVEL_INFO;
    } else if (!strcmp(s, "warn")) {
        *out = SC_LOG_LEVEL_WARN;
    } else if (!strcmp(s, "error")) {
        *out = SC_LOG_LEVEL_ERROR;
    } else {
        return false;
    }
    return true;
}

/* ------------------------------------------------------------ stdin watcher */

struct gfxrecon_stop_signal {
    struct gfxrecon_app *app;
};

static struct gfxrecon_app *g_app;

#if defined(_WIN32)
static BOOL WINAPI
ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT
            || type == CTRL_CLOSE_EVENT) {
        if (g_app) {
            app_request_stop(g_app, GFXRECON_EXIT_OK);
        }
        return TRUE;
    }
    return FALSE;
}
#else
static void
signal_handler(int signum) {
    if (g_app) {
        app_request_stop(g_app, GFXRECON_EXIT_OK);
    }
    (void) signum;
}
#endif

/* Blocks on stdin; any EOF or a line of text requests a clean stop. */
static int
stdin_watcher(void *data) {
    struct gfxrecon_app *app = data;

    for (;;) {
        int c = fgetc(stdin);
        if (c == EOF) {
            break;
        }
        if (c == '\n' || c == '\r') {
            break;
        }
        /* Any other byte: keep reading until a newline or EOF. */
    }

    gfxrecon_stream_emit_event("stop_requested", "source=stdin");
    app_request_stop(app, GFXRECON_EXIT_OK);
    return 0;
}

/* ---------------------------------------------------------------- run loop */

static int
run_stream(struct gfxrecon_app *app) {
    struct gfxrecon_stream *stream = &app->stream;

    if (!gfxrecon_stream_install(stream)) {
        return GFXRECON_EXIT_USAGE;
    }

    /* Everything from here on must never reach the frame descriptor. */
    sc_set_log_level(app->options.log_level);

    if (app->adb_path) {
#if defined(_WIN32)
        _putenv_s("ADB", app->adb_path);
#else
        setenv("ADB", app->adb_path, 1);
#endif
    }

    if (!app->server_path) {
        gfxrecon_stream_emit_event(
            "error", "code=no_server msg=\"--server is required and "
            "SCRCPY_SERVER_PATH is not set\"");
        return GFXRECON_EXIT_ENVIRONMENT;
    }

    gfxrecon_sc_device_server_path = app->device_server_path;
    gfxrecon_sc_decoder_max_pixels = app->max_pixels;

    uint32_t scid = (uint32_t) (sc_tick_now() & 0x7FFFFFFF);

    struct sc_server_params params = {
        .scid = scid,
        .req_serial = app->serial,
        .log_level = app->options.log_level,
        .video_codec = app->options.video_codec,
        .audio_codec = app->options.audio_codec,
        .video_source = SC_VIDEO_SOURCE_DISPLAY,
        .audio_source = SC_AUDIO_SOURCE_AUTO,
        .port_range = app->options.port_range,
        .tunnel_host = 0,
        .tunnel_port = 0,
        .max_size = app->max_size,
        .video_bit_rate = 0,
        .audio_bit_rate = 0,
        .max_fps = app->options.max_fps,
        .angle = NULL,
        .screen_off_timeout = -1,
        .capture_orientation = SC_ORIENTATION_0,
        .capture_orientation_lock = SC_ORIENTATION_UNLOCKED,
        .control = false,          // no input injection, no control socket
        .display_id = 0,
        .new_display = NULL,
        .display_ime_policy = SC_DISPLAY_IME_POLICY_UNDEFINED,
        .video = true,
        .audio = false,            // no audio capture
        .audio_dup = false,
        .show_touches = false,
        .stay_awake = false,
        .video_codec_options = NULL,
        .audio_codec_options = NULL,
        .video_encoder = NULL,
        .audio_encoder = NULL,
        .camera_id = NULL,
        .camera_size = NULL,
        .camera_ar = NULL,
        .camera_fps = 0,
        .force_adb_forward = app->options.force_adb_forward,
        .power_off_on_close = false,
        .clipboard_autosync = false,
        .downsize_on_error = false,
        .tcpip = false,
        .tcpip_dst = NULL,
        .select_usb = false,
        .select_tcpip = false,
        .cleanup = true,           // restore device settings on exit
        .power_on = false,         // never change the display power state
        .kill_adb_on_close = false,// never touch the shared adb server
        .camera_high_speed = false,
        .vd_destroy_content = true,
        .vd_system_decorations = true,
        .list = 0,
    };

    static const struct sc_server_callbacks server_cbs = {
        .on_connection_failed = on_connection_failed,
        .on_connected = on_connected,
        .on_disconnected = on_disconnected,
    };

    if (!sc_server_init(&app->server, &params, &server_cbs, app)) {
        gfxrecon_stream_emit_event(
            "error", "code=server_init msg=\"sc_server_init failed\"");
        return GFXRECON_EXIT_ENVIRONMENT;
    }

    gfxrecon_stream_emit_event("starting", "serial=%s max_size=%u "
                               "max_pixels=%u", app->serial, app->max_size,
                               app->max_pixels);

    if (!sc_server_start(&app->server)) {
        gfxrecon_stream_emit_event(
            "error", "code=server_start msg=\"sc_server_start failed\"");
        sc_server_destroy(&app->server);
        return GFXRECON_EXIT_CONNECTION_FAILED;
    }
    app->server_started = true;

    /* Wait for the device-side server to connect. */
    sc_tick deadline = sc_tick_now() + SC_TICK_FROM_MS(app->startup_timeout_ms);
    while (!atomic_load_explicit(&app->connected, memory_order_acquire)
            && !atomic_load_explicit(&app->stopped, memory_order_acquire)
            && !atomic_load_explicit(&app->connection_failed,
                                     memory_order_acquire)
            && sc_tick_now() < deadline) {
#if defined(_WIN32)
        Sleep(20);
#else
        usleep(20000);
#endif
    }

    if (atomic_load_explicit(&app->connection_failed, memory_order_acquire)) {
        gfxrecon_stream_emit_event(
            "error", "code=connection_failed msg=\"the device-side server "
            "could not be reached\"");
        sc_server_stop(&app->server);
        sc_server_join(&app->server);
        sc_server_destroy(&app->server);
        return GFXRECON_EXIT_CONNECTION_FAILED;
    }

    if (!atomic_load_explicit(&app->connected, memory_order_acquire)) {
        gfxrecon_stream_emit_event(
            "error", "code=startup_timeout msg=\"the device-side server did "
            "not connect in time\"");
        sc_server_stop(&app->server);
        sc_server_join(&app->server);
        sc_server_destroy(&app->server);
        return GFXRECON_EXIT_STARTUP_TIMEOUT;
    }

    static const struct sc_demuxer_callbacks demuxer_cbs = {
        .on_ended = on_video_demuxer_ended,
    };
    sc_demuxer_init(&app->video_demuxer, "video", app->server.video_socket,
                    &demuxer_cbs, app);

    sc_decoder_init(&app->video_decoder, "video");
    sc_packet_source_add_sink(&app->video_demuxer.packet_source,
                              &app->video_decoder.packet_sink);

    gfxrecon_frame_sink_init(&app->frame_sink, stream,
                             GFXRECON_HARD_MAX_DIMENSION, app->max_pixels);
    sc_frame_source_add_sink(&app->video_decoder.frame_source,
                             &app->frame_sink.frame_sink);

    if (!sc_demuxer_start(&app->video_demuxer)) {
        gfxrecon_stream_emit_event(
            "error", "code=demuxer_start msg=\"sc_demuxer_start failed\"");
        gfxrecon_frame_sink_destroy(&app->frame_sink);
        sc_server_stop(&app->server);
        sc_server_join(&app->server);
        sc_server_destroy(&app->server);
        return GFXRECON_EXIT_STREAM_ERROR;
    }
    app->video_demuxer_started = true;

    gfxrecon_stream_emit_event("ready", "device=\"%s\"",
                               app->server.info.device_name);

    /* Wait for the first frame so the controller sees a real startup state. */
    deadline = sc_tick_now() + SC_TICK_FROM_MS(app->startup_timeout_ms);
    while (!atomic_load_explicit(&app->stopped, memory_order_acquire)
            && gfxrecon_frame_sink_frames(&app->frame_sink) == 0
            && sc_tick_now() < deadline) {
#if defined(_WIN32)
        Sleep(20);
#else
        usleep(20000);
#endif
    }

    if (!atomic_load_explicit(&app->stopped, memory_order_acquire)
            && gfxrecon_frame_sink_frames(&app->frame_sink) == 0) {
        gfxrecon_stream_emit_event(
            "error", "code=startup_timeout msg=\"no decoded frame arrived in "
            "time\"");
        app_request_stop(app, GFXRECON_EXIT_STARTUP_TIMEOUT);
    }

    while (!atomic_load_explicit(&app->stopped, memory_order_acquire)) {
#if defined(_WIN32)
        Sleep(20);
#else
        usleep(20000);
#endif
    }

    gfxrecon_stream_emit_event("stopping", "frames=%" PRIu64,
                               gfxrecon_frame_sink_frames(&app->frame_sink));

    /* Upstream ordering: stop the server (interrupts sockets, terminates only
     * the scrcpy server process), then join the demuxer. Both joins complete
     * before any state they reference is destroyed, so no callback can run
     * against freed memory. */
    sc_server_stop(&app->server);
    if (app->video_demuxer_started) {
        sc_demuxer_join(&app->video_demuxer);
        app->video_demuxer_started = false;
    }
    sc_server_join(&app->server);
    sc_server_destroy(&app->server);
    app->server_started = false;

    gfxrecon_frame_sink_destroy(&app->frame_sink);

    int code = app_get_exit_code(app);
    if (!code) {
        code = GFXRECON_EXIT_OK;
    }
    gfxrecon_stream_emit_event("stopped", "code=%d", code);
    return code;
}

/* ------------------------------------------------------------------- entry */

int
main(int argc, char *argv[]) {
    struct gfxrecon_app app;
    memset(&app, 0, sizeof(app));

    app.options = scrcpy_options_default;
    app.options.log_level = SC_LOG_LEVEL_INFO;
    app.options.control = false;
    app.options.video = true;
    app.options.audio = false;
    app.options.video_playback = false;
    app.options.audio_playback = false;
    app.options.window = false;
    app.options.cleanup = true;
    app.options.power_on = false;
    app.options.kill_adb_on_close = false;
    app.options.power_off_on_close = false;
    app.options.show_touches = false;
    app.options.stay_awake = false;
    app.options.clipboard_autosync = false;
    app.options.downsize_on_error = false;
    app.options.force_adb_forward = false;
    app.options.video_codec = SC_CODEC_H264;
    app.options.port_range.first = 27183;
    app.options.port_range.last = 27199;

    app.device_server_path = GFXRECON_DEFAULT_DEVICE_SERVER_PATH;
    app.max_size = GFXRECON_DEFAULT_MAX_SIZE;
    app.max_pixels = GFXRECON_HARD_MAX_PIXELS;
    app.startup_timeout_ms = GFXRECON_DEFAULT_STARTUP_TIMEOUT_MS;
    app.stream.frame_fd = -1;

    atomic_init(&app.connected, false);
    atomic_init(&app.stopped, false);
    atomic_init(&app.connection_failed, false);
    atomic_init(&app.first_frame, false);

    if (!sc_mutex_init(&app.exit_mutex)) {
        fprintf(stderr, "gfxrecon-frame-sink: could not create the exit "
                        "mutex\n");
        return GFXRECON_EXIT_ENVIRONMENT;
    }

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];

        if (!strcmp(arg, "--version")) {
            print_version();
            return GFXRECON_EXIT_OK;
        }
        if (!strcmp(arg, "--help") || !strcmp(arg, "-h")) {
            print_usage(stdout, argv[0]);
            return GFXRECON_EXIT_OK;
        }

#define NEED_VALUE(name) \
        do { \
            if (++i >= argc) { \
                fprintf(stderr, "gfxrecon-frame-sink: %s needs a value\n", \
                        name); \
                return GFXRECON_EXIT_USAGE; \
            } \
        } while (0)

        if (!strcmp(arg, "--serial")) {
            NEED_VALUE("--serial");
            app.serial = argv[i];
        } else if (!strcmp(arg, "--server")) {
            NEED_VALUE("--server");
            app.server_path = argv[i];
        } else if (!strcmp(arg, "--adb")) {
            NEED_VALUE("--adb");
            app.adb_path = argv[i];
        } else if (!strcmp(arg, "--server-device-path")) {
            NEED_VALUE("--server-device-path");
            /* The value becomes an adb argument, so refuse anything that
             * upstream's own parameter validation would reject. */
            if (!argv[i][0] || strpbrk(argv[i], " ;'\"*$?&`#\\|<>[]{}()!~\r\n")) {
                fprintf(stderr, "gfxrecon-frame-sink: invalid "
                                "--server-device-path\n");
                return GFXRECON_EXIT_USAGE;
            }
            app.device_server_path = argv[i];
        } else if (!strcmp(arg, "--max-size")) {
            NEED_VALUE("--max-size");
            if (!parse_u16(argv[i], &app.max_size) || !app.max_size) {
                fprintf(stderr, "gfxrecon-frame-sink: invalid --max-size\n");
                return GFXRECON_EXIT_USAGE;
            }
        } else if (!strcmp(arg, "--max-pixels")) {
            NEED_VALUE("--max-pixels");
            if (!parse_u32(argv[i], &app.max_pixels) || !app.max_pixels
                    || app.max_pixels > GFXRECON_HARD_MAX_PIXELS) {
                fprintf(stderr, "gfxrecon-frame-sink: invalid --max-pixels "
                                "(max %d)\n", GFXRECON_HARD_MAX_PIXELS);
                return GFXRECON_EXIT_USAGE;
            }
        } else if (!strcmp(arg, "--max-fps")) {
            NEED_VALUE("--max-fps");
            app.options.max_fps = argv[i];
        } else if (!strcmp(arg, "--video-codec")) {
            NEED_VALUE("--video-codec");
            if (!parse_codec(argv[i], &app.options.video_codec)) {
                fprintf(stderr, "gfxrecon-frame-sink: invalid --video-codec\n");
                return GFXRECON_EXIT_USAGE;
            }
        } else if (!strcmp(arg, "--port-range")) {
            NEED_VALUE("--port-range");
            if (!parse_port_range(argv[i], &app.options.port_range)) {
                fprintf(stderr, "gfxrecon-frame-sink: invalid --port-range\n");
                return GFXRECON_EXIT_USAGE;
            }
        } else if (!strcmp(arg, "--startup-timeout-ms")) {
            NEED_VALUE("--startup-timeout-ms");
            if (!parse_u32(argv[i], &app.startup_timeout_ms)
                    || !app.startup_timeout_ms) {
                fprintf(stderr, "gfxrecon-frame-sink: invalid "
                                "--startup-timeout-ms\n");
                return GFXRECON_EXIT_USAGE;
            }
        } else if (!strcmp(arg, "--log-level")) {
            NEED_VALUE("--log-level");
            if (!parse_log_level(argv[i], &app.options.log_level)) {
                fprintf(stderr, "gfxrecon-frame-sink: invalid --log-level\n");
                return GFXRECON_EXIT_USAGE;
            }
        } else if (!strcmp(arg, "--force-adb-forward")) {
            app.options.force_adb_forward = true;
        } else {
            fprintf(stderr, "gfxrecon-frame-sink: unknown argument '%s'\n",
                    arg);
            print_usage(stderr, argv[0]);
            return GFXRECON_EXIT_USAGE;
        }
#undef NEED_VALUE
    }

    if (!app.serial) {
        fprintf(stderr, "gfxrecon-frame-sink: --serial is required\n");
        print_usage(stderr, argv[0]);
        return GFXRECON_EXIT_USAGE;
    }

    if (!app.server_path) {
        char *env = sc_get_env("SCRCPY_SERVER_PATH");
        if (env) {
            app.server_path = env;
        }
    }

    if (!net_init()) {
        fprintf(stderr, "gfxrecon-frame-sink: net_init failed\n");
        return GFXRECON_EXIT_ENVIRONMENT;
    }

    g_app = &app;
#if defined(_WIN32)
    SetConsoleCtrlHandler(ctrl_handler, TRUE);
#else
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
#endif

    /* Watch stdin for EOF so the controller can request a clean stop. */
    SDL_Thread *watcher = SDL_CreateThread(stdin_watcher, "gfxrecon-stdin",
                                           &app);

    int code = run_stream(&app);

    if (watcher) {
        /* The watcher may be blocked in fgetc(); closing the descriptor
         * unblocks it. Join it before the app state goes out of scope, so it
         * can never touch freed memory. */
#if defined(_WIN32)
        CloseHandle((HANDLE) _get_osfhandle(0));
#else
        close(0);
#endif
        SDL_WaitThread(watcher, NULL);
    }

    /* Nothing can reach the app state after this point. */
    g_app = NULL;
#if defined(_WIN32)
    SetConsoleCtrlHandler(ctrl_handler, FALSE);
#else
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
#endif

    gfxrecon_stream_close(&app.stream);
    sc_mutex_destroy(&app.exit_mutex);
    net_cleanup();
    return code;
}
