# GLES program preparation and binary reuse

The shared Android replay service automatically prepares supported source-backed programs before the first frame is rendered. Opening a trace also checks the program cache when the frame image is already cached. This lets later, previously unrequested draws reuse executables. Original source calls, resource writes and draws remain in the trace and execute normally; this is not a complete GPU-state checkpoint.

## Native flow

1. Before initializing EGL, the coordinator reads a checksum-bound source/link plan. A new plan verifies the actual device trace digest before and after collection. The host also verifies a newly uploaded trace against the replay identity before launch.
2. A fresh short-lived probe process obtains vendor/renderer/GL/GLSL/extensions/binary-format identity. The cache binds trace SHA256, compiler ABI, driver identity and Android build.
3. Missing programs are dispatched through a bounded queue to fresh `fork` + `exec` worker images. Each worker creates its own EGL context; neither GL objects nor compiler state are shared between workers. The coordinator never forks after initializing its replay EGL context. Arguments are allocated before fork; the child only sets its parent-death signal and execs.
4. Workers compile source and link with the recorded attribute/fragment bindings, separable flag and transform-feedback settings. Identical source/link inputs deduplicate. Each process has a bounded shader-object cache, exports the actual driver binary and exits. Program binaries retain their own format, length, driver identity and SHA256.
5. Replay skips eligible recorded compile callbacks, loads binaries at the corresponding original link calls and retains the upstream object/uniform/resource-location mapping. The original source observer still sees the actual recorded calls, so Pipeline/Shader/editing and instrumentation keep their GLSL. A source compile used by an unsupported/failed link is not skipped.

The plan preserves EGL share groups, object generations and last **compiled** source snapshots, including source arrays/explicit lengths and later uncompiled source mutations. Binary keys contain source/type, context profile and meaningful link inputs; retrievable-binary hints are non-semantic. Unsupported context attributes/link parameters and direct `glCreateShaderProgramv*` currently retain the original source path. The current prepared-source path supports represented GLES3 contexts; GLES2 remains source replay. These limits do not turn an on-demand slice without complete initial state into a replayable capture.

**Current compiler ABI2:** the fresh game-map capture contains235.9MB of unique GLSL and11,036 jobs, beyond ABI1's startup-sized128MiB/10,000-job limits. The source/link plan now contains checked source descriptors; GLSL lives in separate content-addressed files. Workers load only needed source instead of each parsing a copy of the whole source pool. Reuse validates source length/SHA256; damaged source triggers reconstruction from the verified trace while keeping compatible binaries. Interrupted source-file staging is recovered recursively. Selected-call inspection can read the actual compiled-source snapshot from these files when the resident source observer reaches its32MiB budget; it reports the genuine compile call/provenance, not a fabricated shader-source call.

## Lifecycle and failure handling

Workers are bounded to1..8; the default is8. The GUI offers persisted4/8 choices and a preparation/reuse toggle in the existing Replay device dialog. Parent/worker PID records live in the owned run directory. Workers use `PR_SET_PDEATHSIG` with parent identity checks before/after exec. Host cancellation kills only the verified coordinator; observed workers terminate too. No long-lived host connection, RenderDoc, Python/PYD runtime or Android service/APK change is required.

Entry publication uses complete writes plus atomic rename and validates length/SHA256 before loading. Cached binaries are regenerable: queue counters and individual entries avoid synchronous disk barriers per job. A power-loss miss is rebuilt; incomplete data cannot pass checksum validation. Driver rejection recompiles the original shader snapshots, preserves later shader source text, removes the rejected proof and repairs that job on a subsequent operation. With the current JIT policy, incompatible identity/checksum is detected when the binary is loaded, takes genuine source fallback, and removes its proof; the next operation prepares only that missing job. Completed entries survive an interrupted warm-up.

Each trace/driver cache is bounded to1GiB; older owned cache directories use LRU pruning with at most1GiB of other retained caches (2GiB total, plus bounded current-run scratch). Metadata plans are bounded to192MiB, unique source files to512MiB/65,536 sources, individual source to2MiB, individual binary to32MiB and jobs to32,768. Cleanup only handles generated hash-scoped files. `replay gles-cleanup` releases the owned input/program caches, preserving host captures. Historical full-history binary-backed captures avoid another plan scan by default; they already supply executable binaries. Explicit preparation remains available. The default replay/preparation deadline is600 seconds; CLI `--timeout` supports10..1800 seconds and reaches both the host and native/coordinator worker deadlines. Source-reference measurements may require an explicit longer bound.

## CLI

```powershell
# Optional explicit finite warm-up; ordinary device replay and GUI open do this automatically.
gfxrecon-cli replay gles --device --capture capture.trace --prepare-programs --compiler-workers 8 --serial SERIAL

# Fresh draw rendering using prepared binaries, bypassing the final-image cache.
gfxrecon-cli replay gles --device --capture capture.trace --execution 0 --fresh --profile --serial SERIAL

# Correctness/timing reference through the original source path.
gfxrecon-cli replay gles --device --capture capture.trace --execution 0 --fresh --profile --no-program-cache --serial SERIAL
```

The JSON `program_cache` report separates plan reuse, binary hits/misses, workers/PIDs, compile/link/export/store timings, per-worker peak RSS, loaded binaries, skipped source compilations and fallback/rejected entries. Prepare-only returns `source=prepared_programs` and no image. Preparation and replay are finite/cancellable; reports distinguish partial coverage from complete supported preparation.

## Device evidence, 2026-12-02

DeviceSERIAL: Android16, Adreno840. Source trace SHA256 `9331aee7a9b998bd42efbd8706110b4d669b80576fb9247630ae05fb52eb05f6`,28,730,607 bytes,2,102 source calls,1,830 links and1,812 distinct supported program jobs. Its source-pool size is42,116,695 bytes; plan+binaries occupy67,126,573 bytes (about64MiB).

| Case | Measured time |
| --- | ---: |
| Source reference, first selected draw: native / total |85.92 /90.89s |
|4 workers, binary-cold with existing plan |28.065s preparation |
|8 workers, binary-cold with existing plan |18.043s preparation |
|8 workers, entirely cold plan and binaries |18.503s preparation;22.365s whole command |
|Warm fresh first draw, initial measurement: native invocation / total |3.105 /5.550s |
|Previously unrequested last draw216814, source: native / total |79.274 /81.479s |
|Same last draw, prepared binaries: native invocation / total |3.117 /5.388s |

These are engineering samples, not accepted p50/p95 claims.4/8 measurements use the same program set and tuned coordinator. Eight workers peaked at roughly193..197MiB RSS each (about200MB); summed process peaks include shared mappings and are not an instantaneous aggregate memory measurement. Prototype1/2/4 measurements preceded removing per-job disk barriers and are kept in logs rather than mixed into the final scaling comparison. One8-process result retrieval was interrupted by an unrelated ADB client/server restart; the clean rerun is the table result.

The fresh last-draw replay loads1,830 binaries, skips2,102 source compiles and matches source RGB plus every exported resource. Earlier first-draw replay loads1,699 binaries and skips1,966 compiles, with identical RGB. Real fixture tests cover checksum repair, valid-checksum but driver-rejected garbage, driver identity invalidation, shader edit and exact Reset. Pure native contracts cover compiled-source snapshots, explicit lengths, shared/isolated contexts, deleted/reused names, link state and unsupported inputs. Actual GUI checks verify first-open warm-up, all8 observed worker deaths on cancellation, retry, source viewing, reopening and cold binaries despite a cached frame image.

Evidence: `build/gles-compiler-four-eight-scaling.log`, `build/gles-compiler-eight-retry-scaling.log`, `build/gles-compiler-verified-device-checks.log`, `build/gles-compiler-last-draw-validation.log`, `build/gles-compiler-release-acceptance*.log`, `build/gles-compiler-verified-gui-*.log`. Broader regression results are recorded in HANDOVER.md.

The older1.3GB game-map trace still spends most time reconstructing startup resource state. Program preparation does not remove that cost; complete state checkpoints remain open in section8.

## Authoritative new launch automation gameplay sample

Use `captures/game-map.trace` with its adjacent `.trace.assets` folder. The immutable dated capture, evidence and results are in `captures/reference/`. SHA256<reference-sha256>;1,889,393,527 bytes;3 actual game-map frames after14,099 history frames. launch automation foregrounded the same instrumented process, opened the map, closed the observed in-game overlay and saved before/after scene evidence. No app command-line/cache reset was used.

This full-game reference supersedes the small startup trace as gameplay ground truth:11,036 distinct programs/11,402 links,235,894,142 raw source bytes and365,258,885 cache bytes. Eight-process cold preparation succeeded in167.06 seconds. Source-only frame1 took716.23 seconds native /724.09 total; prepared fresh frame1 took67.63 seconds native /76.46 total. **Full-frame RGBA matches exactly**, and the replay visibly reproduces the house, trees, weapon and HUD. This larger workload still spends substantial time executing the complete startup history; the startup sample's5-second replay is not its latency claim.

Actual3D draw34094541 /program21127 exposes20 resources and genuine captured GLSL from the source-file-backed retained compile snapshots. GUI frame/pipeline/source verification passes. Source corruption/reconstruction, recursive interrupted-source cleanup and driver-binary rejection/source fallback/repair pass on the real GLES fixture under ABI2. Full C++,17 Python,33 generic GUI/Vulkan and4 real GLES regression suites pass. Exact paths, commands, captures and timing JSON are in the sample's `README.md` and `VALIDATION.json`.


## 2026-12-03 JIT validation and resident-state interaction

A reused plan descriptor is checksum-validated, but preparation checks candidate
entry presence rather than eagerly reading every235.9MB of source and every
binary. A binary is read once at consumption, its identity/length/SHA256 checked,
then passed to the driver. Source bytes are checked only for compilation,
inspection from source files, or fallback. Corrupt consumed source is rebuilt
from the checksum-verified original trace. Reports include
`validation_policy=on_use`; ready/candidate counts describe available prepared
entries, not an assertion that every unused payload was consumed.

Real fixture checks in `build/gles-jit-validation/` prove unused corrupt GLSL is
left unread, a valid binary still reproduces the source RGBA, and later binary
corruption causes trace-backed source repair plus genuine source fallback.
Missing-entry repair, valid-checksum driver rejection, wrong driver identity and
subsequent repair all preserve full RGBA. The warm game-map preparation phase
improves from4.182s to approximately0.60s without workers.

The separate resident checkpoint now retains loaded executables for covered
windows, so warm selections report `state_resident=true`, zero catalog binary
loads and zero source links. `--fresh --no-state-cache` preserves the finite
full-history comparison path with PSO binary reuse. Portable initial-state
capture/fresh-process disk snapshots remain open. See STATE_SESSION_20261203.md.
