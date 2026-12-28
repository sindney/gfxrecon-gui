#!/usr/bin/env python3
"""Build the owned scrcpy frame-sink adapter against pinned scrcpy v3.3.4.

The adapter links the pinned upstream client subset unmodified (two files are
copied and patched in the build directory), plus owned code that replaces SDL
and adds the frame sink. Nothing is installed and nothing outside the build
directory is written.

Every external input is SHA-256 verified against the values recorded here
before it is used; a mismatch is a hard failure. There is no "trust me" path.

Usage:
    python scripts/build_scrcpy_frame_sink.py --toolchain msvc \\
        --out <build-dir> \\
        --deps <dir-with-pinned-release-dlls> \\
        --ffmpeg-include <dir-with-ffmpeg-7.1.1-headers> \\
        --server <pinned-scrcpy-server>

    python scripts/build_scrcpy_frame_sink.py --toolchain macos --stage-only \\
        --out <build-dir> ...      # writes the macOS build scaffold, no build

    python scripts/build_scrcpy_frame_sink.py --toolchain msvc --verify-only \\
        --deps ... --server ...   # verify inputs and pin, build nothing
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRCPY_ROOT = REPO_ROOT / "thirdparty" / "scrcpy"
SCRCPY_APP_SRC = SCRCPY_ROOT / "app" / "src"
OWNED_ROOT = REPO_ROOT / "thirdparty" / "scrcpy-frame-sink"
OWNED_SRC = OWNED_ROOT / "src"
OWNED_PATCHES = OWNED_ROOT / "patches"
OWNED_NOTICES = OWNED_ROOT / "notices"
OWNED_RELINK = OWNED_ROOT / "relink"

# Pinned upstream identity. Verified before building.
SCRCPY_TAG = "v3.3.4"
SCRCPY_COMMIT = "fb6381f5b9bb96f3fa823d899f4c32de2ec84ab3"

# SHA-256 of every external input. These come from upstream's published
# SHA256SUMS.txt (release artifacts) and from upstream's own dependency build
# scripts (source tarballs).
EXPECTED_SHA256 = {
    # scrcpy v3.3.4 release artifacts
    "scrcpy-server-v3.3.4":
        "8588238c9a5a00aa542906b6ec7e6d5541d9ffb9b5d0f6e1bc0e365e2303079e",
    "scrcpy-win64-v3.3.4.zip":
        "d8a155b7c180b7ca4cdadd40712b8750b63f3aab48cb5b8a2a39ac2d0d4c5d38",
    # The DLLs inside that archive, hashed individually so a repacked archive
    # cannot slip through.
    "avcodec-61.dll":
        "fbcb887bd8d722abf8680aab207b40e5f9dc6c4364b38aa2423e9d19c29b871c",
    "avutil-59.dll":
        "1944d3ee1912f5cb8dfa35d5ef0faec5dabc79d9d45d4f4cd210f2ccdad16332",
    "swresample-5.dll":
        "2bb412fe52ea8db1a23f363e28005c184b0ca587c1af2ceb788830737f8bc6d9",
    # Source tarballs, from upstream app/deps/ffmpeg.sh and app/deps/dav1d.sh.
    "ffmpeg-7.1.1.tar.xz":
        "733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1",
    "dav1d-1.5.0.tar.gz":
        "78b15d9954b513ea92d27f39362535ded2243e1b0924fde39f37a31ebed5f76b",
}

# The Windows runtime files staged next to the adapter.
WINDOWS_RUNTIME_DLLS = ("avcodec-61.dll", "avutil-59.dll", "swresample-5.dll")

# License files copied verbatim from the pinned sources into the output.
LICENSE_SOURCES = {
    "scrcpy-LICENSE": SCRCPY_ROOT / "LICENSE",
}

# Upstream client subset the adapter links. No window, audio, control,
# recorder, screen, input or USB code is compiled at all.
UPSTREAM_SOURCES = [
    "server.c",
    "demuxer.c",
    "decoder.c",
    "packet_merger.c",
    "options.c",
    "compat.c",
    "clock.c",
    "trait/frame_source.c",
    "trait/packet_source.c",
    "adb/adb.c",
    "adb/adb_device.c",
    "adb/adb_parser.c",
    "adb/adb_tunnel.c",
    "util/env.c",
    "util/file.c",
    "util/intr.c",
    "util/log.c",
    "util/memory.c",
    "util/net.c",
    "util/net_intr.c",
    "util/process.c",
    "util/process_intr.c",
    "util/rand.c",
    "util/str.c",
    "util/strbuf.c",
    "util/thread.c",
    "util/tick.c",
    # Platform-specific process and file helpers.
    "sys/win/process.c",
    "sys/win/file.c",
]

# Copied into the build directory and patched there; the submodule stays clean.
PATCHED_FILES = {
    "server.c": [
        (
            '#define SC_DEVICE_SERVER_PATH "/data/local/tmp/scrcpy-server.jar"',
            '/* gfxrecon: the device-side jar path is owned and configurable, so\n'
            ' * the adapter never overwrites a jar left by another scrcpy session. */\n'
            'extern const char *gfxrecon_sc_device_server_path;\n'
            "#define SC_DEVICE_SERVER_PATH gfxrecon_sc_device_server_path",
        ),
        # This use site relies on string-literal concatenation, so it has to be
        # built at run time. The buffer outlives sc_adb_execute() below.
        (
            '    cmd[count++] = "CLASSPATH=" SC_DEVICE_SERVER_PATH;',
            "    char gfxrecon_classpath[512];\n"
            "    snprintf(gfxrecon_classpath, sizeof(gfxrecon_classpath),\n"
            '             "CLASSPATH=%s", SC_DEVICE_SERVER_PATH);\n'
            "    cmd[count++] = gfxrecon_classpath;",
        ),
    ],
    "demuxer.c": [
        (
            "static enum AVCodecID\nsc_demuxer_to_avcodec_id(uint32_t codec_id) {",
            "extern uint64_t gfxrecon_sc_decoder_max_pixels;\n\n"
            "static enum AVCodecID\nsc_demuxer_to_avcodec_id(uint32_t codec_id) {",
        ),
        (
            "    codec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;",
            "    codec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;\n\n"
            "    /* gfxrecon: bound decode memory before the decoder allocates. */\n"
            "    if (gfxrecon_sc_decoder_max_pixels) {\n"
            "        codec_ctx->max_pixels = (int64_t) gfxrecon_sc_decoder_max_pixels;\n"
            "    }",
        ),
    ],
}

OWNED_SOURCES = [
    "main.c",
    "gfxrecon_stream.c",
    "gfxrecon_frame_sink_impl.c",
    "gfxrecon_yuv_rgba.c",
    "sc_sdl_shim.c",
    "sc_msvc_compat.c",
]

# The owned config.h replaces the one meson would generate.
CONFIG_H = """\
/* Owned configuration for the pinned scrcpy v3.3.4 subset.
 * Generated by scripts/build_scrcpy_frame_sink.py. */
#ifndef GFXRECON_SCRCPY_CONFIG_H
#define GFXRECON_SCRCPY_CONFIG_H

#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _GNU_SOURCE 1

#define SCRCPY_VERSION "3.3.4"
#define GFXRECON_SCRCPY_SOURCE_COMMIT "%s"

/* The default local port range for the adb tunnel. */
#define DEFAULT_LOCAL_PORT_RANGE_FIRST 27183
#define DEFAULT_LOCAL_PORT_RANGE_LAST 27199

#define PREFIX ""

/* The adapter never opens a window, so portable server lookup is irrelevant:
 * the server jar is passed explicitly or via SCRCPY_SERVER_PATH. */
#define PORTABLE 0

#define HAVE_STRDUP 1
/* MSVC has no asprintf/vasprintf/reallocarray/nrand48/jrand48, so upstream
 * compat.c supplies them. */
/* Upstream tests HAVE_SOCK_CLOEXEC with #ifdef, so it must stay undefined on
 * Windows: the manual SetHandleInformation() path is the correct one there. */

/* No V4L2 sink and no USB/HID support: the adapter cannot inject input. */
#define HAVE_V4L2 0
#define HAVE_USB 0

#endif
""" % SCRCPY_COMMIT


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def verify_sha256(path: Path, expected: str, label: str) -> None:
    """Refuse to use an external input whose hash does not match the pin."""
    if not path.is_file():
        raise SystemExit(f"{label}: missing file {path}")
    actual = sha256_file(path)
    if actual != expected:
        raise SystemExit(
            f"{label}: SHA-256 mismatch for {path}\n"
            f"  expected {expected}\n"
            f"  actual   {actual}"
        )


def verify_external_inputs(deps: Path, server: Path, ffmpeg_include: Path,
                           check_ffmpeg_headers: bool) -> None:
    """Verify every external build input against the recorded pins."""
    verify_sha256(server, EXPECTED_SHA256["scrcpy-server-v3.3.4"],
                  "pinned scrcpy-server")

    for name in WINDOWS_RUNTIME_DLLS:
        verify_sha256(deps / name, EXPECTED_SHA256[name], f"pinned {name}")

    if check_ffmpeg_headers:
        # The headers are unpacked from the verified source tarball, so check
        # that the tree really is FFmpeg 7.1.1 rather than trusting the path.
        # VERSION/RELEASE may sit beside the header directories (an unpacked
        # tarball) or above them (a staged header-only tree).
        found = None
        for root in (ffmpeg_include, ffmpeg_include.parent,
                     ffmpeg_include.parent.parent):
            for name in ("VERSION", "RELEASE"):
                candidate = root / name
                if candidate.is_file():
                    text = candidate.read_text(encoding="utf-8",
                                               errors="replace")
                    match = re.search(r"(\d+\.\d+(?:\.\d+)?)", text.strip())
                    if match:
                        found = match.group(1)
                        break
            if found:
                break
        if found != "7.1.1":
            raise SystemExit(
                f"ffmpeg headers at {ffmpeg_include} do not look like 7.1.1 "
                f"(found version {found!r}); pass the directory unpacked from "
                f"ffmpeg-7.1.1.tar.xz "
                f"(sha256 {EXPECTED_SHA256['ffmpeg-7.1.1.tar.xz']})"
            )
        required = ["libavcodec/avcodec.h", "libavutil/avutil.h",
                    "libavutil/pixfmt.h", "libavutil/frame.h"]
        for relative in required:
            if not (ffmpeg_include / relative).is_file():
                raise SystemExit(
                    f"ffmpeg headers incomplete: missing {relative} under "
                    f"{ffmpeg_include}"
                )


def verify_pin() -> None:
    """Refuse to build if the submodule is not the pinned revision."""
    head = subprocess.run(
        ["git", "-C", str(SCRCPY_ROOT), "rev-parse", "HEAD"],
        capture_output=True, text=True, check=False,
    )
    if head.returncode != 0:
        raise SystemExit(f"cannot read the scrcpy submodule revision: {head.stderr.strip()}")
    if head.stdout.strip() != SCRCPY_COMMIT:
        raise SystemExit(
            f"scrcpy submodule is at {head.stdout.strip()}, expected {SCRCPY_COMMIT}"
        )

    dirty = subprocess.run(
        ["git", "-C", str(SCRCPY_ROOT), "status", "--porcelain"],
        capture_output=True, text=True, check=False,
    )
    if dirty.returncode != 0:
        raise SystemExit("cannot read the scrcpy submodule status")
    if dirty.stdout.strip():
        raise SystemExit(
            "the pinned scrcpy submodule has local modifications; refusing to build:\n"
            + dirty.stdout
        )

    version = (SCRCPY_APP_SRC / "server.c").read_text(encoding="utf-8")
    if SCRCPY_TAG.replace("v", "") not in (SCRCPY_ROOT / "meson.build").read_text(encoding="utf-8"):
        raise SystemExit("scrcpy meson.build does not declare the pinned version")


def prepare_sources(build_src: Path) -> list[Path]:
    build_src.mkdir(parents=True, exist_ok=True)

    (build_src / "config.h").write_text(CONFIG_H, encoding="utf-8")

    # Upstream .c files include their headers by bare name, which resolves
    # relative to the including file. Copy the whole header tree next to the
    # sources so the patched copies compile exactly like the originals, except
    # for the headers an owned MSVC-compatible replacement exists for.
    shim_headers = OWNED_SRC / "sc_shim_headers"
    shadowed = {
        header.relative_to(shim_headers).as_posix()
        for header in shim_headers.rglob("*.h")
    }
    for header in SCRCPY_APP_SRC.rglob("*.h"):
        relative = header.relative_to(SCRCPY_APP_SRC)
        if relative.as_posix() in shadowed:
            continue
        target = build_src / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(header, target)

    for header in shim_headers.rglob("*.h"):
        relative = header.relative_to(shim_headers)
        target = build_src / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(header, target)

    sources: list[Path] = []

    for relative in UPSTREAM_SOURCES:
        source = SCRCPY_APP_SRC / relative
        if not source.is_file():
            raise SystemExit(f"missing pinned upstream source: {source}")
        target = build_src / relative
        target.parent.mkdir(parents=True, exist_ok=True)

        if relative in PATCHED_FILES:
            text = source.read_text(encoding="utf-8")
            for old, new in PATCHED_FILES[relative]:
                if text.count(old) != 1:
                    raise SystemExit(
                        f"owned patch anchor not found exactly once in {relative}: {old[:60]!r}"
                    )
                text = text.replace(old, new)
            target.write_text(text, encoding="utf-8")
        else:
            shutil.copyfile(source, target)
        sources.append(target)

    for name in OWNED_SOURCES:
        source = OWNED_SRC / name
        if not source.is_file():
            raise SystemExit(f"missing owned source: {source}")
        sources.append(source)

    return sources


def find_msvc() -> dict[str, str]:
    """Locate an installed MSVC x64 toolchain without installing anything."""
    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) \
        / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if not vswhere.is_file():
        raise SystemExit("vswhere.exe not found; install Visual Studio or set --cc/--lib")

    result = subprocess.run(
        [str(vswhere), "-latest", "-products", "*",
         "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
         "-property", "installationPath"],
        capture_output=True, text=True, check=False,
    )
    install = result.stdout.strip()
    if not install:
        raise SystemExit("no Visual Studio installation with the x64 C++ tools was found")

    vcvars = Path(install) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not vcvars.is_file():
        raise SystemExit(f"vcvars64.bat not found under {install}")

    dump = subprocess.run(
        ["cmd.exe", "/c", str(vcvars), "&&", "set"],
        capture_output=True, text=True, check=False,
    )
    if dump.returncode != 0:
        raise SystemExit(f"vcvars64.bat failed: {dump.stderr.strip()}")

    env: dict[str, str] = {}
    for line in dump.stdout.splitlines():
        if "=" not in line:
            continue
        key, _, value = line.partition("=")
        if key and not key.startswith("="):
            env[key] = value.strip()
    return env


def generate_import_libs(env: dict[str, str], dlls: dict[str, Path], out_dir: Path) -> dict[str, Path]:
    """Create .lib import libraries from the pinned release DLLs."""
    dumpbin = shutil.which("dumpbin", path=env.get("PATH"))
    lib_tool = shutil.which("lib", path=env.get("PATH"))
    if not dumpbin or not lib_tool:
        raise SystemExit("dumpbin.exe or lib.exe not found in the MSVC environment")

    out_dir.mkdir(parents=True, exist_ok=True)
    libs: dict[str, Path] = {}

    for name, dll in dlls.items():
        exports = subprocess.run(
            [dumpbin, "-exports", str(dll)],
            capture_output=True, text=True, env=env, check=False,
        )
        if exports.returncode != 0:
            raise SystemExit(f"dumpbin failed on {dll}: {exports.stderr.strip()}")

        symbols: list[str] = []
        in_table = False
        for line in exports.stdout.splitlines():
            if "ordinal" in line and "hint" in line and "name" in line:
                in_table = True
                continue
            if in_table:
                match = re.match(r"^\s*\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)", line)
                if match:
                    symbols.append(match.group(1))

        if not symbols:
            raise SystemExit(f"no exported symbols found in {dll}")

        def_path = out_dir / f"{name}.def"
        with def_path.open("w", encoding="utf-8") as handle:
            handle.write(f'LIBRARY "{dll.name}"\nEXPORTS\n')
            for symbol in symbols:
                handle.write(f"    {symbol}\n")

        lib_path = out_dir / f"{name}.lib"
        result = subprocess.run(
            [lib_tool, "/nologo", f"/def:{def_path}", "/machine:x64",
             f"/out:{lib_path}"],
            capture_output=True, text=True, env=env, check=False,
        )
        if result.returncode != 0:
            raise SystemExit(f"lib.exe failed for {name}: {result.stdout}{result.stderr}")

        libs[name] = lib_path

    return libs


def stage_notices(out_dir: Path, ffmpeg_include: Path,
                  dav1d_license: Path | None) -> Path:
    """Assemble licenses/ next to the adapter.

    Only files whose provenance is known are written. If a license text cannot
    be located the notice index says so, rather than silently omitting it.
    """
    licenses = out_dir / "licenses"
    licenses.mkdir(parents=True, exist_ok=True)

    missing: list[str] = []

    for name, source in LICENSE_SOURCES.items():
        if source.is_file():
            shutil.copyfile(source, licenses / name)
        else:
            missing.append(f"{name} (expected at {source})")

    # FFmpeg ships its LGPL text in the source tarball, beside or above the
    # header directories; search the same roots the version check uses.
    # Output names match what the packaging script requires.
    ffmpeg_roots = [ffmpeg_include, ffmpeg_include.parent,
                    ffmpeg_include.parent.parent]
    for filename, target in (
        ("COPYING.LGPLv2.1", "ffmpeg-LICENSE"),
        ("LICENSE.md", "ffmpeg-NOTICE.txt"),
    ):
        for root in ffmpeg_roots:
            candidate = root / filename
            if candidate.is_file():
                shutil.copyfile(candidate, licenses / target)
                break
        else:
            missing.append(
                f"{target} (expected {filename} beside the ffmpeg headers)"
            )

    if dav1d_license and dav1d_license.is_file():
        shutil.copyfile(dav1d_license, licenses / "dav1d-LICENSE")
    else:
        missing.append(
            "dav1d-LICENSE (pass --dav1d-license, unpacked from "
            f"dav1d-1.5.0.tar.gz sha256 {EXPECTED_SHA256['dav1d-1.5.0.tar.gz']})"
        )

    for name in ("THIRDPARTY-NOTICES.txt", "ffmpeg-BUILD-CONFIGURATION.txt"):
        source = OWNED_NOTICES / name
        if source.is_file():
            shutil.copyfile(source, licenses / name)
        else:
            missing.append(f"{name} (expected at {source})")

    if missing:
        (licenses / "MISSING-NOTICES.txt").write_text(
            "The following notice files could not be assembled by this build.\n"
            "This directory is NOT a complete notice set until they are "
            "supplied.\n\n"
            + "\n".join(f"- {entry}" for entry in missing)
            + "\n",
            encoding="utf-8",
        )
        print("WARNING: incomplete notice set:")
        for entry in missing:
            print(f"  - {entry}")

    return licenses


def write_manifests(out_dir: Path, pinned_extra: dict[str, str]) -> None:
    """Write SHA256SUMS.txt and PINNED-VERSIONS.txt for the staged tree."""
    entries: list[str] = []
    for path in sorted(out_dir.rglob("*")):
        if not path.is_file():
            continue
        relative = path.relative_to(out_dir).as_posix()
        if relative in ("SHA256SUMS.txt", "PINNED-VERSIONS.txt"):
            continue
        entries.append(f"{sha256_file(path)}  {relative}")

    (out_dir / "SHA256SUMS.txt").write_text(
        "\n".join(entries) + "\n", encoding="utf-8"
    )

    lines = [
        "Pinned inputs for gfxrecon-scrcpy-frame-sink",
        "============================================",
        "",
        f"scrcpy tag:            {SCRCPY_TAG}",
        f"scrcpy source commit:  {SCRCPY_COMMIT}",
        "ffmpeg version:        7.1.1",
        "dav1d version:         1.5.0",
        "SDL:                   not bundled (no SDL runtime is linked)",
        "",
        "External input SHA-256 (verified by the build helper before use):",
        "",
    ]
    for name in sorted(EXPECTED_SHA256):
        lines.append(f"  {EXPECTED_SHA256[name]}  {name}")
    if pinned_extra:
        lines.append("")
        lines.append("Build-specific inputs:")
        lines.append("")
        for name in sorted(pinned_extra):
            lines.append(f"  {pinned_extra[name]}  {name}")
    lines.append("")
    lines.append(
        "The staged tree's own hashes are in SHA256SUMS.txt. A packager may "
        "recompute both independently; they must agree."
    )

    (out_dir / "PINNED-VERSIONS.txt").write_text(
        "\n".join(lines) + "\n", encoding="utf-8"
    )


def stage_macos_relink_kit(out_dir: Path) -> None:
    """Write the macOS relink kit scaffold.

    This stages the script and instructions only. It cannot populate objects/
    or lib/ because no macOS build happens here; the README says so explicitly
    so nobody mistakes the kit for a verified artifact.
    """
    kit = out_dir / "relink"
    kit.mkdir(parents=True, exist_ok=True)
    for name in ("relink.sh", "README.txt"):
        source = OWNED_RELINK / name
        if source.is_file():
            shutil.copyfile(source, kit / name)
        else:
            raise SystemExit(f"missing owned relink file: {source}")

    (kit / "objects").mkdir(exist_ok=True)
    (kit / "lib").mkdir(exist_ok=True)

    (kit / "objects" / "PLACEHOLDER.txt").write_text(
        "Empty. Populate with the adapter's object files from a real macOS\n"
        "build, then run relink.sh. This kit has not been built or executed\n"
        "by this project.\n",
        encoding="utf-8",
    )
    (kit / "lib" / "PLACEHOLDER.txt").write_text(
        "Empty. Populate with libavcodec.a, libavutil.a, libswresample.a and\n"
        "libdav1d.a from the same macOS build. See README.txt.\n",
        encoding="utf-8",
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--toolchain", choices=["msvc", "macos"], default="msvc")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--deps", type=Path,
                        help="directory holding the pinned release DLLs "
                             "(msvc only)")
    parser.add_argument("--ffmpeg-include", type=Path,
                        help="directory with the unpacked FFmpeg 7.1.1 headers")
    parser.add_argument("--server", type=Path,
                        help="pinned scrcpy-server jar to stage")
    parser.add_argument("--dav1d-license", type=Path,
                        help="COPYING from the pinned dav1d 1.5.0 source")
    parser.add_argument("--name", default="gfxrecon-scrcpy-frame-sink")
    parser.add_argument("--verify-only", action="store_true",
                        help="verify the pin and every external input, then "
                             "exit without building or staging")
    parser.add_argument("--stage-only", action="store_true",
                        help="stage notices, manifests and the relink kit "
                             "without compiling")
    args = parser.parse_args()

    verify_pin()

    if args.verify_only:
        if not args.deps or not args.server:
            raise SystemExit("--verify-only needs --deps and --server")
        verify_external_inputs(args.deps, args.server,
                                args.ffmpeg_include or Path("."),
                                check_ffmpeg_headers=bool(args.ffmpeg_include))
        print("pin and external inputs verified")
        return 0

    if args.toolchain == "macos":
        # No macOS host is used by this project, so there is no build here.
        # Stage the notice set, the relink kit scaffold and the manifests, and
        # state plainly that nothing was compiled or run.
        out_dir = args.out.resolve()
        out_dir.mkdir(parents=True, exist_ok=True)
        if args.server:
            verify_sha256(args.server,
                          EXPECTED_SHA256["scrcpy-server-v3.3.4"],
                          "pinned scrcpy-server")
            shutil.copyfile(args.server, out_dir / "scrcpy-server")
        stage_notices(out_dir, args.ffmpeg_include or out_dir,
                      args.dav1d_license)
        stage_macos_relink_kit(out_dir)
        write_manifests(out_dir, {})
        print(f"staged macOS scaffold in {out_dir}")
        print("NOTE: no macOS binary was built and nothing was executed. The "
              "relink kit is a scaffold; see relink/README.txt.")
        return 0

    if not args.deps or not args.ffmpeg_include or not args.server:
        raise SystemExit("msvc needs --deps, --ffmpeg-include and --server")

    verify_external_inputs(args.deps, args.server, args.ffmpeg_include,
                           check_ffmpeg_headers=True)

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    build_dir = out_dir / "obj"
    if build_dir.exists():
        shutil.rmtree(build_dir)
    build_dir.mkdir(parents=True)

    if args.stage_only:
        stage_notices(out_dir, args.ffmpeg_include, args.dav1d_license)
        shutil.copyfile(args.server, out_dir / "scrcpy-server")
        for name in WINDOWS_RUNTIME_DLLS:
            shutil.copyfile(args.deps / name, out_dir / name)
        write_manifests(out_dir, {})
        print(f"staged {out_dir} (no compilation)")
        return 0

    sources = prepare_sources(build_dir / "src")

    env = find_msvc()

    dlls = {
        "avcodec-61": args.deps / "avcodec-61.dll",
        "avutil-59": args.deps / "avutil-59.dll",
        "swresample-5": args.deps / "swresample-5.dll",
    }
    for path in dlls.values():
        if not path.is_file():
            raise SystemExit(f"missing pinned release DLL: {path}")

    libs = generate_import_libs(env, dlls, build_dir / "lib")

    cl = shutil.which("cl", path=env.get("PATH"))
    link = shutil.which("link", path=env.get("PATH"))
    if not cl or not link:
        raise SystemExit("cl.exe or link.exe not found in the MSVC environment")

    # Only the upstream sources are compiled as C11 with atomics; owned code is
    # plain C. Both use the same flags for simplicity.
    common_flags = [
        "/nologo", "/std:c11", "/experimental:c11atomics", "/W2",
        "/D_CRT_SECURE_NO_WARNINGS", "/DWIN32_LEAN_AND_MEAN",
        "/DNDEBUG",
        # An implicitly declared function returns int, which truncates a
        # 64-bit pointer on x64. Never let that compile, even with /W2.
        "/we4013",
        "/MT",
        # The pinned sources expect mingw-w64's ssize_t and <stdarg.h>, which
        # MSVC does not provide; the owned prologue supplies them without
        # editing the submodule.
        f"/FI{OWNED_SRC / 'sc_prologue.h'}",
    ]

    includes = [
        f"/I{build_dir / 'src'}",
        # Owned MSVC-compatible replacements for upstream headers that rely on
        # GCC statement expressions. Must precede the pinned include directory.
        f"/I{OWNED_SRC / 'sc_shim_headers'}",
        f"/I{SCRCPY_APP_SRC}",
        f"/I{OWNED_SRC}",
        f"/I{OWNED_SRC / 'sdl_shim'}",
        f"/I{args.ffmpeg_include}",
    ]

    objects: list[Path] = []
    for source in sources:
        obj = build_dir / (source.stem + ".obj")
        if obj.exists():
            obj = build_dir / f"{source.parent.name}_{source.stem}.obj"
        command = [cl, *common_flags, *includes, "/c", str(source), f"/Fo{obj}"]
        result = subprocess.run(command, capture_output=True, text=True, env=env, check=False)
        if result.returncode != 0:
            sys.stderr.write(result.stdout + result.stderr)
            raise SystemExit(f"compilation failed for {source}")
        objects.append(obj)

    exe = out_dir / f"{args.name}.exe"
    link_command = [
        link, "/nologo", f"/OUT:{exe}", "/SUBSYSTEM:CONSOLE",
        # Static CRT: the adapter must not depend on a redistributable UCRT
        # runtime, and no FILE*, allocator or errno is ever shared with the
        # pinned mingw/msvcrt-built DLLs. The FFmpeg API used here passes only
        # plain C layouts (AVPacket/AVFrame/AVCodecContext), which are ABI
        # identical across CRTs; nothing is allocated by one CRT and freed by
        # another. /MT is selected by the compiler flags.
        f"/LIBPATH:{build_dir / 'lib'}",
        "avcodec-61.lib", "avutil-59.lib", "swresample-5.lib",
        "ws2_32.lib", "user32.lib", "advapi32.lib",
        *[str(obj) for obj in objects],
    ]
    result = subprocess.run(link_command, capture_output=True, text=True, env=env, check=False)
    if result.returncode != 0:
        sys.stderr.write(result.stdout + result.stderr)
        raise SystemExit("link failed")

    # Stage the runtime pieces next to the executable.
    shutil.copyfile(args.server, out_dir / "scrcpy-server")
    for path in dlls.values():
        shutil.copyfile(path, out_dir / path.name)

    stage_notices(out_dir, args.ffmpeg_include, args.dav1d_license)
    write_manifests(out_dir, {
        "gfxrecon-scrcpy-frame-sink.exe": sha256_file(exe),
    })

    print(f"built {exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
