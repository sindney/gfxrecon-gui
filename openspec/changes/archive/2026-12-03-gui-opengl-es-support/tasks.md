## 5. Genuine draw replay — user-requested continuation

- [x] 5.1 Preserve native call IDs through genuine selected-frame and selected-draw replay. Reject windows missing initial state.
The RenderDoc feasibility probe is retired. Genuine capture and replay use the owned Android EGL runner.
- [x] 5.3 Implement and test the owned Android EGL pbuffer retrace runner with bounded full-history captures and finite start/trigger/stop. Compact captures and repeat triggers are tracked by `android-gles-portable-state`.
- [x] 5.4 Integrate genuine game draw/frame replay and resource queries into GUI, then ask the user to verify different selected draws produce the corresponding replayed outputs. Genuine GUI frame/draw replay is now real-device verified, including visibly different before-UI/after-HUD outputs; selected-call resources and shared inspection are now covered by section7/9 and real fixture/game checks. The user subsequently confirmed that all those features work, closing this GUI acceptance gate.
- [x] 5.5 Add cancellable capture transfer, bounded Android upload reuse, cleanup and portable Save As sidecars.

## 1. Stage A — Capture OpenGL ES from the GUI

- [x] 1.1 Add `captureApi_` (`Vulkan` vs `OpenGL ES`) selector to the Android capture dialog and persist it in preferences; wire `CheckCaptureSetup`, `StartCapture`, `StartLiveCapture` (`StartAndroidGles`), `TriggerGlesCapture` (`TriggerAndroidGles`), and `EndGlesCapture` (`StopAndroidGles`), plus `.trace` support in `SaveCapture`/`RequestCaptureSave`.
- [x] 1.2 User verification gate for Stage A: launch, trigger and open a GLES capture from the GUI. The user manually captured a three-frame gameplay window and confirmed it opened and rendered. The capture journal verified session cleanup.

## 2. Stage B — Open and browse `.trace` files in the GUI

- [x] 2.1 Extend `Workspace::Open`, `ImportCapture`, and `ReadCapture` to import `.trace` files via `apitrace dump --color=never` into the shared capture cache (`capture.jsonl` + `index.bin`), with frame boundaries at `eglSwapBuffers*`, draw executions at `glDraw*`/`glDispatchCompute*` grouped by FBO/program, and OpenGL ES labelling in `Events` and `Frames`.
- [x] 2.2 Verify frame and draw navigation in the GUI.

## 3. Stage C — Frame preview images in the GUI

- [x] 3.1 Render selected frames and draws through the owned device replay service.
- [x] 3.2 Verify a rendered frame and selected draw in the GUI.

## 6. User follow-up: production latency and draw inspection

- [x] 6.1 Profile actual replay phases and shader/binary-load cost on the real device; test optimizations against unchanged native outputs. Preserve finite commands and full draw history. Report the remaining startup-state checkpoint requirement honestly. Baseline: 99.7% elapsed before the requested window; explicit compile/link/binary loads 0.29 s. Bounded node recycling + contiguous float arrays preserve RGB output; matched 912 MB runner 18.0 -> 13.9 s, end-to-end 22.7 -> 19.3 s. Other probes were measured and rejected; compact state checkpoints remain necessary for a large further gain.
- [x] 6.2 Expose actual HDR color and depth attachments and report source and preview formats independently.
- [x] 6.3 Group GLES Events by FBO only, keeping program and recorded frame-marker text out of group titles; preserve Vulkan grouping. Verified in real GUI attachment tests and review images.

## 4. Stage D — GL resources and documentation

- [x] 4.1 Surface GLSL shader source (`glShaderSource`) when recorded in the trace, label unsupported Vulkan-only panels clearly, and update CLI/GUI docs and capability lists. Implemented with native selected-call metadata, source/binary Shader views and explicit supported-path limits; docs and doctor capability lists updated.

## 7. Requested GUI inspection parity (annotated screenshot follow-up)

The user explicitly identified Pipeline, Shader, Mesh, and the Image toolbar's Original / All draws / Mip controls as unfinished. These are required scope now; the old optional-resource wording does not defer them. Milestone 5.4 includes user acceptance; the required inspector work is decomposed below. Showing a generic unsupported message or simply enabling a control does not complete a feature. Legitimately inapplicable selections (one ordinary draw, one allocated mip, or absent recorded source) must remain truthful and have a specific explanation.

- [x] 7.1 Implement selected-call Pipeline state, links to Shader, Mesh and resources, and separate program stage identities.
- [x] 7.2 Make Shader inspection reachable and useful from selected GLES draws and Pipeline stages. Retain relevant startup shader/program metadata despite window-only browsing; correctly parse GLSL pointer/array strings, attachments, link state and deletion/reuse. Show actual GLSL and resource reflection when available. Binary-only programs must expose their real binary provenance/interfaces and precise missing-source reason, never fabricated GLSL or invented stages. Verify both source-backed and binary-backed programs and stale-selection/context isolation. Native contracts and the real game/fixture GUI test pass, including startup-only sources, exact binary hashes, source arrays/lengths, binary-format identity and share-group isolation.
- [x] 7.3 Implement GLES GLSL edit/compile/apply/reset for programs with available source, using the owned device backend and preserving the original capture. Report native compiler/linker errors, bind overrides to the correct program/stage/share group, and key caches by override content. Prove a shader edit changes a real selected output and Reset restores the baseline. Opaque binaries without source require a truthful limitation or a source-retaining recapture path; do not route through SPIR-V tools or claim unavailable source was reconstructed. Source-backed monolithic vertex/fragment programs now support device Compile/Apply/Reset at the selected native draw; CLI and actual GUI tests prove a green edit and exact baseline restoration. Native errors and wrong-program rejection are verified; source-free/separable/storage-block paths are explicitly limited.
- [x] 7.4 Expose actual vertex and index buffers, attribute layouts and input geometry. Verify the repository GLES fixture.
- [x] 7.5 Capture actual post-vertex positions on supported draws and verify the vertex transform on the repository fixture.
- [x] 7.6 Route selected-draw visualizations through the owned runner. Verify coverage, depth and restoration on the GLES fixture.
- [x] 7.7 Implement All draws / subdraw selection for applicable GLES multi-draw and indirect events, using the recorded or GPU-read actual command count and parameters. Bind results to native call + subdraw ordinal, replay preceding subdraw effects correctly, and support switching back to the aggregate event. Ordinary glDrawElements/glDrawArrays calls must explain that they contain one draw; do not confuse instance count with subdraw count. Validate multiple differing subdraw outputs and single-draw behavior. Real GPU CLI/GUI checks now pass for direct and compute-generated indirect commands, distinct prefixes, aggregate restoration, command metadata/cache identity and post-VS on selected commands. This phone does not advertise EXT multi-draw and returns no-op entry points. The bounded development transformer transparently coalesces supported reference draws into derived fixtures; explicit checksum-bound owned emulation without shader draw-ID access is RGB-compared against both original reference prefixes. Hardware multi-draw execution is therefore not claimed as verified on this phone. Ordinary instanced calls remain one subdraw.
- [x] 7.8 Implement GLES texture mip selection and related layer/cube-face/3D-slice addressing through the owned backend. Report actual allocated/source mip counts separately from the one level currently exported; do not force every input to mipLevels=1. Fetch requested levels on demand, preserve source-format/depth semantics and view identity, key caches by level/slice/face, and cancel/discard stale requests. Verify multiple genuine mip levels with differing extents/pixels, plus legitimate single-level attachment behavior; never resize mip 0 as a substitute. Real CLI/GUI checks now pass for three distinct mips, nonzero base level, array layers, six cube faces, mutable/immutable allocations and shrinking volume slices, plus cache reuse, invalid-address rejection and superseded-request cancellation. The native reader tracks genuine allocation calls because this Adreno driver aliases undefined cube level queries. Only the bound attachment subresource is exposed as a draw output; unproven allocation forms are explicit limits.
- [x] 7.9 Complete real-device GUI acceptance for the highlighted controls and their cross-panel links, including selecting another call/context, pending-operation cancellation, cache hits and revisiting a view. Preserve shader edits and resource selection correctly. Add pure contracts and real fixture/game checks without a new fake-device lifecycle suite; keep Vulkan regressions covered. Update capability/docs per supported operation, and obtain user verification before closing GUI acceptance gates. Closed by the subsequent user confirmation that all those features work; source fixture/game checks and shared Vulkan regressions pass.

## 8. Window indexing and program reuse

Portable checkpoints and compact capture are tracked by `android-gles-portable-state`. The provisional latency targets are deferred.

**Next active objective, per the user's handover:** implement self-contained,
reconstructable initial state similar to RenderDoc. A fresh process must restore
the required resources/state and execute the captured window with **zero prior
startup frames replayed**, removing the approximately35-second history cost.
Resident caching in13.3 is complete for its covered scope and is not a substitute.
See [NEXT_STATE_RECONSTRUCTION.md](../../android-gles-portable-state/NEXT_STATE_RECONSTRUCTION.md) for the code map,
ordered implementation plan and acceptance gates. A one-time legacy conversion
may use history to derive a snapshot, but the saved bundle must subsequently
replay without the original full-history trace. New compact captures should
obtain initial state at the live trigger boundary.

The reader improvements and program preparation are complete for the covered paths. Complete checkpoint restoration, compact captures and repeated triggers follow in [android-gles-portable-state](../../android-gles-portable-state/tasks.md).

On-demand cancellation and disconnect between start and trigger remain open in `android-gles-cli-capture` task 10.5. Earlier one-shot and fake-device checks cover different paths.

- [x] 8.5 Index GLES windows through the native binary reader, preserve native call IDs and inspection metadata, and validate content identity before index reuse. Reference measurements and cancellation evidence are in the handover. Further cold-open and transfer tuning is deferred.

- [x] 8.8 Add bounded compatible program-binary preparation and source fallback. Preserve GLSL for inspection.

## 9. User review: shared Vulkan/GLES UI and retained game GLSL

The shared inspector uses the same pipeline and shader UI for Vulkan and GLES.

- [x] 9.1 Share Pipeline/Shader UI rendering between Vulkan and GLES, preserving the existing Vulkan stage-flow buttons/arrows, resource and buffer tables, editor toolbar/search/undo/compile/apply/reset and pipeline references. Backend adapters provide actual API data and meaningful API-specific labels; replay handles and raw protocol fields belong in details. Compare both actual captures and retain Vulkan functionality.
- [x] 9.2 Expose accurate missing-source status and retain recorded GLSL or verified companion sources. Do not fabricate GLSL or assume a monolithic driver binary can be decompiled into source. Show source/provenance using the shared Shader UI.
- [x] 9.3 Recheck the reported game draws with the actual source path: diagnostic modes, original restoration, Shader and Pipeline resource navigation. Keep unsupported original binary-only artifacts truthful, provide a concrete recovery/recapture path, and obtain user acceptance of the shared UI. The subsequent user confirmation that all those features work closes this gate; performance is tracked separately in section13.

## 10. Default shader source retention and persistent recovery

- [x] 10.1 Support trace-bound source companions for matching application GLSL.
- [x] 10.2 Validate source hashes and preserve program companions through reopening and Save As.

### 2026-12-02 shared-UI/source acceptance evidence



## 11. Owned program binary preparation and isolated compiler processes

The user explicitly requests process isolation for parallel compilation/linking, including persistent binaries to accelerate subsequent CLI/GUI replay. This implements8.8; original GLSL and the full-history correctness path remain available.

- [x] 11.1 Collect bounded exact source/link plans with context/share-group, shader generations, compile snapshots, attributes, separable state, transform-feedback outputs and relevant link settings. Deduplicate only identical inputs; leave unrepresented paths on genuine source replay.
- [x] 11.2 Persist device/driver/input-keyed program binaries with checksum validation, atomic publication, quota/LRU bounds and interrupted-write recovery. Load them through normal replay program mappings, preserve inspection GLSL, and fall back correctly for missing, corrupt or driver-rejected binaries.
- [x] 11.3 Implement bounded fresh compiler worker processes with independent EGL contexts, dynamic job dispatch, per-worker measurements and parent-death cleanup. Verify sequential and multiple-process preparation, cancellation and worker failure without a persistent host service or new fake-device lifecycle suite.
- [x] 11.4 On first open with Android replay selected, automatically warm all supported source-backed programs using isolated workers before rendering the initial frame. Persist and reuse binaries for later frames, draws and reopenings through the shared CLI/GUI service. Include explicit finite prepare-only, worker-count and source-reference controls. Report preparation/cache/worker/native replay costs and avoid repeated prefix scans on historical binary-backed captures. User specifically requests comparison of4 versus8 processes.
- [x] 11.5 Validate source-backed fixtures: source-vs-binary output/resource equality, GLSL inspection, shader overrides/reset, fresh uncached selections, cold1/2/4-worker measurements, warm binary reuse, corruption/incompatibility and interruption recovery. Preserve older binary-backed replay and shared Vulkan UI. Document achieved speed and any remaining limits before closing8.8.

Technical acceptance for section11 is complete. Actual device evidence includes: native planning contracts; fresh source/binary fixture output and resource equality;8-worker first-open/cached-preview warm-up; observed coordinator+8-worker cancellation and retry; individual worker kill with1 source fallback and1-entry repair; checksum/driver rejection/identity repair; GLSL edit/reset; all4 real fixture suites;33 generic GUI/Vulkan tests; full C++ and17 Python tests. The later user confirmation closes GUI acceptance gates7.9/9.3; complete portable checkpoints remain open.

## 12. Source retention and replay validation

- [x] 12.1 Verify a source-backed capture with retained startup history and compare replay to an independent source reference.
- [x] 12.2 Validate genuine GLSL and native resources at selected draws.
- [x] 12.3 Use checked source-file storage and preserve exact cache fallback for larger workloads.


## 13. Vulkan-parity draw-switch latency investigation

- [x] 13.1 Profile warm and fresh replay separately from image-cache hits.
- [x] 13.2 Implement work reduction with resident state and binary reuse.
- [x] 13.3 Implement bounded GPU state restore for a covered replay window. Verify independent frame and draw artifacts, cleanup and fallback.
- [x] 13.4 Validate prepared source/binary payloads just in time: validate the immutable plan descriptor on reuse, check source bytes only when source is consumed, and verify a binary once when loading it. Corrupt or driver-rejected data must take genuine source fallback and repair without affecting original draw/resource results. Measure preparation and actual selection separately. Real device tests prove unused corruption is not consumed, consumed corrupt source is trace-recovered, binary checksum/driver/identity rejection takes genuine fallback, and repair preserves full RGBA. Warm program preparation falls4.182s -> approximately0.60s.
