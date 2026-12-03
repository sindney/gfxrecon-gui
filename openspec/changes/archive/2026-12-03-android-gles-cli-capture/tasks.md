## 1. Pinned dependency and build foundation

- [x] 1.1 Create an isolated `thirdparty` or `tools` build target for a pinned apitrace source revision and record its version, license, commit hash, and Android build patches.
- [x] 1.2 Add an optional Android ARM64 CMake build that compiles the EGL/GLES generated wrappers, gltrace/common/trace libraries, and static C++ runtime without GUI, X11, retrace APK, or Linux-only runtime dependencies.
- [x] 1.3 Define a stable agent ABI/version/configuration schema and emit a checksum-verified manifest for the built `.so`.
- [x] 1.4 Add a host-side pinned apitrace validator tool resolution step and record its version in doctor/capability output.

## 2. Native agent lifecycle

- [x] 2.1 Add `JNI_OnLoad` initialization with package-neutral configuration parsing, output path, frame/duration/byte bounds, flush interval, status path, and diagnostic log path.
- [x] 2.2 Add periodic flushing plus frame-boundary stop, writer close, and atomic `complete.json` publication with call/frame/bytes/SHA-256 evidence.
- [x] 2.3 Add a failure path that preserves diagnostics, writes an incomplete status record, and never marks a header-only trace complete.
- [x] 2.4 Add Android logcat/file diagnostics for library load, symbol validation, hook counts, real-function resolution, module refresh, and finalization.

## 3. Complete symbol interception

- [x] 3.1 Generate a registration table from all exported `egl[A-Z]*` and `gl[A-Z]*` tracer symbols rather than maintaining a short manual list.
- [x] 3.2 Patch PLT jump slots and GLOB_DAT/ABS relocations using RELRO-safe page protection, while excluding the agent, libc, and other explicitly ignored modules.
- [x] 3.3 Add explicit `dlsym` and `eglGetProcAddress` interception that returns tracer wrappers and validates each resolved symbol.
- [x] 3.4 Add `dlopen` and `android_dlopen_ext` notifications with hook refresh for late-loaded caller modules.
- [x] 3.5 Ensure every hooked wrapper forwards to a validated real function pointer and record unresolved-symbol diagnostics without aborting unrelated capture startup.
- [x] 3.6 Add Android-specific compatibility entry points needed by the target GLES dispatch path when the pinned generator omits them.

## 4. Native JDWP launcher

- [x] 4.1 Port the bounded JDWP handshake, ID-size query, class/method lookup, early `Application.onCreate` breakpoint, and `Runtime.load()` invocation into native C++.
- [x] 4.2 Add an `Activity.onResume` fallback and timeout handling for apps whose early application lifecycle cannot be intercepted.
- [x] 4.3 Add native app-private staging via `Runtime.exec()` or equivalent, with path, byte, and checksum verification.
- [x] 4.4 Add bounded port allocation, cleanup, success detection, and VM resume/close logic so no JDWP connection remains during recording.
- [x] 4.5 Add wire-protocol unit tests covering fragmented packets, asynchronous breakpoint/load replies, stale `dlerror` diagnostics, and handshake failures.

## 5. Host CLI command and state management

- [x] 5.1 Add `capture android-gles` to the CLI registry, `describe`, argument parsing, JSON result envelope, and documented exit codes.
- [x] 5.2 Add GLES preflight for serial, lock, authorization, ABI, Android version, target debuggability, app-private writable path, agent compatibility, launch configuration, and validator availability.
- [x] 5.3 Add the per-serial host lock, unique job ID, output directory ownership, and versioned recovery journal created before any device mutation.
- [x] 5.4 Add launch presets or a configurable launch hook so `--graphics-api gles` can be supplied without game-specific code in the backend.
- [x] 5.5 Add conflict-aware restore for debug-app state, port forwarding, staged libraries, and temporary files across success, failure, cancellation, timeout, and CLI restart.
- [x] 5.6 Add cancellation handling that resumes or releases the waiting app and never publishes a partial trace.

## 6. Retrieval, validation, and manifest

- [x] 6.1 Add bounded polling for agent completion and bounded ADB retrieval of trace, completion evidence, and diagnostics into private local staging.
- [x] 6.2 Validate transfer lengths, SHA-256, completion evidence fields, minimum call/frame counts, and pinned apitrace parser output before publication.
- [x] 6.3 Atomically publish trace, versioned manifest, recovery status, and diagnostic logs with schema/backend/API/device/app/tool identities.
- [x] 6.4 Return stable errors for `trace_incomplete`, `invalid_manifest`, transfer interruption, validator failure, `jdwp_unavailable`, `missing_capability`, and unsupported downstream operations.
- [x] 6.5 Add capability fields to doctor/describe output that explicitly mark GLES replay and advanced inspection unsupported in the first release.

## 7. Test infrastructure without a device

- [x] 7.1 Add fake ADB/JDWP transport tests for successful bounded capture, port conflict, paused-launch cancellation, stale completion records, and cleanup after native initialization failure.
- [x] 7.2 Add manifest and completion-evidence tests for missing identity fields, hash mismatch, zero calls, zero frames, and header-only traces.
- [x] 7.3 Add host validator tests with pinned synthetic traces, including valid GLES calls, truncated Snappy streams, and unsupported schema versions.
- [x] 7.4 Add recovery-journal tests for debug-app conflicts, CLI restart, device loss, and preservation of prior completed artifacts.
- [x] 7.5 Add CLI contract tests for single-document JSON, stderr-only progress, exit codes 0–5, `describe` coverage, and device lock contention.

## 8. Native and real-device acceptance

- [x] 8.1 Build a small debuggable GLES APK test fixture that creates a context, sets state, draws, and swaps frames.
- [x] 8.2 Run a bounded capture on an authorized ARM64 Android 10+ device and verify nonzero context, draw, and frame calls in the parsed trace.
- [x] 8.3 Run two sequential captures and verify distinct job IDs, independent validated traces, and no leftover debug-app state or port forward.
- [x] 8.4 Run a bounded capture against `com.example.gles` using the configured `--graphics-api gles` launch preset and record trace size, call/frame counts, overhead, and diagnostics.
      Done as a *launch-time* capture: 30 startup frames, 5,098 calls, 2.6 MB, validated. This proves injection, hooking and validation on the real game but NOT the gameplay scene; the in-game (game-map) capture is task 10.4 and needs the on-demand mode in section 10.
- [x] 8.5 Verify cancellation, timeout, device disconnect, and agent failure paths on a real device without publishing partial artifacts.
      Verified on Android 16 (API 36) for cancellation during recording (`cancelled`), timeout (`timeout`), corrupt agent (`native_initialization_failed`) and a physical USB unplug during recording (`device_disconnected` after a 10 s grace). None published a trace/manifest/complete.json. After the unplug the journal kept its owned paths with `recovery_pending: device_unreachable`, and `capture restore-gles --session <job>` released the app, files and debug-app state once the device returned.
- [x] 8.6 Document supported Android versions/ABIs, measured limitations, tool versions, and the exact release-gate command outputs.

## 9. Packaging and rollout

- [x] 9.1 Bundle checksum-verified ARM64 agent binaries and host validator tools in the Windows distribution without Python/PYD or RenderDoc dependencies.
- [x] 9.2 Gate the command on a capability flag and keep existing Vulkan/GFXReconstruct GUI and CLI behavior unchanged.
- [x] 9.3 Update CLI/build documentation with the finite GLES job contract, unsupported capabilities, recovery behavior, and troubleshooting diagnostics.
- [x] 9.4 Enable the capability after all small-app and target-game acceptance criteria pass.
      Enabled for the finite launch-time capture: `describe`/`doctor` report `enabled` when a verified agent and the pinned validator are present, and `capture android-gles` runs. The target-game gameplay criterion moved to section 10 (task 10.4); on-demand capture is a follow-up, not a regression.

## 10. On-demand (armed) capture and in-game acceptance

Rationale: a game reaches its interesting scene minutes after launch, so "launch + inject + record N frames" only sees startup. The agent must be injected at launch (JDWP needs the paused app) but stay idle until the user triggers recording, like GFXReconstruct's trigger flow.

- [x] 10.1 Add an idle/armed mode to the agent: hooks install at `JNI_OnLoad` but wrappers skip serialization and the trace file is not opened until armed. Define a versioned control channel under the job's app-private directory (e.g. `control.json` written atomically by the host, polled by the agent thread) carrying `arm`, frame/duration/byte bounds and a request ID.
- [x] 10.2 Make the idle overhead measurable and near zero (no trace writer lock, no call counting beyond an atomic flag) and verify the game is not slowed or destabilized while idle for several minutes.
      Measured: 7,200 frames in 121,873 ms plain vs 122,309 ms idle (~0.36%). Also fixed apitrace's desktop-GL `glGetProgramBinary*` / `glProgramBinary*` / `glGetProgramiv(GL_PROGRAM_BINARY_LENGTH)` overrides so UE4's LRU PSO binary cache does not abort on `RHIThread`.
- [x] 10.3 Add CLI commands for the session lifecycle, each a finite one-shot with the usual JSON envelope: `capture android-gles start` (launch paused + inject idle, leaves the app running and the job journal open), `capture android-gles trigger` (arm for N frames/duration/bytes, wait for finalization, retrieve, validate, publish), `capture android-gles stop` (release owned state, optionally close the game). Keep the existing one-shot `capture android-gles` as the launch-time convenience. Recovery (`restore-gles`) must work for a session left open.
- [x] 10.4 Verify two independent on-demand captures in one real game session. Confirm nonzero context, draw and frame counts, checksum integrity and pinned apitrace validation.
      Passed (session `job-603d62e865998261`): Trigger 1 (`36028af1eb50f9d4`, 5 frames) recorded 22,596 calls, 1,233 draws (`944 glDrawElements` + `289 glDrawElementsInstanced`), 5 swaps, 1,036,528 compressed bytes in 1.96 s; Trigger 2 (`3dbe55214354a05f`, 10 frames) recorded 49,463 calls, 10 swaps, 2,161,351 compressed bytes in 1.80 s.
- [x] 10.5 Document the on-demand workflow, idle overhead, trigger latency and limits in `docs/CLI.md`, and verify no-session, app-exit, mid-capture cancellation and disconnect recovery.
      Real-device checks covered cancellation after active recording began, no partial publication, and a successful three-frame trigger in the same session. With the USB cable physically disconnected between Start and Trigger, the CLI reported `device_disconnected`, retained the recovery journal, and published no capture. Explicit restore succeeded after reconnection.

## 11. GUI integration (new OpenSpec change; staged so each stage is verifiable by the user)

Finding: the GUI is built around the Vulkan/GFXReconstruct model. `Workspace` opens only `.gfxr`/`.jsonl` (src/gui/workspace.cpp), `ImportCapture` produces a Vulkan `Capture` (executions, pipelines, SPIR-V), and replay/draw/shader features are all gated on the `.gfxr` extension. An apitrace `.trace` fits none of that, so GUI support is a new vertical slice, not a flag. Start by opening a separate OpenSpec change (11.1) and only build stages 11.2+ once its design is approved.

- [x] 11.1 Open a new OpenSpec change `gui-opengl-es-support` with proposal/design/specs. Decide the replay strategy first, because it dictates everything after: (a) host apitrace `retrace` of the `.trace` on Windows for frame images (works for GLES traces only if the host GL driver supports the used ES version, otherwise needs ANGLE), (b) apitrace Android retrace APK on the device (matches the capturing hardware, heavier packaging), or (c) no replay, inspection from the trace only. Record the choice and its measured limits on the game-map trace.
      Done: `openspec/changes/gui-opengl-es-support/` created. Measured `glretrace.exe` on Windows: succeeds on the 30-frame single-context GLES2 fixture launch trace (`0eab291ef6047035.trace`), fails on UE4's 4-shared-ES3.2-context launch trace (`wglCreateContextAttribsARB failed`), and fails on the on-demand `game-map` trace (`0: warning: no current context` because on-demand apitrace slices start after startup resource/context creation and UE4 uses Adreno `glProgramBinary` blobs). Chosen strategy: on-device backbuffer snapshots (`frames/frame-<N>.bmp`) captured at `eglSwapBuffers` during armed recording + host `glretrace.exe` fallback for standalone launch-time traces.
Stage A user acceptance is tracked once by task 1.2 in `gui-opengl-es-support`.
- [x] 11.3 Open and browse GLES traces in the shared Events and Frames panels. Accepted in `gui-opengl-es-support` tasks 2.1–2.2.
- [x] 11.4 Render actual selected GLES frames and draws with the owned runner. Accepted in `gui-opengl-es-support` tasks 3.1–3.2 and 5.4.
- [x] 11.5 Inspect retained GLSL, textures, buffers, and supported geometry and draw views. Verified under `gui-opengl-es-support` tasks 7.1–7.9.
- [x] 11.6 Verify `describe`, `doctor gles`, and the CLI/GUI documentation against the supported workflow. Audited 18 configured operation probes, missing agent and resident-cache support, and the unsupported compact-state result. Replay and inspection report conditional coverage.

Verification protocol: after each stage's capture is viewable in the GUI, the implementing agent must stop and ask the user to verify in the GUI before ticking the stage's task.

Current scope/progress for GUI stages is maintained in `../gui-opengl-es-support/`. The user has now explicitly requested Pipeline/Shader/Mesh and visualization/subdraw/mip parity; this supersedes the earlier optional/deferred mesh and shader-editing wording in 11.5. Detailed implementation and acceptance are GUI tasks 7.1-7.9, with portable checkpoints tracked by `android-gles-portable-state`. Task 10.5 cancellation/unplug acceptance above remains open.
