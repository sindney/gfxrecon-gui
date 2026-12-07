# Next agent: self-contained reconstructable GLES initial state

## User's current objective

Replace startup-history reconstruction with a saved initial-state representation,
following RenderDoc's architectural model. A fresh Android replay process must
recreate the required resources/state and replay the captured window without
executing the 14,099 preceding frames. Remove the approximately 35-second
history-replay preparation cost, including after process death or cache expiry.

The resident session is a useful completed optimization, not completion of this
objective. Extending its timeout, preserving the process longer, prefetching
PNGs, or adding further PSO parallelism does not close the gap.

See the [checkpoint contract](CHECKPOINT.md) and [resident replay measurements](../archive/2026-12-03-gui-opengl-es-support/STATE_SESSION_20261203.md).
The implementation and correctness gates are tracked in [tasks.md](tasks.md).

## Executed standalone terminal draw

The native proof now captures the boundary immediately before canonical
game-map draw 34102468, reconstructs its saved default framebuffer,
executable, uniforms, texture and vertex/index bindings, and executes the
four real calls through the swap at 34102471. A fresh shell-UID process
with no access to the original trace executed zero prefix calls. The draw
changed 456 pixels from its restored initial framebuffer. Both the final
frame and all seven draw image/buffer files matched independent full-history
replay byte for byte. This is coverage for that recorded terminal suffix.
General portable replay from the three-frame window start remains open.

The prototype restores a single-sample default framebuffer draw driven by
a linked current program and checks the draw/swap suffix before export
and before execution. It records the driver-compatible executable and
uniform values by name, preserves typed native-to-trace resource
identities, and verifies all covered payloads in the fresh process.
The current program can drive the draw while a separate pipeline remains
bound. [OpenGL ES 3.2 section 7.4](https://registry.khronos.org/OpenGL/specs/es/3.2/es_spec_3.2.pdf#page=113).

The separate development runner is `build-tools/android/gfx-gles-retrace-terminal-draw`
with SHA256 `3af806f4b26f5e951f2bc4d65a2a21f07e120f13d7dbb6d9cd775c13fe2a7570`.
Its finite commands are `--checkpoint-export-terminal-draw TRACE DRAW SWAP BUNDLE`
and `--checkpoint-replay-terminal-draw BUNDLE OUTPUT`. The 144,639,580-byte
proof bundle, raw outputs, and receipts are under
`build/game-map-selected-parity/terminal/`. Export took 66.48 s on the
canonical trace with its prepared compiler cache. Fresh validation,
reconstruction, execution and inspection took 14.28 s.

Independently, fresh shared-CLI resident replay matched full-history references
for all three frames and three selected draws, including an A / frame 1 /
final UI / frame 3 / B / frame 2 / A sequence. Draws A, final UI and B
matched 23, 7 and 22 raw image/buffer files respectively. The normal GUI
uses that resident path. Its automated game-map test checked the first
frame against the independent reference, then verified draw 34094541,
resources, and recorded GLSL. Reports are under
`build/game-map-selected-parity/`.

## Portable component prototype

The native `gfx-gles-checkpoint-components/4` prototype adds a checksummed
`programs.bin` payload for linked programs in the boundary share group. It
records executable format, separability and interface counts and restores the
original typed program mappings in a fresh process. On the manual three-frame
GUI capture, it serialized and relinked all 10,215 inventoried programs in the
boundary share group using 103,315,057 payload bytes. Program restore took
3.44 s within 15.47 s of component restoration. The fresh shell-UID process
ran from the bundle alone with zero startup and window calls. It reconstructed
7,820 buffers and 530 textures and validated all 13,477 window calls. It
rejected a same-size change to `programs.bin`. Native preparation recorded
46.76 s across the 9,511-frame prefix and export, with 228,780,555 component
payload bytes.

The recorded proof used `build-tools/android/gfx-gles-retrace-checkpoint-programs`.
Local receipts are under `build/gles-portable-programs-proof/`. Uniform values
and locations, block bindings, program pipelines, and full-window execution
remain open. The component manifest continues to mark the bundle incomplete.
The standard GLES build ships the resident path. Build the separate prototype
runner with `GFXRECON_APITRACE_PORTABLE_CHECKPOINTS` enabled by passing
`--portable-checkpoints` to the Android runner builder.

```sh
python scripts/build_gles_retrace.py --ndk-root /path/to/ndk/26.3.11579264 --portable-checkpoints
```

The default output is `build-tools/android/gfx-gles-retrace-portable-checkpoints`.
Use the same runner build to export and verify a bundle.

Version `gfx-gles-checkpoint-components/3` added depth/stencil storage.
It serializes D24 and D24S8 texture slices and the current 2344×1080 EGL
pbuffer's RGBA8 and packed D24S8 planes. Restoration creates one immutable
texture per completely covered recorded name, applies captured core texture
parameters and rebuilds the typed texture mapping. It checks every covered
mip, face, layer and slice after all uploads. Partially covered textures
retain the independent slice checks. The pbuffer proof blits into a fresh
default framebuffer and reads both planes back before comparison.

| Real game-map trace | Original startup frames | Buffers | Whole textures | Texture slices | Fresh component verification |
| --- | ---: | ---: | ---: | ---: | ---: |
| Canonical `game-map.trace` | 14,099 | 8,920 | 519 | 1,925 | 14.38 s |
| Independent GUI capture `0cab0d62409c62e1.trace` | 6,422 | 11,918 | 581 | 2,007 | 16.26 s |

Both verifiers ran as fresh shell-UID processes without access to the
app-private original traces. Both restored byte-exact RGBA8 and D24S8 and
executed zero startup calls. Separate full-history replay runs stopped at
the immediately preceding swap. Their raw framebuffer RGBA matched the
restored frame byte for byte, including the alpha bytes stored in the
32-bit BMP payload. Independent dumps matched all 11,332 and 10,671 window
calls respectively. Both rejected same-size window corruption and bare
window playback. The D24 and D24S8 extraction tests also checked all
16,777,216 depth values on the same Adreno driver with zero mismatches.
The restored depth texture slices include non-uniform game depth. The
default framebuffer depth/stencil planes at these boundaries are uniform.

The independent component runs sampled different raw bytes in 129 canonical
buffer allocations. Sampled differing allocations originated in
`glBufferData(..., NULL, ...)` and five independently referenced draw
buffer ranges still matched exactly. Preserve definedness and write
provenance when comparing or closing coverage for these allocations.

The version 3 candidate was `build-tools/android/gfx-gles-retrace-checkpoint-surfaces`,
SHA256 `10e5b4bbbc46255d85ba9ecbdb4a30a14edcfb43118771302cf33d500cbc34dd`.
See `build/gles-checkpoint-components/surface-real-trace-summary.json` and
the `surface-canonical/` and `surface-second/` receipts and bundles. The
second input came from the existing GUI capture, so no new application launch
or launch automation session was required.

Keep full-history replay for legacy captures, reference comparisons, and
unsupported state. Compact reconstruction can become the default for new
captures once those bundles execute the real window and pass frame and
resource parity in both frontends. The full-history reference can remain a
separate capture option.

### Earlier component evidence

The native runner now has finite `--checkpoint-export-components TRACE BEFORE LAST BUNDLE`
and `--checkpoint-verify-components BUNDLE` development operations. The exporter
replays the legacy prefix once, inventories typed live names and observed
allocations, reads GPU storage and writes an apitrace window with a separate
original-call and frame index. Export publishes a checksummed component manifest
after the window and buffer/image payloads have been written to a staging
directory. The verifier binds the bundle to the runner and driver, rebuilds
recorded buffer mappings in a new EGL context, and checks the reconstructed
storage by reading it back.

Component bundles carry `restorable=false`. The runner reports
`missing_initial_state` when given the bare window as normal replay input. The
verifier checks the real window and recreates covered storage for byte
comparison. Complete texture coverage, program executables and uniform
locations, context and container state, storage beyond covered depth/stencil
formats, and an executable fresh-process window are still required.

The verified canonical bundle covered boundary 34091140 and 11,332 window
calls across three frames. An independent apitrace dump matched all window
calls and arguments. The exporter executed 34,091,140 prefix calls across
14,099 earlier frames once, taking 59.85 s with the prepared program cache.
The 102,338,314-byte bundle was then opened from a fresh shell-UID process
with no access to the app-private original trace. It rebuilt and read back
8,920 buffers (48,573,010 bytes) and 1,913 texture slices (37,674,971 bytes)
exactly with zero prefix calls executed. This included 332 compressed slices
and three packed HDR slices. The native component check took 1.30 s for
validation and 10.50 s for GPU reconstruction and readback comparison.
Five boundary buffer ranges also matched saved full-history draw-reference
bytes. Same-size corruption of the window payload was rejected.

The live inventory identified four EGL contexts in two share groups, 11,402
live programs, 4,726 live texture names and one actively mapped buffer. It
recorded unsupported sync operations, two VAO names from other contexts and
917 textures with unresolved allocation provenance.

The image component uses GLES 3.2 compatible integer textures to preserve
color bits and compressed ASTC/ETC2 blocks. A separate Adreno probe verified
both compressed formats and GPU-written `GL_R11F_G11F_B10F` against known
bits. Adreno reported success while leaving stale destination bytes for
partial ASTC edge blocks. The exporter excludes those extents and tests every
written slice with an inverse GPU copy and readback. The original block
provenance is needed for excluded compressed extents. A separate compute
probe recovered all 16,777,216 possible D24 values and their paired stencil
values without mismatches on the same driver. That extraction remains outside
version 2 of the bundle. See
[GLES 3.2 section 16.2 and tables 16.3–16.4](https://registry.khronos.org/OpenGL/specs/es/3.2/es_spec_3.2.pdf#page=434).

Implementation is in `thirdparty/apitrace-android/tools/gfx_gles_checkpoint.cpp`
and `gfx_gles_checkpoint_images.cpp`. The candidate is built separately from
the default runner as `build-tools/android/gfx-gles-retrace-checkpoint-checked`.
Device receipts and the bundle are under `build/gles-checkpoint-components/verified/`.
The development reproduction uses `build/probe_gles_checkpoint_components.py`.
The probe uses Python for device orchestration and runs both bundle operations
in the native Android runner.

## What works now

- Genuine Android GLES capture and replay through both CLI and GUI, using our
  owned native EGL pbuffer runner and pinned apitrace reader/callbacks. There is
  no RenderDoc or Python/PYD runtime dependency.
- Shared Vulkan/GLES Pipeline and Shader UI; actual selected-call resources,
  input/output images, buffers, Mesh/post-VS, GLSL editing/reset, diagnostic modes
  and applicable mip/subdraw inspection. Preserve the established shared UI.
- Default source-retaining capture policy; original GLSL remains inspectable.
  Older binary-only inputs remain truthful or use verified source associations.
- Program binary preparation/reuse with bounded isolated compiler processes,
  default 8 and tested 4/8 choices. Retain this infrastructure.
- JIT payload validation: validate the immutable plan descriptor on reuse, source
  bytes when consumed and binary bytes once at load. Real corruption/driver
  rejection takes genuine source fallback and repair with identical RGBA.
- A covered resident state checkpoint. It prepares once from history, retains
  immutable objects/programs and original mappings, resets mutable storage and
  context/program/container state, and executes only the real window per request.
- Finite CLI/GUI requests; one resident session per replay package, five-minute
  idle expiry, thirty-minute hard lifetime and active-owner watchdog. Expiry,
  deadline-owner loss/recovery and state-only cleanup are real-device verified.
- Shared LZ4/xxh64 artifact transport and removal of a redundant full-trace hash
  within each operation. Independent/final content checks still detect same-size
  rewrites; do not restore a timestamp-only digest cache.

## Current measured results

Same device, canonical source-backed game-map trace, final runner:

| Measurement | Result |
| --- | ---: |
| Previous fresh warm GLES replay service | 48.700 s |
| Current fresh warm service, 5 requests | 6.285-7.791 s |
| Current median / nearest-rank p95 | 7.365 / 7.791 s |
| Native request invocation | 0.280-0.387 s |
| One-time resident preparation, PSOs already cached | about 35.2 s |
| Earlier same-device Vulkan service, different capture | 6.856-8.057 s |

These are uncached outputs (`--fresh`), not final-image hits. Whole CLI
startup/import checks still add several seconds. The provisional 2 s / 3 s
percentile targets remain unmet. Current warm overhead is largely host hashing,
transfer and cleanup, independently of the initial 35-second history cost.

Correctness evidence includes A / final UI / B / A, full-frame reference RGBA,
23 raw image/numeric files for A and 22 for B matching full history byte for byte,
and exact Original restoration after all five diagnostics, shader edit, post-VS
and mip1. Four real GLES GUI suites, the generic GUI/Vulkan suite, full C++,
17 Python tests (4 optional skips), native contracts and strict OpenSpec
validation pass. The user confirmed the functional GUI features work.

## The missing architecture

Current:

    full startup trace -> execute prior frames -> live GL objects/maps
                       -> resident boundary reset -> replay window

Required:

    resource creation/state records + exact initial contents + real window
                       -> fresh-process reconstruction -> replay window

RenderDoc tracks resource records and dirty contents while the application runs,
saves the required initial contents at capture, and applies them during replay.
It can retain resource initialization records originating before capture;
that is different from replaying every earlier frame's draws.

Verified reference code, for study only:

- https://github.com/baldurk/renderdoc/blob/v1.x/renderdoc/driver/gl/gl_driver.cpp
  (`PrepareInitialContents`, `InsertReferencedChunks`,
  `InsertInitialContentsChunks`, `ApplyInitialContents`, `ReplayLog`).
- https://github.com/baldurk/renderdoc/blob/v1.x/renderdoc/driver/gl/gl_initstate.cpp
- https://github.com/baldurk/renderdoc/blob/v1.x/renderdoc/driver/gl/gl_renderstate.cpp
- https://github.com/baldurk/renderdoc/blob/v1.x/renderdoc/core/resource_manager.h

The existing resident checkpoint is not directly serializable complete state:

- Much of its state consists of live GLuints, original apitrace name/location
  mappings and C++ restore closures. Those do not survive process death.
- Immutable resources/programs stay alive rather than being exported into a
  standalone reconstruction payload.
- Mutable textures use GPU shadow copies; handles to those copies are not disk
  contents. Mutable buffer bytes are only part of the required resource data.
- The 97,838,968-byte figure is conservative mutable-checkpoint accounting. It
  is not the size of a complete self-contained capture or total GPU memory.
- The path covers a closed, fixed-topology single-thread/context window.
  Unsupported lifecycle/state/storage classes use full-history fallback.

## Recommended implementation sequence

1. **Define the reconstructable representation and coverage.** Use the existing
   CHECKPOINT.md contract. Represent typed object identities/generations,
   context/share relationships, resource descriptors and exact contents, programs
   and their source/link settings, uniforms, VAO/FBO/sampler bindings and fixed
   state. Inventory live resources first. If using a smaller referenced-resource
   closure, prove its completeness, including aliases, GPU writes and required
   inspection data; do not simply discard unused-looking programs/resources.

2. **Prove disk export and fresh-process restore on the canonical trace.** A
   one-time legacy conversion may replay the prefix to derive a snapshot at
   native call 34091140, immediately before the window. Persist actual resource
   records/contents and a minimal real window payload. Then terminate the
   preparing process and reconstruct in a new native process. The resulting
   bundle must not require the original full-history trace to replay.

3. **Rebuild replay mappings, not just GL objects.** The original window refers
   to recorded names/locations. Recreate typed trace-to-native maps, shader/program
   provenance, uniform/resource locations and context-local containers. The
   current resident path gets these for free by retaining the original retracer;
   a fresh process will not. Preserve original call IDs and inspection identity.

4. **Move state serialization to live capture.** Extend the agent's resource/state
   tracking and trigger boundary to emit required initialization records, exact
   current contents and the captured window. This is the final capture-format
   goal: new replayable captures should not need startup draw history. Verify
   repeated triggers from one running session, standalone Save As/open and both
   frontends. Legacy conversion is a transition tool, not the final capture path.

5. **Integrate, benchmark and retain optional residency.** Restore through the
   existing shared CLI/GUI service. The resident cache can accelerate navigation
   after reconstruction, but expiry must no longer imply replaying old frames.
   Measure snapshot generation, serialization, resource/program reconstruction,
   uploads, real window execution and host transfer separately. Resource creation,
   uploads and genuinely cold shader compilation still have legitimate cost;
   do not promise zero initialization time.

## Essential correctness gates

- Kill/clean resident state, then restore in a fresh process with only the new
  bundle as input. Verify zero startup-history frames/calls are replayed. Make
  fallback explicit so a supposedly successful restore cannot silently use the
  original trace. Keep original reference artifacts intact during this test.
- Compare full frame and fresh A/C/B/A selections against saved full-history
  reference results, including raw buffers and numeric depth/HDR/integer data.
- Preserve GPU-produced temporal inputs such as history textures, depth, exposure
  and compute-written buffers. Saving only CPU uploads is insufficient.
- Preserve compressed texture blocks and exact typed subresources or use a
  proven lossless representation. GLES readback support is limited; existing
  decoded RGBA/BMP previews are not complete initial texture storage. Tracking
  uploads and GPU-copy provenance may be necessary.
- Cover aliases, mip/layer/face/slice addressing, delete-pending/reused names,
  uniform-location remapping, shared and separate programs, synchronization and
  inspection mutations. Explicitly reject unresolved external/mapped/MSAA cases.
- Version and checksum the manifest, records, window and compatible binaries;
  publish complete manifests last. Verify interrupted writes/restore, quotas,
  cancellation, process loss, driver mismatch and same-size input mutation.
- Reuse shared UI and native/compiler infrastructure. Do not introduce another
  GLES UI implementation or a new fake-device lifecycle suite.

## Code map

- `thirdparty/apitrace-android/tools/gfx_gles_session.cpp`: resident `Checkpoint`,
  boundary/window coverage, CPU buffer copies, GPU image copies, restore closures,
  finite client/session controller and watchdog. Reuse tested query/restore logic,
  but do not mistake the current closure for a portable serializer.
- `.../gfx_gles_replay.cpp`: parse/begin/end hooks, per-request reset and profiles.
- `.../gfx_gles_programs.cpp`, `gfx_gles_allocations.cpp`, `gfx_gles_state.cpp`:
  existing program provenance/allocation observation and selected-state queries.
- `.../gfx_gles_compiler.cpp`, `gfx_gles_compile_plan.cpp`: exact source/link
  plans, JIT validation, binary reuse and fresh isolated compiler workers.
- `.../gles_agent.cpp`, `gles_agent.hpp`, `generate_gles_agent.py`: live capture
  agent and wrapper generation. This is where final trigger-time state capture
  must connect, rather than adding more startup-history recording.
- `scripts/build_gles_retrace.py`: stages pinned apitrace, patches generated
  callbacks/hooks from the pinned fork, which exports `gfxGlesMapped*` accessors. Fresh restore needs
  corresponding map population/reconstruction, not only current lookup helpers.
- `src/replay/gles_replay.cpp/.h`: shared Android service, identities, bounded
  input upload, native invocation, artifact validation and cleanup.
- `src/capture/gles_capture.cpp`, `src/analysis/import.cpp`,
  `src/capture/save_capture.cpp`: capture/manifest transport, import and portability.
- `src/gui/workspace.cpp`, `src/gui/gles_inspection.cpp`,
  `src/cli/commands_gles.cpp`: existing frontend integration. Preserve shared UI.

## Reproduction, environment and evidence

- The local benchmark captures and raw device receipts remain private. The
  paths and package below are examples for a local reproduction.
- Canonical sample: `captures/game-map.trace`, 1,889,393,527 bytes.
  Keep its `.trace.assets` folder. SHA256:
  `<reference-sha256>`.
- Immutable reference/evidence directory:
  `captures/reference/`.
- Boundary 34091140; frame1 swap 34094894; A 34094541 (FBO52, program21127),
  B 34094486; final UI draw 34102468; window ends 34102471.
- The test device used Android 16 and an Adreno 840. Use the selected device
  serial and the installed debuggable app's package for a local run.
- ADB: `<android-sdk>/platform-tools/adb.exe`.
  Preserve unrelated `tcp:6666` forwarding and user application data.
- Default native runner: `build-tools/android/gfx-gles-retrace`, SHA256
  `8a6ca9e14a5c957cbc7f2fd33331b3e2466ec25aa04073346fad6ed36104510c`;
  matching capabilities sidecar, compiler ABI2, `state_cache_protocol=1`.
- Build with NDK `26.3.11579264` and the fork pinned in `thirdparty/apitrace`.
- Owned device input/cache root: app-private `files/gfxrecon-gles-replay-v1`.
  Keep reusable program binaries unless explicitly testing full cleanup.
- `build/gles-state-final-verification.json`: final runner/test receipt.
- `build/gles-state-service-release/`: final performance cohort and artifact paths.
- `build/gles-state-lifecycle/final-frame-and-raw-resources.json`: final runner
  full-frame RGBA and raw-resource equality receipt.
- `build/gles-resident-views/`, `build/gles-jit-validation/`,
  `build/gles-state-lifecycle/`: view resets, JIT corruption and lifecycle proofs.
- `build/gles-state-gameplay-gui.log`, `build/gles-state-gui-regressions.log`,
  `build/gles-state-core-tests.log`, `build/gles-state-python-tests.log`,
  `build/gles-state-native-contracts.log`: passing checks. Some redirected Windows
  logs are UTF-16; detect the BOM rather than assuming UTF-8.

```powershell
# Current warm covered-state replay; --fresh bypasses the final-image cache.
build/Release/gfxrecon-cli.exe replay gles --device --capture captures/game-map.trace --call 34094541 --fresh --serial SERIAL --settings-dir captures/reference/validation --quiet

# Existing correctness reference: full history, with prepared program binaries.
# This still costs tens of seconds; it is not the required future restore path.
build/Release/gfxrecon-cli.exe replay gles --device --capture captures/game-map.trace --call 34094541 --fresh --no-state-cache --serial SERIAL --settings-dir captures/reference/validation --quiet

# Release resident GPU state while preserving the input and prepared binaries.
build/Release/gfxrecon-cli.exe replay gles-cleanup --state-only --package com.example.gles --serial SERIAL --quiet
```

Do not run competing real-device tests concurrently: the shared device lock
correctly rejects overlapping CLI/GUI operations. Preserve existing user GUI
windows. Build scripts can take about a minute; avoid rebuilding the same staged
native tree concurrently or replacing a runner while a test is hashing/uploading it.
