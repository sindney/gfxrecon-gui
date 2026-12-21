# Self-contained GLES initial state

The current resident replay service prepares a boundary from complete startup history and restores covered mutable state for subsequent selections. The portable component prototype reconstructs covered resources and executables in a fresh process. Complete window replay requires the [checkpoint contract](CHECKPOINT.md), original object mappings and sufficient coverage for every live resource.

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

2. **Prove disk export and fresh-process restore with a reference trace.** A
   one-time legacy conversion may replay the prefix to derive a snapshot at
   the exact pre-window boundary. Persist actual resource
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
