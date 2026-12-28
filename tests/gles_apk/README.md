# ARM64 Android GLES APK fixture

A small, debuggable, pure-`NativeActivity` GLES2 app for real-device capture
acceptance tests. It contains no Java bytecode, Gradle, or network dependencies.
The APK is ARM64-only and declares `minSdk 24` / `targetSdk 34`; the NDK target
for the compiled library is API 24 (`aarch64-linux-android24`).

## What the app does

`tests/gles_apk/main.cpp` uses the NDK
`android_native_app_glue` event loop to:

1. Create an EGL display, GLES2 config/context, and a window surface.
2. Create a program and VBO, then set explicit state: viewport, clear color and
   depth, depth test/function, blend function, scissor disabled, vertex array,
   and active program.
3. Issue **three** `glDrawArrays(GL_TRIANGLES, 0, 3)` calls per frame with
   different uniform colors, followed by `eglSwapBuffers`.
4. Target ~60 FPS and continue indefinitely while the activity is visible. A
   status log explicitly notes the passing of the 10-second minimum animation
   window; the loop does not self-terminate. Touch input is ignored.
5. Set `FLAG_KEEP_SCREEN_ON` so an unattended device does not sleep during a
   capture window.
6. Log startup, EGL/GL errors, and periodic `frame/draw/swap` counters under
   logcat tag `GlesFixture`.

The optional launch modes `--args density` and `--args density-indexed`
draw the same two triangles in a 64 × 64 viewport, using `glDrawArrays`
and `glDrawElements` respectively. The tiny triangle overlaps two 16-pixel
tiles and its projected Y values fall between pixel-center rows. The live
acceptance script compares the device's captured positions with the
exact saved-draw reference and checks that the fixture image is restored.

Launch with `--args palette` to draw a grid with 32 separately linked programs.
Run `scripts/gles_live_acceptance.py --palette` to verify the palette, selected
solid and tint colors, custom stages, and fixed and adaptive checkerboards.
The first five tiles include stretched, low-range and constant UVs. The script
records PNGs and rule legends for visual review.

Run `scripts/gles_live_acceptance.py --inspect` to verify the reported varying
interfaces, inheritance from a fragment shader with multiple inputs, and grouped
varying differences after an incompatible override.

Run `scripts/gles_live_acceptance.py --textures` to verify GPU-sampled ASTC and
RGBA8 texture previews and trigger a frame capture with a live shader edit active.
Run `scripts/gles_live_acceptance.py --replace-texture` to verify the full-size
export, PNG and ASTC replacement, rejection of a mismatched upload, and restoration
while a shader edit is active.
Run `scripts/gles_live_acceptance.py --texture-batch` to verify concurrent
overrides, selective clearing and rollback for conflicting and invalid batches.
Run `scripts/gles_live_acceptance.py --inventory` to exercise a 320-program
draw grid alongside a one-shot program and a bind-only program. The test pages
the overflow, checks indirect draw accounting, and applies a rule to a program
outside the ordinary first page.
Run `scripts/gles_live_acceptance.py --draw-fbo` to verify framebuffer scoping.
The fixture shares a single program bind across the scene, offscreen
post-process and final composite draws. It uses a uniform array for clip
coordinates, and checks that a scoped zero-strength tint preserves the scene.
The direct and indexed density modes use the same array dependency.

Run the same acceptance script with `--inspect` to check live shader reflection and source export.
The test checks four distinct sampler types and their texture units, saves original GLSL, and
applies a custom tint wrapper that calls the original fragment function.

## Files

| Path | Purpose |
| --- | --- |
| `tests/gles_apk/AndroidManifest.xml` | NativeActivity manifest; `android:debuggable="true"`, `android:hasCode="false"`, `android.app.lib_name=gles_fixture` |
| `tests/gles_apk/main.cpp` | EGL/GLES2 setup, state, draws, continuous swaps, logging |
| `tests/gles_apk/res/values/strings.xml` | App label resource |
| `tests/gles_apk/build.sh` | Complete offline build: NDK clang, aapt2/aapt, keytool, zipalign, apksigner |
| `tests/gles_apk/debug.keystore` | Local debug signing key (store/key password `android`, alias `gles-fixture-debug`) |
| `tests/gles_apk/gles-fixture-arm64.apk` | Built, zipaligned, signed APK |
| `build-tools/gles-apk/` | Scratch objects, unsigned/aligned intermediates, and `build.log` |

## Build

From Git Bash (or another POSIX shell on Windows):

```bash
bash tests/gles_apk/build.sh
```

Defaults:

```text
ANDROID_SDK_ROOT=/path/to/android-sdk
ANDROID_NDK_ROOT=/path/to/android-sdk/ndk/26.3.11579264
BUILD_TOOLS_VERSION=34.0.0
platform=android-34
```

To use build-tools 36.0.0:

```bash
BUILD_TOOLS_VERSION=36.0.0 bash tests/gles_apk/build.sh
```

The script compiles `android_native_app_glue.c` with NDK `clang` and `main.cpp`
with NDK `clang++` for `aarch64-linux-android24`, links `libEGL.so`,
`libGLESv2.so`, `libandroid.so`, and `liblog.so`, and statically links the C++
runtime so no extra `.so` is required. It compiles resources with `aapt2`,
links the APK skeleton, adds `lib/arm64-v8a/libgles_fixture.so` with `aapt`,
generates a PKCS12 debug keystore with `keytool` if absent, runs
`zipalign -p -f 4`, signs with `apksigner` (v1/v2/v3, v4 disabled), and finally
runs `apksigner verify`, `aapt list`, `aapt dump badging`, and `sha256sum`.

## Exact install / launch commands

For real-device acceptance, connect an ARM64 Android device with USB
debugging enabled and a GLES2-capable display, then from Git Bash:

```bash
ADB="$ANDROID_SDK_ROOT/platform-tools/adb.exe"
APK="tests/gles_apk/gles-fixture-arm64.apk"
PACKAGE="com.gfxrecon.glesfixture"
ACTIVITY="android.app.NativeActivity"

"$ADB" devices
"$ADB" install -r -t --no-incremental "$APK"
"$ADB" shell am force-stop "$PACKAGE"
"$ADB" shell am start -W -n "$PACKAGE/$ACTIVITY" \
    -a android.intent.action.MAIN \
    -c android.intent.category.LAUNCHER
"$ADB" logcat -s GlesFixture:V threaded_app:V
```

Launcher-only equivalent:

```bash
"$ADB" shell monkey -p "$PACKAGE" -c android.intent.category.LAUNCHER 1
```

Useful checks while the app is visible:

```bash
"$ADB" shell dumpsys activity activities | grep -i glesfixture
"$ADB" shell dumpsys SurfaceFlinger --latency \
    "SurfaceView - $PACKAGE/$ACTIVITY"
"$ADB" shell pidof "$PACKAGE"
```

Expected logcat breadcrumbs include `EGL initialized`, `EGL surface ready`,
`GL state set`, `Fixture ready`, and repeated status lines with increasing
`frames`, `draws`, and `swaps`. After 10 seconds, look for
`Minimum 10-second animation window passed; continuing`. To stop:

```bash
"$ADB" shell am force-stop "$PACKAGE"
```

## Verification performed without a device

The built APK was verified locally with SDK build-tools 34.0.0:

```bash
BUILD_TOOLS="$ANDROID_SDK_ROOT/build-tools/${BUILD_TOOLS_VERSION:-34.0.0}"
AAPT="$BUILD_TOOLS/aapt.exe"
APKSIGNER="$BUILD_TOOLS/apksigner.bat"
ZIPALIGN="$BUILD_TOOLS/zipalign.exe"
APK="tests/gles_apk/gles-fixture-arm64.apk"

"$AAPT" dump badging "$APK"
"$AAPT" dump xmltree "$APK" AndroidManifest.xml
"$APKSIGNER" verify --verbose --print-certs --min-sdk-version 24 "$APK"
"$ZIPALIGN" -c -p -v 4 "$APK"
"$AAPT" list -v "$APK"
sha256sum "$APK"
```

Results:

* Package: `com.gfxrecon.glesfixture`
* Launchable activity: `android.app.NativeActivity`
* `application-debuggable` and `android:debuggable=true` in the compiled manifest
* `sdkVersion:'24'`, `targetSdkVersion:'34'`, `uses-gl-es: '0x20000'`,
  `native-code: 'arm64-v8a'`
* `meta-data android.app.lib_name` resolves to `gles_fixture`
* `apksigner verify`: `Verifies`; v2 and v3 true at the declared minSdk 24.
  v1 JAR signature files are present (verifiable with
  `--min-sdk-version 23`), but Android 24+ uses v2/v3 directly.
* `zipalign -c -p -v 4`: all entries aligned; verification successful
* `aapt list -v`: `AndroidManifest.xml`, `resources.arsc`,
  `lib/arm64-v8a/libgles_fixture.so`, and the three v1 signing files
* ELF is `ELF64 / AArch64`, has debug sections and exports
  `ANativeActivity_onCreate` plus `android_main`; imports `eglCreateContext`,
  `eglCreateWindowSurface`, `eglMakeCurrent`, `glDrawArrays`, `glClear`,
  `glViewport`, `glUseProgram`, and `eglSwapBuffers`.
The fixture has also passed real-device GLES capture, frame replay, and on-demand cancellation and recovery checks.
