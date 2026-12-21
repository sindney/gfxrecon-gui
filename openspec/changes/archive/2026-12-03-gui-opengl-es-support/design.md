## Context and decision

The user requires Android OpenGL ES capture and genuine device replay in both the CLI and GUI, using our own implementation without a RenderDoc runtime. Screenshots may be capture evidence, but must never stand in for replay of a selected frame or draw. Existing lightweight mid-session slices lack startup EGL/GL resources and remain browse-only (`missing_initial_state`).

Our native Android EGL pbuffer runner combines the pinned apitrace reader/generated callbacks with our platform and procedure resolver. It supports selected calls and genuine frame replay for self-contained traces.

## Capture lifecycle

The Android GUI selects Vulkan or OpenGL ES. GLES supports scheduled launch capture and finite start/trigger/stop commands. The default GUI on-demand mode is an explicitly displayed replayable full-startup-history baseline, with configurable compressed-byte and elapsed-time limits. It records startup through the requested window, incurs higher overhead, and supports one trigger per launch. After capture, the GUI disables another trigger and directs the user to end/relaunch. Disabling the replayable option produces repeated browse-only idle slices. The CLI requests the baseline with `--full-history`.

Full history is a correctness baseline, not compact initial-state serialization. Repeated replayable triggers in one launch, compact snapshots, and low-overhead idle replay remain follow-up work. Dropping earlier draws is unsafe because those draws can populate resources consumed later.

`StartAndroidGles`, `TriggerAndroidGles`, and `StopAndroidGles` are shared by CLI and GUI. Each invocation is finite and releases its host connection. Capture publication requires agent completion, matching trace hash/size, validator frame evidence, and atomic publication. Downloads and uploads use cancellable byte-based deadlines: 30 seconds plus one second per MiB, capped at 30 minutes. A partial download never replaces a published trace.

## Browse index and identities

`ImportCapture` validates sibling or saved-sidecar manifest hash/size before trusting replay metadata. For full-history captures, the pinned binary reader finds native first/last call IDs for the requested frame window. Only that window is dumped to JSONL and indexed. The original compressed trace retains the complete startup replay payload.

Events expose requested frames relative to 1..N; warmup events in non-window indexes use frame 0 and produce no draw executions. Synthetic internal block indices and native apitrace `call_no` values remain distinct. Replay selectors always read the native call ID. GL program/draw-framebuffer binding tracking follows EGL contexts/threads; read-framebuffer binds do not alter draw grouping. Absent startup bindings and shader sources remain inspection limitations.

Import indexes the replay window while preserving history in the trace.

## Genuine replay and bounded device storage

The shared replay service executes through exactly one selected native draw or swap. Local replay uses glretrace for compatible self-contained traces. Android replay uses the owned EGL pbuffer runner in a debuggable app's private directory, with a device-side hard deadline and host cancellation. Image caches bind the trace, runner, device build and native selection; only validated images are published.

A device lock serializes GUI/CLI staging, replay and cleanup. One checksum-verified trace/runner input slot is retained per app, with a 4 GiB input quota. Selecting another draw reuses the uploaded trace. Each run gets a unique executable path, PID and snapshot directory; Android SELinux prohibits hard links on the tested phone, so the runner is copied locally. Cancellation checks the recorded PID's actual executable argument before killing it. Success/failure/cancel clean per-run files. A subsequent replay recovers interrupted runs before staging another. `replay gles-cleanup --package PKG` explicitly releases the retained device input slot while preserving host captures and outputs.

The GUI uses this same service for frame previews/thumbnails and draw outputs. A selected draw is not published as a completed-frame thumbnail. Capture screenshots are evidence only. Real GUI acceptance produced visibly distinct scene-before-UI and after-HUD/dialog outputs, differing at 1,806,407 pixels. Automated checks do not replace the user's acceptance gates.

Selected-call inspection protocol 1 exports active sampler previews and color/depth attachments in a bounded 128 MiB bundle. HDR/packed-float and compressed texture previews are sampled on the replay device; metadata separates their original storage format from decoded RGBA8 previews. Depth retains float32 sampled values in a companion file. The host validates call identity, filenames, extents and depth companions before publishing the cache. Presentation views and resource previews share the same display interpretation. Unsupported layouts are reported explicitly. GLES Events group titles use only the FBO; programs and recorded debug frame markers do not split groups.

Aggregate profiling showed that 99.7% of a 31.9-second baseline elapsed before the requested window: full startup-history reconstruction dominates. Explicit shader compile/link/binary loads took only 0.29 seconds. Bounded trace-node recycling and contiguous float arrays preserve all recorded calls and improve a matched 912 MB replay from 18.0 to 13.9 seconds in the runner (22.7 to 19.3 seconds for the whole CLI command), with identical RGB output. They are enabled by default; `--profile` and `--reference-parser` provide measured comparisons. Whole-program compilation and an inline-scalar experiment showed no material gain and were not enabled. Complete replay-state checkpoints remain necessary for a large further reduction in uncached random-access latency.

## Portable saved captures

Save As verifies the trace, copies it atomically and preserves replay metadata, completion evidence and frame sidecars in `<trace-filename>.assets/<trace-sha256>/`. The copied manifest names the new trace path. Hash-scoped sidecars allow several traces in one destination folder and avoid attaching another capture's package/window metadata. Keep that folder with the trace.

## Expanded inspection implementation plan

The user's highlighted controls are required scope. Current source evidence explains why the already-completed image-readback work did not make these panels functional:

| Surface | Current gap | Required implementation |
| --- | --- | --- |
| Pipeline | GLES returns from a minimal observed-state branch; old text incorrectly says all texture readback is unavailable | Populate selected-call GL program/interfaces, vertex input, raster/depth/blend state and attachments, with working stage/resource/mesh navigation |
| Shader | The trace-window model often lacks startup sources/stages; binary programs expose no source through the current document path | Preserve genuine shader metadata across window indexing, parse source arrays, expose native reflection and binary provenance, then support source-backed edit/compile/apply/reset |
| Mesh | An explicit GLES early return prevents any geometry query | Export actual VAO/VBO/IBO/indirect state and bytes, decode input geometry/instances, and separately implement measured post-VS capture |
| Original / diagnostic modes | Eligibility checks require vkCmdDraw and scheduling requires .gfxr | Add owned GLES mode requests and outputs, preserving actual vertex processing, pre-draw depth, identity and Original restoration |
| All draws | Only Vulkan drawCount/indirect paths are interpreted | Support real GLES multi-draw/indirect parameters; ordinary glDrawElements is correctly a single draw and must explain that distinction |
| Mip selector | The exporter reports only one level; missing-level queries use the Vulkan ReplayCapture service | Report real source allocation separately from exported levels, request actual mip/layer/face/slice data through GLES and validate dimensions/content |

Implement shared selected-call state/buffer/shader metadata first, then Pipeline and Shader, input Mesh, post-VS/diagnostic paths, subdraws and mips. Cache each product by its own shader/override, context/share-group, native call, subdraw, instance, mip/layer/face and visualization identity. Keep original trace object identities distinct from replay GL handles. Selection-generation checks must discard old async results without overwriting shader edits or the current resource view.

Shader source cannot be fabricated from an opaque program binary. Binary-only programs must have useful real program/interface metadata and a precise source limitation; source-backed fixtures and a source-retaining game capture path are required to validate editable stages. Post-VS and diagnostic views cannot substitute guessed vertex transforms, raw input geometry or another draw's output. Feature completion requires actual supported-path behavior plus documented genuine limits, not simply a disabled control or an unsupported message.

## Checkpoint and load-latency implementation plan

The profiling/reader optimization in 6.1 is complete. [CHECKPOINT.md](../../android-gles-portable-state/CHECKPOINT.md)
now defines the exact boundary, typed identity, required state/data classes,
publication lifecycle and correctness checks. An opt-in native boundary inventory
is implemented as `gfx-gles-checkpoint-audit/1`; it is checksum-bound, bounded and
explicitly non-restorable. Complete live-object enumeration, serialization and
fresh-process restoration below remain unimplemented. Preserve the full-history
runner as the reference and fallback.

1. Define a versioned checkpoint at the exact boundary **before** the requested window/call. Inventory contexts/share groups, typed GL object references, program binaries/uniforms, all live buffer/image contents and subresources, VAO/FBO/sampler bindings, fixed/dynamic draw state, CPU mapped writes, GPU writes and synchronization. A JSON binding summary and existing RGBA8 inspection previews cannot restore complete GPU state, particularly compressed/HDR/MSAA/stencil/aliased resources.
2. Prototype a finite native prepare command on the real game: replay the prefix once, serialize the supported complete state plus minimal replay payload and required inspection metadata, validate it and publish atomically. Measure preparation time and peak memory/storage before frontend integration. Unsupported/unreadable dependencies must force an explicit full-history path, not a partial checkpoint labelled complete.
3. Restore that checkpoint in fresh native CLI/GUI replay operations and execute only the necessary real calls. Validate previously unrequested calls in arbitrary forward/backward order, source-backed overrides, views and resource bytes against full history. Preserve exact native call IDs and capture-relative frames. Keep the no-RenderDoc/no-Python-runtime requirement and finite commands without a cross-command host connection.
4. Apply the same complete-state machinery to compact on-demand captures and repeated triggers. Separately improve cold import using bounded binary/window indexing and retained startup inspection metadata instead of repeated huge textual dumps. Optimize transfers and hashes only with sound content-change detection; the existing same-size-rewrite protection must survive.
5. Bound prepared state, inputs and derived readbacks with schema/trace/runner/device/driver/selection identities, quotas, atomic recovery journals, eviction and cancellation that kills owned native work. Do not introduce an unbounded worker, accidental upload per draw, or all-draw export by default.

Provisional engineering targets on the reference device are prepared **uncached** selection p50 <=2 seconds and p95 <=3 seconds, with cold window indexing separately targeting <=10 seconds. Report the full distribution, sample count, first preparation/upload cost, restore/execution/readback/total phases and bytes. These targets are goals to validate, not promises or already-completed acceptance. Final-image cache hits do not count as actual prepared-state replay. If coverage or timing falls short, record the result and leave the relevant task open. Revisit parallel PSO compilation only if a later profile shows material compilation cost; the measured trace already loads binaries and its explicit shader cost is small.

## Packaging and remaining scope (expanded)

### Default GLSL retention and existing-capture recovery

New captures default to advertising no optional program-binary extension and zero binary formats, consistently across extension-string/indexed/count queries. Real binary upload/download calls remain driver pass-through for compatibility with applications ignoring the advertised profile. This encourages applications to submit their GLSL without modifying application caches or engine settings. CLI `--allow-program-binaries` and the GUI preference preserve a compatibility opt-out. The manifest records policy request/support/application; this is not proof that every shader has source. First-time source compilation can increase startup cost.

Source-backed replay supports isolated program-binary preparation. Cache keys cover link inputs, trace identity and driver compatibility. The runner preserves source for inspection and falls back to original GLSL when a prepared binary cannot be used. [Program-cache implementation](PROGRAM_CACHE.md)

## 2026-12-03 resident boundary-state milestone

The user explicitly selected prepare-once state and just-in-time payload
validation. A bounded resident device checkpoint precedes the separate portable
checkpoint format. Existing full-history artifacts prepare once per session,
retaining immutable objects/programs and their typed mappings. Each finite
CLI/GUI request restores covered mutable buffer/image contents, uniforms,
VAO/FBO/context state and terminal-inspection mutations, then executes only the
original window. Coverage is explicit; unsupported lifecycle, external, mapped,
MSAA and storage/state paths retain full-history fallback. A watchdog monitors
the finite active owner; idle expiry is five minutes and hard lifetime thirty
minutes. Trace/runner replacement and explicit cleanup stop only owned sessions.
No host connection remains open. Portable initial-state capture and fresh-process
disk restoration remain incomplete work; see CHECKPOINT.md.

Program preparation validates the immutable plan descriptor and candidate file
presence, checking individual source/binary bytes only when consumed. Driver
rejection still takes genuine source fallback. Artifact retrieval shares
Vulkan's LZ4/xxh64 transport. A digest already verified within one request is
passed to manifest lookup; independent requests and final mutation checks still
hash actual content, including same-size rewrites. These changes do not introduce
a timestamp-only digest cache.
