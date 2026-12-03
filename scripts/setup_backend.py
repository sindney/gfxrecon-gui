"""Build pinned GFXReconstruct dependencies and write machine-local tool paths."""
import argparse
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def run(args, **kwargs):
    subprocess.run([str(arg) for arg in args], check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('target', choices=['host', 'android'])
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
