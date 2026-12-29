"""Stage, verify and publish the portable Windows x64 app and ZIP archives."""
from __future__ import annotations

from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
import time
from contextlib import contextmanager

from package_scrcpy import LIBRARIES_WINDOWS, LICENSE_FILES, TOOL as SCRCPY_TOOL, stage_scrcpy, verify_scrcpy

ROOT = Path(__file__).resolve().parents[1]
NAME = "gfxrecon-gui"
ARCHIVE = NAME + "-windows-x64.zip"
CLI = "gfxrecon-cli.exe"
PUBLIC_DOCS = ("docs/GUI.md", "docs/CLI.md", "docs/RELATIONS.md", "docs/BUILD.md", "docs/MALI_COUNTERS.md",
               "docs/OPENGL_ARCHITECTURE.md", "docs/images/inspector-wireframe.png")
# astcenc ships as two CPU variants; the core picks AVX2 when supported, else SSE2 (design D9).
ASTCENC = ("astcenc-avx2.exe", "astcenc-sse2.exe")
ASTCENC_LICENSE = "licenses/astc-encoder.txt"
GLES_AGENT = "libgles-agent.so"
GLES_RETRACER = "gfx-gles-retrace"
GLES_VALIDATOR = "apitrace.exe"
GLES_VALIDATOR_CAPABILITY = "apitrace.exe.capabilities.json"
GLES_VALIDATOR_SHA256 = "c22c5f546fd258f363cb84a095eba85dacd4b0fe8b57e8948b15e75ef3a38a46"
GLES_AGENT_CAPABILITY = GLES_AGENT + ".capabilities.json"
WGL_WRAPPER = "lib/wrappers/opengl32.dll"
WGL_CAPABILITY = WGL_WRAPPER + ".capabilities.json"
WGL_FILES = ("tools/glretrace.exe", "tools/inject.exe", "tools/injectee_iat.dll", WGL_WRAPPER)
WGL_LICENSES = ("LICENSE.txt", "LICENSE-brotli.txt", "LICENSE-devcon.rtf", "LICENSE-getopt.txt", "LICENSE-libpng.txt",
                "LICENSE-snappy.txt", "LICENSE-zlib.txt", "LICENSE-zstd.txt")
# Tool keys that doctor must resolve to the bundled tools/ directory (same resolution as the GUI).
BUNDLED_TOOL_KEYS = dict(convert="gfxrecon-convert", info="gfxrecon-info", extract="gfxrecon-extract", optimize="gfxrecon-optimize",
                         replay="gfxrecon-replay", compiler="glslangValidator", disassembler="spirv-dis", assembler="spirv-as",
                         validator="spirv-val", adb="adb", apitrace="apitrace")


@contextmanager
def staging_directory(parent):
    temporary = Path(tempfile.mkdtemp(prefix=".imgui-template-package-", dir=parent))
    try:
        yield temporary
    except BaseException:
        print(f"Unpublished package retained for diagnosis: {temporary}", file=sys.stderr)
        raise
    else:
        if temporary.absolute().parent.resolve() != parent.resolve():
            raise ValueError("Package cleanup escaped its staging parent")
        # Windows may briefly retain image-file locks after compiler/test exit.
        for attempt in range(12):
            try:
                shutil.rmtree(temporary)
                break
            except PermissionError:
                if attempt == 11:
                    raise
                time.sleep(0.25)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def is_link(path):
    return path.is_symlink() or path.resolve() != path.absolute()


def require_x64(path):
    with path.open("rb") as stream:
        if stream.read(2) != b"MZ":
            raise ValueError(f"Not a Windows executable: {path}")
        stream.seek(0x3C)
        stream.seek(struct.unpack("<I", stream.read(4))[0])
        if stream.read(6) != b"PE\0\0\x64\x86":
            raise ValueError(f"Expected a Windows x64 executable: {path}")


D3D12_PROGRAMS = ('gfxrecon-convert.exe', 'gfxrecon-info.exe', 'gfxrecon-extract.exe', 'gfxrecon-replay.exe')
D3D12_PROXIES = ('d3d12.dll', 'dxgi.dll', 'd3d12_capture.dll')
D3D12_AGILITY = ('D3D12Core.dll', 'd3d12SDKLayers.dll')
D3D12_FILES = {*(f'tools/d3d12/{name}' for name in D3D12_PROGRAMS),
               *(f'tools/d3d12/capture/{name}' for name in D3D12_PROXIES),
               *(f'tools/d3d12/D3D12/{name}' for name in D3D12_AGILITY),
               'licenses/agility-sdk/LICENSE_ThirdParty.txt'}


def release_files(stage):
    required = {"gfxrecon-gui.exe", CLI, "README.md", "LICENSE", "build-info.json",
                "msvcp140.dll", "vcruntime140.dll", "licenses/MSVC-RUNTIME-NOTICE.txt", ASTCENC_LICENSE,
                "licenses/sqlite.txt", "dependencies.json",
                *("tools/astcenc/" + name for name in ASTCENC), *PUBLIC_DOCS,
                *("tools/scrcpy/" + name for name in {SCRCPY_TOOL + ".exe", "scrcpy-server", *LIBRARIES_WINDOWS}),
                *("licenses/scrcpy/" + name for name in (*LICENSE_FILES, "PINNED-VERSIONS.txt", "SHA256SUMS.txt"))}
    files = []
    for path in sorted(stage.rglob("*")):
        relative = path.relative_to(stage)
        if is_link(path):
            raise ValueError(f"Links are not allowed in releases: {relative}")
        if not path.is_file():
            continue
        tool_file = relative.parts[0] == "tools" and path.suffix.lower() in (".exe", ".dll", ".json", ".apk")
        sample_file = relative.parts[0] == "samples" and path.suffix.lower() in (".gfxr", ".md", ".spv")
        if not (relative.as_posix() in required or relative.parts[0] == "licenses" or tool_file or sample_file or
                relative.as_posix() in (WGL_WRAPPER, WGL_CAPABILITY) or
                relative.as_posix() in ("dependencies.json", "tool-versions.json", "tools/android/gpu-counter-producer", "tools/android/gfxrecon-artifact-transport",
                    "tools/android/" + GLES_AGENT, "tools/android/" + GLES_AGENT_CAPABILITY, "tools/android/" + GLES_RETRACER) or
                (len(relative.parts) == 1 and path.suffix.lower() == ".dll")):
            raise ValueError(f"Unexpected release file: {relative}")
        files.append(path)
    inventory = {p.relative_to(stage).as_posix() for p in files}
    if inventory.intersection(WGL_FILES):
        required.update(WGL_FILES, ("licenses/apitrace-wgl/" + name for name in WGL_LICENSES))
    if any(name.startswith('tools/d3d12/') for name in inventory):
        required.update(D3D12_FILES)
        if 'tools/d3d12/dxcompiler.dll' in inventory:
            required.add('licenses/dxc/LICENSE-LLVM.txt')
        if any(f'tools/d3d12/{name}' in inventory for name in D3D12_PROXIES):
            raise ValueError('D3D12 capture proxies must be kept away from the replay executable')
    missing = required - inventory
    if missing:
        raise ValueError(f"Missing release files: {', '.join(sorted(missing))}")
    return files


def bundle_desktop_gl(stage, apitrace, retrace, wrapper=None):
    apitrace_root = apitrace.parent.parent
    wrapper = wrapper or apitrace_root / WGL_WRAPPER
    sources = (retrace, apitrace.parent / "inject.exe", apitrace.parent / "injectee_iat.dll", wrapper)
    for source, target in zip(sources, WGL_FILES):
        if not source.is_file():
            raise ValueError(f"Missing desktop OpenGL tool {source}. Use the full apitrace 14.0 archive and the Inspector glretrace build.")
        require_x64(source)
        path = stage / target
        path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, path)
    descriptor = Path(str(wrapper) + ".capabilities.json")
    if descriptor.is_file():
        capability = json.loads(descriptor.read_text(encoding="utf-8"))
        if capability.get("desktop_gl_protocol") != 1 or capability.get("binary_sha256") != sha256(wrapper):
            raise ValueError("Windows OpenGL wrapper capability/hash mismatch")
        shutil.copy2(descriptor, stage / WGL_CAPABILITY)
    notices = stage / "licenses/apitrace-wgl"
    notices.mkdir()
    for name in WGL_LICENSES:
        shutil.copy2(apitrace_root / "doc" / name, notices / name)


def bundle_d3d12(stage, config, runtimes):
    tools, capture = config.get('d3d12_tools'), config.get('d3d12_capture')
    if not tools and not capture:
        return
    if not tools or not capture:
        raise ValueError('Configure both d3d12_tools and d3d12_capture for D3D12 packaging')
    tools, capture = Path(tools).resolve(), Path(capture).resolve()
    target = stage / 'tools/d3d12'
    payload = [(tools / name, target / name) for name in D3D12_PROGRAMS]
    payload += [(capture / name, target / 'capture' / name) for name in D3D12_PROXIES]
    payload += [(tools / 'D3D12' / name, target / 'D3D12' / name) for name in D3D12_AGILITY]
    payload += [(dll, target / dll.name) for dll in runtimes]
    notices = [(ROOT / 'thirdparty/gfxreconstruct/LICENSES/LICENSE_ThirdParty.txt',
                stage / 'licenses/agility-sdk/LICENSE_ThirdParty.txt')]
    if (tools / 'dxcompiler.dll').is_file():
        payload.append((tools / 'dxcompiler.dll', target / 'dxcompiler.dll'))
        notice = tools.parent / 'external/DXC/LICENSE-LLVM.txt'
        notices.append((notice, stage / 'licenses/dxc/LICENSE-LLVM.txt'))
    for source, dest in payload:
        require_x64(source)
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, dest)
    for source, dest in notices:
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, dest)


def bundle_tools(stage, config, runtimes):
    directory = stage / "tools"
    directory.mkdir()
    names = dict(convert="gfxrecon-convert", info="gfxrecon-info", extract="gfxrecon-extract", optimize="gfxrecon-optimize", replay="gfxrecon-replay",
                 compiler="glslangValidator", disassembler="spirv-dis", assembler="spirv-as", validator="spirv-val", adb="adb",
                 apitrace="apitrace")
    if not config.get("scrcpy_frame_sink"):
        raise ValueError("Build and configure scrcpy_frame_sink in --tools-config with scripts/build_scrcpy_frame_sink.py")
    scrcpy = stage_scrcpy(config["scrcpy_frame_sink"], directory, stage / "licenses/scrcpy", windows=True)
    require_x64(scrcpy)
    versions = {}
    for key, name in names.items():
        source = Path(config.get(key, ""))
        if not source.is_file():
            raise ValueError(f"Configure an existing {key} executable in --tools-config")
        shutil.copy2(source, directory / (name + ".exe"))
        if key == "replay":
            from write_replay_capability import write_capability
            shutil.copy2(write_capability(source), directory / (name + ".exe.capabilities.json"))
        if key == "adb":
            versions[key] = "Bundled ADB; not invoked during offline package validation. SHA-256: " + sha256(source)
            continue
        if key == "apitrace":
            if sha256(source) != GLES_VALIDATOR_SHA256:
                raise ValueError("Pinned apitrace 14.0 validator SHA-256 mismatch")
            versions[key] = "apitrace info 14.0 (pinned); SHA-256: " + GLES_VALIDATOR_SHA256
            shutil.copy2(ROOT / "thirdparty/apitrace-android/tools" / GLES_VALIDATOR_CAPABILITY,
                         directory / GLES_VALIDATOR_CAPABILITY)
            if config.get("glretrace"):
                retrace = Path(config["glretrace"])
                wrapper = Path(config.get("desktop_gl_wrapper") or retrace.parent / "wrappers/opengl32.dll")
                if not wrapper.is_file():
                    raise ValueError("Build or configure the Inspector Windows session wrapper with build_apitrace_desktop.py")
                bundle_desktop_gl(stage, source, retrace, wrapper)
                if not (stage / WGL_CAPABILITY).is_file():
                    raise ValueError("Missing Inspector Windows OpenGL wrapper capability descriptor")
                versions["glretrace"] = "Inspector WGL retracer for apitrace 14.0; SHA-256: " + sha256(retrace)
            continue
        result = subprocess.run([str(source), "version" if key == "adb" else "--version"], capture_output=True,
                                text=True, encoding="utf-8", errors="replace", timeout=30)
        if result.returncode:
            raise ValueError(f"Tool version check failed: {key}: {result.stderr}")
        versions[key] = "\n".join(line for line in result.stdout.splitlines() if not line.startswith("Installed as"))
    for source in runtimes:
        shutil.copy2(source, directory / source.name)
    adb_directory = Path(config["adb"]).parent
    for name in ["AdbWinApi.dll", "AdbWinUsbApi.dll", "libwinpthread-1.dll"]:
        if (adb_directory / name).is_file(): shutil.copy2(adb_directory / name, directory / name)
    layer = directory / "layer"
    layer.mkdir()
    for name in ["VkLayer_gfxreconstruct.dll", "VkLayer_gfxreconstruct.json", "capture-control.json"]:
        source = Path(config["layer"]) / name
        if not source.is_file(): raise ValueError(f"Missing capture layer file: {source}")
        shutil.copy2(source, layer / name)
    for source in runtimes: shutil.copy2(source, layer / source.name)
    validation=directory/"validation";validation.mkdir()
    validation_source=Path(config.get("validation_layer",str(ROOT/'thirdparty/validation-binaries/windows')))
    for name in ['VkLayer_khronos_validation.dll','VkLayer_khronos_validation.json']:
        shutil.copy2(validation_source/name,validation/name)
    for source in runtimes:shutil.copy2(source,validation/source.name)
    validator = Path(config.get("apitrace", ""))
    if not validator.is_file() or sha256(validator) != GLES_VALIDATOR_SHA256:
        raise ValueError("Configure the pinned apitrace 14.0 Windows x64 validator (SHA-256 mismatch or missing)")
    android = directory / "android"
    android.mkdir()
    producer = Path(config.get("gpu_counter_producer", ""))
    producer_capability = Path(str(producer) + ".capabilities.json")
    if not producer.is_file() or not producer_capability.is_file():
        raise ValueError("Build/configure the Android GPU counter producer with scripts/setup_backend.py android")
    shutil.copy2(producer, android / "gpu-counter-producer")
    shutil.copy2(producer_capability, android / "gpu-counter-producer.capabilities.json")
    agent = Path(config.get("gles_agent", ""))
    agent_capability_file = Path(str(agent) + ".capabilities.json")
    if not agent.is_file() or not agent_capability_file.is_file():
        raise ValueError("Build/configure the checksum-verified Android ARM64 GLES agent")
    agent_capability = json.loads(agent_capability_file.read_text())
    apitrace_revision = json.loads((ROOT / "dependencies.json").read_text(encoding="utf-8"))["android_gles_capture"]["source_revision"]
    if agent_capability.get("schema") != 1 or agent_capability.get("backend") != "apitrace" or \
       agent_capability.get("abi") != "arm64-v8a" or agent_capability.get("source_commit") != apitrace_revision or \
       agent_capability.get("binary_sha256") != sha256(agent):
        raise ValueError("Android GLES agent capability/hash mismatch")
    shutil.copy2(agent, android / GLES_AGENT)
    shutil.copy2(agent_capability_file, android / GLES_AGENT_CAPABILITY)
    runner = Path(config.get("gles_retrace", ""))
    runner_capability_file = Path(str(runner) + ".capabilities.json")
    if not runner.is_file() or not runner_capability_file.is_file():
        raise ValueError("Build/configure the owned Android GLES replay runner with scripts/build_gles_retrace.py")
    runner_capability = json.loads(runner_capability_file.read_text())
    if runner_capability.get("schema") != 1 or runner_capability.get("backend") != "apitrace" or \
       runner_capability.get("abi") != "arm64-v8a" or runner_capability.get("platform") != "owned-android-egl-pbuffer" or \
       runner_capability.get("source_commit") != apitrace_revision or runner_capability.get("binary_sha256") != sha256(runner):
        raise ValueError("Android GLES replay runner capability/hash mismatch")
    shutil.copy2(runner, android / GLES_RETRACER)
    shutil.copy2(runner_capability_file, android / (GLES_RETRACER + ".capabilities.json"))
    if config.get("gles_index"):
        indexer = Path(config["gles_index"])
        sidecar = Path(str(indexer) + ".capabilities.json")
        capability = json.loads(sidecar.read_text())
        if capability.get("schema") != 1 or capability.get("platform") != "native-host-window-index" or \
           capability.get("window_index_protocol") != 1 or capability.get("source_commit") != apitrace_revision or \
           capability.get("binary_sha256") != sha256(indexer):
            raise ValueError("GLES host window indexer capability/hash mismatch")
        require_x64(indexer)
        shutil.copy2(indexer, directory / "gfx-gles-window-index.exe")
        shutil.copy2(sidecar, directory / "gfx-gles-window-index.exe.capabilities.json")
    transport = Path(config.get("artifact_transport", ""))
    if config.get("artifact_transport"):
        capability=json.loads(Path(str(transport)+'.capabilities.json').read_text())
        if capability.get('artifact_transport_protocol')!=1 or capability.get('binary_sha256')!=sha256(transport) or capability.get('abi')!='arm64-v8a':
            raise ValueError("Artifact transport helper capability/hash mismatch")
        shutil.copy2(transport, android / "gfxrecon-artifact-transport")
        shutil.copy2(str(transport) + '.capabilities.json', android / 'gfxrecon-artifact-transport.capabilities.json')
    for key, name in [("replay_apk", "replay-debug.apk"), ("test_apk", "test_launcher-debug.apk")]:
        source = Path(config.get(key, ""))
        if not source.is_file(): raise ValueError(f"Configure the source-built debuggable {key}")
        shutil.copy2(source, android / name)
        if key == "replay_apk":
            with zipfile.ZipFile(source) as archive:
                if not any(name.endswith('arm64-v8a/libVkLayer_khronos_validation.so') for name in archive.namelist()):
                    raise ValueError('Build the replay APK after scripts/setup_validation.py to include Khronos validation')
            from write_replay_capability import write_capability
            shutil.copy2(write_capability(source), android / (name + ".capabilities.json"))
    launcher = ROOT / "build-tools/test/test_apps/launcher/Release/gfxrecon-test-launcher.exe"
    if not launcher.is_file(): raise ValueError("Build the upstream Windows test launcher before packaging")
    shutil.copy2(launcher, directory / launcher.name)
    shutil.copytree(ROOT / "thirdparty/gfxreconstruct/test/test_apps/res/triangle", stage / "samples/test-res/triangle")
    live_game = ROOT / "build-tools/validation/Release/gfxrecon-gui-live.exe"
    if not live_game.is_file(): raise ValueError("Build the long-running on-demand capture sample before packaging")
    shutil.copy2(live_game, directory / live_game.name)
    shutil.copytree(ROOT / "build-tools/gui-mesh/res/mesh-preview", stage / "samples/test-res/mesh-preview")
    (stage / "tool-versions.json").write_text(json.dumps(versions, indent=2) + "\n", encoding="utf-8")


def bundle_cli(stage, build):
    """Ship the agent CLI beside the GUI and astcenc under tools/astcenc. Both are mandatory: fail clearly if absent."""
    cli = build / "Release" / CLI
    if not cli.is_file():
        raise ValueError(f"Missing {cli}; build the gfxrecon_cli target (cmake --build <build> --config Release --target gfxrecon_cli)")
    require_x64(cli)
    shutil.copy2(cli, stage / CLI)
    source_directory = build / "Release/tools/astcenc"
    missing = [name for name in ASTCENC if not (source_directory / name).is_file()]
    if missing:
        raise ValueError(f"Missing astcenc binaries in {source_directory}: {', '.join(missing)}; "
                         "configure/build with cmake/astcenc.cmake (set GFXRECON_ASTCENC_ZIP for offline builds)")
    target = stage / "tools/astcenc"
    target.mkdir(parents=True, exist_ok=True)
    for name in ASTCENC:
        require_x64(source_directory / name)
        shutil.copy2(source_directory / name, target / name)


def run_cli(package, arguments, cwd, environment):
    """Run the packaged CLI and return (exit code, the single JSON document on stdout)."""
    result = subprocess.run([str(package / CLI), *arguments], cwd=cwd, env=environment, capture_output=True,
                            text=True, encoding="utf-8", errors="replace", timeout=120)
    try:
        document = json.loads(result.stdout)
    except ValueError as error:
        raise ValueError(f"{CLI} {' '.join(arguments)} did not print exactly one JSON document ({error}):\n"
                         f"{result.stdout}\n{result.stderr}")
    if not isinstance(document, dict):
        raise ValueError(f"{CLI} {' '.join(arguments)} printed a JSON value that is not an object")
    return result.returncode, document


def verify_cli(package, settings_dir):
    """Smoke-test the CLI inside an extracted package with a clean PATH; raises ValueError on any violation."""
    package, settings_dir = Path(package).resolve(), Path(settings_dir).resolve()
    environment = dict(os.environ, PATH=str(Path(os.environ["SystemRoot"]) / "System32"))
    cwd = settings_dir  # not the package directory: nothing may depend on the working directory
    if (package / 'tools/d3d12').is_dir():
        code, document = run_cli(package, ['doctor', 'desktop', '--settings-dir', str(settings_dir)], cwd, environment)
        api = document.get('result', {}).get('apis', {}).get('d3d12', {})
        if code or api.get('available') is not True or api.get('code') != 'available':
            raise ValueError(f'Bundled D3D12 capture tool set is unavailable: {document}')
        for key, path in {'tools': 'tools/d3d12', 'capture': 'tools/d3d12/capture',
                          'replay': 'tools/d3d12/gfxrecon-replay.exe',
                          'agility_runtime': 'tools/d3d12/D3D12/D3D12Core.dll'}.items():
            if Path(api.get(key, '')).resolve() != (package / path).resolve():
                raise ValueError(f'D3D12 {key} did not resolve from the extracted package: {api}')
    verify_scrcpy(package / "tools/scrcpy" / (SCRCPY_TOOL + ".exe"), cwd, environment)
    help_result = subprocess.run([str(package / CLI), "--help"], cwd=cwd, env=environment,
                                 capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=30)
    if help_result.returncode or "Usage:" not in help_result.stdout or "indexed-cube.gfxr" not in help_result.stdout:
        raise ValueError(f"{CLI} --help failed: {help_result.stdout}\n{help_result.stderr}")
    code, document = run_cli(package, ["describe"], cwd, environment)
    if code or document.get("ok") is not True:
        raise ValueError(f"{CLI} describe failed ({code}): {document}")
    names = {item.get("name") for item in document["result"].get("commands", [])}
    if "doctor" not in names:
        raise ValueError(f"{CLI} describe does not list doctor: {sorted(names)}")
    code, document = run_cli(package, ["doctor", "--no-versions", "--settings-dir", str(settings_dir)], cwd, environment)
    if code or document.get("ok") is not True:
        raise ValueError(f"{CLI} doctor failed ({code}): {document}")
    tools = document["result"].get("tools", {})
    expected = {key: package / "tools" / (name + ".exe") for key, name in BUNDLED_TOOL_KEYS.items()}
    expected["astcenc"] = package / "tools/astcenc" / ASTCENC[0]
    if (package / "tools/gfx-gles-window-index.exe").is_file():
        expected["gles_index"] = package / "tools/gfx-gles-window-index.exe"
    for key, path in expected.items():
        entry = tools.get(key)
        if entry is None:
            raise ValueError(f"{CLI} doctor does not report tool '{key}'")
        reported = Path(entry.get("path", ""))
        # astcenc selects AVX2 or SSE2 by CPU; any bundled variant is correct.
        accepted = [package / "tools/astcenc" / name for name in ASTCENC] if key == "astcenc" else [path]
        if not any(str(reported).casefold() == str(item).casefold() for item in accepted):
            raise ValueError(f"{CLI} doctor resolved '{key}' to {reported}, expected the bundled {path}")
        if entry.get("available") is not True:
            raise ValueError(f"{CLI} doctor reports bundled tool '{key}' unavailable: {entry}")
    code, document = run_cli(package, ["doctor", "gles", "--operation", "live_shader_diagnostics",
                                      "--settings-dir", str(settings_dir)], cwd, environment)
    live = document.get("result", {}).get("live_shader_diagnostics", {})
    if code or document.get("ok") is not True or live.get("protocol_version") != 2 or \
            set(live.get("views", [])) != {"solid", "tint", "uv", "uv_density", "program_id"} or \
            live.get("program_id_slots") != 32 or live.get("rule_limit") != 32 or \
            set(live.get("color_views", [])) != {"solid", "tint"} or not live.get("tint_strength") or \
            live.get("uv_density_pattern") != "checkerboard" or \
            live.get("uv_density_auto_scale") is not True or \
            live.get("inherit_fragment_inputs") is not True or \
            live.get("program_inspection_protocol") != 1 or \
            live.get("texture_inspection_protocol") != 1 or \
            live.get("texture_replacement_protocol") != 2 or \
            live.get("texture_full_size") is not True or \
            live.get("inventory_coverage_protocol") != 1 or \
            live.get("draw_fbo") is not True or \
            set(live.get("custom_shader_stages", [])) != {"vertex", "fragment"}:
        raise ValueError(f"Bundled GLES agent does not provide the release live diagnostics views: {document}")
    density = document.get("result", {}).get("live_triangle_density", {})
    if density.get("supported") is not True or density.get("protocol_version") != 1:
        raise ValueError(f"Bundled GLES agent does not support live triangle density: {document}")
    code, document = run_cli(package, ["capture", "android-gles", "live-apply", "--view", "program_id",
                                      "--identity", "12ffdf:17:0123456789abcdef", "--color-slot", "32",
                                      "--session", str(settings_dir / "absent-session")], cwd, environment)
    if code != 1 or document.get("error", {}).get("code") != "no_session":
        raise ValueError(f"{CLI} did not validate a program_id rule before checking its session: {document}")
    invalid_rules = settings_dir / "invalid-live-rules.json"
    invalid_rules.write_text('{"schema":2,"rules":[]}', encoding="utf-8")
    code, document = run_cli(package, ["capture", "android-gles", "live-apply", "--rules", str(invalid_rules)], cwd, environment)
    if code != 2 or document.get("error", {}).get("code") != "usage" or "schema" not in document["error"].get("message", ""):
        raise ValueError(f"{CLI} did not report the invalid rule file as a usage error: {document}")
    retrace = package / WGL_FILES[0]
    if retrace.is_file():
        result = subprocess.run([str(retrace), "--help"], cwd=cwd, env=environment, capture_output=True,
                                text=True, encoding="utf-8", errors="replace", timeout=30)
        if result.returncode or "--snapshot" not in result.stdout:
            raise ValueError(f"Bundled glretrace could not start: {result.stdout}\n{result.stderr}")
    code, document = run_cli(package, ["bogus"], cwd, environment)
    if code != 2 or document.get("ok") is not False or document.get("error", {}).get("code") != "usage":
        raise ValueError(f"{CLI} bogus must exit 2 with a usage error, got {code}: {document}")
    manifest_path = package / "build-info.json"
    if manifest_path.is_file():
        files = json.loads(manifest_path.read_text(encoding="utf-8")).get("files", {})
        for name in [CLI, *("tools/astcenc/" + item for item in ASTCENC)]:
            if name not in files:
                raise ValueError(f"{name} is missing from the release inventory in build-info.json")


def verify_manifest(stage):
    files = release_files(stage)
    actual = {p.relative_to(stage).as_posix(): sha256(p) for p in files if p.name != "build-info.json"}
    manifest = json.loads((stage / "build-info.json").read_text(encoding="utf-8"))
    if manifest.get("files") != actual:
        raise ValueError("Release file inventory or SHA-256 hashes do not match build-info.json")
    return files


def publish(items, temporary, out_dir):
    """Replace the distribution and archives together, restoring earlier outputs on failure."""
    out_dir, temporary = out_dir.resolve(), temporary.resolve()
    for source, target in items:
        if is_link(target) or target.resolve().parent != out_dir:
            raise ValueError(f"Unsafe release destination: {target}")
        if not source.resolve().is_relative_to(temporary):
            raise ValueError("Release source escaped temporary staging")
    moved, backups = [], []
    try:
        for index, (source, target) in enumerate(items):
            if target.exists():
                backup = temporary / f"previous-{index}"
                os.replace(target, backup)
                backups.append((backup, target))
            os.replace(source, target)
            moved.append((target, source))
    except BaseException:
        for target, source in reversed(moved):
            os.replace(target, source)
        for backup, target in reversed(backups):
            os.replace(backup, target)
        raise


def package_runtime(args):
    build = args.build_dir.resolve()
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    if f"IMGUI_TEMPLATE_OS_LAYER:STRING={args.os_layer}\n" not in cache:
        raise ValueError("Build OS layer does not match --os-layer; configure or select the matching build")
    executable = build / "Release/gfxrecon-gui.exe"
    require_x64(executable)
    sources = [Path(line) for line in (build / "runtime-redistributables.txt").read_text(encoding="utf-8").splitlines() if line.strip()]
    if not {"msvcp140.dll", "vcruntime140.dll"}.issubset({p.name.lower() for p in sources}):
        raise ValueError("MSVC x64 runtime inventory is incomplete; configure with the current CMakeLists.txt")
    target = args.output_dir.absolute()
    if target.name != NAME or is_link(target):
        raise ValueError(f"Use an output directory named {NAME} without links, e.g. dist/{NAME}")
    out_dir = target.parent.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    target = out_dir / NAME
    with staging_directory(out_dir) as folder:
        temporary = Path(folder)
        stage = temporary / NAME
        stage.mkdir()
        shutil.copy2(executable, stage / executable.name)
        shutil.copytree(ROOT / "licenses", stage / "licenses")
        shutil.copy2(ROOT / "LICENSE", stage / "LICENSE")
        shutil.copy2(ROOT / "dependencies.json", stage / "dependencies.json")
        shutil.copytree(ROOT / "samples", stage / "samples")
        for source in sources:
            if source.suffix.lower() != ".dll":
                raise ValueError(f"Invalid compiler redistributable: {source}")
            require_x64(source)
            shutil.copy2(source, stage / source.name)
        tool_config = json.loads(args.tools_config.read_text(encoding="utf-8"))
        bundle_tools(stage, tool_config, sources)
        bundle_d3d12(stage, tool_config, sources)
        bundle_cli(stage, build)
        (stage / "licenses/MSVC-RUNTIME-NOTICE.txt").write_text(
            "Microsoft Visual C++ runtime redistributables from the selected Visual Studio toolchain.\n"
            "Copyright Microsoft Corporation. Redistribution is subject to the Visual Studio license terms.\n"
            "Windows system DLLs and the Universal CRT are supplied by supported Windows 10/11 installations.\n",
            encoding="utf-8")
        shutil.copy2(ROOT / "README.md", stage / "README.md")
        shutil.copytree(ROOT / "docs", stage / "docs")
        commit = subprocess.run(["git", "rev-parse", "--verify", "HEAD"], cwd=ROOT, capture_output=True, text=True)
        manifest = dict(schema_version=1, version=(build / "distribution-version.txt").read_text().strip(),
                        source_commit=commit.stdout.strip() if commit.returncode == 0 else "uncommitted",
                        source_dirty=bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=ROOT, text=True)),
                        built_at_utc=datetime.now(timezone.utc).isoformat(), configuration="Release",
                        platform="windows-x64", os_layer=args.os_layer,
                        files={p.relative_to(stage).as_posix(): sha256(p) for p in sorted(stage.rglob("*")) if p.is_file()})
        (stage / "build-info.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        files = verify_manifest(stage)
        archive_path = temporary / ARCHIVE
        with zipfile.ZipFile(archive_path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
            for path in files:
                archive.write(path, NAME + "/" + path.relative_to(stage).as_posix())
        with zipfile.ZipFile(archive_path) as archive:
            if archive.testzip():
                raise ValueError("Release ZIP integrity verification failed")
            extracted = temporary / "extracted"
            archive.extractall(extracted)
        unpacked = extracted / NAME
        verify_manifest(unpacked)
        environment = dict(os.environ, PATH=str(Path(os.environ["SystemRoot"]) / "System32"))
        result = subprocess.run([str(unpacked / "gfxrecon-gui.exe"), "--open", str(unpacked / "samples/windows-triangle.gfxr"), "--quit-when-ready"],
                                cwd=unpacked, env=environment, capture_output=True, text=True,
                                encoding="utf-8", errors="replace", timeout=30)
        if result.returncode:
            raise ValueError(f"Extracted app smoke test failed ({result.returncode}):\n{result.stdout}\n{result.stderr}")
        if "Indexed " not in result.stdout:
            raise ValueError("Extracted app could not open its bundled capture with a clean PATH")
        with tempfile.TemporaryDirectory(prefix="cli-smoke-", dir=temporary) as settings:
            verify_cli(unpacked, settings)
        fixture = build / "Release/gfxrecon_desktop_gl_fixture.exe"
        if fixture.is_file() and (unpacked / WGL_CAPABILITY).is_file():
            from verify_desktop_capture import verify
            test_directory = temporary / "desktop"
            test_directory.mkdir()
            verify(unpacked / CLI, unpacked / "gfxrecon-gui.exe", unpacked / "samples/windows-triangle.gfxr",
                   fixture, test_directory, environment)
        print("Extracted ZIP: gfxrecon-cli describe/doctor/usage smoke test passed", flush=True)
        # Tests are staged only in the extracted verification copy, never shipped.
        shutil.copy2(build / "Release/gfxrecon_gui_tests.exe", unpacked / "gfxrecon_gui_tests.exe")
        shutil.copy2(build / "Release/gfxrecon_core_tests.exe", unpacked / "gfxrecon_core_tests.exe")
        for key in list(environment):
            if key.startswith("GFXRECON_GUI_"): environment.pop(key)
        environment["GFXRECON_GUI_TEST_CAPTURE"] = str(unpacked / "samples/windows-triangle.gfxr")
        environment['GFXRECON_GUI_VALIDATE_FIXTURE']='1'
        if (unpacked / 'samples/indirect-triangles.gfxr').is_file():
            environment['GFXRECON_GUI_INDIRECT_CAPTURE']=str(unpacked / 'samples/indirect-triangles.gfxr')
        environment["GFXRECON_GUI_LIVE_GAME"] = str(unpacked / "tools/gfxrecon-gui-live.exe")
        environment["GFXRECON_GUI_LIVE_WORKDIR"] = str(unpacked / "samples/test-res")
        if (unpacked / "samples/indexed-cube.gfxr").is_file():
            environment["GFXRECON_GUI_MESH_CAPTURE"] = str(unpacked / "samples/indexed-cube.gfxr")
        if (unpacked / "samples/mip-depth-stencil.gfxr").is_file():
            environment["GFXRECON_GUI_SUBRESOURCE_CAPTURE"] = str(unpacked / "samples/mip-depth-stencil.gfxr")
        if args.verify_android: environment["GFXRECON_GUI_CAPTURE_DEVICE"] = args.verify_android
        from test_workflow import registered_layer
        with (build / "packaged-workflow.log").open("w", encoding="utf-8") as log:
            with registered_layer(True, unpacked / "tools/layer/VkLayer_gfxreconstruct.json"), registered_layer(True,unpacked/'tools/validation/VkLayer_khronos_validation.json'):
                tested = subprocess.run([str(unpacked / "gfxrecon_gui_tests.exe"), "--test"], cwd=unpacked,
                                        env=environment, stdout=log, stderr=subprocess.STDOUT, timeout=600)
        if tested.returncode:
            raise ValueError(f"Packaged GUI capture/replay workflow failed (see {build / 'packaged-workflow.log'})")
        print("Extracted ZIP: file hashes and app startup/shutdown passed", flush=True)
        checksum = temporary / (ARCHIVE + ".sha256")
        checksum.write_text(sha256(archive_path) + "  " + ARCHIVE + "\n", encoding="ascii")
        publish([(stage, target), (archive_path, out_dir / ARCHIVE),
                 (checksum, out_dir / checksum.name)], temporary, out_dir)
    print(f"Portable distribution: {target}\nRelease ZIP: {out_dir / ARCHIVE}\nSHA-256: {out_dir / checksum.name}", flush=True)


if __name__ == "__main__":
    from build import main
    raise SystemExit(main(["package", *sys.argv[1:]]))
