"""Stage the owned scrcpy helper and verify it using only the bundled files."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess

SERVER_SHA256 = "8588238c9a5a00aa542906b6ec7e6d5541d9ffb9b5d0f6e1bc0e365e2303079e"
TOOL = "gfxrecon-scrcpy-frame-sink"
LIBRARIES_WINDOWS = {
    "avcodec-61.dll": "fbcb887bd8d722abf8680aab207b40e5f9dc6c4364b38aa2423e9d19c29b871c",
    "avutil-59.dll": "1944d3ee1912f5cb8dfa35d5ef0faec5dabc79d9d45d4f4cd210f2ccdad16332",
    "swresample-5.dll": "2bb412fe52ea8db1a23f363e28005c184b0ca587c1af2ceb788830737f8bc6d9",
}
LICENSE_FILES = {"scrcpy-LICENSE", "ffmpeg-LICENSE", "ffmpeg-NOTICE.txt", "ffmpeg-BUILD-CONFIGURATION.txt",
                 "dav1d-LICENSE", "THIRDPARTY-NOTICES.txt"}


def check_release_assets(directory, *, windows):
    assets = {"scrcpy-server": SERVER_SHA256, **(LIBRARIES_WINDOWS if windows else {})}
    for name, expected in assets.items():
        path = directory / name
        if not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest() != expected:
            raise ValueError(f"{name} does not match the pinned upstream scrcpy v3.3.4 release")


def stage_scrcpy(source, tools, notices, *, windows):
    source = Path(source)
    executable = TOOL + (".exe" if windows else "")
    files = {executable, "scrcpy-server"}
    if windows:
        files.update(LIBRARIES_WINDOWS)
    for name in files | {f"licenses/{name}" for name in LICENSE_FILES}:
        path = source / name
        if not path.is_file() or path.is_symlink():
            raise ValueError(f"Invalid scrcpy bundle: missing regular file {path}")
    check_release_assets(source, windows=windows)
    target = tools / "scrcpy"
    target.mkdir()
    for name in sorted(files):
        shutil.copy2(source / name, target / name)
    notices.mkdir()
    for name in sorted(LICENSE_FILES):
        shutil.copy2(source / "licenses" / name, notices / name)
    for name in ("PINNED-VERSIONS.txt", "SHA256SUMS.txt"):
        shutil.copy2(source / name, notices / name)
    if not windows:
        relink = source / "relink"
        if not all((relink / name).is_file() for name in ("README.txt", "relink.sh")) or not any(relink.glob("objects/*.o")):
            raise ValueError("The statically linked macOS scrcpy helper requires a complete relink kit")
        if any(path.is_symlink() for path in relink.rglob("*")):
            raise ValueError("Unexpected link in scrcpy relink kit")
        shutil.copytree(relink, notices / "relink")
    return target / executable


def verify_scrcpy(executable, cwd, environment):
    environment = {k: v for k, v in environment.items() if k.upper() not in
                   {"ADB", "SCRCPY_SERVER_PATH", "FFMPEG_DATADIR", "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "DYLD_FALLBACK_LIBRARY_PATH"}}
    check_release_assets(executable.parent, windows=executable.suffix == ".exe")
    result = subprocess.run([str(executable), "--version"], cwd=cwd, env=environment, capture_output=True,
                            text=True, encoding="utf-8", errors="replace", timeout=10)
    if result.returncode or result.stdout.splitlines()[:1] != ["gfxrecon-frame-sink/1"]:
        raise ValueError(f"Packaged scrcpy helper failed clean-PATH verification: {result.stdout}{result.stderr}")
    return (result.stdout + result.stderr).strip()
