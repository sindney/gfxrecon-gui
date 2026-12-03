# Prepared Android GLES state, 2026-12-03

The canonical source-backed game-map trace previously reconstructed 14,099
startup frames for every fresh selection. Program binaries avoided source
compilation but still restored 11,402 executables and replayed the entire prefix.
The shared CLI/GUI service now prepares covered boundary state once in a bounded
device process and restores it for each finite request.

## Follow-up on a second manual gameplay capture

A separate three-frame capture had 9,511 startup frames. The cold program
plan and binary preparation took 139.8 s with eight workers and prepared
9,895 programs. Warm draws hit every program cache entry, but resident
preparation rejected a zero-time fence poll and each draw replayed the
startup history. The owned runner now covers zero-time, no-flush polls
recorded as already signaled. It validates the pre-window fence through
the normal replay mapping after draining earlier GPU work. Fence lifecycle
and server waits remain outside this coverage.

On that same capture with warm program binaries, resident preparation took
27.68 s. Three fresh selections reused one device process and took
6.96–7.13 s in the replay service, with 0.37–0.43 s in the native invocation.
The frame and all 23 and 25 draw files matched full-history references byte
for byte. The old runner reproduced the automatic fallback and verified
the host warning and structured fallback reason.

This is a resident checkpoint, **not** the portable initial-state serialization
in CHECKPOINT.md. Existing files still contain history and must prepare again
after expiry, process loss, input or runner replacement. Compact capture and
fresh-process disk restore tasks remain open.

## Implementation and correctness scope

- The owned runner's finite entry point either starts preparation or submits a
  file-based request to its app-private session. No host connection remains open.
- Preparation executes the prefix once, drains GL work at replay-thread handoffs,
  retains original program/object mappings, and preloads the actual window with
  original call numbers. The tested window has one thread/context, 11,332 calls
  and 527 draws across three frames.
- Covered mutable buffers retain checked raw CPU bytes and are uploaded back to
  the original GL objects. The direct GPU buffer copy-back prototype crashed in
  the Adreno driver; it is not the shipped restore path. Aliased image-buffer
  storage is included. Render-target/image texture contents use exact GPU copies,
  including HDR and depth. Default pbuffer color/depth/stencil is copied too.
- Restore includes uniforms modified by the supported vocabulary, VAO formats and
  bindings, indexed blend/masks, raster/depth/enables, texture/sampler/image and
  generic buffer bindings, FBO read/draw buffers and recorded-program provenance.
  Inspection's sampler/base/mip/filter changes and temporary shader replacements
  are reset, and diagnostic per-request state is cleared.
- Coverage is closed and checked before readiness. Object lifecycle/context
  changes, unrepresented commands/capabilities, mapped buffers, unsupported
  immutable writes, renderbuffers/MSAA/external samplers, unknown allocation
  provenance and sparse texture levels retain full-history fallback. Referenced
  object liveness is checked before creating checkpoint storage. Legacy traces
  without indexed bounds retain their existing replay path.
- One active session per replay package; conservative checkpoint accounting is
  capped at1GiB. The sample accounts97,838,968bytes (an upper-bound accounting,
  not a GPU-memory measurement). Owned disk input/program quotas remain separate.
- Active finite-owner loss is monitored by a watchdog, including preparation.
  Compiler workers retain their coordinator parent-death cleanup. Idle expiry is
  five minutes and hard process lifetime thirty minutes. Input/runner replacement
  and explicit cleanup verify executable ownership before stopping processes.

## Measured latency

Same device `SERIAL`, Adreno840. Canonical trace
`captures/game-map.trace`, SHA256
`<reference-sha256>`.

| Path | Measured time |
| --- | ---: |
| Prior fresh GLES service, warm programs/input |48.700s |
| Covered state preparation, existing program binaries |approximately35.2s once |
| Five warm fresh service requests, final runner |6.285-7.791s; median7.365s |
| Corresponding native invocations |below0.5s |
| Boundary restore |approximately16–23ms |
| Actual window plus inspection |approximately108-161ms in that sample |
| Prior same-device Vulkan full-inspection service |6.856–8.057s |

Vulkan uses a different capture and workload; this is the immediate service-speed
comparison, not normalized GPU throughput. Every measured warm GLES request uses
`--fresh` and reuses the same resident PID, with zero catalog binary loads,
source-link fallbacks or worker processes. Whole CLI startup/import time is
reported separately. The2s/3s percentile targets are **not achieved**.

Program-cache reuse now validates the immutable plan descriptor and file
presence, checking source/binary payload bytes only when consumed. Warm
preparation falls from4.182s to approximately0.60s. A reused binary is read and
checksum-checked once at load, with genuine source fallback and repair. Actual
fixture corruption/driver-rejection tests preserve full RGBA.

Retrieval shares Vulkan's LZ4/xxh64 transport: an A inspection transfers about
31.07MB raw as12.19MB wire. Manifest lookup reuses the digest verified within the
same request; each independent request and its final mutation check still hash
actual trace contents. Host hashing/transfer/cleanup now dominate warm latency.

## Evidence and regression coverage

- `build/gles-state-service-release/`: final-runner five fresh warm requests and phase timings; earlier cohorts are under `...-final/` and `...-verified/`.
- `build/gles-state-service-verified/`: independent lifecycle/PID reuse and
  full-history comparison; the earlier prototype caught and fixed thread-scoped
  parent-death handling before acceptance.
- `build/gles-state-session-probe/`: A / final UI / B / A. All exported image and
  numeric files match full history:23,7,22,23files respectively.
- `build/gles-resident-views/`: all five diagnostics, shader edit/reset, actual
  post-VS and mip1. Each Original reset matches all23reference data files.
- `build/gles-jit-validation/`: unused corrupt source, consumed-source recovery,
  binary corruption, driver rejection/identity, missing-entry repair and RGBA.
- `build/gles-state-gameplay-gui.log` and review images: real full-frame reference,
  resources, shared Pipeline and retained compile-snapshot GLSL.
- `build/gles-state-gui-regressions.log`: all four real fixture suites plus the
  generic GUI/Vulkan suite. The old multi-draw fixture exposed missing indexed
  bounds; the gate was corrected and the full suite rerun successfully.
- `build/gles-state-lifecycle/`: observed automatic idle expiry; deadline-owned
  preparation termination with no surviving owned process; successful recovery
  and exact reference RGBA. Unrelated `tcp:6666` is preserved.
- Full C++ and17Python tests (4optional skips), plus native parser contracts.

Use `--fresh --no-state-cache` for full-history reference replay with prepared
program binaries. `--no-program-cache` additionally preserves source-reference
behavior for source-backed captures. `replay gles-cleanup` stops owned resident
state and removes owned device input/program caches, preserving host artifacts.


Final shipped runner SHA256:
`8a6ca9e14a5c957cbc7f2fd33331b3e2466ec25aa04073346fad6ed36104510c`.
Final five-sample warm service median is7.3648684s; nearest-rank p95 is7.7910493s.
Native invocations are0.280?0.387s. Whole CLI requests remain approximately
10?11s because CLI startup/import validation is outside the shared replay-service
interval. The remaining host file verification/transport costs are explicit.

`replay gles-cleanup --state-only` is separately verified against a live session:
it stops the owned resident process while preserving the input inode/change
metadata, program plan and all11,036program binaries. Full cleanup retains its
previous input/program deletion semantics. Android deadline status is normalized
for this older Windows ADB's signed remote exit byte; the real interrupted
preparation returns `timeout`, leaves no owned process and recovers correctly.
