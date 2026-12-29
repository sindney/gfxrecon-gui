"""Build pinned GFXReconstruct dependencies and write machine-local tool paths."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]

# The D3D12 tool set is staged into two directories so one key names one directory:
# the four executables (plus the Agility SDK runtime beside the replay binary) and
# the three capture libraries that a session places beside the target executable.
# They must stay separate: gfxrecon-replay.exe imports d3d12.dll and dxgi.dll, so
# capture proxies sharing its directory would be loaded instead of the real runtime.
D3D12_EXECUTABLES = ['info', 'convert', 'extract', 'replay']
D3D12_CAPTURE_LIBRARIES = ['d3d12', 'dxgi', 'd3d12_capture']


def run(args, **kwargs):
    subprocess.run([str(arg) for arg in args], check=True, **kwargs)


def stage_d3d12(build, config):
    """Copy the built D3D12 tools and capture libraries into their own directories and verify them."""
    tools = build / 'd3d12-tools'
    capture = build / 'd3d12-capture'
    tools.mkdir(parents=True, exist_ok=True)
    capture.mkdir(parents=True, exist_ok=True)
    for name in D3D12_EXECUTABLES:
        executable = build / 'tools' / name / config / ('gfxrecon-' + name + '.exe')
        shutil.copy2(executable, tools / executable.name)
    # AgilitySDK.cmake and InstallDXC.cmake stage these beside the replay binary.
    shutil.copytree(build / 'tools' / 'replay' / config / 'D3D12', tools / 'D3D12', dirs_exist_ok=True)
    # DXC is optional; a rebuild without it must not leave the previous copy behind.
    dxc = build / 'tools' / 'replay' / config / 'dxcompiler.dll'
    if dxc.is_file():
        shutil.copy2(dxc, tools / 'dxcompiler.dll')
    elif (tools / 'dxcompiler.dll').is_file():
        (tools / 'dxcompiler.dll').unlink()
    for name in D3D12_CAPTURE_LIBRARIES:
        library = build / 'layer' / name / config / (name + '.dll')
        shutil.copy2(library, capture / library.name)

    expected = [tools / ('gfxrecon-' + name + '.exe') for name in D3D12_EXECUTABLES]
    expected += [capture / (name + '.dll') for name in D3D12_CAPTURE_LIBRARIES]
    expected.append(tools / 'D3D12' / 'D3D12Core.dll')
    missing = [str(path) for path in expected if not path.is_file()]
    if missing:
        raise SystemExit('D3D12 backend build did not produce: ' + ', '.join(missing))
    version = subprocess.run([str(tools / 'gfxrecon-replay.exe'), '--version'], check=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True).stdout
    if 'D3D12' not in version:
        raise SystemExit('The D3D12 replay binary does not list D3D12 among its compiled features:\n' + version)
    return tools, capture


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('target', choices=['host', 'host-d3d12', 'android'])
    parser.add_argument('--config', default='Release', choices=['Release', 'Debug'])
    parser.add_argument('--sdk-root', type=Path)
    parser.add_argument('--java-home', type=Path)
    parser.add_argument('--shader-bin', type=Path)
    parser.add_argument('--parallel', type=int, default=8)
    parser.add_argument('--gles', action='store_true', help='Build the GLES tools from the pinned apitrace submodule')
    parser.add_argument('--apitrace-source', type=Path, help='Override the pinned apitrace checkout used for GLES tools')
    parser.add_argument('--apitrace-validator', type=Path, help='Optional pinned apitrace 14.0 Windows validator')
    args = parser.parse_args()
    source = ROOT / 'thirdparty/gfxreconstruct'
    run(['git', '-C', source, 'submodule', 'update', '--init', '--depth', '1',
         'external/Vulkan-Headers', 'external/SPIRV-Headers'])
    local_path = ROOT / 'local-tools.json'
    config = json.loads(local_path.read_text(encoding='utf-8')) if local_path.exists() else {}
    validation=ROOT/'thirdparty/validation-binaries/windows'
    if (validation/'VkLayer_khronos_validation.json').is_file():config['validation_layer']=str(validation)
    if args.shader_bin:
        for name, executable in [('compiler', 'glslangValidator'), ('disassembler', 'spirv-dis'),
                                 ('assembler', 'spirv-as'), ('validator', 'spirv-val')]:
            config[name] = str(args.shader_bin.resolve() / (executable + ('.exe' if os.name == 'nt' else '')))
    if args.target == 'host':
        build = ROOT / 'build-tools'
        have_sample = os.name == 'nt' and Path(config.get('compiler', '')).is_file()
        hook = 'validation_targets.cmake' if have_sample else 'backend_gui.cmake'
        local_path.write_text(json.dumps(config, indent=2) + '\n', encoding='utf-8')
        platform_args = ['-A', 'x64', '-DCMAKE_CXX_FLAGS=/utf-8'] if os.name == 'nt' else ['-DCMAKE_BUILD_TYPE=' + args.config]
        run(['cmake', '-S', source, '-B', build, *platform_args, '-DD3D12_SUPPORT=OFF',
             '-DGFXRECON_ENABLE_OPENXR=OFF', '-DGFXRECON_TOCPP_SUPPORT=OFF',
             '-DGFXRECON_INCLUDE_TEST_APPS=' + ('ON' if os.name == 'nt' else 'OFF'), '-DBUILD_WERROR=OFF',
             '-DCMAKE_PROJECT_GFXReconstruct_INCLUDE='+str(ROOT/'cmake'/hook)])
        run(['cmake', '--build', build, '--config', args.config, '--parallel', args.parallel,
             '--target', 'gfxrecon-info', 'gfxrecon-convert', 'gfxrecon-extract', 'gfxrecon-replay', 'gfxrecon-optimize',
             'VkLayer_gfxreconstruct_json'] + (['gfxrecon-test-launcher'] if os.name == 'nt' else []) + (['gfxrecon-gui-live'] if have_sample else []))
        for name in ['info', 'convert', 'extract', 'replay', 'optimize']:
            directory = build / 'tools' / name
            if os.name == 'nt': directory /= args.config
            config[name] = str(directory / ('gfxrecon-' + name + ('.exe' if os.name == 'nt' else '')))
        config['layer'] = str(build / 'layer' / args.config if os.name == 'nt' else build / 'layer')
        from write_replay_capability import write_capability
        write_capability(config['replay'])
    elif args.target == 'host-d3d12':
        if os.name != 'nt':
            parser.error('host-d3d12 requires Windows x64 with the MSVC toolchain and Windows SDK 10.0.26100.0')
        build = ROOT / 'build-tools-d3d12'
        # The capture-control bridge is shared with the Vulkan layer, so the three capture
        # libraries and the four tools come from one build. The Vulkan replay patches are
        # not applied: this tool set is used only for D3D12 captures.
        run(['cmake', '-S', source, '-B', build, '-A', 'x64', '-DCMAKE_CXX_FLAGS=/utf-8',
             '-DCMAKE_SYSTEM_VERSION=10.0.26100.0', '-DD3D12_SUPPORT=ON', '-DGFXRECON_AGS_SUPPORT=OFF',
             '-DGFXRECON_ENABLE_OPENXR=OFF', '-DGFXRECON_TOCPP_SUPPORT=OFF',
             '-DGFXRECON_INCLUDE_TEST_APPS=OFF', '-DBUILD_WERROR=OFF',
             '-DCMAKE_PROJECT_GFXReconstruct_INCLUDE=' + str(ROOT / 'cmake' / 'backend_gui_d3d12.cmake')])
        run(['cmake', '--build', build, '--config', args.config, '--parallel', args.parallel,
             '--target', 'gfxrecon-info', 'gfxrecon-convert', 'gfxrecon-extract', 'gfxrecon-replay',
             'd3d12', 'dxgi', 'd3d12_capture'])
        tools, capture = stage_d3d12(build, args.config)
        config['d3d12_tools'] = str(tools)
        config['d3d12_capture'] = str(capture)
        # Written only after a verified build, so a failed run leaves the previous keys intact.
        local_path.write_text(json.dumps(config, indent=2) + '\n', encoding='utf-8')
        print('Configured D3D12 tool paths:', config['d3d12_tools'], config['d3d12_capture'])
        return
    else:
        if not args.sdk_root or not args.java_home:
            parser.error('android requires --sdk-root and --java-home (JDK 17 or compatible)')
        android = source / 'android'
        (android / 'local.properties').write_text('sdk.dir=' + args.sdk_root.resolve().as_posix() + '\n', encoding='utf-8')
        env = dict(os.environ, JAVA_HOME=str(args.java_home.resolve()))
        # Native app-private transfer uses run-as and requires debuggable APKs.
        variant = 'assembleDebug'
        run([android / ('gradlew.bat' if os.name == 'nt' else 'gradlew'), ':test_launcher:' + variant, ':replay:' + variant,
             '-Parm64-v8a', '-PDisableOpenXR', '--init-script', ROOT / 'scripts/android_native_activity.init.gradle',
             '--console=plain'], cwd=android, env=env)
        config['adb'] = str(args.sdk_root.resolve() / 'platform-tools' / ('adb.exe' if os.name == 'nt' else 'adb'))
        config['replay_apk'] = str(android / 'tools/replay/build/outputs/apk/debug/replay-debug.apk')
        config['test_apk'] = str(android / 'test/test_apps/launcher/build/outputs/apk/debug/test_launcher-debug.apk')
        from build_counter_producer import build_counter_producer
        producer = ROOT / 'build-tools/android/gpu-counter-producer'
        build_counter_producer(args.sdk_root / 'ndk/26.3.11579264', producer)
        config['gpu_counter_producer'] = str(producer)
        from build_artifact_transport import build_artifact_transport
        artifact_transport = ROOT / 'build-tools/android/gfxrecon-artifact-transport'
        build_artifact_transport(args.sdk_root / 'ndk/26.3.11579264', artifact_transport)
        config['artifact_transport'] = str(artifact_transport)
        from write_replay_capability import write_capability
        write_capability(config['replay_apk'])
        if args.gles or args.apitrace_source:
            from build_gles_agent import APITRACE_SOURCE, build
            apitrace_source = args.apitrace_source or APITRACE_SOURCE
            agent = ROOT / 'build-tools/android/libgles-agent.so'
            build(args.sdk_root / 'ndk/26.3.11579264', apitrace_source,
                  ROOT / 'build-tools/android-gles', agent, None)
            config['gles_agent'] = str(agent)
            from build_gles_retrace import build as build_retrace
            retrace = ROOT / 'build-tools/android/gfx-gles-retrace'
            build_retrace(args.sdk_root / 'ndk/26.3.11579264', apitrace_source,
                          ROOT / 'build-tools/android-gles-retrace', retrace)
            config['gles_retrace'] = str(retrace)
            from build_gles_index import build as build_index
            indexer = ROOT / ('build-tools/gfx-gles-window-index.exe' if os.name == 'nt' else 'build-tools/gfx-gles-window-index')
            build_index(apitrace_source, ROOT / 'build-tools/gles-window-index', indexer)
            config['gles_index'] = str(indexer)
        if args.apitrace_validator:
            config['apitrace'] = str(args.apitrace_validator.resolve())
    local_path.write_text(json.dumps(config, indent=2) + '\n', encoding='utf-8')
    print('Configured tool paths:', local_path)


if __name__ == '__main__':
    main()
