/*
 * Owned frame stream writer.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gfxrecon_stream.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
# include <fcntl.h>
# include <io.h>
# include <windows.h>
#else
# include <fcntl.h>
# include <sys/stat.h>
# include <unistd.h>
#endif

#include "util/binary.h"

void
gfxrecon_stream_emit_event(const char *event, const char *fmt, ...) {
    char detail[1024];
    detail[0] = '\0';

    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof(detail), fmt, ap);
        va_end(ap);
    }

    if (detail[0]) {
        fprintf(stderr, "gfxrecon-frame-sink: event=%s %s\n", event, detail);
    } else {
        fprintf(stderr, "gfxrecon-frame-sink: event=%s\n", event);
    }
    fflush(stderr);
}

void
gfxrecon_stream_emit_error(struct gfxrecon_stream *stream, const char *code,
                           const char *message) {
    (void) stream;
    gfxrecon_stream_emit_event("error", "code=%s msg=\"%s\"",
                               code ? code : "unknown",
                               message ? message : "");
}

bool
gfxrecon_stream_install(struct gfxrecon_stream *stream) {
    stream->frame_fd = -1;
    stream->installed = false;
    stream->write_failed = false;

#if defined(_WIN32)
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);

    if (out == NULL || out == INVALID_HANDLE_VALUE) {
        gfxrecon_stream_emit_event("error",
                                   "code=no_stdout msg=\"stdout is not a "
                                   "valid handle\"");
        return false;
    }
    if (err == NULL || err == INVALID_HANDLE_VALUE) {
        gfxrecon_stream_emit_event("error",
                                   "code=no_stderr msg=\"stderr is not a "
                                   "valid handle\"");
        return false;
    }

    /* Refuse to write frames into the same object as the logs. Comparing by
     * file identity rather than CompareObjectHandles(), which would require a
     * Windows 8+ import and pull the OS floor up for no benefit. */
    BY_HANDLE_FILE_INFORMATION out_info;
    BY_HANDLE_FILE_INFORMATION err_info;
    if (GetFileInformationByHandle(out, &out_info)
            && GetFileInformationByHandle(err, &err_info)
            && out_info.dwVolumeSerialNumber == err_info.dwVolumeSerialNumber
            && out_info.nFileIndexHigh == err_info.nFileIndexHigh
            && out_info.nFileIndexLow == err_info.nFileIndexLow) {
        gfxrecon_stream_emit_event(
            "error",
            "code=stdout_is_stderr msg=\"stdout and stderr refer to the same "
            "object; do not launch with stderr redirected onto stdout\"");
        return false;
    }

    HANDLE frame_handle = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), out, GetCurrentProcess(),
                         &frame_handle, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        gfxrecon_stream_emit_event(
            "error", "code=dup_failed msg=\"DuplicateHandle failed (%lu)\"",
            (unsigned long) GetLastError());
        return false;
    }
    /* Belt and braces: the duplicate must never leak into a child. */
    if (!SetHandleInformation(frame_handle, HANDLE_FLAG_INHERIT, 0)) {
        gfxrecon_stream_emit_event(
            "error",
            "code=inherit_failed msg=\"SetHandleInformation failed (%lu)\"",
            (unsigned long) GetLastError());
        CloseHandle(frame_handle);
        return false;
    }

    int frame_fd = _open_osfhandle((intptr_t) frame_handle,
                                   _O_WRONLY | _O_BINARY);
    if (frame_fd < 0) {
        gfxrecon_stream_emit_event(
            "error", "code=osfhandle_failed msg=\"_open_osfhandle failed\"");
        CloseHandle(frame_handle);
        return false;
    }

    /* Send the process stdout to stderr for everything except frames. */
    if (!SetStdHandle(STD_OUTPUT_HANDLE, err)) {
        gfxrecon_stream_emit_event(
            "error", "code=setstd_failed msg=\"SetStdHandle failed (%lu)\"",
            (unsigned long) GetLastError());
        return false;
    }
    if (_dup2(2, 1) < 0) {
        gfxrecon_stream_emit_event(
            "error", "code=dup2_failed msg=\"could not repoint fd 1\"");
        return false;
    }

    stream->frame_fd = frame_fd;
#else
    if (!isatty(1) && !isatty(2)) {
        struct stat out_stat;
        struct stat err_stat;
        if (fstat(1, &out_stat) == 0 && fstat(2, &err_stat) == 0
                && out_stat.st_dev == err_stat.st_dev
                && out_stat.st_ino == err_stat.st_ino) {
            gfxrecon_stream_emit_event(
                "error",
                "code=stdout_is_stderr msg=\"stdout and stderr are the same "
                "file; do not launch with stderr redirected onto stdout\"");
            return false;
        }
    }

    int frame_fd = dup(1);
    if (frame_fd < 0) {
        gfxrecon_stream_emit_event("error",
                                   "code=dup_failed msg=\"dup(1) failed\"");
        return false;
    }
    if (fcntl(frame_fd, F_SETFD, FD_CLOEXEC) == -1) {
        gfxrecon_stream_emit_event(
            "error", "code=cloexec_failed msg=\"could not set FD_CLOEXEC\"");
        close(frame_fd);
        return false;
    }
    if (dup2(2, 1) < 0) {
        gfxrecon_stream_emit_event(
            "error", "code=dup2_failed msg=\"could not repoint fd 1\"");
        close(frame_fd);
        return false;
    }

    stream->frame_fd = frame_fd;
#endif

    stream->installed = true;
    return true;
}

static bool
write_all(int fd, const uint8_t *data, size_t len) {
    while (len) {
#if defined(_WIN32)
        int chunk = len > 0x40000000u ? 0x40000000u : (int) len;
        int written = _write(fd, data, (unsigned int) chunk);
#else
        ssize_t written = write(fd, data, len);
#endif
        if (written <= 0) {
            return false;
        }
        data += written;
        len -= (size_t) written;
    }
    return true;
}

bool
gfxrecon_stream_write_frame(struct gfxrecon_stream *stream, uint32_t width,
                            uint32_t height, const uint8_t *rgba) {
    if (!stream->installed || stream->frame_fd < 0 || stream->write_failed) {
        return false;
    }

    uint8_t header[GFXRECON_FRAME_HEADER_SIZE];
    memcpy(header, GFXRECON_FRAME_MAGIC, 4);
    sc_write32le(&header[4], width);
    sc_write32le(&header[8], height);

    size_t payload = (size_t) width * (size_t) height * 4u;

    if (!write_all(stream->frame_fd, header, sizeof(header))
            || !write_all(stream->frame_fd, rgba, payload)) {
        /* The reader went away; stop the stream quietly. */
        stream->write_failed = true;
        return false;
    }

    return true;
}

void
gfxrecon_stream_close(struct gfxrecon_stream *stream) {
    if (stream->frame_fd >= 0) {
#if defined(_WIN32)
        _close(stream->frame_fd);
#else
        close(stream->frame_fd);
#endif
        stream->frame_fd = -1;
    }
    stream->installed = false;
}
