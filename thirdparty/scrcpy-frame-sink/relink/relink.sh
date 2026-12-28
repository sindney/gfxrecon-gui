#!/bin/sh
# Relink the gfxrecon scrcpy frame-sink adapter for macOS.
#
# Standalone: every path is relative to this script's own directory, and no
# network access, repository checkout or build system is required. Only $CC
# (default: cc) is taken from the environment.
#
# This exists because FFmpeg is linked statically into the adapter. LGPL-2.1
# requires that the recipient be able to relink the combined work against a
# modified FFmpeg; this script plus the archived objects and static libraries
# is what makes that possible.
#
# SPDX-License-Identifier: Apache-2.0

set -eu

KIT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CC=${CC:-cc}

OBJ_DIR="$KIT_DIR/objects"
LIB_DIR="$KIT_DIR/lib"
OUT="${1:-$KIT_DIR/gfxrecon-scrcpy-frame-sink}"

if [ ! -d "$OBJ_DIR" ]; then
    echo "error: missing $OBJ_DIR" >&2
    exit 1
fi
if [ ! -d "$LIB_DIR" ]; then
    echo "error: missing $LIB_DIR" >&2
    exit 1
fi

set -- "$OBJ_DIR"/*.o

if [ ! -f "$1" ]; then
    echo "error: no object files found in $OBJ_DIR" >&2
    exit 1
fi

# libdav1d is linked as an archive inside libavcodec when FFmpeg was built
# with --enable-libdav1d; include it only when the kit ships it.
if [ -f "$LIB_DIR/libdav1d.a" ]; then
    DAV1D="$LIB_DIR/libdav1d.a"
else
    DAV1D=""
fi

# shellcheck disable=SC2086
"$CC" -o "$OUT" \
    "$@" \
    "$LIB_DIR/libavcodec.a" \
    "$LIB_DIR/libavutil.a" \
    "$LIB_DIR/libswresample.a" \
    $DAV1D \
    "$LIB_DIR/libavcodec.a" \
    "$LIB_DIR/libavutil.a" \
    -lpthread -lm

echo "relinked $OUT"
