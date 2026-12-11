"""Stage the desktop draw inspector and build its WGL retracer on Windows."""
from __future__ import annotations

import argparse
import shutil
import sys
from pathlib import Path

from build_gles_agent import APITRACE_SOURCE, ROOT, prepare_source, run
from desktop_gl_capture import enable_capture, write_capability


def enable_inspection(source: Path) -> None:
    patch = (ROOT / "cmake/apitrace-desktop-inspection.patch").read_bytes().replace(b"\r\n", b"\n")
    run(["git", "apply", "-"], cwd=source, input=patch)
    for name in ("gfx_gl_inspect.cpp", "gfx_gl_inspect.hpp"):
        shutil.copy2(ROOT / "thirdparty/apitrace-desktop" / name, source / "retrace")
    for name in ("gfx_gles_state.cpp", "gfx_gles_state.hpp", "gfx_gles_buffers.cpp",
                 "gfx_gles_clone.cpp", "gfx_gles_clone.hpp", "gfx_gles_diagnostics.cpp"):
        shutil.copy2(ROOT / "thirdparty/apitrace-android/tools" / name, source / "retrace")


def build_windows(work: Path) -> Path:
    work = work.resolve()
    source = prepare_source(APITRACE_SOURCE, work, capture=False)
    enable_inspection(source)
    enable_capture(source)
    directory = work / "build"
    run([
        "cmake", "-S", source, "-B", directory, "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
        "-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF",
        "-DENABLE_GUI=OFF", "-DENABLE_EGL=OFF", "-DBUILD_TESTING=OFF",
        "-DGFXRECON_DESKTOP_GL_INSPECTION=ON",
        "-DGFXRECON_JSON_INCLUDE_DIR=" + str(ROOT / "thirdparty/json/include"),
        "-DPython3_EXECUTABLE=" + sys.executable,
    ])
    run(["cmake", "--build", directory, "--target", "glretrace", "wgltrace"])
    wrapper = directory / "wrappers/opengl32.dll"
    if not wrapper.is_file():
        wrapper.parent.mkdir(exist_ok=True)
        shutil.copy2(directory / "opengl32.dll", wrapper)
    write_capability(wrapper)
    return directory / "glretrace.exe"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, default=ROOT / "build-tools/apitrace-windows")
    options = parser.parse_args()
    if sys.platform != "win32":
        parser.error("Run this builder from a Windows Visual Studio developer shell for the target architecture.")
    print(build_windows(options.work))
