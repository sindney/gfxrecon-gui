# gfxrecon-scrcpy-frame-sink

Owned adapter that exposes decoded device frames from pinned scrcpy v3.3.4 to
the Live Inspection GUI. It keeps upstream's capture and transport and adds a
frame sink at the upstream decoder boundary. It has no window, audio, control,
recording, playback or input injection.

The `thirdparty/scrcpy` submodule pins a client fork based on upstream
`v3.3.4`. The fork provides the configurable device server path and pre-open
video decoder pixel limit; the build does not patch those sources. The bundled
Android server JAR is the unchanged upstream release artifact.

## Invocation

```
gfxrecon-scrcpy-frame-sink --version
gfxrecon-scrcpy-frame-sink --serial <serial> --server <scrcpy-server> [options]
```

`--version` writes only to stdout, starts with the line
`gfxrecon-frame-sink/1`, and exits 0. It never installs the split-stream
setup, so both a stdout-only probe and a merged probe see the token.

Options: `--adb`, `--server-device-path`, `--max-size` (default 1280),
`--max-pixels` (default 2073600, maximum 2073600), `--max-fps`,
`--video-codec h264|h265|av1`, `--port-range first:last`,
`--startup-timeout-ms` (default 8000), `--log-level`, `--force-adb-forward`.
`ADB` and `SCRCPY_SERVER_PATH` are honoured as environment fallbacks.

## Frame format

stdout is a pure byte stream of records. Each record is a 12-byte header
followed by a payload, with no framing between records:

- bytes 0..3: ASCII `GFX1`
- bytes 4..7: uint32 little-endian width
- bytes 8..11: uint32 little-endian height
- payload: `width * height * 4` bytes, tightly packed RGBA8888, row-major,
  top-left origin, no row padding, alpha 255

The frame size may change mid-stream (rotation or resize); the next header
governs. There is no pts or sequence field, so use arrival time for staleness.
A future incompatible change would bump the magic to `GFX2`.

Bounds: a decoded frame with any dimension above 1920 or more than 2,073,600
pixels is refused with exit 6 and `event=error code=frame_too_large`. Frames
are never silently clamped. The bound is enforced twice: `max_pixels` is set on
the codec context before `avcodec_open2()` so a bogus stream cannot allocate
unbounded decode memory, and the decoded frame is checked again in the sink.

## Exit codes

| Code | Meaning |
| --- | --- |
| 0 | stopped on request (stdin EOF, Ctrl+C, SIGTERM) |
| 2 | usage error, or stdout and stderr are the same object |
| 3 | startup timeout, no decoded frame arrived |
| 4 | device disconnected or stream ended |
| 5 | server or tunnel connection failure |
| 6 | decoder or sink error, including `frame_too_large` |
| 7 | environment error, e.g. adb or server jar missing |

## Streams

Diagnostics go to stderr only, as single-line records
`gfxrecon-frame-sink: event=<name> key=value ...`. Nothing but frame bytes
ever reaches stdout.

The frame descriptor is a duplicate of the original stdout and is
non-inheritable (Windows: `DuplicateHandle` with `bInheritHandle=FALSE` plus
`SetHandleInformation`; POSIX: `dup` plus `FD_CLOEXEC`). Process stdout is then
repointed at stderr before anything is spawned, so upstream logging, the
device-side server's logs and any inherited adb or `app_process` stdout cannot
corrupt the frame stream, and the adb daemon cannot hold the frame pipe open.
If stdout and stderr are the same object the adapter refuses to start rather
than writing frames into a log pipe.

## Lifecycle and shared ADB

A stop is requested by stdin EOF, Ctrl+C or SIGTERM. The adapter then calls
upstream `sc_server_stop()`, which interrupts the sockets, waits a one second
watchdog, and terminates only the scrcpy server process it started. It never
stops adb and never touches the borrowed application.

Shared ADB is safe: upstream only runs `adb start-server` (idempotent) and
`adb devices`, and `kill_adb_on_close` stays false. The adb tunnel is closed as
soon as the sockets are connected and on every failure path, so no forward or
reverse is left behind even on a hard kill.

The only device-side write is the pinned server jar, pushed on every start.
The path defaults to `/data/local/tmp/gfxrecon-scrcpy-frame-sink-server.jar` so
a jar left by another scrcpy session is never overwritten. With `cleanup` set,
upstream removes the jar when the server exits, so no jar is left behind after
a clean stop. Avoid running another scrcpy session against the same device at
the same time.

## No SDL

The adapter does not link SDL. Upstream's `util/thread.c` and `util/log.c` use
SDL only for threads, mutexes, condition variables and logging, and those are
replaced by owned Win32/POSIX code. Consequently there is no SDL runtime to
ship, no window or video subsystem is ever initialised, and no input path
exists at all.

Note that upstream's own `sc_sdl_log_print()` sends INFO and DEBUG to stdout,
which would corrupt the frame stream; the owned logger never does this.

## Build

```
python scripts/build_scrcpy_frame_sink.py \
    --out <build-dir> \
    --deps <dir-with-pinned-release-dlls> \
    --ffmpeg-include <dir-with-ffmpeg-7.1.1-headers> \
    --server <pinned-scrcpy-server>
```

The helper verifies the pinned submodule revision and refuses to build if the
submodule is dirty or at a different commit. It verifies every external input
against the recorded SHA-256 before use and refuses to continue on a mismatch.

Windows uses MSVC with `/std:c11 /experimental:c11atomics`, `/we4013` and a
static CRT. `/we4013` makes an implicitly declared function a hard error: it
would be assumed to return `int`, which truncates a 64-bit pointer on x64.
MSVC cannot compile the pinned subset without help, because upstream targets
mingw-w64; owned code supplies the gaps (`ssize_t`, `S_ISREG`, `<stdlib.h>`,
`__builtin_mul_overflow`, an MSVC-compatible `util/vector.h`, and a forced
include prologue). Import libraries are generated from the pinned release DLLs
with local `dumpbin`/`lib`, so no downloaded toolchain is required.

## Known limitations

These are real gaps, not future work items to assume away.

- **Windows verification.** The MSVC build was exercised with `--version`
  and with the GUI attached to an Android device (1280×592 H.264 at about
  30 fps). The helper stopped cleanly on stdin EOF. Reconnect, rotation, and
  resizing have not been verified through the real helper.
- **macOS is scaffolding.** The macOS build path, the static-link decision and
  `relink/` are written but have never been built or run, because no macOS
  host was available. `relink/README.txt` says the same. Do not treat the
  macOS path as verified.
- **No license compliance review has been done.** The notices record versions,
  sources, checksums and the upstream FFmpeg configure line, and the Windows
  build links FFmpeg dynamically. That is not a compliance certification. The
  macOS static-link relink kit is the mechanism, not a legal conclusion.
- **The owned `util/vector.h` replacement covers only what the adapter needs.**
  It implements `SC_VECTOR`, `SC_VECTOR_INITIALIZER`, `sc_vector_init`,
  `sc_vector_destroy` and `sc_vector_push`, which is the entire surface the
  linked subset uses. Adding a call to any other upstream vector helper would
  need that helper added here.
- **The owned YUV conversion handles only the formats scrcpy produces**
  (YUV420P, YUVJ420P, NV12), with BT.601 coefficients. Anything else is
  refused rather than approximated.
- **The frame stream has no backpressure buffer.** Frames are written
  synchronously from the demuxer thread, so a slow reader stalls the decoder
  and the device encoder drops frames. There is no unbounded queue.
- **macOS/Windows behaviour differences in upstream `net.c` remain**, notably
  that Windows and macOS close the socket to interrupt rather than calling
  `shutdown()`. That is upstream's documented small race, inherited unchanged.
