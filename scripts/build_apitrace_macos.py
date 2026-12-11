"""Build the Inspector's native macOS apitrace CLI, CGL wrapper and retracer."""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

from build_apitrace_desktop import enable_inspection
from build_gles_agent import APITRACE_SOURCE, ROOT, prepare_source, run
from desktop_gl_capture import enable_capture, write_capability


def build(work: Path, arch: str | None) -> Path:
    work = work.resolve()
    source = prepare_source(APITRACE_SOURCE, work, capture=False)
    run(["git", "apply", ROOT / "cmake/apitrace-macos.patch"], cwd=source)
    enable_inspection(source)
    enable_capture(source)
    directory = work / "build"
    configure = [
        "cmake", "-S", source, "-B", directory, "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_OSX_DEPLOYMENT_TARGET=13.0",
        "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", "-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF",
        "-DENABLE_GUI=OFF", "-DBUILD_TESTING=OFF", "-DGFXRECON_DESKTOP_GL_INSPECTION=ON",
        "-DGFXRECON_JSON_INCLUDE_DIR=" + str(ROOT / "thirdparty/json/include"),
        "-DPython3_EXECUTABLE=" + sys.executable,
    ]
    if arch:
        configure.append("-DCMAKE_OSX_ARCHITECTURES=" + arch)
    run(configure)
    run(["cmake", "--build", directory, "--target", "apitrace", "cgltrace", "glretrace"])
    write_capability(directory / "wrappers/gfxrecon-cgltrace.dylib")
    return directory / "apitrace"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path, default=ROOT / "build-tools/apitrace-macos")
    parser.add_argument("--arch", choices=["arm64", "x86_64"], help="Target architecture (default: native)")
    options = parser.parse_args()
    if sys.platform != "darwin":
        parser.error("This builder requires macOS and the Xcode SDK.")
    print(build(options.work, options.arch))
