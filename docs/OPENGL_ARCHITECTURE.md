# Android OpenGL ES capture and replay

GFXReconstruct Inspector gives debuggable Android OpenGL ES apps a Vulkan-like
workflow through a JSON CLI and the same desktop GUI. Capture a gameplay window,
open it, replay a frame or selected draw, and inspect the resulting image, GPU
resources, mesh, and shader state. Each host operation is finite. The debugger
connection is needed only to load the capture agent.

## How the backends work

| | Vulkan | Android OpenGL ES |
| --- | --- | --- |
| Capture | The GFXReconstruct Vulkan layer records API calls, resource data, and state into a `.gfxr` file. | Our native JDWP loader starts an in-app EGL/GLES tracing agent. The agent records calls and data in the apitrace `.trace` format. |
| Replay | GFXReconstruct reconstructs the recorded objects and submits the recorded work through Vulkan. Android replay runs on the device. | Our native Android runner uses apitrace’s reader and generated callbacks to replay into an offscreen EGL pbuffer. |
| Inspection | The backend exports selected-call data for the shared inspector. | The runner queries live GLES state and reads back resources at the selected call. An adapter supplies the shared inspector panels. |

GFXReconstruct's Vulkan layer can track resource state and include the
initialization needed for a trimmed capture. A replay process uses the resulting
file to recreate resources, populate memory, and execute the captured calls.
See the [vendored Vulkan capture guide](../thirdparty/gfxreconstruct/USAGE_android.md).

## The short-lived JDWP connection

1. The host stages the native agent and launch settings in the debuggable app's
   private storage. It launches the app waiting for a debugger.
2. Our C++ JDWP client uses a temporary ADB forward and an early app lifecycle
   breakpoint to call Java `Runtime.load`. Once the library is initialized, the
   client resumes the app, disconnects, and removes its forward.
3. The agent wraps EGL/GLES calls, including dynamically resolved entry points,
   and writes the trace locally. A later trigger tells the agent how many frames
   to record. The host retrieves and validates the finished trace and its
   companion metadata. Stop restores the temporary launch settings.

The CLI and GUI call the same C++ capture lifecycle
(`StartAndroidGles`, `TriggerAndroidGles`, and `StopAndroidGles`) and the same
device replay service (`ReplayGlesTraceAndroid`). Trace import preserves native
call IDs and provides the shared event and frame model. The Pipeline and Shader
panels reuse the Vulkan UI with API-specific data adapters. The build keeps the
Vulkan backend separate and builds against a pinned apitrace fork with
committed Android integration hooks. The loader, capture controls, EGL platform, and inspector
integration live in this repository, so the upstream integration surface stays
small. See the [GLES build guide](BUILD.md#android-gles-capture-agent-optional-capability-gated).

The host opens a connection as needed for each `start`, `trigger`, `stop`,
and replay command and releases it when the command finishes.
On-device recording proceeds autonomously. Replay can reuse prepared binaries
and a bounded resident GPU state while each CLI or GUI request still finishes
independently.

## The two main reconstruction problems

- **GLSL and program binaries.** An app can load an opaque driver binary with
  `glProgramBinary`, leaving the trace without GLSL for inspection or edits.
  Source retention asks cooperating apps to submit GLSL by advertising the
  app-side binary cache as unavailable. Exact matches from supported app shader
  caches can recover source for some older traces. Separately, the replay runner
  can compile retained source in isolated workers and reuse compatible,
  validated program binaries while keeping the GLSL available.
- **Initial GL state.** A window can start with textures, buffers, programs,
  bindings, and GPU-written contents created by earlier frames. Full-history
  recording supplies that context and remains the reference and fallback. The
  resident replay process restores a covered boundary for fast navigation.
  Portable checkpoints also reconstruct verified storage in a fresh process
  and have executed the real game-map final draw and swap with zero startup
  calls. Complete multi-frame replay from portable state and compact
  trigger-time capture are the remaining goals.

See the [CLI workflow](CLI.md#android-gles-finite-capture), the
[GUI workflow](GUI.md), and the
[real-trace reconstruction evidence](../openspec/changes/android-gles-portable-state/NEXT_STATE_RECONSTRUCTION.md).
