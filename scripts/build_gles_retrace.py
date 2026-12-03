"""Build our finite Android EGL pbuffer replay runner from the pinned apitrace reader/callbacks.
No RenderDoc or Python runtime is deployed. Source and submodules must already be local.
"""
import argparse
import json
import shutil
import sys
from pathlib import Path

# -I is supported; explicitly import this project's known build helper, not the source checkout.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_gles_agent import ROOT, prepare_source, run, sha256, APITRACE_COMMIT, APITRACE_SOURCE


def build(ndk: Path, source: Path, work: Path, output: Path, lto=True):
    staged = prepare_source(source, work, capture=False)
    for name in ("glws_egl_android.cpp", "glproc_egl_android.cpp", "gfx_gles_replay.cpp", "gfx_gles_replay.hpp", "gfx_gles_inspect.cpp", "gfx_gles_state.cpp", "gfx_gles_state.hpp", "gfx_gles_programs.cpp", "gfx_gles_buffers.cpp", "gfx_gles_clone.cpp", "gfx_gles_postvs.cpp", "gfx_gles_clone.hpp", "gfx_gles_allocations.cpp", "gfx_gles_multi_emulation.cpp", "gfx_gles_fixture_merge.cpp", "gfx_gles_diagnostics.cpp", "gfx_gles_checkpoint_audit.hpp", "gfx_gles_compiler.hpp", "gfx_gles_compile_plan.cpp", "gfx_gles_compiler.cpp", "sha256.c", "sha256.h"):
        shutil.copy2(ROOT / "thirdparty/apitrace-android/tools" / name, staged / "retrace" / name)
    for name in ('gfx_gles_session.cpp', 'gfx_gles_session.hpp', 'gfx_gles_checkpoint.hpp'):
        shutil.copy2(ROOT / 'thirdparty/apitrace-android/tools' / name, staged / 'retrace' / name)
    shutil.copy2(ROOT / 'thirdparty/apitrace-android/tools/gfx_gles_parser_tests.cpp', staged / 'retrace/gfx_gles_parser_tests.cpp')
    build_dir = work / "build"
    configure = ["cmake", "-S", staged, "-B", build_dir,
        "-DGFXRECON_APITRACE_MODE=replay",
        "-DGFXRECON_APITRACE_PORTABLE_CHECKPOINTS=OFF",
        "-DGFXRECON_JSON_INCLUDE_DIR=" + str(ROOT / "thirdparty/json/include"),
        "-DCMAKE_TOOLCHAIN_FILE=" + str(ndk / "build/cmake/android.toolchain.cmake"),
        "-DANDROID_ABI=arm64-v8a", "-DANDROID_PLATFORM=android-26", "-DANDROID_STL=c++_static",
        "-DCMAKE_BUILD_TYPE=Release", "-DENABLE_EGL=ON", "-DENABLE_CLI=OFF", "-DENABLE_GUI=OFF",
        "-DENABLE_X11=OFF", "-DENABLE_WAFFLE=OFF", "-DENABLE_TESTS=OFF", "-DBUILD_TESTING=OFF",
        "-DENABLE_STATIC_SNAPPY=ON", "-DPython3_EXECUTABLE=" + sys.executable]
    configure += ["-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=" + ("ON" if lto else "OFF")]
    if sys.platform == "win32": configure += ["-G", "Ninja"]
    run(configure)
    run(["cmake", "--build", build_dir, "--target", "gfx-gles-retrace", "gfx-gles-parser-tests", "gfx-gles-fixture-merge", "--parallel", "8"])
    binary = build_dir / "gfx-gles-retrace"
    output.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(binary, output)
    shutil.copy2(build_dir / 'gfx-gles-parser-tests', output.parent / (output.name + '-parser-tests'))
    shutil.copy2(build_dir / 'gfx-gles-fixture-merge', output.parent / (output.name + '-fixture-merge'))
    metadata = {"schema": 1, "backend": "apitrace", "api": "gles", "abi": "arm64-v8a",
        "source_commit": APITRACE_COMMIT, "platform": "owned-android-egl-pbuffer",
        "binary_sha256": sha256(output), "experimental": True,
        "inspection_protocol": 1, "state_protocol": 1, "source_edit_protocol": 1, "program_sources_protocol": 1, "program_inventory_protocol": 1, "program_cache_protocol": 1, "compiler_cache_abi": 2, "compiler_workers_max": 8, "postvs_protocol": 1, "image_view_protocol": 1, "subdraw_protocol": 1, "stage_probe_protocol": 1, "diagnostic_protocol": 1, "checkpoint_audit_protocol": 1, "aggregate_profile_protocol": 1, "value_pool_probe": True, "packed_arrays_probe": True, "lto": lto}
    metadata["state_cache_protocol"] = 1
    metadata["state_cache_storage"] = "bounded-resident-checkpoint/1"
    Path(str(output) + ".capabilities.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    return metadata


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ndk-root", type=Path, required=True)
    parser.add_argument("--source", type=Path, default=APITRACE_SOURCE)
    parser.add_argument("--work", type=Path, default=ROOT / "build-tools/android-gles-retrace")
    parser.add_argument("--output", type=Path, default=ROOT / "build-tools/android/gfx-gles-retrace")
    optimization = parser.add_mutually_exclusive_group()
    optimization.add_argument("--lto", dest="lto", action="store_true", help="Use the verified upstream ThinLTO default")
    optimization.add_argument("--no-lto", dest="lto", action="store_false", help="Disable upstream ThinLTO for a controlled probe")
    parser.set_defaults(lto=True)
    args = parser.parse_args()
    print(json.dumps(build(args.ndk_root.resolve(), args.source.resolve(), args.work.resolve(), args.output.resolve(), args.lto), indent=2))
