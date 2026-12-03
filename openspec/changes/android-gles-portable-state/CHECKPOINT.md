# Complete GLES state checkpoint contract, version 1

## Next objective: self-contained fresh-process reconstruction

The resident optimization below is complete for its covered scope. The user now
explicitly prioritizes a reconstructable initial-state artifact similar to
RenderDoc, removing the roughly 35-second startup-history preparation even after
process death. See [NEXT_STATE_RECONSTRUCTION.md](NEXT_STATE_RECONSTRUCTION.md).
The required result is resource/state initialization plus the actual window;
replaying old frames or keeping a process alive longer does not satisfy it.

The native `gfx-gles-checkpoint-components/4` prototype covers portable
buffer bytes, tested image slices and complete covered immutable textures,
the current default framebuffer, linked program executables, and an original-ID
replay window. It reconstructs the covered storage and loads program binaries in
a new process to verify the payloads.
Its manifest explicitly marks the bundle incomplete. The complete
`gfx-gles-checkpoint/1` contract below remains the gate for window execution.

## Completed 2026-12-03 resident GPU checkpoint milestone

The user explicitly requires preparing state once and validating cache payloads
when consumed. The implemented first optimization is a bounded device-side
GPU checkpoint: execute the existing artifact's history once, retain immutable
objects/programs and original typed mappings, copy mutable buffers/images, and
restore the boundary before each finite CLI/GUI request. Window commands retain
their original call IDs. Inspection's terminal state changes must also be reset.
The session is app-private, single-owner, quota-bounded, expires after inactivity,
and must be cancelled/recovered without affecting unrelated applications/ADB.
Unsupported mutation/context/resource classes require full-history fallback.

This is **not** the portable `gfx-gles-checkpoint/1` disk format specified below.
It does not remove history from existing artifacts, does not survive process
death, and does not satisfy the compact-capture or fresh-process serialization
tasks merely because warm navigation is fast. A session restart still prepares
once from history. Newly captured portable initial-state serialization remains
required work. The resident path now has exact resource equality and
backward/forward/repeated-selection evidence on the covered game-map window;
that evidence does not establish portable serialized-state coverage.

This is the preparation/restoration contract for [portable state](tasks.md). The native
boundary audit is a prototype inventory, **not a restorable checkpoint**. No
serializer or restore path may advertise completion using inspection previews,
binding JSON, a shortened startup trace, or an image-cache hit.

## Boundary and identity

The boundary is immediately **before** one original native call, before applying
selection-specific shader, subdraw, post-VS, mip or diagnostic instrumentation.
All earlier commands on every relevant context must have completed. The window
retains original call numbers, thread order and relative frame metadata. A
checkpoint is independent of the first requested draw; forward/backward selection
restores the same boundary in a fresh process.

`gfx-gles-checkpoint/1` binds SHA-256 of the entire trace, window payload and
runner/serializer binary, serial, ABI, OS build, EGL/GL vendor/renderer/version,
driver identity and enabled extensions to `boundary.before_call`. Unknown schema,
driver or runner versions force full history. Original typed object identity is
`(share-group OR context, object type, trace name, generation)`; names in different
namespaces never alias. Restore builds a new typed name map. A replay handle is
never a portable identity. Context creation attributes, share relationships,
surfaces/configurations and each recorded thread's current bindings are required.

## Required coverage

Every class below needs an explicit completeness entry and object enumeration.
An absent class must be proven absent, not omitted. Unknown calls/extensions,
budget truncation, pending CPU writes, unreadable data or lost provenance prevent
publication. Querying only currently bound objects is insufficient.

| Class | Exact state/data required; important rejection conditions |
| --- | --- |
| contexts | EGL display/config/surfaces, context attributes and versions, sharing, per-thread current draw/read surfaces; reject unresolved external surfaces/images |
| object identities | All live and delete-pending objects, typed generations, references and aliases; recreate context-local containers separately |
| buffers | Every live byte including GPU/compute/TF writes, storage/access flags, all target/indexed/range bindings; resolve mapped CPU writes and capture memcpy provenance; persistent/coherent/external aliases require proven synchronization |
| textures | Every allocated mip, array layer, cube face and 3D slice, exact internal format, extents, base/max levels, parameters and view aliasing; retain exact compressed block payloads, integer/float/depth/stencil precision; decoded RGBA8 is insufficient |
| renderbuffers | Exact format, extents, sample count and every color/depth/stencil sample; reject MSAA state without lossless per-sample serialization |
| framebuffers | Read/draw bindings, all attachment object identities/levels/layers/faces, read buffer and per-target draw buffers; default surfaces require exact color/depth/stencil preservation |
| vertex arrays | Every live VAO, attribute format/integer/normalized/current values, buffer/offset/stride/binding/divisor, element binding and restart state; client arrays need owned exact data |
| samplers | All parameters, texture-unit and sampler bindings, image-unit access/format/layered state; track aliases rather than duplicating mutable storage |
| programs | All live shaders/programs and delete-pending attachments, source arrays/lengths, compile/link parameters, actual executable binaries and formats, all uniform values/locations, UBO/SSBO/atomic bindings, subroutines where supported, transform-feedback varyings; binaries are driver-bound |
| program pipelines | Context-local stage/executable assignments, active program, validation/compatibility; preserve each stage's generation and inspection provenance |
| fixed state | Viewport/depth ranges/scissor arrays, raster/cull/front face/polygon offset/line/point/clip state, depth/stencil front/back, all indexed blend equations/factors/masks, logic/sRGB/dither, sample coverage/masks/shading, pixel pack/unpack and transfer state, primitive restart, hints and all relevant enables |
| queries and feedback | Active queries, conditional rendering and transform feedback, object counters/ranges/paused state; reject active states that cannot be recreated exactly |
| synchronization | Finish prior GPU writes per relevant context plus cross-context dependency resolution; fences/semaphores/external memory need explicit reconstruction or rejection; a finish on one context alone is insufficient |
| replay metadata | Minimal real window calls/payload, original call/thread/frame map, shader/binary provenance needed by inspectors, object allocation metadata and native name mappings |

Each payload is a bounded binary record with a safe relative basename, SHA-256,
byte length, representation, original numeric type/format, dimensions/strides and
subresource coordinates. Buffer data is raw bytes. Images use exact typed texels
or original compressed blocks, preserving bit patterns and undefined-content
provenance. Representations requiring a lossy conversion are unsupported. Aliased
views reference one underlying storage identity. New names must be allocated
without colliding with original names used by the replay window.

## Finite lifecycle and publication

1. Prepare in an owned unique staging directory with cancellation/deadline and
   CPU/GPU/storage byte quotas. Replay the complete prefix exactly once.
2. Audit all contexts/objects and reject unsupported dependencies before claiming
   a complete snapshot. Synchronize, serialize exact data, and record peak bytes,
   native phase times and preparation cost.
3. Verify every record length/hash/reference and the complete coverage inventory.
   Fsync/close files, publish an immutable manifest last by atomic rename. A
   failed/cancelled/truncated preparation never has a reusable complete marker.
4. Restore in a fresh finite runner: verify identity/hashes/quota before allocation,
   recreate contexts/storage, populate contents, recreate programs/containers,
   restore bindings/state and synchronization, then execute the real window.
   Restore instrumentation must not mutate recorded resources.
5. On unsupported state or any mismatch, report the reason and use explicit full
   history. Evict only owned completed entries; journal and recover partial owned
   work. Preserve capture files, unrelated ADB forwards and other processes.

## Correctness and performance acceptance

Reference replay must compare new uncached selections in order A,C,B,D,A, across
contexts and frames: actual color, raw numeric depth/integer/float resources,
buffer bytes, shader/mesh/post-VS, mips/layers/faces/slices and diagnostics. Include
GPU-written indirect commands, deletion/name reuse, compressed/HDR/depth-stencil,
separate programs and unsupported external/MSAA/persistent cases. Invalid identity,
same-size trace rewrites, broken hashes, missing records, cancellation, unplug and
interrupted publication must fail closed. Never remove earlier draws merely
because their output was not displayed.

Measure preparation and cold upload/indexing separately. Report prepared restore,
window execution, readback/transfer and end-to-end time, sample count, p50/p95 and
bytes, with final image cache disabled and newly requested calls. Provisional
targets are uncached prepared p50 ≤2 s / p95 ≤3 s and cold indexing ≤10 s. Tasks
Portable acceptance remains open until full-window real replay matches the reference.
