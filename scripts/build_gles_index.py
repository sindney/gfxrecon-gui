"""Build the finite native host GLES window indexer from pinned local sources."""
import argparse
import json
import shutil
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_gles_agent import ROOT, APITRACE_COMMIT, APITRACE_SOURCE, prepare_source, run, sha256


def build(source: Path, work: Path, output: Path):
    source, work, output = source.resolve(), work.resolve(), output.resolve()
    staged = prepare_source(source, work, capture=False)
    shutil.copy2(ROOT / "thirdparty/apitrace-android/tools/gfx_gles_window_index.cpp", staged / "gfx_gles_window_index.cpp")
    directory = work / "build"
    args = ["cmake", "-S", str(staged), "-B", str(directory),
            "-DGFXRECON_APITRACE_MODE=index", "-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF",
            "-DGFXRECON_JSON_INCLUDE_DIR=" + str(ROOT / "thirdparty/json/include"), "-DENABLE_GUI=OFF", "-DENABLE_CLI=OFF",
            "-DENABLE_EGL=OFF", "-DENABLE_X11=OFF", "-DENABLE_TESTS=OFF", "-DBUILD_TESTING=OFF",
            "-DENABLE_STATIC_EXE=OFF", "-DPython3_EXECUTABLE=" + sys.executable, "-DCMAKE_BUILD_TYPE=Release"]
    if sys.platform == "win32":
        args += ["-G", "Visual Studio 17 2022", "-A", "x64"]
    run(args)
    run(["cmake", "--build", str(directory), "--config", "Release", "--target", "gfx-gles-window-index", "--parallel", "8"])
    binary = directory / ("Release/gfx-gles-window-index.exe" if sys.platform == "win32" else "gfx-gles-window-index")
    output.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(binary, output)
    metadata = {"schema": 1, "backend": "apitrace", "api": "gles", "platform": "native-host-window-index",
                "source_commit": APITRACE_COMMIT, "window_index_protocol": 1, "binary_sha256": sha256(output)}
    Path(str(output) + ".capabilities.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    return metadata


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=APITRACE_SOURCE)
    parser.add_argument("--work", type=Path, default=ROOT / "build-tools/gles-window-index")
    parser.add_argument("--output", type=Path, default=ROOT / ("build-tools/gfx-gles-window-index.exe" if sys.platform == "win32" else "build-tools/gfx-gles-window-index"))
    options = parser.parse_args()
    print(json.dumps(build(options.source.resolve(), options.work.resolve(), options.output.resolve()), indent=2))
