# Live Vulkan diagnostics on Android

This experimental tool lets you find a graphics pipeline in a running app, change
its fragment output and compare screenshots without recording a trace. It uses
an Android Vulkan layer and a standalone Python controller. Building the desktop
inspector or modifying the app is unnecessary.

Use your own debuggable ARM64 app on an authorized Android 10+ ARM64 test
device. The app must actually use Vulkan, run under the primary Android user
and render in the main process named after its package. The tool assumes one
Vulkan instance, one rendering device and one controller. Exit other GPU tools
before starting. Run commands one at a time.

**Starting restarts the app.** The controller temporarily installs a layer APK
and changes the Android GPU debug settings. Stopping terminates the app, restores
the settings it changed and uninstalls the matching layer APK. Keep the session
directory until cleanup succeeds.

## Build the layer

From this directory, run the following with Python 3.9+, a JDK on PATH (including
`keytool`), Android SDK Platform 35, Build Tools 35.0.0 and NDK r27d.
Replace each path with the corresponding installed SDK directory or file.

```sh
python3 build.py --ndk /path/to/ndk/27.3.13750724 --build-tools /path/to/build-tools/35.0.0 --android-jar /path/to/platforms/android-35/android.jar --output /path/to/live.apk
```

The build uses an ephemeral local signing key, verifies the APK signature and
16 KiB native library alignment, and prints the APK SHA-256. Use that exact APK
for the session. Each build gets a new signing key. The desktop packages and
existing Android capture layer are unchanged.

## Run a session

Put the SDK's `adb` on PATH or pass `--adb /path/to/adb` before the subcommand.
Replace SERIAL with a device from `adb devices -l` and PACKAGE with your app ID.
Choose a **new** directory for `--session`. Reuse that directory for all commands
in this run. Only install a layer you built or verified independently.

```sh
python3 live.py --session run1 start --serial SERIAL --package PACKAGE --apk /path/to/live.apk --confirm
python3 live.py --session run1 info
python3 live.py --session run1 pipelines
```

Navigate to the scene you want to inspect and run `pipelines` again. It samples
for about a second. Choose a row with `editable: true`, a positive `sample_count`
and the desired mode in `views`. Replace IDENTITY below with the complete
`identity` value from that row. Pipeline numbers are local to a process. The
identity also carries the session and PID to reject stale selections.

```sh
python3 live.py --session run1 frame --output before.png
python3 live.py --session run1 mode solid --identity IDENTITY --color "#ff00bf"
python3 live.py --session run1 info
python3 live.py --session run1 frame --output applied.png
python3 live.py --session run1 reset
python3 live.py --session run1 frame --output restored.png
python3 live.py --session run1 stop --confirm
```

Wait for a new present and check the actual image after applying or resetting.
The controller accepts one active rule. Reset it before selecting another mode.
Screenshots use the device display and require the target in the foreground.
Choose unused output names. Keep screenshots and session files private.

| View | Fragment output |
| --- | --- |
| `solid` | Opaque RGB from `--color "#RRGGBB"` |
| `tint` | Blend in 60% of the specified RGB and retain the original alpha |
| `program_id` | Identify the selected pipeline with GLES palette slot 1 |
| `uv` | Red and green UV gradients repeating eight times per unit |
| `uv_density` | Derivative-based checker with a target of 16 pixels per cell and amber for constant coordinates |

## Recovery and interpretation

If a command is interrupted, keep the same device connected. Inspect `info`
before retrying a change. Run `python3 live.py --session run1 recover --confirm`
to clean up an interrupted session. Recovery checks the device, PID, settings,
app session marker and installed APK as applicable. On a conflict, inspect the
session file and resolve ownership before retrying. Never clear other tools'
debug settings. If no frames appear, check that the game selected Vulkan and
inspect `adb -s SERIAL logcat -s GFXRECON_VK` and Android Vulkan loader logs.

- The layer publishes status at successful presents, at most once per 200 ms.
  Acknowledgement means the rule was processed. It affects subsequent pipeline
  binds in newly recorded command buffers. Previously recorded buffers may keep
  their old bindings. Check `frame`, `rules`, `counters.draws_replacement` and
  `counters.build_failures` together.
- Counters measure recording of draw, indexed draw and their indirect variants.
  Each intercepted command counts once, regardless of indirect draw count or
  queue submissions. A screenshot's frame is the status read after capture.
- Editable pipelines use a conventional render pass, vertex and fragment
  `main` stages, and direct fragment stores of a float32 vec4 at location 0.
  The layer copies supported pipeline state and retains original shader words.
  Unknown extension chains, specialization and expired render passes or layouts
  disable editing. Other outputs, descriptor bindings and discard are retained.
  UV views require a direct vec2 input used as a texture coordinate. When there
  are multiple candidates, the lowest input location wins.
- The sample tracks up to 4,096 pipelines, 16,384 command buffer bindings and
  shader modules up to 4 MiB each. It keeps variants alive until their source
  pipeline is destroyed. The cap is 12 variants per pipeline and 64 per device.
  Compiling variants and collecting samples adds overhead. Avoid timing
  comparisons with diagnostics enabled.

## Tests

`python3 -m unittest -v test_live` uses a fake device and requires no Android
tools. For shader tests, install Clang and SPIRV-Tools on PATH. Run the command
below from this directory in Bash. It assembles the included fragment fixture,
generates every view and validates each result for Vulkan 1.1. You can append
absolute paths to compatible fragment modules from your own app.

```sh
BIN="$PWD/../../build/live-test/bin" OUT="$PWD/../../build/live-test/out" bash test-shader.sh
```
