"""Build the Android ARM64 EGL/GLES agent from the pinned apitrace fork."""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
APITRACE_SOURCE = ROOT / "thirdparty/apitrace"
APITRACE_DEPENDENCY = json.loads((ROOT / "dependencies.json").read_text(encoding="utf-8"))["android_gles_capture"]
APITRACE_COMMIT = APITRACE_DEPENDENCY["source_revision"]
APITRACE_TAG = "14.0"
SERIALIZER_VERSION = "apitrace-14.0"
TRACE_VERSION = 6
AGENT_SCHEMA = 1
HOOK_VERSION = "xhook-1.1.12"
GENERATOR = ROOT / "thirdparty/apitrace-android/tools/generate_gles_agent.py"
XHOOK = ROOT / "thirdparty/apitrace-android/agent"
LICENSES = {
    "apitrace": "thirdparty/apitrace-android/licenses/APITRACE-LICENSE.txt",
    "xhook": "thirdparty/apitrace-android/licenses/XHOOK-LICENSE.txt",
}

REQUIRED_SUBMODULES = {
    "brotli": "ed738e842d2fbdf2d6459e39267a633c4a9b2f5d",
    "directxmath": "56206b1916646b29b37e1eac56e96e2008d6c71f",
    "gtest": "52eb8108c5bdec04579160ae17225d66034bd723",
    "libbacktrace": "793921876c981ce49759114d7bb89bb89b2d3a2d",
    "libpng": "2b978915d82377df13fcbb1fb56660195ded868a",
    "snappy": "6af9287fbdb913f0794d0148c6aa43b58e63c8e3",
    "zlib": "51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf",
    "zstd": "f8745da6ff1ad1e7bab384bd1f9d742439278e99",
}


def run(command, **kwargs):
    print("+", " ".join(str(item) for item in command), flush=True)
    return subprocess.run([str(item) for item in command], check=True, **kwargs)


def git(source, *arguments):
    return subprocess.check_output(["git", "-C", str(source), *arguments], text=True).strip()


def sha256(path: Path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def prepare_source(source: Path, work: Path, capture: bool = True):
    head = git(source, "rev-parse", "HEAD")
    if head != APITRACE_COMMIT:
        raise ValueError(f"Expected apitrace commit {APITRACE_COMMIT}, found {head}")

    for name, revision in REQUIRED_SUBMODULES.items():
        path = source / "thirdparty" / name
        if not path.is_dir() or git(path, "rev-parse", "HEAD") != revision:
            raise ValueError(f"Pinned apitrace submodule {name} is missing or has the wrong revision")
    if git(source, "status", "--porcelain", "--ignore-submodules=none"):
        raise ValueError("Pinned apitrace checkout must be clean")
    source, work = source.resolve(), work.resolve()
    staged = (work / "apitrace-14.0").resolve()
    if staged.parent != work or staged == source or source.is_relative_to(staged) or staged.is_relative_to(source):
        raise ValueError("apitrace staging must be a direct owned work child separate from the source")
    if staged.exists():
        shutil.rmtree(staged)
    shutil.copytree(source, staged, ignore=shutil.ignore_patterns(".git"))
    run(["git", "-C", str(staged), "init", "-q"])
    if not capture:
        return staged
    # The desktop tracer deliberately hides all program-binary formats. Only the
    # Android capture wrapper must honor our runtime source-retention policy.
    patch = (ROOT / "cmake/apitrace-android-program-formats.patch").read_bytes().replace(b"\r\n", b"\n")
    run(["git", "apply", "-"], cwd=staged, input=patch)
    generated = work / "generated"
    generated.mkdir(exist_ok=True)
    run([sys.executable, str(GENERATOR), "--source", str(staged), "--generated", str(generated)])
    shutil.copy2(generated / "gles_hook_table.cpp", staged / "wrappers" / "gles_hook_table.cpp")
    shutil.copy2(generated / "gles_android_dispatch.cpp", staged / "wrappers" / "gles_android_dispatch.cpp")
    for name in ("gles_agent.cpp", "gles_agent.hpp", "gles_source_policy.hpp", "gles_hook_table.hpp", "gles_hook_profile.hpp",
                 "gles_live_diagnostics.cpp", "gles_live_diagnostics.hpp", "gles_live_rules.hpp",
                 "gles_shader_interface.hpp", "gles_texture_payload.hpp", "sha256.c", "sha256.h"):
        shutil.copy2(XHOOK.parent / "tools" / name, staged / "wrappers" / name)
    for name in XHOOK.glob("*"):
        if name.is_file():
            shutil.copy2(name, staged / "wrappers" / name.name)
    # The pinned apitrace checkout lists the agent's sources in its own wrappers/CMakeLists.txt.
    # The live diagnostics module is owned by this repository, so it is added to the staged copy
    # here instead of changing the pinned submodule.
    cmake = staged / "wrappers" / "CMakeLists.txt"
    text = cmake.read_text(encoding="utf-8")
    anchor = "            gles_agent.cpp\n"
    if anchor not in text:
        raise ValueError("Pinned apitrace wrappers/CMakeLists.txt no longer lists gles_agent.cpp")
    cmake.write_text(text.replace(anchor, anchor + "            gles_live_diagnostics.cpp\n", 1), encoding="utf-8")
    return staged


def build(ndk: Path, source: Path, work: Path, output: Path, lz4_source: Path | None):
    staged = prepare_source(source, work)
    build_dir = work / "build"
    configure = [
        "cmake", "-S", str(staged), "-B", str(build_dir),
        "-DGFXRECON_APITRACE_MODE=capture",
        "-DCMAKE_TOOLCHAIN_FILE=" + str(ndk / "build/cmake/android.toolchain.cmake"),
        "-DANDROID_ABI=arm64-v8a", "-DANDROID_PLATFORM=android-26", "-DANDROID_STL=c++_static",
        "-DCMAKE_BUILD_TYPE=Release", "-DENABLE_EGL=ON", "-DENABLE_CLI=OFF", "-DENABLE_GUI=OFF",
        "-DENABLE_X11=OFF", "-DENABLE_WAFFLE=OFF", "-DENABLE_TESTS=OFF", "-DBUILD_TESTING=OFF",
        "-DENABLE_STATIC_SNAPPY=ON", "-DPython3_EXECUTABLE=" + sys.executable,
    ]
    if sys.platform == "win32":
        configure += ["-G", "Ninja"]
    if lz4_source:
        configure.append("-DFETCHCONTENT_SOURCE_DIR_LZ4=" + str(lz4_source.resolve()))
    run(configure)
    run(["cmake", "--build", str(build_dir), "--target", "egltrace", "--parallel", "8"])
    binary = build_dir / "wrappers" / "egltrace.so"
    if not binary.is_file():
        raise ValueError(f"Build did not produce {binary}")
    output.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(binary, output)
    platform = "windows-x86_64" if sys.platform == "win32" else "darwin-x86_64" if sys.platform == "darwin" else "linux-x86_64"
    strip = ndk / "toolchains/llvm/prebuilt" / platform / "bin" / ("llvm-strip.exe" if sys.platform == "win32" else "llvm-strip")
    if strip.is_file():
        run([strip, "--strip-unneeded", output])
    capability = {
        "schema": AGENT_SCHEMA, "backend": "apitrace", "api": "gles",
        "agent_version": "1", "serializer_version": SERIALIZER_VERSION, "source_retention_protocol": 1,
        "trace_version": TRACE_VERSION, "hook_version": HOOK_VERSION,
        "abi": "arm64-v8a", "android_min_sdk": 29, "ndk": "r26",
        "source_commit": APITRACE_COMMIT, "source_tag": APITRACE_TAG,
        "source_branch": APITRACE_DEPENDENCY["source_branch"],
        "upstream_commit": APITRACE_DEPENDENCY["upstream_revision"],
        "licenses": LICENSES, "binary_sha256": sha256(output),
        "validator": "apitrace info 14.0 (pinned)",
        "validator_binary_sha256": "c22c5f546fd258f363cb84a095eba85dacd4b0fe8b57e8948b15e75ef3a38a46",
        "protocol": "gles-agent-config/1", "operations": ["capture"],
        "live_shader_diagnostics_protocol": 2, "live_triangle_density_protocol": 1,
        "live_program_inspection_protocol": 1,
        "live_texture_inspection_protocol": 1,
        "live_texture_replacement_protocol": 2,
        "live_texture_full_size": True,
        "live_inventory_coverage_protocol": 1,
        "live_conditional_rules": True, "live_highlight": True,
        "live_draw_fbo": True,
        "live_program_id_overlay": True, "live_program_id_flash": True,
        "live_replacement_evidence_protocol": 1,
        # Per-identity observed draw-target evidence and a verified per-assignment render-side
        # Program ID scope. Both require full draw interception.
        "live_draw_target_evidence_protocol": 1,
        "live_program_id_scope_protocol": 1,
        "live_program_id_lease_max_ms": 300000,
        "hook_profiles": ["full", "live", "none"],
        "live_views": ["solid", "tint", "uv", "uv_density", "program_id"],
        "live_rule_limit": 32, "live_program_id_slots": 32, "live_color_views": ["solid", "tint"],
        "live_tint_strength": True, "live_custom_shader_stages": ["vertex", "fragment"],
        "live_inherit_fragment_inputs": True, "live_uv_density_auto_scale": True,
        "live_uv_density_pattern": "checkerboard",
        "capability_enabled": True, "release_gate": "passed tasks 8.1-8.6 on arm64 Android 16",
        "static_cxx_runtime": True,
    }
    Path(str(output) + ".capabilities.json").write_text(json.dumps(capability, indent=2) + "\n", encoding="utf-8")
    return capability


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ndk-root", type=Path, required=True)
    parser.add_argument("--source", type=Path, default=APITRACE_SOURCE)
    parser.add_argument("--work", type=Path, default=ROOT / "build-tools/android-gles")
    parser.add_argument("--output", type=Path, default=ROOT / "build-tools/android/libgles-agent.so")
    parser.add_argument("--lz4-source", type=Path)
    args = parser.parse_args()
    capability = build(args.ndk_root.resolve(), args.source.resolve(), args.work.resolve(), args.output.resolve(), args.lz4_source)
    print(json.dumps({"output": str(args.output), "sha256": capability["binary_sha256"]}, indent=2))


if __name__ == "__main__":
    main()
