## Why

Android OpenGL ES inspection cannot currently be automated through a stable, distributable, finite CLI. RenderDoc's headless API requires a version-matched Python/PYD runtime and a long-lived remote control session, both of which conflict with this project's GFXReconstruct-style one-command/artifact workflow. Device probes have now shown that short-lived JDWP injection plus a native on-device agent is viable on an unmodified debuggable game running OpenGL ES 3.2 on Android 16.

## What Changes

- Add a finite Android OpenGL ES capture workflow exposed through the existing CLI's JSON/exit-code contract.
- Add a versioned native capture agent that is injected early through JDWP, records GLES calls autonomously, and finalizes a bounded `.trace` on-device.
- Add a small JDWP launch/injection adapter written in native code; Python is not required in the distributed runtime.
- Add generated EGL/GLES interception with PLT/GOT coverage, plus `dlsym`, `eglGetProcAddress`, and late `dlopen` handling.
- Add frame/time-bounded recording, periodic flushing, completion status, trace retrieval, integrity validation, and host-side parse verification.
- Add recovery and cleanup for debug-app state, JDWP port forwarding, injected libraries, and temporary device files.
- Add explicit capability reporting so unsupported inspection, replay, resource, and shader features return stable errors rather than being implied by a GLES trace.
- Limit the first release to a separately named, visibly scoped GLES capture workflow; do not claim parity with Vulkan/GFXReconstruct inspection.

## Capabilities

### New Capabilities
- `android-gles-capture-cli`: finite CLI commands, preflight, bounded capture parameters, machine-readable results, cancellation, timeouts, and recovery.
- `android-gles-agent-injection`: native JDWP injection, early lifecycle loading, symbol interception, agent configuration, and device-state restoration.
- `android-gles-trace-artifact`: on-device finalization, completion evidence, host retrieval, integrity and format validation, and explicit capability metadata.

### Modified Capabilities
None. Existing GUI capture behavior, Vulkan/GFXReconstruct replay, and the generic CLI output contract retain their current requirements; this change adds a new backend surface without changing those contracts.

## Impact

- Extends `src/cli` with a new backend command family and shared preflight/error handling.
- Adds an independent GLES capture implementation under `src/capture` or a similarly isolated backend module; reuses ADB, device locking, process execution, journaling, and recovery helpers.
- Adds a buildable Android ARM64 native agent and generated apitrace-derived EGL/GLES serializer sources as a vendored or explicitly versioned build dependency.
- Adds host-side trace validation using a distributable apitrace tool; no Python/PYD, RenderDoc remote server, root access, GPU debug-layer settings, or APK repackaging is required.
- Adds CLI and device-fake tests for the complete bounded job, plus an optional real-device smoke test against a small GLES APK.
- Does not modify the existing game, existing project working-tree changes, or the current Vulkan/GFXReconstruct capture path.
- Leaves GUI integration, offline GLES call/state inspection, frame replay, shader editing, resource readback, mesh inspection, and GPU counters out of scope for this change.
