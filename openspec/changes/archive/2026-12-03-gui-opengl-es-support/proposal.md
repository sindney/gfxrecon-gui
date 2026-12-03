## Why

The CLI and GUI now capture, browse and genuinely replay Android GLES traces, including selected-call image resources. However, replayable capture still uses a full-startup-history baseline, uncached selection remains slow, and Pipeline/Shader/Mesh plus several Image controls still use minimal or Vulkan-only paths. Users need functional GLES inspection across those views and complete replay-state checkpoints for production latency, while preserving real replay correctness and finite native commands.

## What Changes

The original screenshot-preview plan below is superseded by genuine replay. Our owned Android EGL pbuffer runner now produces exact frame/draw outputs for full-history game-map captures through both CLI and GUI. GUI capture exposes the replayable startup-history baseline with explicit byte/time limits and one trigger per launch; ordinary repeated idle slices remain browse-only. Import indexes only the requested window, while replay retains the complete compressed startup payload. Save As preserves checksum-scoped sidecars. See design.md and HANDOVER.md for current behavior and evidence. Compact snapshots and repeated replayable triggers remain follow-up work.

## Required inspection and latency follow-up

**Scope expansion after the user's annotated GUI screenshot:** Pipeline, Shader, Mesh, and Image visualization/subdraw/mip controls are now required GLES work, not optional follow-ups. Add actual selected-call pipeline/shader/buffer/mesh inspection and supported GLSL edit/replay, genuine diagnostic views, applicable multi-draw selection, and on-demand texture levels. Preserve truthful behavior for single-draw/single-level selections and binary-only shaders; empty placeholders or Vulkan-only routing do not satisfy the request. Detailed work and acceptance are in tasks 7.1-7.9 and `gui-gles-draw-inspection`.

Complete portable initial state and compact capture are tracked by `android-gles-portable-state`. This change covers the current shared inspection workflow, resident replay and native window indexing.

## Original staged proposal (historical where superseded)

- **Stage A — GUI Android GLES capture (`gui-gles-capture`):** Add a graphics API selector (`Vulkan (GFXReconstruct)` vs `OpenGL ES (apitrace)`) to the Capture Application dialog when targeting Android. In OpenGL ES mode, `Launch` starts an idle on-demand GLES session (`StartAndroidGles`), `Capture` triggers a bounded N-frame recording (`TriggerAndroidGles`) and surfaces the validated `.trace` in the completed-captures list with `Open` / `Save` / `Save As...`, and `End session` stops the session (`StopAndroidGles`). Scheduled launch-time capture is also supported when `Timing` is set to `Scheduled`.
- **Stage B — Open and browse `.trace` files (`gui-gles-trace-browser`):** Extend `Workspace::Open` and `ImportCapture` to accept `.trace` files, convert them via the pinned `apitrace dump --color=never` into the indexed `.jsonl` cache format (with `eglSwapBuffers*` frame markers and `glDraw*`/`glDispatchCompute*` execution entries grouped by FBO/context), and display them in the existing `Frames` and `Events` panels labelled as OpenGL ES.
- **Stage C — Frame images (`gui-gles-frame-preview`):** Capture on-device backbuffer snapshots (`frames/frame-<N>.bmp`) during armed GLES recording right before `eglSwapBuffers`, and fall back to host `glretrace.exe --headless` when opening a self-contained launch-time `.trace` that has no bundled snapshots. Display frame thumbnails and full frame previews in the `Frames` and `Image` panels.
- **Stage D — GL resources (`gui-gles-resources`, optional follow-up):** Extract GLSL shader sources (`glShaderSource`) recorded in the trace and label unsupported SPIR-V/Vulkan-only panels clearly.

## Capabilities

### New Capabilities
- `gui-gles-draw-inspection`: Functional GLES Pipeline/Shader/Mesh views, source-backed shader overrides, diagnostic modes, applicable subdraw selection and texture subresource navigation through the owned backend.
- `gui-gles-replay-latency`: Isolated program preparation, bounded resident replay, native window indexing and measured uncached replay correctness.
- `gui-gles-capture`: Backend selector in the GUI capture dialog driving `StartAndroidGles`, `TriggerAndroidGles`, `StopAndroidGles`, and one-shot `CaptureAndroidGles`.
- `gui-gles-trace-browser`: `.trace` import into the shared capture cache (`capture.jsonl` + `index.bin`) and browsing in `Frames` and `Events`.
- `gui-gles-frame-preview`: Frame preview images in `Frames` and `Image` from on-device swap snapshots with host `glretrace` fallback for self-contained traces.

### Modified Capabilities
None. Existing Vulkan `.gfxr` capture, replay, shader replacement, mesh viewer, and GPU performance workflows remain unchanged.
