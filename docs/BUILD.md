# Build and test

## Windows

Use Visual Studio 2022 with C++/Windows SDK support, CMake 3.24+, Git and Python 3.10+.

```powershell
git submodule update --init --recursive
cmake -S . -B build -A x64
cmake --build build --config Release --parallel 8
ctest --test-dir build -C Release --output-on-failure
```

Executables are in `build/Release`. SDL3 is the default backend; configure
`-DIMGUI_TEMPLATE_OS_LAYER=SFML` for the alternative. Native macOS builds and
app/CLI ZIP packaging are also supported below.

## macOS

Use Xcode Command Line Tools, CMake 3.24+, Ninja, Git and Python 3.10+.
The default SDL3 backend builds native app bundles and a console CLI:

```sh
git submodule update --init --recursive
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 8
ctest --test-dir build -C Release --output-on-failure
```

The executables are `build/gfxrecon-cli` and
`build/gfxrecon-gui.app/Contents/MacOS/gfxrecon-gui`. The GUI bundles include
the captures used by **File > Samples** and an `.icns` generated from
`assets/app-icon.png`. App resources and bundled tools live in `Contents/Resources`.
GUI and CLI settings, sessions and caches share
`~/Library/Application Support/GFXReconstruct Inspector`; `--settings-dir DIR`
overrides that location. They do not modify the signed app bundle.

macOS builds fetch the pinned astcenc 5.7.0 universal release, verify its archive
SHA-256, and copy the native executable into the app and `build/tools/astcenc`.
For offline builds, configure `-DGFXRECON_ASTCENC_MACOS_ZIP=/path/to/astcenc-5.7.0-macos-universal.zip`.
The distribution includes ASTC decoding and includes ADB when its path is
configured in `local-tools.json`. Saved GUI tool paths override bundled defaults;
an empty saved path disables that tool until changed in **Settings > Tools and devices**.

For sample decoding, shader compilation and local GPU replay, install the
[LunarG Vulkan SDK for macOS](https://vulkan.lunarg.com/sdk/home#mac)
with MoltenVK and build the pinned host tools. Local replay requires the Vulkan
loader and driver; this build does not bundle them. The full SDK is the
supported way to obtain them for this development setup. The GUI and offline
inspection do not require a local Vulkan runtime, and replaying on an Android
device does not require Vulkan on the host Mac. Set `VULKAN_SDK` to its
`macOS` directory, then run:

```sh
export VULKAN_SDK="$HOME/VulkanSDK/1.4.363.0/macOS"
export GFXRECON_VULKAN_LIBRARY_PATH="$VULKAN_SDK/lib/libvulkan.dylib"
export VK_DRIVER_FILES="$VULKAN_SDK/share/vulkan/icd.d/MoltenVK_icd.json"
python3 scripts/setup_backend.py host --shader-bin "$VULKAN_SDK/bin"
```

The setup script records host tool paths in ignored `local-tools.json`.
The explicit loader path also survives launches through Apple's system Python,
which strips `DYLD_LIBRARY_PATH` from its environment.
For host-only testing, set its `adb` entry to an empty string to disable device
discovery. macOS replay rebinds captured allocations to the local GPU's memory
requirements; captures can still require unavailable GPU features or extensions.
Live application capture remains Windows/Android only.

Run the real GUI sample checks without selecting a device or capturing a game:

```sh
python3 scripts/test_workflow.py --capture samples/windows-triangle.gfxr \
  --mesh-capture samples/indexed-cube.gfxr \
  --indirect-capture samples/indirect-triangles.gfxr \
  --screenshot .sessions/macos/inspector.png
build/gfxrecon-cli dump --capture samples/indexed-cube.gfxr --out .sessions/macos/cube-dump
build/gfxrecon-gui.app/Contents/MacOS/gfxrecon-gui --open samples/indexed-cube.gfxr
```

GUI tests require an interactive macOS desktop. The sample workflow covers
frame/draw replay, shader compile/apply/reset, indexed input and post-VS mesh
preview, and indirect draw visualization. Android captures can be decoded
offline; Android replay tests remain opt-in.

## Replay/capture tools

Offline inspection can use converted data without a replay target. Capture,
shader compilation and replay need configured tools. `gfxrecon-cli doctor`
reports availability. Machine-local paths belong in ignored `local-tools.json`.

Build the pinned host backend, specifying the directory with `glslangValidator`,
`spirv-as`, `spirv-dis` and `spirv-val`:

```powershell
python scripts/setup_backend.py host --shader-bin "PATH_TO_SHADER_TOOLS"
python scripts/setup_validation.py
```

### Direct3D 12 capture and replay (Windows x64)

Build the separate pinned tool set with MSVC and Windows SDK 10.0.26100.0:

```powershell
python scripts/setup_backend.py host-d3d12 --parallel 16
```

The setup command writes `d3d12_tools` and `d3d12_capture` to `local-tools.json`.
The former contains the converter, extractor, info and replay tools with the
Agility SDK in `D3D12/`; the latter contains only the three capture proxies.
Do not place the proxies beside `gfxrecon-replay.exe`. The Vulkan tool set is
unchanged. For offline Windows packaging, pass both directories in the release
`--tools-config`; the packager verifies bundled discovery from a clean extraction.

### Desktop OpenGL capture and replay

On macOS, build the native CGL wrapper and glretrace from the pinned apitrace
checkout. The build uses Xcode, CMake, Ninja and Python.

```sh
git submodule update --init --recursive thirdparty/apitrace
python3 scripts/build_apitrace_macos.py
```

Set `apitrace` in **Settings > Tools and devices** or `local-tools.json` to the
executable printed by the script. Its default location is
`build-tools/apitrace-macos/build/apitrace`. Keep the sibling `glretrace` and
`wrappers/gfxrecon-cgltrace.dylib` in place. Build for the target app's
architecture with `--arch arm64` or `--arch x86_64` when it differs from the host.
Use a development build that permits dyld interposition. The patched retracer
runs Cocoa calls on the main thread and preserves recorded CGL context switches.

On Windows, extract the full [apitrace 14.0 release](https://github.com/apitrace/apitrace/releases/tag/14.0)
for the target app's architecture. Point `apitrace` to the extracted
`bin/apitrace.exe` and keep `bin/glretrace.exe` and
`lib/wrappers/opengl32.dll` in the extracted layout. The Inspector's bundled
Android GLES validator executable can read traces. The full archive provides
the desktop WGL wrapper and retracer. To inspect draw attachments, textures,
GLSL, pipeline state and input geometry, build the Inspector's WGL retracer in
a Visual Studio developer shell for the same architecture:

```powershell
git submodule update --init --recursive thirdparty/apitrace
python scripts/build_apitrace_desktop.py
```

Use the resulting `glretrace.exe` beside `bin/apitrace.exe` in the extracted
desktop distribution. For runtime sessions, copy the Inspector-built
`wrappers/opengl32.dll` and `opengl32.dll.capabilities.json` to the distribution's
`lib/wrappers` directory or configure `desktop_gl_wrapper` with its full path.
Keep the macOS wrapper and its capability descriptor together as well.

To verify live capture using the SDK-independent OpenGL fixture, build
`gfxrecon_desktop_gl_fixture` with the default SDL3 backend and run
`python scripts/verify_desktop_capture.py --cli <cli> --gui <gui> --fixture <fixture> --gfxr samples/indexed-cube.gfxr --tools local-tools.json`.
This verifies two runtime captures, application survival, direct GUI opening,
and frame and draw replay with a texture created at startup. On Windows,
`--vulkan-exe` and `--vulkan-cwd` also run the session against the Vulkan
workload and replay its result.

The Windows GUI integration test accepts `GFXRECON_GUI_OPENGL_FIXTURE` pointing
to a JSON file with `executable`, `directory`, `arguments`, `frames`, `execution`,
and `fragment` fields. Use an app that exits after a fixed number of frames, a
zero-based draw execution greater than zero, and replacement fragment GLSL that
changes the center pixel. Configure `apitrace` in the test settings and run
`gfxrecon_gui_tests.exe --test` with `GFXRECON_GUI_TEST_FILTER` set to
`Windows OpenGL capture replay and shader edit`. To exercise Pipeline without
recording again, set `GFXRECON_GUI_OPENGL_TRACE` to an existing `.trace`,
`GFXRECON_GUI_OPENGL_CALL` to a draw call with a fragment shader, and use the
`Windows OpenGL shared pipeline` filter instead.

## Android device capture and replay

Using compatible prebuilt APKs requires:

- [Android SDK Platform-Tools](https://developer.android.com/tools/releases/platform-tools)
  for the host OS (`adb`); Android Studio and the NDK are not needed to use them.
- A Vulkan-capable Android device with GPU debug-layer loading support. Enable
  USB or wireless debugging, authorize this host, and unlock the phone.
- Our compatible **debug replay APK**, matching the device ABI. It includes the
  capture layer and must remain debuggable for app-private file transfer.
- For capture, a **debuggable Vulkan target app**; this workflow uses `run-as`
  and cannot capture arbitrary non-debuggable production APKs.
- Host `gfxrecon-convert`/`gfxrecon-extract` for inspection, plus shader tools when
  editing shaders. A local macOS Vulkan runtime is unnecessary for device replay.

Configure `adb` and `replay_apk` in **Settings > Tools and devices** or `local-tools.json`.
Use **Settings > Tools and devices > Capture environment** to select a device,
probe support and install the replay APK. **File > Capture application** offers
device/app selection and launch/recording controls. The sample APK (`test_apk`) is only needed for the
bundled Android test workload. Validation layers are only needed when enabling
validation. Replay still depends on GPU/extension compatibility; use the original
capture device when possible.

### Android capture setup

For this workflow, the target APK must be **debuggable** and actually use Vulkan
for the scene being captured. A game supporting both Vulkan and OpenGL ES must
be running its Vulkan renderer. The target process and capture layer must have
matching ABIs; the bundled Android APKs use `arm64-v8a`. This setup loads the layer
from a separate APK, supported on Android 10 and newer.

1. Connect an authorized, unlocked phone with USB or wireless debugging enabled.
2. Configure `adb` and `replay_apk` in **Settings > Tools and devices**, then use
   **Capture environment > Install replay APK**. The replay APK supplies `VK_LAYER_LUNARG_gfxreconstruct`;
   installing only the target app or test sample is insufficient. The test sample
   APK is optional when capturing your own app.
3. Open **File > Capture application**. It selects the first ready connected phone
   independently of replay-device history; choose another device if needed, enter
   or select the target app, and click **Launch**. The inspector checks `run-as`,
   configures the GPU debug layer and capture output, and restarts the target so
   the layer loads before Vulkan initialization. For on-demand capture, navigate
   to the scene and trigger recording after arming.
   Missing prerequisites open a focused setup dialog; a successful check proceeds
   to launch without wizard pages. **Probe** is optional. Timing, arguments,
   frame counts/ranges and the Windows working directory are shown inline.
4. Use **Capture** when ready and **End session** to finish any recording and
   restore its journaled settings. End session asks whether to close the app:
   **Yes** closes it, **No** leaves it running. End session stays available while
   the app runs, allowing a later Yes answer. The title-bar X only hides controls;
   closing the question with its X cancels the end request. After an interrupted
   session, use the recovery controls or CLI `capture restore`.

The target normally needs no embedded GFXReconstruct library, SDK integration,
or storage permission changes. Captures go into its private `files/` directory
and are retrieved through `run-as`. Android also supports a manifest opt-in,
`com.android.graphics.injectLayers.enable`, for external layer loading; this is
unnecessary for an already debuggable app and does not replace the inspector's
`run-as` requirement. See [Android's external-layer conditions](https://developer.android.com/ndk/guides/graphics/validation-layer#enable-app).

### Android 11+ package visibility shortcut

Android 11+ can hide an installed layer APK from the target's Vulkan loader.
Install the **replay/layer APK** with `--force-queryable` to make it visible without
rebuilding each target APK. **Settings > Tools and devices > Capture environment >
Install replay APK** adds
this flag on Android 11+; use that button again if the replay APK was previously
installed with a plain `adb install`.

Manual equivalent from the extracted Windows distribution:

```powershell
.\tools\adb.exe -s SERIAL install --force-queryable -g -t -r .\tools\android\replay-debug.apk
```

On Android 10, omit `--force-queryable`. Accept any installation confirmation on
the phone. GFXReconstruct's [Android instructions](https://github.com/LunarG/gfxreconstruct/blob/dev/USAGE_android.md#android-11-and-newer)
also note that some devices require repeating the installation for visibility
to take effect.

If you control the target's manifest, declaring the layer package inside
`<manifest>` is an alternative to that install flag, not a requirement to do both:

```xml
<queries>
    <package android:name="com.lunarg.gfxreconstruct.replay" />
</queries>
```

### Android capture troubleshooting

| Symptom | Check or action |
| --- | --- |
| `run-as` says the target is not debuggable | Install a debuggable build of the target; a profileable-only build is insufficient for this workflow. |
| `Debug layer app ... not installed` even though the replay APK is present | Reinstall the replay APK through the GUI or with `--force-queryable` on Android 11+, then restart/arm the target again. |
| `VK_ERROR_LAYER_NOT_PRESENT` | Check the replay APK installation/visibility and that its native layer ABI matches the target process. |
| App runs but no capture is produced | Confirm Vulkan is active and capture was armed before the app restarted; inspect the capture log and `adb logcat -s gfxrecon vulkan`. |
| Capture remains at “waiting for the game's next frame” | Update the inspector and reinstall its current replay APK through setup. Older layer builds can stop writing the file log after repeated Vulkan initialization. Current builds preserve that log and also read game-scoped logcat events; inspect `capture-events.log`, `layer.log`, and `layer-logcat.log`. A missing start event reports a timeout. |
| `fopen ... permission denied` after manual configuration | Choose an app-writable capture path. The inspector normally chooses private storage; external paths can require separate permissions. |

Successful layer initialization logs `Initializing GFXReconstruct capture layer`.
Keep the capture session's logs and settings journal when diagnosing a failure.
Starting a trimmed capture writes existing GPU resources before recording the
requested frames. This can pause a large game for several seconds and produce
a large file even for a short frame range. A file's existence or stable size
alone does not establish completion; the inspector requires a recording-finished
event before importing it.

The backend's repeated file-logger initialization regression can be checked
separately from game capture:

```powershell
cmake --build build-tools --config Release --target gfxrecon_capture_logging_test
.\build-tools\Release\gfxrecon_capture_logging_test.exe .sessions\capture-logging-test.log
```

Create `.sessions` first if it does not exist. The test writes the supplied new
log file and checks that both probe-instance and renderer-instance messages survive.

### Building Android APKs

Building the Android APKs from source additionally requires:

- JDK 17 and Android SDK command-line tools, with accepted SDK licenses.
- SDK Platform **34** and NDK **26.3.11579264**, pinned in
  `thirdparty/gfxreconstruct/android/gradle.properties`.
- SDK Build-Tools ([AGP 9.2 uses **36.0.0**](https://developer.android.com/build/releases/agp-9-2-0-release-notes)) and CMake/Ninja for native builds.
  Gradle is supplied by the checked-in wrapper; Android Studio is optional.

```sh
python3 scripts/setup_backend.py android --sdk-root "PATH_TO_ANDROID_SDK" --java-home "PATH_TO_JDK_17"
```

The script uses `gradlew` and `adb` on macOS/Linux, and their Windows equivalents
on Windows. It builds arm64 debug replay/sample APKs and records their paths;
installing them and running device checks are separate steps. Device checks
can also use compatible prebuilt debug APKs. APK compilation on
this Mac has not been validated; the real-device workflow was tested using APKs
already installed on the connected phone, with their hashes recorded locally.

The generated Android sample manifest also declares visibility of the replay
package. This is an alternative when the replay APK was installed manually;
your own target can use the Android 11+ install shortcut above without adding
a manifest query.

The same unprivileged ARM64 helper launches Adreno and Mali OEM Perfetto counter
producers. Build it and configure `gpu_counter_producer` to the output path; keep
the generated `.capabilities.json` beside it:

```sh
python3 scripts/build_counter_producer.py --ndk-root PATH_TO_ANDROID_NDK --output build-tools/android/gpu-counter-producer
```

Counter availability requires runtime discovery and successful sample emission.
No root or GPU clock changes are needed. See [Mali acceptance evidence](MALI_COUNTERS.md)
for the tested device, clock handling, and reproducible checks.

To exercise the real GUI capture/replay workflow on an authorized, unlocked
device with `adb`, `replay_apk` and `test_apk` explicitly configured:

```sh
python3 scripts/test_workflow.py --android SERIAL --screenshot .sessions/android/inspector.png
```

This installs the configured replay/sample APKs, checks cancelled capture
restoration, records the sample and exercises inspection and shader replay.
Add `--use-installed-apks` when compatible replay/sample APKs are already installed
and installation requires on-device confirmation; capture, restoration and replay
checks still run.
Validation is a separate opt-in replay check; review its reported errors even
when the capture/replay workflow completes successfully.

## Public regression samples

The checked-in samples are triangle, indexed cube and indirect triangles:

```powershell
python scripts/test_workflow.py --capture samples/indexed-cube.gfxr
```

`verify_mesh.py`, `verify_draw_visualization.py` and `verify_secondary.py` generate
or reuse public Vulkan fixtures for focused checks. Tests run the real GUI through
ImGui Test Engine; ImGui errors and ID conflicts fail acceptance. Generated
captures/evidence stay under ignored `.sessions/` and build directories.

`verify_android_readback.py --help` describes an opt-in check that full Android
draw inspection retrieves all referenced vertex/index/uniform buffer files.

## Package

The Windows release and macOS release with ADB require the owned scrcpy
frame-sink bundle. For existing checkouts, run `git submodule sync -- thirdparty/scrcpy`,
then `git submodule update --init thirdparty/scrcpy` to check out the pinned client
fork. Build the adapter with `scripts/build_scrcpy_frame_sink.py` (see `--help`). Set
`scrcpy_frame_sink` in `local-tools.json` to the resulting **directory**, not an
executable or an upstream scrcpy installation. The packagers stage the helper
under `tools/scrcpy`, verify the matching server and Windows DLL hashes, copy
license materials, and probe the helper from a clean PATH. The macOS path
also requires a static-FFmpeg relink kit. GUI development runs can stage the
same helper, server, and runtime libraries beside the executable under
`tools/scrcpy` (under `Contents/Resources/tools/scrcpy` on macOS).

On macOS, after configuring the host tools above:

```sh
python3 scripts/build.py release
```

This builds and tests the Release targets, then creates
`dist/gfxrecon-gui/gfxrecon-gui.app`, the `dist/gfxrecon-gui/gfxrecon-cli` launcher,
`dist/gfxrecon-gui-macos-arm64.zip` (or `x86_64` for an Intel build), and its
`.sha256` checksum. `python3 scripts/build.py package` reuses an existing build.
The app contains the logo, native host/shader tools, samples and licenses. ADB
and Android APKs are included only when explicitly configured; no device is
queried during packaging. Set `apitrace` in `local-tools.json` to bundle the
[native macOS OpenGL tools](#desktop-opengl-capture-and-replay). For Android GLES
replay, configure `gles_retrace` and `gles_index` with the built tools and
their adjacent capability files before packaging.

Verification extracts the ZIP outside the repository, checks file hashes,
executable permissions and signatures, and runs CLI decode/shader checks and
GUI/Launch Services startup with a clean PATH. When the explicit
`GFXRECON_VULKAN_LIBRARY_PATH` environment variable is supplied, it also verifies
frame and full-draw replay for all three desktop samples. Verification results
are in `build/packaged-macos-verification.json` and
`build/packaged-macos-workflow.log`.

macOS builds are ad-hoc signed for local testing and are not notarized. The ZIP
preserves app structure and executable permissions; its companion `.sha256`
file and the package's `build-info.json` record archive and file hashes.

From the extracted macOS distribution folder, open `gfxrecon-gui.app` or run
`./gfxrecon-cli --help`. **File > Samples** opens the four bundled captures.
For CLI inspection:

```sh
./gfxrecon-cli info --capture gfxrecon-gui.app/Contents/Resources/samples/indexed-cube.gfxr
```

The Vulkan runtime remains external. For local GPU replay, configure the SDK
environment described in [macOS setup](#macos), then launch:

```sh
./gfxrecon-gui.app/Contents/MacOS/gfxrecon-gui
```

Offline inspection and shader tools work without the Vulkan runtime. Host tools
resolve from the bundle; **Settings > Tools and devices** and CLI `--tools FILE` allow manual
overrides. GUI and CLI share settings, sessions and caches in
`~/Library/Application Support/GFXReconstruct Inspector`; `--settings-dir DIR`
selects another location. Keep the signed app bundle intact.

For device use, see [Android prerequisites](#android-device-capture-and-replay).
Check `build-info.json` to see whether ADB and the Android APKs are included.

On Windows:

```powershell
python scripts/build.py release
```

This builds, tests and verifies an extracted ZIP with a clean PATH. Results are
`dist/gfxrecon-gui`, the ZIP and its checksum. To bundle desktop OpenGL, set
`apitrace` to `bin/apitrace.exe` in the full Windows x64 apitrace 14.0 archive and
set `glretrace` to the `glretrace.exe` built by `scripts/build_apitrace_desktop.py`
in `local-tools.json` or the file passed to `--tools-config`. The packager takes
the session wrapper from that build or the explicit `desktop_gl_wrapper` path.
The extracted
distribution will discover these bundled tools automatically. When preserving an
installation's sessions/settings, package to a separate staging destination first:

```powershell
python scripts/build.py package --output-dir .sessions/release-stage/gfxrecon-gui
```

Keep the staging destination short on Windows: bundled SPIR-V tools can reject
shader paths longer than 259 characters inside the extracted verification copy.

## Source map

| Directory | Responsibility |
| --- | --- |
| `src/analysis` | Indexes, state, dump schema, resource decoding |
| `src/replay`, `src/capture` | Shared services and provenance |
| `src/gui`, `src/cli` | Workspace panels; headless commands/help/JSON |
| `src/tests`, `tests` | Native, GUI and packaging tests |
| `cmake` | Build-copy patches for the pinned replay backend |

Keep submodules pinned. Backend changes are applied to generated copies through
CMake; do not edit vendored replay sources in place.

### Android artifact compression helper

`python scripts/build_artifact_transport.py --ndk-root /path/to/ndk --output build-tools/android/gfxrecon-artifact-transport`
builds the ARM64 helper and its hash-bound capability file. The helper and host
use the same pinned LZ4 source. `--lz4-source DIR` supports an existing source
checkout for offline builds. `scripts/setup_backend.py android` also builds it.
### Android GLES capture agent (optional, capability-gated)

Initialize the apitrace fork and its dependencies before building the GLES tools.
The Inspector pins the exact fork commit in the `thirdparty/apitrace` submodule
and records the branch and upstream 14.0 base in `dependencies.json`.

```sh
git submodule update --init --recursive thirdparty/apitrace
python scripts/build_gles_agent.py --ndk-root /path/to/ndk/26.3.11579264
```

The script verifies the fork commit and nested dependency pins, stages a build
copy, generates the EGL/GLES hook and dispatch bindings, adds the agent sources
owned by this repository (`gles_agent`, `gles_hook_profile`,
`gles_live_diagnostics`, `gles_live_rules`) to the staged copy, and emits a
SHA-256-bound `.capabilities.json`. The manifest declares
`live_shader_diagnostics_protocol` (currently 2), hook profiles, built-in live
views, rule and palette limits, color controls, and custom shader stages.
Separate capability fields advertise triangle density, program inspection,
texture inspection and replacement, full-size texture exports, draw inventory
paging, and draw-framebuffer scoping.
Live requests require matching host and agent protocol versions. The Windows package smoke test
runs `doctor gles --operation live_shader_diagnostics` against the bundled agent.
The build uses NDK r26, `arm64-v8a`,
`android-26`, and `c++_static`; only public Android `liblog/libdl/libz/libm/libc`
are linked. GUI, CLI, X11, Waffle, tests and retrace features are disabled for
this target. Python is a build-time generator only; the distributed runtime has
no Python/PYD, RenderDoc, APK repackaging or root dependency.

Build the owned Android replay runner from the same pinned checkout:

```sh
python scripts/build_gles_retrace.py --ndk-root /path/to/ndk/26.3.11579264
```

Configure `gles_retrace` alongside `gles_agent` and `apitrace`. The runner uses
our EGL pbuffer platform and procedure resolver with the pinned apitrace reader
and generated callbacks. `setup_backend.py android --gles ...` builds
both. Windows release packaging verifies and bundles both Android binaries and
their capability sidecars; neither needs Python/PYD or RenderDoc at runtime.
The build also emits a development-only `<runner>-parser-tests` binary containing
pure parser, shader-provenance and checkpoint-inventory contracts. The separate
development-only `<runner>-fixture-merge` coalesces adjacent reference draws into
explicitly derived multi-draw regression fixtures; it is never required by
capture/replay or packaged as a runtime tool. Hardware extension support is
validated separately. The replay reader patches preserve normal trace
semantics while recycling short-lived nodes and storing float arrays contiguously.
The packaged runner supports resident checkpoints and full-history replay.
Standalone checkpoint tooling is tracked in the
[portable-state change](../openspec/changes/android-gles-portable-state/proposal.md).
`--lto` preserves the verified upstream ThinLTO default; `--no-lto` explicitly
disables it for a controlled experiment. The pinned upstream CMake previously
overrode the command-line OFF setting, so the earlier reported on/off comparison
did not establish a benefit from toggling LTO. The builder now controls that
upstream setting and reports the actual choice. The substantial remaining cost is
reconstructing full startup history; complete checkpoints remain unfinished.

Build the optional native host window indexer from the same pinned source:

```powershell
python scripts/build_gles_index.py
```

Configure `gles_index` to the generated `build-tools/gfx-gles-window-index.exe`
(without `.exe` on other hosts). `setup_backend.py android --gles ...`
also builds/configures it. It scans startup records once without allocating their
argument values, then fully decodes the requested frame window. CLI and GUI use
the same converter and index cache. Pending/out-of-order boundary calls fall back
to full decoding. The source trace and device replay history remain intact.
Packaging includes the optional executable and checksum capability sidecar when
configured; Python is build/test tooling only. Native file-format tests run with
`GFXRECON_GLES_WINDOW_INDEX` set to the executable.

The host validator is pinned apitrace 14.0 `apitrace.exe` (SHA-256
`c22c5f546fd258f363cb84a095eba85dacd4b0fe8b57e8948b15e75ef3a38a46`) with
`apitrace info --dump-frames`. Configure `gles_agent` and `apitrace` in
`local-tools.json`; release packaging hash-checks both and bundles their
capability sidecars and licenses. Capture is enabled with the verified agent and
validator. `doctor gles --operation frame_replay` checks the owned Android runner;
replay additionally requires a self-contained trace or full startup history.
See [CLI GLES capture](CLI.md#android-gles-finite-capture)
for the job contract and diagnostics.

Configure `artifact_transport` in `local-tools.json` to include it in a release;
the GUI and CLI resolve the bundled copy automatically. Devices do not need a new
replay APK. A missing, unsupported or unavailable helper uses raw transfers.

The shared inspector uses the same Pipeline and Shader rendering code for OpenGL ES. Runners with `program_sources_protocol: 1` accept trace-bound source companions, using exact driver binary identities and device definitions from the capture. Save As preserves the companion.
