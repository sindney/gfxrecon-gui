# GLES program preparation and binary reuse

The shared Android replay service automatically prepares supported source-backed programs before the first frame is rendered. Opening a trace also checks the program cache when the frame image is already cached. This lets later, previously unrequested draws reuse executables. Original source calls, resource writes and draws remain in the trace and execute normally; this is not a complete GPU-state checkpoint.

## Native flow

1. Before initializing EGL, the coordinator reads a checksum-bound source/link plan. A new plan verifies the actual device trace digest before and after collection. The host also verifies a newly uploaded trace against the replay identity before launch.
2. A fresh short-lived probe process obtains vendor/renderer/GL/GLSL/extensions/binary-format identity. The cache binds trace SHA256, compiler ABI, driver identity and Android build.
3. Missing programs are dispatched through a bounded queue to fresh `fork` + `exec` worker images. Each worker creates its own EGL context; neither GL objects nor compiler state are shared between workers. The coordinator never forks after initializing its replay EGL context. Arguments are allocated before fork; the child only sets its parent-death signal and execs.
4. Workers compile source and link with the recorded attribute/fragment bindings, separable flag and transform-feedback settings. Identical source/link inputs deduplicate. Each process has a bounded shader-object cache, exports the actual driver binary and exits. Program binaries retain their own format, length, driver identity and SHA256.
5. Replay skips eligible recorded compile callbacks, loads binaries at the corresponding original link calls and retains the upstream object/uniform/resource-location mapping. The original source observer still sees the actual recorded calls, so Pipeline/Shader/editing and instrumentation keep their GLSL. A source compile used by an unsupported/failed link is not skipped.

The plan preserves EGL share groups, object generations and last **compiled** source snapshots, including source arrays/explicit lengths and later uncompiled source mutations. Binary keys contain source/type, context profile and meaningful link inputs; retrievable-binary hints are non-semantic. Unsupported context attributes/link parameters and direct `glCreateShaderProgramv*` currently retain the original source path. The current prepared-source path supports represented GLES3 contexts; GLES2 remains source replay. These limits do not turn an on-demand slice without complete initial state into a replayable capture.

Compiler ABI 2 stores sources in checksum-bound files. The source/link plan now contains checked source descriptors; GLSL lives in separate content-addressed files. Workers load only needed source instead of each parsing a copy of the whole source pool. Reuse validates source length/SHA256; damaged source triggers reconstruction from the verified trace while keeping compatible binaries. Interrupted source-file staging is recovered recursively. Selected-call inspection can read the actual compiled-source snapshot from these files when the resident source observer reaches its32MiB budget; it reports the genuine compile call/provenance, not a fabricated shader-source call.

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
