## Context

The project currently captures Android Vulkan workloads through GFXReconstruct and exposes GUI/CLI workflows over shared core services. RenderDoc's Android capture and replay APIs are powerful but unsuitable as the boundary for this product: its Python bindings require a version-specific runtime, and its target-control/remote-server session is long-lived. The user has already encountered unreliable device connections with that approach and prefers finite commands with durable artifacts.

A device probe on an unrooted Xiaomi running Android 16 established that:

- `com.example.gles` is debuggable and launches with `--graphics-api gles`.
- It uses OpenGL ES 3.2 on Adreno 840.
- `am set-debug-app -w`, `adb forward ... jdwp:<pid>`, and a JDWP `Runtime.load()` successfully inject an ARM64 shared object.
- A small xhook-based agent intercepted real `eglSwapBuffers` and `glDrawElements` calls over thousands of frames without crashing the app.
- Current apitrace 14.0 EGL tracer sources build for Android ARM64 with NDK r26 and static libc++; only `libdl`, `libz`, `libm`, and `libc` are required.
- Loading the stock tracer through `Runtime.load()` opens its Snappy trace stream but does not intercept app calls by itself. A valid, complete game `.trace` has not yet been produced.

This change therefore introduces a new backend boundary: a finite, bounded capture job using a small native agent and apitrace's serializer. Existing Vulkan/GFXReconstruct workflows remain unchanged.

## Goals / Non-Goals

**Goals:**

- Deliver a distributable CLI command whose success is a validated `.trace` artifact plus machine-readable job metadata.
- Use JDWP only for early, short-lived injection; close it before recording begins.
- Make the native agent autonomous after injection, with on-device frame/time bounds, flushing, finalization, and completion evidence.
- Cover direct ELF imports, `dlsym`/`eglGetProcAddress` lookups, and late-loaded modules.
- Preserve and restore device state through conflict-aware journals.
- Reuse proven project infrastructure for ADB, per-serial locking, process execution, cancellation, staging, hashing, and JSON errors.
- Gate first-release success on a parseable trace with verified nonzero GL/frame call counts from a small GLES test app.

**Non-Goals:**

- GUI capture controls, app UI navigation, or game-specific login automation.
- RenderDoc Python/C++ remote-server integration, RenderDoc `.rdc` support, or a persistent target-control connection.
- Offline GLES call/state indexing, shader/source inspection, resource readback, mesh preview, GPU counters, or diagnostic overlays.
- On-device or host-side frame replay in the first release.
- Root access, arbitrary APK repackaging, signature changes, or GPU debug-layer settings.
- Feature parity with Vulkan/GFXReconstruct inspection.
- Making `eglGetProcAddress`, `dlsym`, or PLT hooking alone the acceptance criterion.

## Decisions

### Decision 1: Finite job instead of a persistent capture session

The CLI SHALL expose one bounded command, conceptually `capture android-gles`, that performs preflight, launch, injection, bounded recording, finalization, retrieval, validation, and cleanup before returning. It SHALL emit the project's existing single-JSON-document contract and documented exit codes.

**Rationale:** This matches the GFXReconstruct CLI workflow, removes a long-lived connection as a failure point, and gives agents a deterministic artifact.

**Alternatives considered:** Wrapping RenderDoc's Python API or rebuilding RenderDoc to expose its C++ API. Both retain its remote-control/session architecture or add a large dependency merely to use its injection.

### Decision 2: Native JDWP loader, not Python in the distributed runtime

The host SHALL implement the small JDWP handshake, lifecycle breakpoint, `Runtime.exec()` staging copy, and `Runtime.load()` invocation in the compiled CLI/core. It SHALL launch with `am set-debug-app -w`, wait for an early `Application.onCreate` event, and use `Activity.onResume` only as a documented fallback.

**Rationale:** The protocol is bounded and already proven. A native implementation avoids PYD/Python version coupling and produces a self-contained distribution.

**Alternatives considered:** Shipping loli_profiler's `jdwp-shellifier.py` as a subprocess; rejected because it adds an external Python dependency and asynchronous process lifecycle.

### Decision 3: JDWP is a loader, not the capture transport

After `Runtime.load()` succeeds, the CLI SHALL close the JDWP channel. The agent SHALL receive its output path, frame/time bound, flush interval, and completion path before or during load and SHALL record without host supervision.

**Rationale:** Device debug connections can be lost for unrelated reasons. An autonomous agent can finish and leave a durable completion record even if the host reconnects.

**Alternatives considered:** A target-control socket like RenderDoc or a malloc-profiler-style TCP stream; rejected as unnecessary long-lived state for bounded capture.

### Decision 4: Use apitrace's tracer as a serializer, with a custom Android bridge

The on-device agent SHALL combine:

1. A generated EGL/GLES wrapper and trace writer derived from a pinned apitrace version.
2. Android ARM64 build settings with static C++ runtime.
3. A `JNI_OnLoad` initialization entry point.
4. Full generated PLT/GOT hook registration from the tracer's export table.
5. Explicit `dlsym` and `eglGetProcAddress` interception that returns tracer wrappers for requested GL/egl symbols.
6. `dlopen`/`android_dlopen_ext` notifications and hook refresh for late-loaded modules.
7. A custom frame/time bounded finalizer.

**Rationale:** apitrace already generates thousands of correct GL call signatures, argument serializers, context tracking, and a compressed trace format. The missing part is Android-native symbol delivery and bounded lifecycle, not a new trace format.

**Alternatives considered:**

- **Custom GLES serializer from scratch:** highest correctness risk and unnecessary duplication.
- **Stock apitrace Linux binary via `Runtime.load()`:** fails on non-Android C++ runtime and does not patch callers.
- **Historical apitrace 7.1 Android branch:** old NDK/SDK and APK assumptions, with no modern validation.
- **RenderDoc interceptor/capture engine:** large codebase and persistent transport; its hook concepts are useful but importing the engine is not warranted.

### Decision 5: Two-level symbol interception

The agent SHALL patch both `.rel.plt`/`.rela.plt` jump slots and `.rel.dyn`/`.rela.dyn` GLOB_DAT/ABS relocations for all relevant loaded caller modules, with RELRO-safe `mprotect`. It SHALL additionally intercept dynamic symbol lookup so function pointers acquired after the initial patch still resolve to tracer wrappers.

**Rationale:** Device probes showed direct `glDrawElements` calls can be PLT-hooked, while Unreal also resolves many GL and EGL extension entry points dynamically. PLT-only coverage would silently produce incomplete traces.

**Alternatives considered:** Full function-entry assembly interception/trampolines, as used by RenderDoc's optional interceptor-lib. More invasive and not required for the first milestone.

### Decision 6: Explicit completion and validation gate

The agent SHALL write `complete.json` only after the trace is flushed and closed. It SHALL record call count, frame count, bytes, SHA-256, tool/version, agent/version, ABI, package, serial, output path, and failure code. The host SHALL reject a file containing only a trace header and SHALL verify with an official pinned apitrace tool before publishing.

**Rationale:** The current probe reached a valid two-byte Snappy header without recording calls. Injection success, library load, or file creation MUST NOT be reported as a successful capture.

**Alternatives considered:** Publishing on process exit or relying on file size; both can accept truncated or empty traces.

### Decision 7: Capability-gated new backend identity

Imported GLES traces and CLI results SHALL carry explicit backend, API, and supported-capability fields. The first release SHALL report `capture` and `trace_validation` support only; unavailable GUI inspection features SHALL produce stable `unsupported_capability` errors.

**Rationale:** Existing analysis models are Vulkan/GFXReconstruct-specific. Reusing them for GLES traces would produce misleading empty or fabricated data.

**Alternatives considered:** Extending the existing `Capture` model with GLES fields; deferred until a dedicated GLES parser exists.

### Decision 8: Recovery follows existing device-lock and journal patterns

Every job SHALL hold the per-serial host lock, journal prior debug-app state and any changed properties before mutation, use app-private staging paths, and restore owned state on success, failure, timeout, or cancellation. Recovery SHALL be conflict-aware across CLI restarts.

**Rationale:** The existing Android Vulkan workflow already has tested patterns for journals, device locks, and staged publication.

**Alternatives considered:** Ad hoc ADB cleanup; rejected because interrupted JDWP launches can leave the app waiting for a debugger.

## Risks / Trade-offs

- [Partial GLES call coverage from dynamic lookup or vendor libraries] → Treat full generated symbol registration and `dlsym`/`eglGetProcAddress` coverage as mandatory; validate call/frame counts on small GLES APKs and the target game before release.
- [apitrace's upstream Android support is removed and its generated wrappers assume `LD_PRELOAD`] → Pin the source version, maintain a documented Android build patch, and vendored generated sources; isolate the bridge behind a small capability-tested module.
- [Large traces and game performance overhead] → Bound frames/bytes/time, support periodic flush and early stop, and publish measured overhead; do not enable full-game recording as the default.
- [Early injection before `libUE4.so` is loaded] → Register hooks against module-name patterns, refresh on `dlopen`, and verify context-creation calls are present in the output.
- [JDWP port conflict or another debugger attached] → Allocate a bounded port range, validate handshake errors, and fail with a stable `jdwp_unavailable` code without leaving the app paused.
- [App exits or restarts before finalization] → Treat missing `complete.json` as failure; retain private staging and logs for diagnosis; never publish partial traces.
- [Device-specific linker namespaces or non-debuggable targets] → Preflight checks for debuggability, ABI, and `run-as` access; fail with human-actionable errors and no APK modification.
- [Host replay of Android EGL traces is not guaranteed] → Scope first release to trace capture and parse validation; add replay as a separate capability with its own acceptance test.
- [Stale `dlerror()` or unresolved JNI symbols from `Runtime.load()`] → Validate every `dlsym` result explicitly before hook registration; do not infer success from a non-null library handle alone.
- [Unloading hooks is unreliable on Android] → Finalize by process-scoped bounded capture and closure; do not promise live unhook/restore while the app keeps running.

## Migration Plan

1. Land the CLI command and schemas in a disabled or capability-gated state.
2. Add the Android agent build behind an explicit CMake option and pin the apitrace-derived generator version.
3. Validate the agent against a small debuggable GLES APK on ARM64 Android 10+ devices.
4. Validate against `com.example.gles` launched with the existing `--graphics-api gles` command line, using bounded capture only.
5. Enable the command in distribution packages with bundled ARM64 agent binaries and checksums.
6. Keep Vulkan/GFXReconstruct capture unchanged; no data migration is required.
7. Roll back by disabling the capability flag and removing the new command from the CLI registry; existing captures and settings remain valid.
8. If an on-device agent fails finalization, the CLI removes only its owned staging files and restores the journaled debug state; application data is untouched.

## Open Questions

- Which pinned apitrace version and license-compatible source layout should be vendored for reproducible generated wrappers?
- Should the first release bundle ARM64 only, or also ARM32 agents for older test APKs?
- Which official host-side apitrace command provides the strongest deterministic `.trace` validation on Windows and Linux without requiring replay?
- What maximum frame count, duration, and byte limit should be defaults for the sample game?
- Should command-line launch presets be supplied generically, or integrated with external tools such as `launch automation` through a configurable launch hook?
