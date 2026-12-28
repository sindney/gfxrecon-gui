Relinking the macOS adapter against a modified FFmpeg
=====================================================

Why this kit exists
-------------------
On macOS the adapter links FFmpeg statically. FFmpeg is licensed under
LGPL-2.1-or-later, and static linking means the combined binary cannot be
relinked by the recipient unless the intermediate pieces are available. This
kit contains those pieces so that you can replace FFmpeg and produce a working
adapter again.

Contents
--------
  objects/*.o   The adapter's own compiled object files.
  lib/*.a       The static FFmpeg libraries the adapter was linked against
                (libavcodec.a, libavutil.a, libswresample.a, and libdav1d.a
                if the build used it).
  relink.sh     The link step, using only paths relative to this directory.

How to relink unchanged
-----------------------
  sh relink.sh

That reproduces the shipped binary's link step. Override the output path with
`sh relink.sh /path/to/output`. Override the compiler with $CC.

How to relink against a modified FFmpeg
---------------------------------------
1. Build your own FFmpeg 7.1.1 with the same configuration recorded in
   ../ffmpeg-BUILD-CONFIGURATION.txt, using
   https://ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz
   (sha256 733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1).
2. Replace the files in lib/ with the .a files from your build.
3. Run `sh relink.sh`.

If you change the FFmpeg ABI in a way that alters the AVFrame or AVCodecContext
layout the adapter depends on, relinking will fail; that is expected, and the
adapter source is what would then need updating.

Status of this kit in this repository
-------------------------------------
This kit has NOT been produced or executed by this project. No macOS host was
available, so the macOS build path, this relink script and the static linking
itself are written but unverified. Before a macOS release, someone with a macOS
host must build the adapter, populate objects/ and lib/, and run relink.sh once
to confirm it produces a working binary. Treat the macOS path as scaffolding
until that has happened.
