# CLI guide

## Discover

```powershell
.\gfxrecon-cli.exe --help
.\gfxrecon-cli.exe replay --help
.\gfxrecon-cli.exe replay draw --help
.\gfxrecon-cli.exe describe > commands.json
.\gfxrecon-cli.exe doctor
```

No arguments, `help`, `--help` and `-h` show text help. `describe` exposes commands
and options as JSON. Normal commands write one JSON document to stdout. Read
`ok` and `result`, or `error.code` and `error.message`. The desktop session
command streams one JSON event per line. Progress goes to stderr.

| Exit | Meaning |
| --- | --- |
| 0 | Success |
| 1 | Operation failed |
| 2 | Invalid command/options |
| 3 | Device action required |
| 4 | Required tool/capability missing |
| 5 | Cancelled or timed out |

Common options: `--settings-dir DIR`, `--tools FILE`, `--target auto|local|android`,
`--serial SERIAL`, `--timeout SEC`, `--wait-device SEC`, `--quiet`. Settings default
to the executable directory, shared with the GUI.

## 1. Decode

```powershell
.\gfxrecon-cli.exe info --capture samples/indexed-cube.gfxr
.\gfxrecon-cli.exe dump --capture samples/indexed-cube.gfxr --out decoded
```

The default dump is static: no replay. Start with:

| Path | Contents |
| --- | --- |
| `manifest.json` | Capture/tool identity, options, completion |
| `index.json` | Submitted draws in frame/pass/execution order |
| `frames/0001/passes/.../pass.json` | Pass boundaries, attachments, classification |
| `.../draws/.../draw.json` | Arguments, state, descriptors, shader IDs |
| `pipelines/`, `shaders/`, `objects/` | Pipeline state, SPIR-V/GLSL/reflection, object data |

A matching completed dump is reused. `--overwrite` replaces a mismatched dump.
Use fresh output directories for replay commands.

## 2. Search by replay

```powershell
.\gfxrecon-cli.exe frames --capture samples/indexed-cube.gfxr
.\gfxrecon-cli.exe events --capture samples/indexed-cube.gfxr --draws-only
.\gfxrecon-cli.exe replay draw --capture samples/indexed-cube.gfxr --execution 0 --outputs --out inspect/cube
```

Select by `--execution I`, `--block B`, or `--draw DIR` for a decoded draw
directory. IDs come from the dump/events output; execution indices are zero-based.
Results list output directories, artifacts and timings.

For larger captures, inspect pass-end outputs first:

```powershell
.\gfxrecon-cli.exe dump --capture capture.gfxr --out decoded-pass --frames 1 --dynamic pass
```

Within a relevant pass, replay the midpoint execution and inspect the same color
attachment. Search the half containing the first appearance of the feature, then
confirm adjacent draws. Keep target/subresource identity fixed: clears, attachment
changes and later overwrites can break a simple monotonic search.
`--visualize original|solid|wireframe|depth|outline|uv` matches the GUI inspect modes.

```powershell
.\gfxrecon-cli.exe replay draw --capture samples/indexed-cube.gfxr --execution 0 --visualize wireframe --out inspect/wire
.\gfxrecon-cli.exe replay draw --capture samples/indexed-cube.gfxr --execution 0 --visualize outline --out inspect/outline
```

`image_png` selects COLOR 0 when available. All attachments remain in `outputs`.
Choose a specific output with `--attachment color:1|depth|stencil` or `--image ID`;
add `--mip N --layer N` for a subresource. `selected_output` identifies the chosen
image. Missing selections return `output_unavailable` with available metadata.
Nonzero mips/layers enable all-subresource readback, which can increase memory use.
Outline automatically prepares original/solid source passes; `diagnostic_sources`
records their manifests and timings. UV uses a compatible interpolated UV varying
from the effective fragment shader and reports unavailable when none exists.
Combine any mode with `--full`, shader overrides or indirect `--subdraw K`.
Wireframe requires device support. Diagnostic geometry ignores fragment discard
and stencil, as in the GUI.
`operation_timings` reports total processing wall time, accumulated replay wall
time, remaining frontend time and replay call count (including outline sources
and baseline runs). It excludes process startup and final JSON serialization.
`inspection_seconds` remains the single-draw total; `timings` describes the final
backend replay. `--execution` is global across the capture, not frame-local.

Inspect several candidates without exporting the static dump again:

```powershell
.\gfxrecon-cli.exe replay draws --capture samples/indexed-cube.gfxr --executions 0-2 --full --out inspect/candidates
```

Indexes/ranges are comma-separated, ordered and unique (maximum 4096). Original
mode merges readbacks per frame in chunks of `--batch-draws N` (default 32, maximum
256). Modes, `--subdraw` and `--baseline` use isolated strategy with shared import
and override compilation. `draws` lists each execution's status and result;
`batches` records shared replay provenance. On partial failure, exit 1 and
`batch_incomplete` point to the saved `result.json`, including completed draws.

## 3. Probe

```powershell
.\gfxrecon-cli.exe replay draw --capture samples/indexed-cube.gfxr --execution 0 --full --out inspect/cube-full
```

`--full` adds descriptors, textures and vertex/index bytes. Read shader inputs and
uniform/storage accesses alongside the vertex layout. Compare readbacks across
frames to distinguish changing geometry from changing transforms; a shader name
alone is not proof of skinning or animation.

`geometry` reports `submitted_triangles`, `unique_vertices`, per-record counts and
referenced buffer availability. Triangles include instances and degenerates at
input assembly, before tessellation/geometry amplification. Unique vertices are
distinct adjusted IDs across active records, independent of instances. Missing
indices can leave triangle-list counts known while unique vertices remain null;
restart needs index bytes. Unresolved dynamic topology and unsupported paths
include a reason. These counts describe submitted geometry, not visible pixels.

For batches, `dump --dynamic draws --draws pass=1/000` collects a pass's outputs.
`--dynamic full` requires `--draws`, such as `block=B` or `pipeline=P`. These tiers
can be expensive; narrow the selection first.

## Edit and verify

Replace `MOD` with a module ID from the draw/pipeline output:

```powershell
.\gfxrecon-cli.exe shader export MOD --capture samples/indexed-cube.gfxr --out edit
# Edit edit/module.glsl.
.\gfxrecon-cli.exe shader check MOD edit/module.glsl --capture samples/indexed-cube.gfxr
.\gfxrecon-cli.exe replay frame --capture samples/indexed-cube.gfxr --frame 1 --override MOD=edit/module.glsl --baseline
.\gfxrecon-cli.exe compare before.png after.png --out diff.png
```

`shader check` compiles/validates against the captured stage, entry and interface.
`--baseline` compares on the same target/options. `--validate` runs fresh Vulkan
validation. `perf --help` explains repeatable timing. Omitting overrides uses the
captured shaders.

Each CLI invocation performs a real replay; rendered results are never restored
from another session. Completed session artifacts remain as evidence, not as a
cross-session result cache. `--fresh` also disables GUI process-local snapshot
reuse for that request. Validation and performance measurements always run
fresh. Compatible target-generated PSO caches can remain warm and are separate
from rendered output. File content is hashed for replay/artifact identity
validation; timestamps alone are not trusted to prove unchanged bytes.

`replay frame --swapchain virtual|captured|offscreen` selects the same backend
mode exposed by `perf` (default: `virtual`). Use a matching mode for image checks,
for example `replay frame --capture C --frame 3 --swapchain offscreen --baseline
--override MOD=edit/module.spv --out images/offscreen-pair`. Each run and its
manifest record requested/effective mode; non-default modes require backend
confirmation. Swapchain modes remain separated in cache identities.

Replay commands (`replay frame`, `replay draw`, `replay draws`), `perf`, and
dynamic dumps accept `--memory-translation default|none|remap|realign|rebind`.
This is an explicit memory portability policy; it never automatically retries
with another mode. `default` preserves existing behavior: local macOS resolves
to `rebind`, while Windows and Android resolve to `none`. Explicit `none` remains
`none` on every target. For a capture whose original memory/address allocation
cannot be replayed on a different GPU, select a policy deliberately, for example:

```powershell
.\gfxrecon-cli.exe replay frame --capture capture.gfxr --frame 1 --memory-translation remap --out images/remapped
```

`memory_translation` records requested and effective policy with source
`backend_arguments` and `backend_confirmed: false`: effective here denotes the
mode passed to the backend, not a native-reported observation. Resolved modes
enter pipeline cache identities and comparison checks; requested policy
is also retained in request provenance. Dumps record the dynamic replay policy
in resume provenance. Use matching policies for image and performance pairs.

## GPU frame measurements

`perf --gpu-timing isolated-frame` measures device timestamps around the first
through last GPU submission of each selected frame. It supports one active
command queue per frame and replays the original capture. Earlier GPU work is
drained before the frame; no idle waits are inserted between its submissions.
This changes overlap with adjacent frames. The resulting GPU elapsed interval
may include dependency waits and CPU submission gaps between its endpoints.
Waits that gate the start timestamp are excluded. It does not represent pure GPU
busy time, display latency, or the game's normal frame latency.

Use `--swapchain offscreen` to avoid creating real swapchains, surfaces and
windows. This removes display-backed acquisition/presentation from replay;
dependency waits and CPU gaps between the GPU timestamp endpoints can still
contribute to the elapsed interval. The default remains `virtual`, which can
acquire real swapchain images and copy replay images for presentation.
`--swapchain captured` is also available and uses captured image indices with
the real replay swapchain.

Every run records requested and backend-confirmed effective swapchain modes.
GPU reports retain this under `gpu.swapchain` and `gpu.provenance.swapchain`;
the request manifest/cache identity includes `swapchain_mode`. Different modes
use separate pipeline cache identities and cannot produce a compatible GPU
comparison. Explicit offscreen replay fails if an older backend cannot confirm
its effective implementation; rebuild/update the bundled replay tool or APK.

For a manual Android baseline/modified sample pair:

```powershell
.\gfxrecon-cli.exe perf --capture captures/capture-1.gfxr --frames 2 --gpu-timing isolated-frame --swapchain offscreen --runs 1 --override MOD=edit/module.spv --target android --serial DEVICE --out profiles/pair-1
```

Use a new output directory when manually collecting another pair. GPU mode
defaults to one run per variant. Existing `--runs` remains available; it keeps
baseline/modified alternating order. There is no automatic warm-up, frame loop,
sample rejection, or steady-state detection. A few short-capture samples cannot
by themselves establish a small performance improvement.

Each run includes `gpu_measurement_file`, `manifest`, and a `gpu` report with
individual frame samples, raw timestamp ticks, timestamp period/valid bits,
availability, completion strategy, actual replay GPU/driver, shader replacement
evidence, cache policy/observations, and optional before/after telemetry.
`gpu_frame_deltas` compares corresponding frames within each pair. Different
frames are not pooled as repeated measurements. Incompatible device, scope,
backend/capture identity, cache policy, or pipeline-cache load state suppresses
that GPU delta.

The existing `frame_time_ms`, `fps`, `load_seconds`, and `frame_time_delta` fields
retain their CPU replay-elapsed meanings, including instrumentation overhead
when GPU mode is enabled. GPU values are separate.

GPU requests require the matching bundled replay executable/APK. Unsupported
timestamp queues, ambiguous frame boundaries, unsupported multi-queue or submit
configurations, invalid query results, and timeouts fail explicitly. No CPU
timer substitutes for a GPU result. Check `error.detail.gpu_report` and
`error.detail.replay_log` for backend diagnostics; a preflight scope failure uses
`gpu_profiling_unsupported`.

Thermal and GPU-clock readings are optional host-side observations outside the
timed frame. Their source, units, access status, observation interval and sensor
freshness are reported. Cached temperatures are not treated as current readings;
missing or denied sensors do not invalidate GPU timestamps. These snapshots do
not describe continuous clock or temperature behavior during a frame.

Cache provenance distinguishes result-cache bypass, excluded captured pipeline
data, target-generated pipeline-cache use, and uncontrolled driver/hardware
caches. No pipeline-cache file loaded does not imply all caches were cold.

Hardware counters remain separate from timestamps. Sustained mode below collects
them through the OEM Perfetto provider. Controlled Adreno workloads verify a
qualitative full/half fragment counter response; exact normalization and
per-shader attribution remain limited. Mali support requires independent validation.

## Optional counters for a fresh frame replay

GPU timing uses a fresh replay process for each outer run. Optional
`--counters` also measures device timestamps and
requires one explicit `--frames N`. Counters are off by default.
`--counter-profile all` is equivalent to `--counters`; `precision` and `bandwidth`
remain compatibility aliases for `all` and no longer filter acquisition.
`--counter-period-us` is accepted only with an active counter profile.

```powershell
.\gfxrecon-cli.exe perf --capture captures/capture-1.gfxr --frames 3 --gpu-timing isolated-frame --runs 5 --out profiles/gpu-5
.\gfxrecon-cli.exe perf --capture captures/capture-1.gfxr --frames 3 --counters --counter-period-us 1000 --runs 3 --override MOD=edit/module.spv --out profiles/counter-pairs
.\gfxrecon-cli.exe perf --capture captures/capture-1.gfxr --frames 3 --counters --runs 3 --out profiles/counters-3
```

`--runs` is the number of fresh processes per variant (default 1 for GPU timing
and counter requests). With overrides, baseline and modified runs alternate.
Each process loads captured state and executes the selected frame once.
There is no automatic in-process repetition, warm-up, or frame pacing.
The older `--sustained`, `--fps`, `--duration-ms`, and `--warmup-ms` options have
been removed and are rejected as unknown options. Replace them with outer
`--runs N` and, when useful, `--counters`.
Legacy CPU replay-time measurements and manual GPU frame ranges keep their
existing behavior; CPU replay timing retains its default three runs.
Plain `perf` without either GPU option retains this legacy CPU wall-time mode.
Use `--gpu-timing isolated-frame --frames N --runs N` for GPU-only measurements;
explicit `--counter-profile none` also enables GPU timing while leaving counters off.

Android OEM Perfetto providers support optional counter sampling on Adreno and
Mali devices with an accessible `gpu.counters` producer. This was tested on a
Mali-G720-Immortalis MC12 (V2339A, Android 16); the GPU vendor alone does not
guarantee that a phone exposes counters.
Configure the bundled `gpu_counter_producer` helper and matching replay APK.
All advertised metrics are exposed without a named-metric allowlist, including
ALU, bandwidth and unfamiliar vendor counters. IDs and units are discovered at
runtime. Simultaneous-counter block capacities constrain collection only when
the provider advertises such a limit; metrics not sampled for this reason stay
in the report as unavailable. Missing or sparse counter data remains explicit and does
not invalidate successful GPU timestamps.

GPU duration uses device timestamps. Counters are system-wide sampled estimates
in this frame window; averaging and clock alignment can blur boundaries, and
short frames may have few samples. Bandwidth rates do not establish exact bytes
per frame. Full/half fragment rates do not by themselves prove a particular
shader used FP16 arithmetic.

Mali MONOTONIC/RAW timestamps are mapped to BOOTTIME using direct trace clock
snapshots. The report retains `counter_clock_bridges`, original timestamps in
`gpu-counters-decoded.json`, observed offset variation and extrapolation distance.
Snapshot acquisition latency and drift between snapshots remain unverified;
observed offset variation is not an uncertainty bound. Missing/inconsistent clock
evidence leaves counters unavailable. Discovery and helper failures retain
`counter-producer.log` when available, alongside the selected producer identity.

The report retains `runs[].gpu.samples`, each run's `gpu.counter_window`,
`runs[].counters`, summary `metrics`, paired `comparisons`, CSV exports, and raw
counter artifacts. Counter plots use milliseconds relative to each frame
window's start and keep distinct replay sessions separate. GPU and counter
comparison policies retain device/driver, cache, shader-override, swapchain,
memory-translation, and selected-definition provenance. Unsupported or
incompatible numerical comparisons remain suppressed.

## Capture

### Desktop capture sessions

`gfxrecon-cli doctor desktop` reports the current host and each API's
`supported`, `available`, `code` and any `reason` under `result.apis`.
`describe` exposes the same information under `result.desktop_capture` and
lists `capture desktop` with `"output":"jsonl"`. OpenGL sessions support
Windows WGL and macOS CGL. Vulkan and Direct3D 12 sessions use the pinned
GFXReconstruct backend on Windows. D3D12 requires the `d3d12_tools` and
`d3d12_capture` directories; unsupported host requests fail with
`unsupported_platform` and exit code 4. Availability checks verify the capture tools. The launched
application still needs a working graphics driver and must present frames.

Launch Fury through the controller and keep its stdout open.

```powershell
.\gfxrecon-cli.exe capture desktop --api vulkan --exe C:\fury3d\examples\furye.exe --cwd C:\fury3d\examples --arg=--rhi=vulkan --frames 3 --out C:\captures\editor-session
```

```sh
./gfxrecon-cli capture desktop --api opengl --exe /path/to/furye \
  --arg=--rhi=opengl --frames 3 --out /tmp/editor-session
```

Use `--arg` for each literal argument, or `--args` for one quoted command line.
`--exe` accepts a macOS `.app` or its executable. Use a development build that
permits loading the CGL interposer. `--frames` is fixed at launch (default 3,
range 1 to 1,000,000). `--timeout` bounds startup and each capture request
separately (default 120 seconds). An armed, idle controller can run indefinitely.

1. Wait for the `armed` event. It contains the absolute `session` directory,
   the `requests` inbox, the `stop_file` path, and the `launcher_pid`. For Windows
   OpenGL this PID belongs to the launcher that starts the app.
2. Write `{}` to a temporary file in the inbox, close it and atomically rename
   it to `<request-id>.json`. Use 1 to 64 lowercase ASCII letters, digits,
   hyphens or underscores. Each ID can be used once per session. Temporary
   files with other extensions are ignored. The controller moves published
   requests out of the inbox and processes them one at a time in filename
   order. Submit the next request after completion if ordering matters.
3. Read `recording` and then `capture_complete` or `capture_failed`. A
   completion contains the absolute capture path and the inclusive, one-based
   application frame range. Frame numbers inside the Inspector start at 1
   within the captured window. The application can continue presenting while
   the controller finalizes the artifact.
4. Create the empty file at `stop_file` to end the controller. It drains an
   active capture and leaves queued requests unprocessed. The stop file stays
   in the session directory. Each launch uses a new directory. Ctrl+C or
   SIGTERM cancels the controller. The application stays running by default.
   Pass `--close-app` at launch to close it when the controller ends.

All session events include `schema`, `event`, `api` and `status`. Once a session
directory exists, events also carry its absolute path in `session`.

```json
{"schema":"gfxrecon-desktop-session/1","event":"capture_complete","status":"complete","api":"opengl","session":"/tmp/editor-session","request_id":"viewport-1","capture_path":"/tmp/editor-session/captures/capture-viewport-1/capture.trace","frame_range":{"first":181,"last":183,"count":3}}
```

`capture_failed` provides `error.code` and `error.message`. A session-level
failure has a null request ID. Invalid or duplicate requests leave the
controller armed. A backend failure or request timeout ends the controller.
`session_ended` reports `reason`, `game_running` and `close_app`. Options that
fail CLI parsing before a session starts use the normal CLI error format.

OpenGL traces include the startup and earlier calls as replay history. The
Inspector uses the adjacent `capture.trace.assets` manifest to index the
requested frames and uses the earlier calls for frame and draw replay. Keep
the trace and its asset directory together when moving a capture. History
uses temporary disk space while the controller runs and is limited to 4 GiB.
The wrapper stops writing history when it sees the session end at a present
boundary. If the controller disappears, the wrapper expires its heartbeat
after two minutes.

#### Open a completed capture in the GUI

```powershell
.\gfxrecon-gui.exe --open "C:\captures\editor-session\captures\capture-1.gfxr"
```

```sh
open -n /path/to/gfxrecon-gui.app --args --open "/tmp/editor-session/captures/capture-viewport-1/capture.trace"
```

You can also invoke `gfxrecon-gui.app/Contents/MacOS/gfxrecon-gui` directly.
Pass an absolute path when using Launch Services. The GUI opens `.gfxr` and
`.trace` files after initialization and reads adjacent assets in place. A
missing argument or unreadable capture opens a problem dialog.

### Direct3D 12 inspection

On Windows, select `--api d3d12` for `capture desktop`, and pass `--close-app`
so the target releases the staged `d3d12.dll`, `dxgi.dll` and
`d3d12_capture.dll` on End. The controller refuses existing proxy names and
keeps a recovery journal. `doctor desktop` lists active claims separately
from pending restorations; use `capture restore --session SESSION` for an
interrupted session once the owned process has stopped. `capture_complete`
means the layer finalized the capture and the published bytes were hashed;
indexing is a separate operation.

The same `info`, `frames`, `events`, `draw`, `pipeline` and `object` commands
accept D3D12 captures. Run `replay frame --capture FILE --frame 1` for the
presented image and `replay draw --capture FILE --execution 0 --full` for
verified post-draw outputs, root resources and input buffers. Prefer an
execution index when a recorded draw was submitted more than once. Use
`--validate` to collect native Direct3D diagnostics for the work replayed;
`incomplete` means messages were lost or truncated, not a clean pass.

D3D12 replay is local Windows only. Shader overrides, visualization modes
other than `original`, isolated indirect subdraws, Vulkan optimization and
swapchain/memory options, structured dump and relation queries, performance
measurement, and GPU counters are unavailable. Unsupported image formats
are retained as raw bytes; post-vertex evaluation is unavailable.

### Desktop OpenGL

Configure a [desktop apitrace installation](BUILD.md#desktop-opengl-capture-and-replay).
Capture starts when the app launches and finishes when it exits normally.
`--cwd` defaults to the executable's directory. `--timeout` defaults to
600 seconds and the recording limit is 4 GiB. The command validates and indexes `capture.trace` in the output
directory. Use `replay opengl` to get a selected frame or draw as a PNG.

```sh
./build/gfxrecon-cli capture opengl \
  --exe /path/to/fury3d/examples/fury --cwd /path/to/fury3d/examples \
  --args '../tests/lua/render_scenario.lua feature_hdr_off --rhi=opengl --render-thread=0 --screenshot /tmp/fury-opengl.png --screenshot-frame 10' \
  --out /tmp/fury-opengl
./build/gfxrecon-cli replay opengl --capture /tmp/fury-opengl/capture.trace --frame 11
```

Fury's screenshot flag exits the app after writing its PNG. The documented
feature scene uses Fury's existing inline render mode for macOS tracing.
Frame 11 includes the scene from Fury's screenshot frame 10 because the
trace also records a startup swap. `--execution N` instead of `--frame`
selects a zero-based draw execution. The Inspector's retracer reports a
`pipeline_state` path, a `resource_count` and any unavailable readbacks. The
pipeline directory contains `inspection.json`, image previews and the buffer
bytes used by the GUI. Depth-only outputs are grayscale PNG previews with
`"image_aspect": "depth"`. Add `--diagnostic solid|wire|depth|uv|outline`
to a selected draw to export its diagnostic preview. The JSON report includes
the original image and the separate overlay path.

Use `--shader-override FILE` to replace the vertex shader, fragment shader,
or both at a selected `--execution`. First replay that execution with no
override. Copy `call` from the CLI result and `trace_program`, `share_group`,
and `link_call` from `program` in the reported `pipeline_state` file. Use the
retained GLSL in `program.stages` as the starting point for your edits.

```sh
./build/gfxrecon-cli replay opengl --capture /tmp/fury-opengl/capture.trace \
  --execution 599 --shader-override edit.json
```

```json
{
  "schema": "gfx-gl-shader-override/1",
  "call": 19268,
  "trace_program": 14,
  "share_group": 2,
  "link_call": 663,
  "stages": {
    "fragment": "#version 330\nlayout(location=0) out vec4 fragment_output;\nvoid main() { fragment_output = vec4(1.0, 0.0, 1.0, 1.0); }"
  }
}
```

The IDs above are from one Fury capture. Replacement requires retained
vertex and fragment source for one linked program and compatible draw
bindings. The capture stays intact. `"compile_only": true` checks the edit
and renders the original draw. `--shader-override` and `--diagnostic` are
separate replay modes. The CLI reports compiler and validation errors.

```powershell
.\gfxrecon-cli.exe capture opengl --exe C:\fury3d\examples\fury.exe --cwd C:\fury3d\examples --args 'FeatureGame.lua --rhi=opengl' --out captured-fury
.\gfxrecon-cli.exe replay opengl --capture captured-fury/capture.trace --frame 2
```

### Vulkan

```powershell
.\gfxrecon-cli.exe capture windows run --exe tools/gfxrecon-gui-live.exe --cwd samples/test-res --trigger-after 2 --frames 3 --out captured
```

Before Android capture, install the compatible **replay APK**, which supplies
the capture layer. On Android 11+, install it with `--force-queryable` so the
target can see it; this usually avoids target manifest changes. From the extracted
Windows distribution:

```powershell
.\tools\adb.exe -s SERIAL install --force-queryable -g -t -r .\tools\android\replay-debug.apk
```

On Android 10, omit `--force-queryable`. The GUI's **Install replay APK** button
selects the flag automatically. The target must be debuggable, actively rendering
with Vulkan, and match the layer ABI (`arm64-v8a` for the bundled APKs). No capture
SDK or extra storage permissions are needed in the target: CLI capture uses its
private storage and `run-as`. See [Android setup](BUILD.md#android-capture-setup)
for layer visibility alternatives and troubleshooting.

Android sample (also install the bundled debug sample APK first):

```powershell
.\gfxrecon-cli.exe capture arm --package com.lunarg.gfxreconstruct.test.test_apps.test_launcher --args triangle --frames 3 --out capture-session
# Interact with the sample, then record.
.\gfxrecon-cli.exe capture trigger --session capture-session
.\gfxrecon-cli.exe capture end --session capture-session
```

`capture status` reports progress; `capture restore` recovers journaled settings
after interruption. Keep the phone authorized and unlocked. See command `--help`
for scheduling and device selection. Keep private captures and generated reports
outside Git, for example under `.sessions/`.
`capture arm` configures the layer before restarting the app; trigger recording
after reaching the desired scene and use `capture end` to restore settings.
An app already running before layer setup must be restarted to load the layer.
Android recording events are merged from the layer file and game-scoped logcat,
with duplicates and other sessions excluded. The session retains `layer.log`,
`layer-logcat.log`, and `capture-events.log`. Short trimmed captures can still
require a large initial resource snapshot. The CLI waits for a recording-finished
event before retrieval; a timeout does not make an existing partial file valid.

Advanced manual Android recording keeps the app and session armed between clips:

```powershell
.\gfxrecon-cli.exe capture arm --package com.example.game --frames 0 --out manual-session
.\gfxrecon-cli.exe capture start --session manual-session
# Interact with the app, then finish and retrieve the clip.
.\gfxrecon-cli.exe capture stop --session manual-session
# Repeat start/stop for more clips, then restore settings.
.\gfxrecon-cli.exe capture end --session manual-session
```

`start` returns when recording begins; calling it again while recording does not
start another clip. `stop` waits for finalization, retrieves and verifies the file,
and leaves the app running. Repeating `stop` without another recording returns no
new files. Stop before `end` to retrieve a manual clip; `end --close-game` closes
the app. The GUI combines finishing a manual clip and ending the session into
**End session**. The C++ capture API also retains separate `Capture`,
`StopCapture`, and `End` operations for automation.

### Android GLES finite capture

`capture android-gles` is a separate, finite `apitrace`/GLES backend. It does not
use the Vulkan/GFXReconstruct layer. The GUI can capture and browse `.trace` calls
and frames. For replayable gameplay, launch with `--full-history` and trigger once
after reaching the scene. This bounded baseline retains startup/resource history;
it has higher overhead and can generate gigabytes. Ordinary idle slices omit
startup state and remain browse-only. End and relaunch for each replayable capture.

`replay gles --capture FILE --frame N` or `--execution N` performs genuine local
`glretrace` replay through exactly the selected native call for self-contained
traces. Add `--device --serial SERIAL` to use our native Android EGL pbuffer
runner (`gles_retrace`), with no RenderDoc or Python runtime. `--package PKG`
selects the debuggable app for replay scratch files; validated capture manifests
supply it by default. Missing initial state returns `missing_initial_state`. Output caches bind the trace, runner, device build and exact native call. Device uploads reuse one checksum-verified
input slot with a 4 GiB input quota. Each replay's executable, PID and snapshots
are cleaned after success/failure/cancellation; an interrupted run is recovered
before the next replay. The latest input remains cached for subsequent draws.
Use `replay gles-cleanup --package PKG --serial SERIAL` to release that input
cache explicitly; host captures and replay outputs are preserved.

```powershell
.\gfxrecon-cli.exe capture android-gles start --package com.example.gles --full-history --history-max-bytes 2147483648 --history-duration-ms 240000 --out captures
# Play to the desired scene, within the configured startup-history limits.
.\gfxrecon-cli.exe capture android-gles trigger --session captures/job-<id> --frames 2
.\gfxrecon-cli.exe capture android-gles stop --session captures/job-<id>
.\gfxrecon-cli.exe replay gles --device --capture captures/job-<id>/capture-<request>/<request>.trace --frame 2
.\gfxrecon-cli.exe replay gles --device --capture captures/job-<id>/capture-<request>/<request>.trace --execution 0
```

Frames and execution indices are relative to the requested window; the complete
trace retains warmup history for replay. Import indexes only that window and
verifies manifest hash and size before trusting frame metadata.
Transfers use a cancellable byte-based deadline (30 seconds plus one second per
MiB, capped at 30 minutes), with size and capture checksum validation.

In the GUI, choose Android / **OpenGL ES (apitrace)** / **N frames**. Replayable
capture is enabled by default. Launch, play to the scene, Capture once, then
End session. The GUI defaults to 3 GiB of compressed trace storage and 30
minutes from launch. Adjust them under **Advanced capture options** if needed.
Open the result and choose Android replay to render frames or selected draws. Save As
preserves metadata, completion evidence and previews beside the trace under
`<filename>.trace.assets/<sha256>/`; keep this companion folder with the trace.
Selected draw replay now exports active sampler texture previews and readable
color/depth attachments into the replay cache's `inspection.json`. Depth-only
passes export their actual depth attachment with a float32 depth companion;
they do not require a color attachment. ASTC/ETC and float texture previews are
decoded on the replay device. Preview metadata distinguishes the source storage
format from decoded RGBA8 data. Multisample depth resolves, general buffer
readback, compact initial-state snapshots and repeated replayable triggers within
one launch remain unfinished. Probe image support with `doctor gles --operation
image_readback` (owned runner inspection protocol 1).

Replay uses bounded trace-node recycling and contiguous float-array storage by
default. These optimizations preserve the recorded GL calls and native call IDs;
earlier draws are not discarded. For reproducible profiling:

```powershell
.\gfxrecon-cli.exe replay gles --device --capture capture.trace --frame 2 --profile
.\gfxrecon-cli.exe replay gles --device --capture capture.trace --frame 2 --profile --reference-parser
.\gfxrecon-cli.exe replay gles --device --capture capture.trace --frame 2 --fresh
```

`--profile` always executes replay and writes aggregate native parser/callback
timings, plus host identity, upload, runner and readback phases. `--fresh` bypasses
the selected-image cache. Use the phase timings to distinguish startup-history reconstruction from draw execution and readback.

The capture command performs preflight, app-private staging, short-lived
native JDWP injection, bounded on-device recording, trace retrieval,
SHA-256/completion validation, `apitrace info --dump-frames` parsing, atomic
publication, and recovery in one invocation. JDWP is closed before recording;
the agent records autonomously and publishes `complete.json` only after the
trace writer closes.

```powershell
.\gfxrecon-cli.exe doctor gles
# Launch-time one-shot capture:
.\gfxrecon-cli.exe capture android-gles --package com.example.gles --frames 30 --max-bytes 67108864 --out gles-captures
# On-demand (armed) session: launch with idle agent, trigger N frames in-game, then stop:
.\gfxrecon-cli.exe capture android-gles start --package com.example.gles --out gles-captures
.\gfxrecon-cli.exe capture android-gles trigger --session gles-captures\job-<id> --frames 10
.\gfxrecon-cli.exe capture android-gles stop --session gles-captures\job-<id>
```

The command requires an authorized, unlocked ARM64 Android 10+ device, a
debuggable package, a checksum-verified `libgles-agent.so` and the pinned
apitrace 14.0 Windows validator. `doctor gles` reports the backend, agent,
validator, supported ABIs and unsupported operations; `doctor --no-versions`
reports tool presence without invoking placeholder tools. Each job writes to a
unique `job-<id>/` directory and retains `diagnostics.log`,
`device-journal.json`, `complete.json`, `manifest.json` and `<id>.trace`.
Retries never overwrite a previous job.

Capture, validation and trace browsing are supported. Frame/draw replay is
conditional on complete startup state and a compatible runner; `doctor gles`
reports these conditions separately. The current owned runner adds selected-call
pipeline/source/binary interfaces, actual vertex/index/uniform-buffer bytes and
source-backed shader editing, separate-program inspection, subdraw and texture
subresource selection, and source-backed draw diagnostics. GPU counters, complete
compact snapshots and repeated replayable triggers remain unfinished.

Use `describe` for the command schema and platform-independent capability
categories. An explicit `doctor gles --operation capture` checks the configured
agent and validator. Replay operations check the owned runner and the
protocols they require. `doctor gles --operation resident_state_replay` checks
resident and program cache support. These tool checks do not determine
coverage for a particular trace or draw.

`--subdraw N` selects an actual multi-draw prefix, preserving earlier commands;
omit it for aggregate replay. Instance count is independent of command count.
`--image-view FILE` requests `gfx-gles-image-view/1` with exact native `call`,
`category: "input"`, `image_id`, `target`, `binding`, `uniform`, `mip`, `layer`,
`face` (0–5), and `slice`. Use the returned inspection metadata for those identities.
Allocation/source mip counts differ from levels already exported; invalid or
unproven addresses fail rather than resizing another mip.

`--diagnostic original|solid|wire|depth|uv|outline` renders real source-backed
geometry/instances with independently cached GPU masks. The primary image is a
display composite; `diagnostic-view.json` records original/mask provenance and the
overlay, while resource artifacts retain original samples. Depth compares against
pre-draw depth. UV reports its real varying and reference base-mip extent;
`--uv-varying NAME` selects a supported retained input. Opaque binaries, separate
pipelines, multisample and shader storage side effects are limited. Fragment
discard, custom depth/sample masks and stencil are not emulated.

`--checkpoint-audit` records a bounded native inventory immediately before the
recorded window (or selected call for a self-contained launch trace). Returned
`checkpoint_audit` binds the inventory to trace/runner/device identity and lists
incomplete serialization classes. It always reports `restorable: false` and
`fallback: "full_history"`. This preparation prototype does not restore GPU state
or reduce selection latency. The complete state contract is tracked in
[CHECKPOINT.md](../openspec/changes/android-gles-portable-state/CHECKPOINT.md).

Configure optional `gles_index` for faster first import of full-history captures.
The checksum-verified native host helper scans the startup prefix once and fully
decodes only the requested window, retaining exact call IDs and arguments. It
uses the same cache format as legacy import, so validated existing indexes remain
reusable. Cross-boundary pending arguments or out-of-order calls require full
decoding. Full source hashes before and after conversion still reject same-size
rewrites; no timestamp-only hash shortcut is used. This optimizes browsing/import,
independently of the device replay checkpoint work.

`replay gles --device --execution N --post-vs --mesh-instance 0` requests actual
device transform-feedback positions alongside input buffers. The returned
`pipeline_state` JSON identifies the original call and the files/layouts in its
`mesh`, `buffers` and `mesh.post_vs` sections. Post-VS needs complete retained
vertex/fragment source and a supported, bounded draw without shader side effects;
opaque binaries retain their input geometry and a specific post-VS limitation.

#### Saved-draw triangle density

For a saved GLES replay bundle, a standalone reference measures subpixel projected triangles by tile:

```powershell
python scripts/gles_projected_triangle_density.py <replay-dir>/pipeline.json --out-prefix <existing-dir>/density --tile-size 16
```

This requires `mesh.post_vs` from a selected direct `GL_TRIANGLES` draw and Pillow for PNG output.
It writes `density.png` and `density.json` with exact counts and a legend. The count is geometric
and pre-depth, not fragment overdraw, device cost, or a live replacement.

`--shader-override FILE` accepts a `gfx-gles-shader-override/1` JSON document:

```json
{
  "schema": "gfx-gles-shader-override/1",
  "call": 58,
  "trace_program": 3,
  "share_group": 1,
  "generation": 3,
  "stages": {
    "fragment": "precision mediump float; void main(){gl_FragColor=vec4(0,1,0,1);}"
  },
  "compile_only": false
}
```

Use the identities from that selected draw's `pipeline_state`; the values above
are only an example. `compile_only: true` validates compilation/linking and keeps
the original draw. A false/omitted value applies the candidate at that selected
draw, preserving earlier draws and the capture file. Omit the override to reset.
Cache identity includes the complete request. Native compiler/linker failures
return `shader_compile_failed`. Complete source-backed monolithic programs are
supported; opaque/separable/storage-block programs have explicit limits.
Success requires nonzero call and frame counts, a matching SHA-256 and a
successful pinned validator parse; a trace header, stale completion record or
missing `complete.json` returns `trace_incomplete` and publishes nothing.
Stable failures include `invalid_manifest`, `validator_failed`,
`jdwp_unavailable`, `missing_capability`, `device_busy`, `device_disconnected`,
`transfer_interrupted`, `cancelled` and `timeout`. Cancellation resumes/releases the waiting app and
restores only owned debug-app state, port forwards and job files. If the
device is unplugged while recording, the job fails as `device_disconnected` after
a 10 s grace window and keeps its journal marked `recovery_pending`; after
reconnecting, run `capture restore-gles --session <job-dir>` to stop the app and
remove the job's staged files and debug-app setting.

The command is enabled when `doctor gles` reports a checksum-verified agent and
the pinned validator (`tools.gles_agent`, `tools.apitrace`); otherwise it returns
`missing_capability` (exit 4). Two workflows are supported:

- **One-shot launch-time capture (`capture android-gles --package PKG ...`):**
  records immediately from app launch for `--frames N` (default 30), then stops
  the app and restores device state.
- **On-demand session (`capture android-gles start | trigger | stop`):**
  Without `--full-history`, `start` launches the app paused, injects the agent in `idle` mode (hooks
  installed, zero trace serialization, no trace file open, single atomic load on
  the call wrapper fast path), clears the global `debug-app` wait flag, and
  leaves the app running with an open session journal (`cleanup_state:
  "session_ready"`). Each `trigger --session <job-dir> --frames N` writes a
  versioned `control.json` (`gles-agent-control/1`) with a unique `request_id`,
  waits for `status-<request_id>.json`, retrieves and validates
  `capture-<request_id>.trace`, publishes it under `<job-dir>/capture-<request_id>/`,
  and deletes the device-side copy so repeated triggers in the same session do
  not fill storage. `stop --session <job-dir>` (or `capture restore-gles`)
  force-stops the app and removes all owned files. Each CLI subcommand holds
  the per-serial `DeviceLock` only for the duration of that command, so external
  launch automation or `adb` can drive the target between `start` and `trigger`.

  Cancelling an active trigger discards that request's trace. The next trigger
  can reuse a browse-only session. If the device is disconnected before
  `trigger`, the CLI reports `device_disconnected` and keeps the recovery
  journal. Reconnect to retry or use `capture restore-gles --session <job-dir>`
  to restore the session.

Existing Vulkan/GFXReconstruct capture commands are unchanged.

#### Measured support (acceptance gate)

Results below were measured with the bundled agent and validator; they define
the first-release support envelope rather than a general compatibility claim.

| Item | Value |
| --- | --- |
| Device verified | Android 16 / API 36, arm64-v8a |
| Minimum Android | API 29 (preflight); newer versions verified only as listed above |
| Supported ABI | `arm64-v8a` only |
| Agent identity | Pinned fork of apitrace 14.0, NDK r26, xhook 1.1.12, static C++ runtime, trace container v6 |
| Validator | apitrace 14.0 Windows build, `apitrace info --dump-frames` |
| Small GLES fixture, 30 frames | 585 calls, 61,336 trace bytes, validator frames 30 |
| Small GLES fixture, 600 frames | 10,845 calls, 268,591 trace bytes |
| Frame pacing overhead (recording) | fixture frame 360 at 5,911 ms without the agent vs 5,944 ms with it (~0.6%, app is frame-capped) |
| Idle mode overhead (2 min / 7,200 frames) | fixture frame 7,200 at 121,873 ms plain vs 122,309 ms with idle agent (~0.36%) |

Failure-path results (same device, no artifact published in any case):

| Scenario | Stable result |
| --- | --- |
| Cancel while recording | `cancelled`, state restored |
| Unreachable frame bound | `timeout`, state restored |
| Corrupt native library | `native_initialization_failed`, state restored |
| USB unplugged while recording | `device_disconnected` after 10 s; `capture restore-gles` completes recovery after reconnecting |
| `trigger` with missing or already-stopped session | `no_session` (exit 1) |
| `trigger` after target app exited or was force-stopped | `app_not_running` (exit 1) |
| `start` passed `--frames`/`--duration-ms`/`--max-bytes` | `usage` (exit 2) |

Measured limitations:

- Hooks are installed only into application modules (`/data/**/*.so`), plus
  `dlopen`/`android_dlopen_ext` in `libnativeloader` so late-loaded game modules
  are refreshed before their first graphics call. Platform (`libEGL`,
  `libandroid_runtime`, `libhwui`) and vendor driver libraries are deliberately
  not patched; patching them deadlocks the app inside the platform's own EGL
  locks.
- Program-binary calls (`glGetProgramBinary*`, `glProgramBinary*`,
  `glGetProgramiv(GL_PROGRAM_BINARY_LENGTH)`) pass through to the real driver on
  Android so applications with mandatory program-binary caches do not
  abort during gameplay; this means traces captured from warm shader caches may
  reference driver-specific program binaries rather than GLSL source unless the
  shader was compiled during the recorded window.
- Only EGL/GLES entry points are recorded. Desktop-GL symbols have no real
  counterpart on a GLES device; the agent reports them as unresolved real
  symbols in `agent.log`, which is expected and not a failure.
- Frame replay, offline inspection, resource readback, shader editing, mesh
  inspection and GPU counters are unavailable for these traces in the CLI.

Release-gate command (acceptance harness, not the public CLI path):

```bash
./build/Release/gfxrecon_core_tests.exe --gles-acceptance-capture \
  SERIAL com.example.gles "" \
  <repo-root>/build-tools/gles-device-acceptance \
  <repo-root>/build-tools/gles-acceptance-tools.json
```

Successful output reports a job ID, trace path and `"restored": true`; the job
directory contains `manifest.json`, `complete.json`, `diagnostics.log`,
`device-journal.json` and `<job>.trace`. Optional trailing `key=value` arguments
`frames`, `timeout_s`, `duration_ms`, `max_bytes`, `cancel_after_ms` and `agent`
drive the failure-path checks.

Windows automation can use separate trigger and stop files:

```powershell
.\gfxrecon-cli.exe capture windows run --exe game.exe --cwd game-dir --trigger-file start.capture --frames 0 --stop-file stop.capture --out manual-windows
```

From another terminal, create `start.capture` when ready, then `stop.capture`
to finish. Use fresh signal paths or remove old signal files before running;
an existing file is acted on immediately. The command retrieves and verifies
the finished capture and closes its launched app. Bounded Windows captures still
use `--frames N` without `--stop-file`.

## Static relationship queries

```powershell
.\gfxrecon-cli.exe index build --capture C.gfxr
.\gfxrecon-cli.exe index info --index relations.sqlite
.\gfxrecon-cli.exe query fields --entity executions
.\gfxrecon-cli.exe query draws --capture C.gfxr --frame 1 --pass 2 --shader 1392 --stage vertex --columns execution,block,pipeline_id,index_count,instance_count --limit 50
.\gfxrecon-cli.exe query pipelines --index relations.sqlite --shader 1392
.\gfxrecon-cli.exe query stats --index relations.sqlite --kind draw --group-by frame,pass
.\gfxrecon-cli.exe draw --capture C.gfxr --execution 0 --section rasterization
.\gfxrecon-cli.exe pipeline 12 --capture C.gfxr --columns pipeline_id,name --section shaders
```

`index build` returns the published database path and snapshot identity. It reuses
compatible decoded metadata and indexes, without replay, a device, shader
extraction/disassembly or a dump tree. `--rebuild` publishes a new owned generation
while existing readers keep their original snapshot.

Every list/stat query requires exactly one of `--capture FILE` and `--index FILE`.
The capture form validates current source identity and ensures a matching index.
The index form reads an immutable snapshot directly; original capture, converter
and decoded evidence may be offline. Responses identify the as-indexed source and
report external evidence availability, rather than claiming the source is current.

`query executions`, `draws`, `pipelines`, `shaders` and `passes` share frame, pass,
pipeline, shader, stage and execution-kind filters. Different filters are AND;
repeated or comma-separated values within one filter are OR. Frames are one-based;
passes are zero-based within a frame, so `--pass` requires one explicit `--frame`.
Shader and stage must match the same captured pipeline-stage edge. These are
binding relationships, not proof that shader instructions ran or affected pixels.
Missing bindings remain unresolved coverage; unavailable indirect counts are null.

`query fields --entity executions|pipelines|shaders|passes` discovers canonical
column/section names, types, defaults and filterability without opening a source.
`--columns` projects rows; `--section` adds structured details. Rasterization detail
includes recorded static and dynamic components and discloses unresolved effective
state. Source/evidence metadata appears once in `gfxrecon-query/1` responses.

Pages default to 100 rows, maximum 1000. Follow `page.next_cursor` with the same
snapshot, filters, columns and sections to continue deterministic ordering. Changed
queries or stale snapshot cursors fail. `--count` explicitly requests total rows.
`query stats` counts submitted executions, splitting draw/dispatch counts; its
default grouping is `frame,pass`. Other groups are `pipeline_id` and `shader_id`.
Shader groups can overlap because one execution can bind several modules.

Existing unprojected `draw --block B [--occurrence K]`, `pipeline ID` and `object ID`
retain their full dump-equivalent documents. `draw --execution I` also returns that
full document unless projection is requested; zero is valid. Execution selection
conflicts with block/occurrence selection. Projection is static and never causes
resource readback or replay.

```powershell
.\gfxrecon-cli.exe query draws --index relations.sqlite --columns execution,block,pipeline_id --limit 50 --export draws.csv --export-format csv
.\gfxrecon-cli.exe query executions --index relations.sqlite --columns execution --section arguments --export executions.jsonl --export-format jsonl --all
```

Exports contain the selected page by default. Export-only `--all` follows pages
with bounded memory, starting at any supplied cursor. Stdout contains one compact
JSON receipt with identity, row count and file path, without duplicating the table.
JSONL preserves JSON types and exact unsigned IDs. CSV uses catalog/projection
field order, quotes non-null values and doubles embedded quotes; null is an empty
unquoted cell, while an empty string is `""`. Structured values use compact JSON
inside the quoted cell. Output is staged privately and published only on success;
cancellation/failure preserves an existing destination. Export destinations cannot
replace the index or recorded source/decoded evidence.

### Android artifact transfer integrity

Uploads wait for the Android receiver to consume the declared byte count and
verify SHA-256 before publishing the file. ADB's `exec-in` exit alone does not
establish completion. Each upload uses its own staging files, so a failed or
cancelled upload cannot replace a valid destination. Reusable capture-cache
entries are also checksum-verified before replay uses them.

When the bundled `artifact_transport` helper is available, Android replay sends
artifact bundles with LZ4. The header precedes the compressed payload and records
protocol, codec, uncompressed length, payload length and the XXH64 checksum of the
entire uncompressed bundle. The receiver verifies frame completion, both lengths,
the content checksum and artifact records before publishing files. Invalid data
fails the replay; it is never silently retried as successful raw data. Cancellation
removes private staging files. Raw transfer remains available when the optional
helper cannot be used (or its configured path is empty).

`backend_timing.artifact_transfer` in the replay manifest records `codec`,
`integrity`, `raw_bytes` and `wire_bytes`. Every request performs a real replay;
the timings describe that replay.

### Convert an Android GLES RenderDoc frame

The Windows Inspector build accepts single-frame Android OpenGLES RDCs with
frame schemas **`0x1A` through `0x24`**, inclusive, and binary RDC containers
`0x100` through `0x102`. Run `gfxrecon-cli setup renderdoc` once to download and
verify the official Windows x64 portable ZIP. Inspector installs the bundle
under `tools/renderdoc/1.43` in its settings directory. The same
`--settings-dir` makes the installed decoder available to later commands.
The setup command downloads the decoder. Conversion runs offline, and
Inspector replays the resulting trace without RenderDoc.
[RenderDoc 1.43 Windows x64 ZIP](https://renderdoc.org/stable/1.43/RenderDoc_1.43_64.zip)

You can also point `renderdoccmd` in `gfxrecon_tools.json` at an existing
RenderDoc 1.43 executable. This takes precedence over the managed copy. Keep
the portable bundle together so the executable can load its DLLs. Run
`gfxrecon-cli doctor` to verify the decoder and the apitrace 14.0 validator.
The conversion receipt reports the capture producer version and frame schema
separately. These schema numbers are independent of the OpenGL ES API and
the RenderDoc release that recorded the capture. `doctor` reports the range
as `frame_schema_min` and `frame_schema_max`.

```text
gfxrecon-cli setup renderdoc
gfxrecon-cli convert rdc-to-trace --input capture.rdc --output frame.trace
gfxrecon-cli replay gles --capture frame.trace --device
gfxrecon-cli replay gles --capture frame.trace --device --execution 0
```

Conversion writes a standalone apitrace v6 file and an optional
`frame.trace.conversion.json` provenance receipt. The receipt records input and
output hashes, timings, the synthesized setup boundary, and the mapping from
RenderDoc chunks to native call IDs. Pass a mapped ID to `replay gles --call`
to inspect that draw.

For GUI replay, open the trace with **Automatic** or select a phone under
**Replay device**. Automatic uses Android for standalone GLES traces.
The GUI and CLI use Inspector's bundled debuggable `replay-debug.apk` for a bare
trace. Install that APK on the selected device. The CLI also accepts
`--package PKG` to select a different debuggable package.

The covered profile uses one EGL context, retained vertex and fragment GLSL,
indexed draws, and the resource layouts and GL commands exercised by the
repository Android fixture and supported reference captures. Replay requires a GPU and driver that
support the recorded GLES operations and formats. The converter preserves
GLES buffer textures, including whole-buffer and ranged attachments, on
targets that support them. Multisampled and multiview render targets are
outside this profile. The converter restores legacy framebuffer and uniform
state when the capture supplies it. RenderDoc `0x24` annotations are omitted
from the trace. Floating-point uniforms retain NaN and infinity values.
RenderDoc's XML export describes NaNs without their original payload bits.
The converter applies recorded mapped-buffer writes to their original byte
ranges. Zero-timeout client fence polls with no flush flag are omitted.
Blocking and flushing waits require additional synchronization support.
If RenderDoc replaced a vertex attribute offset with a placeholder,
conversion can restore it from a matching recorded format call. A draw
that needs an unresolved offset requires a capture-specific repair.
The converter reports the failing phase for unsupported state, malformed
input, missing data and timeout.
Choose a new output filename if the trace or receipt already exists. After a
forced interruption, the trace can be used if publication completed and its
hash matches the receipt. Retry under a new output name if an orphaned receipt
blocks the original path.

#### Repair a missing vertex attribute offset

Pass `--vertex-layout-repair FILE.json` to `convert rdc-to-trace` when
independent evidence supplies the offset. Use the input RDC's SHA-256 and the
attribute format and buffer binding at the draw that needs the repair.

```json
{
  "schema": "gfxrecon-rdc-vertex-layout-repair/1",
  "input_sha256": "<SHA-256 of the original RDC>",
  "repairs": [
    {
      "vao": 12,
      "attribute": 4,
      "binding": 2,
      "stride": 24,
      "components": 4,
      "type": 5131,
      "normalized": false,
      "integer": false,
      "relative_offset": 8,
      "evidence": "An independent API trace records this instance layout."
    }
  ]
}
```

The converter checks the file hash, placeholder, format, binding and stride.
It applies the repair before the first draw that needs it. Applied repairs
produce a warning on stderr and are recorded in `mapping.vertex_layout_repairs`
in the conversion receipt. Unused or mismatched repairs fail conversion.
The output trace contains the repaired state for standalone replay.

#### Replay correctness on Android

Compare selected intermediate and final replay images against a reference from the same capture. Use the same GPU and driver when validating exact pixel parity. For an input that records a placeholder vertex offset, the independently verified repair is identified in the conversion receipt.

### GLES application shader source associations

Owned Android runners can load a trace-bound GLSL companion during replay. Open **Import shader sources** in the GUI or import it with the CLI:

```powershell
.\gfxrecon-cli.exe shader gles-sources --capture capture.trace --source-pack program-sources.json
```

The JSON uses schema `gfx-gles-program-sources/1`, the original capture's `trace_sha256` and a `programs` array. Each program has a captured driver binary's `format` and `binary_sha256`, and a `stages` array. Each stage supplies its name (`stage`), `source` and `source_sha256`. Use binary identities from GLES pipeline inspection. Companions are stored beside the trace under its digest and participate in the replay cache identity.

### Live shader diagnostics

`capture android-gles start --live-diagnostics` opens a session whose agent answers
`gles-live-diagnostics/1` requests at protocol version 2 while the application runs. A rule can name
a built-in view (`solid`, `tint`, `uv`, `uv_density`, `program_id`) or an explicit custom stage override.
For the projected area and per-tile count of small triangles, use `live-density` on a running session or the [saved-draw reference](#saved-draw-triangle-density).

```powershell
.\gfxrecon-cli.exe doctor gles --operation live_shader_diagnostics
$launch = .\gfxrecon-cli.exe capture android-gles start --package com.example.gles --live-diagnostics --out captures | ConvertFrom-Json
if (-not $launch.ok) { throw $launch.error.message }
$session = $launch.result.session
# Play into the scene, then list programs and copy a full identity from the inventory file.
.\gfxrecon-cli.exe capture android-gles live-list --session $session --inventory-file
$program = '<context>:<program>:<digest>'
.\gfxrecon-cli.exe capture android-gles live-apply --session $session --view program_id --identity $program --color-slot 1
.\gfxrecon-cli.exe capture android-gles live-screenshot --session $session --label highlight
.\gfxrecon-cli.exe capture android-gles live-clear --session $session
.\gfxrecon-cli.exe capture android-gles stop --session $session
```

Each live action is a finite command that writes one JSON document with `ok`, `command` and `result`,
using the documented exit codes. `live-list` samples recent draws for about 1.5 seconds (recent binds if
using the narrow hook profile without `--draw-counts`). With draw interception,
the agent keeps session draw coverage independently of the replacement cache.
Each row reports its program identity (`<context>:<program>:<digest>`), total
intercepted draw calls, calls in the sample, last draw frame, and available
fragment digest and preview. Multi-draw submissions count as one intercepted
call. The frame number advances on successful EGL presentations across the
session.

```powershell
$page = .\gfxrecon-cli.exe capture android-gles live-list --session $session --drawn --limit 128 --inventory-file | ConvertFrom-Json
.\gfxrecon-cli.exe capture android-gles live-list --session $session --cursor $page.result.next_cursor --inventory-file
.\gfxrecon-cli.exe capture android-gles live-list --session $session --last-frames 60 --unlisted --inventory-file
```

`--drawn` includes programs observed earlier in the session, including those
evicted from the replacement cache. `--last-frames N` includes the last N completed
presentation intervals and the current in-progress interval. `--unlisted` shows
the programs that would be absent from the ordinary first page of the same
sample. It combines with the frame filter to surface recent omissions.
An ordinary first page holds up to 256 rows. Follow `next_cursor` for all matching
rows from the same snapshot. A fresh query replaces that snapshot. `--inventory-file`
saves one page under `<session>/live/` and returns its path on stdout.

`inventory_coverage` reports distinct drawn programs, distinct drawn programs
evicted from the cache, unresolved identities, and programs missing from the
ordinary first page, including omissions from the current sample. A program
that only bound is absent from draw coverage. An unresolved row can acquire a
digest on a later draw. Rows marked `retired` describe program lifetimes that
have ended. The agent budgets eight inventory source reads per
125 ms interval and keeps at most 512 preview bytes per resolved row. Memory
grows with observed program lifetimes. The ledger stores metadata and short
previews and leaves shader replacements unchanged. Use `live-inspect` after
the identity resolves.
`live-apply` and `live-clear` return the replacement status. `live-status`
returns the status alone. `live-screenshot` writes the image and a JSON record (rule set, counters,
time) under `<session>/live/` and returns both paths; the image is a screenshot of the device taken
while the game was running, not a replayed frame. A screenshot that cannot be taken fails for that
screenshot only and leaves the session running.

On an updated agent, pass `--expected-generation N` to `live-apply` or
`live-clear` to commit only if generation `N` is still current. On conflict,
read `live-status` before deciding whether to retry; the rejected update does
not change shader rules or texture overrides. Omitting the option keeps the
usual unconditional behavior. `--rule-edit prepend` installs one exact-identity
rule before the existing rules; `--rule-edit revert` removes it only from the
generation it created. Both operations require `--expected-generation`.

`live-highlight --identity CONTEXT:PROGRAM:DIGEST [--draw-fbo ID]` requests a
Solid highlight without changing persistent rules. It requires full draw
hooks and an updated agent. Poll `live-status` for `highlight` and verify its
`request_id`: the agent arms for up to five seconds and expires the pulse
three seconds after the first highlighted draw, even without a host client.

#### Trigger a frame capture during a live edit

With the default full hook profile, use the same session for shader edits and
frame capture. Leave the rule active, then trigger a bounded capture and take
a screenshot of the edited scene.

```powershell
.\gfxrecon-cli.exe capture android-gles live-apply --session $session --identity $program --view tint --color "#ff8000"
.\gfxrecon-cli.exe capture android-gles trigger --session $session --frames 1
.\gfxrecon-cli.exe capture android-gles live-screenshot --session $session --label edited
```

The trigger leaves the application and live rules running. The screenshot shows
the edit. The trace records the application's GLES calls, so replay starts with
the original shaders and texture bindings. If the captured frame needs earlier texture uploads or
other startup resources for replay, start with both `--live-diagnostics` and
`--full-history`. Full history incurs recording overhead from launch and gives
one replayable trigger per launch. Live commands remain available after that
trigger. For texture checks in the running scene, use
`live-inspect` directly.

Use `--rules FILE` for a batch. The first enabled rule that selects a program takes effect. The file is `gles-live-rules/1`
JSON: either `{"schema":"gles-live-rules/1","rules":[…]}` or a bare array. Each rule has `view`, an
optional `enabled` (default true) and a selector: `match` (fragment source text), `identity`
(`<context>:<program>:<digest>` or `<program>:<digest>`), both, or `"all": true` (every program bound
while the rule is enabled). Use the identity as printed by `live-list`: the program name is decimal;
the context and digest are hexadecimal. On the command line `--all` is the same selector. `uv` shows
the U and V coordinates as repeated red and green ramps. `uv_density` applies a grayscale checkerboard
to the actual UVs to show stretching and seams. It adapts to the local UV gradients, targeting cells
roughly 16–32 framebuffer pixels wide on the faster-changing axis. Amber marks fragments with
essentially constant UVs. Adaptation uses one scale for both axes and can change between parts of
a surface. Set `--scale 128` to compare mapping density at a fixed number of cells per UV unit.
GLSL ES 1.00 shaders use eight cells per UV unit by default. The `uv` gradient view defaults to eight
repeats per UV unit.

Use `--varying` to select the fragment input. The checker prefers UV0 or TEXCOORD0. A rule set is
limited to 32 rules. An unreadable rule file, a file
over 256 KiB, or an invalid rule exits with usage error code 2 before contacting the device.

```json
{"schema": "gles-live-rules/1", "rules": [
  {"view": "uv_density", "match": "in_TEXCOORD0", "scale": 8, "draw_fbo": 52},
  {"view": "solid", "identity": "12ffdf:17:0123456789abcdef", "color": "#ffbf00"},
  {"view": "tint", "all": true, "color": "#ff8500", "strength": 0.25}
]}
```

Scope a rule to a draw framebuffer with `--draw-fbo` or the numeric
`draw_fbo` field:

```powershell
.\gfxrecon-cli.exe capture android-gles live-apply --session $session --view uv_density --all --draw-fbo 52
```

Use the framebuffer name captured in the same running session. `live-inspect`
reports `program.draw.framebuffer` for the draw it samples. Use `--identity`
with a framebuffer name to select a program in one EGL context when framebuffer
names repeat. Framebuffer `0` selects the default framebuffer. Draw interception
is required. The agent tests the currently bound draw framebuffer on each draw,
applies the first enabled rule matching both the program and draw, and restores
the application program afterward. An unscoped rule in the same batch matches
any framebuffer at its position in the rule order.

Use the scene framebuffer to let later post-processing and UI draws consume the
edited scene through their normal shaders. Offscreen post-process passes can
have their own nonzero framebuffer names. Status and screenshot records include
each rule's `draw_fbo`. Rules without a draw framebuffer retain the ordinary
live shader behavior.

`solid` and `tint` accept `color` as an RGB hex value (`#RRGGBB`). `tint` also accepts a `strength`
from 0 (original shading) through 1 (full tint color). Magenta and 0.6 remain the defaults. Use
`--color '#ff8500' --strength 0.25` for an orange tint on the command line.

For visual program attribution, use up to 32 `program_id` rules with full identities from the
current session and distinct `color_slot` values from 1 through 32:

```json
{"schema":"gles-live-rules/1","rules":[
  {"view":"program_id","identity":"12ffdf:17:0123456789abcdef","color_slot":1},
  {"view":"program_id","identity":"12ffdf:18:0123456789abcdee","color_slot":32}
]}
```

Apply the rule file, open the PNG from `live-screenshot`, and compare it with the JSON record beside
the PNG. The record gives each rule's effective `diagnostic_rgb` and, as applicable, its `color_slot`
or tint `strength`. `diagnostic_rgb` describes the shader color before later passes. Blending, shared
programs and postprocessing affect visual attribution. Select scene programs explicitly. Slots 1–3
keep their original colors. For a larger inventory, clear the rule set between batches.

#### Supply a custom live stage

Start with `live-inspect` and a full identity copied from `live-list`:

```powershell
$inspect = .\gfxrecon-cli.exe capture android-gles live-inspect --session $session --identity $program | ConvertFrom-Json
$inspect.result.program
```

The receipt reports the original program's reflected fragment outputs, sampler names, types and base
texture units, plus `vertex_outputs` and `fragment_inputs` with each declared varying's name, type,
array size and location. Implicit locations and unresolved array sizes are `null`. The `report` file
adds full declarations and qualifiers, vertex inputs, uniforms and buffer bindings.
`sources.fragment` and `sources.vertex` point to the driver's complete
retained sources, saved locally under the session. The command leaves the current rules in effect.
Programs without attached retained GLSL are reported as unavailable. The varying lists describe
source declarations, including conditional branches, and the GLES driver determines the linked
interface. Sampler bindings identify where to look in the source to determine how a texture is used.

#### Inspect bound textures while a shader edit is active

With draw interception and GLES 3.1 or newer, `live-inspect` samples the next
matching draw. `textures` maps the original program's sampler uniforms to the
bound texture and sampler objects, with the target, filtering and wrap modes, and available level metadata.
`draw` identifies the original and effective programs, draw framebuffer and rule
generation. `effective_textures` describes the replacement when one is active.
The manifest includes input bindings without transferring pixels.

```powershell
$probe = .\gfxrecon-cli.exe capture android-gles live-inspect --session $session --identity $program --texture u_albedo | ConvertFrom-Json
$probe.result.program.texture_preview
```

`--texture` exports an RGBA8 PNG from one texture in the original material.
The default mip is the texture's base level. Use `--texture-mip`,
`--texture-layer` or `--texture-face` to select a mip in the active range, an
array layer or volume slice, or a cube face. Cube faces 0 through 5 follow
`+X, -X, +Y, -Y, +Z, -Z`. The phone samples floating-point color samplers
including ASTC into a preview with a longest edge of 512 pixels. This can briefly
synchronize the GPU. The receipt records capture time and either the PNG path
or an unavailability reason. The live edit stays active.

The Windows package includes both AVX2 and SSE2 builds of `astcenc` for offline
ASTC decoding and encoding. A live preview is sampled RGBA8 and can include
texture swizzle and sRGB decoding. Exact compressed upload blocks require
capture of their original upload payload.

#### Replace a bound texture during a live GLES session

Use the default full hook profile on GLES 3.1 or newer. Identify the original
texture in `live-inspect` and select the sampler name and `texture` object from
the same row. Export the editable image at its original dimensions when needed.

```powershell
$probe = .\gfxrecon-cli.exe capture android-gles live-inspect --session $session --identity $program --texture u_albedo --texture-full-size | ConvertFrom-Json
$original = $probe.result.program.textures | Where-Object uniform -eq u_albedo
.\gfxrecon-cli.exe capture android-gles live-texture-apply --session $session --identity $program --texture u_albedo --texture-object $original.texture --texture-file edited.png
.\gfxrecon-cli.exe capture android-gles live-screenshot --session $session --label edited-texture
.\gfxrecon-cli.exe capture android-gles live-texture-clear --session $session
```

The replacement must match the original base image dimensions, up to 4096 by
4096. A PNG can replace a scalar `sampler2D` bound to RGBA8, sRGB RGBA8, or ASTC.
Use a two-dimensional LDR `.astc` file to keep an ASTC texture compressed. The
file's block footprint selects the new storage format. The agent preserves the
original color space for either input and creates a separate texture with one
mip. PNGs are uploaded in GL row order. ASTC files are used as encoded, so flip
an image exported as PNG vertically before encoding it with `astcenc` for this
workflow. The full-size PNG uses the original texture's swizzle. An unusual
channel swizzle can require remapping before replacement.

The agent temporarily binds replacements on matching draws and restores the
application's bindings afterward. A single upload updates the selected
program, sampler and original object. Other overrides stay active. A custom
shader can use a replacement when it retains the selected sampler.

Use `--texture-batch FILE` to apply several uploads together. The file contains
an array of entries, and relative image paths resolve from the batch file's
directory.

```json
[
  {"identity":"12ffdf:17:0123456789abcdef","sampler":"u_albedo","texture_object":21,"file":"material-a.png"},
  {"identity":"12ffdf:18:0123456789abcdee","sampler":"u_albedo","texture_object":25,"file":"material-b.astc"}
]
```

```powershell
.\gfxrecon-cli.exe capture android-gles live-texture-apply --session $session --texture-batch textures.json
$textures = .\gfxrecon-cli.exe capture android-gles live-texture-list --session $session | ConvertFrom-Json
.\gfxrecon-cli.exe capture android-gles live-texture-clear --session $session --override $textures.result.status.texture_overrides[0].id
```

Up to eight overrides and 128 MiB of upload payloads can be active. The batch
commits when all uploads validate on matching draws. A failed upload or an
observed conflict leaves the previous set active. If a sampler reassignment
later sends two overrides to the same unit, that draw uses the original binding
on the conflicting unit and records the conflict. Separate draws can use the
same unit independently. Omit `--override` to clear all texture overrides.
The current set and per-override draw and conflict counts are available in
`texture_overrides` on status and screenshot records. Texture clearing
preserves live shader rules.

Pass a complete stage file and the same full identity. For example, if the original program
has a single `vec4 color` output at location zero, a red fragment stage can write
`color = vec4(1.0, 0.0, 0.0, 1.0);` from its `main`:

```powershell
.\gfxrecon-cli.exe capture android-gles live-apply --session $session --identity $program --fragment-shader red.frag
.\gfxrecon-cli.exe capture android-gles live-screenshot --session $session --label custom-red
.\gfxrecon-cli.exe capture android-gles live-clear --session $session
```

Add `--inherit-inputs` to have the agent insert the original fragment input declarations and
their precision statements. The replacement file should include its GLSL version, any required
extensions and the original output declaration. Its `main` can use any inherited varying.

```powershell
.\gfxrecon-cli.exe capture android-gles live-apply --session $session --identity $program --fragment-shader probe.frag --inherit-inputs
```

In a rules file use `"inherit_inputs": true` with `fragment_source`. Omit input declarations from
the replacement when inheriting. Supply declarations explicitly if the original uses conditional
input or precision declarations, or if an input depends on a macro or type definition.

To blend over the original output, start with the exported fragment file. Rename its `main`
function to `original_main`, keep its declarations and code, and append a new `main`. Use the
output name from the inspection report. This example assumes the output is `color`:

```glsl
void main() {
    original_main();
    color.rgb = mix(color.rgb, vec3(1.0, 0.45, 0.0), 0.25);
}
```

Pass the complete edited file to `--fragment-shader`. Existing discard handling, alpha, and the
other output writes stay in the original function.

Use `--vertex-shader FILE` for a vertex stage. A `custom` rule in a rules JSON file can supply
one `vertex_source` or `fragment_source` string with a full `identity`. GLSL is limited to 128 KiB
per stage. Built-in rules reject shader source fields. The custom stage requires GLES 3.1 or newer
and links with the other original stage. Keep fragment output names, types and locations, vertex
input bindings, and any retained uniforms, samplers and buffer layouts compatible with the original.
Unused uniforms and samplers can be omitted. The agent rejects new active resources, separable
programs, active atomic counters and programs with transform-feedback outputs on the custom path.
Read compile, link or interface failures in `status.failures`. On a custom link failure,
`varying_mismatches` lists source-detectable differences with expected types and locations next to
the driver's log. Implicit locations are `null`. The screenshot record includes the custom stage
digest and input inheritance flag. [Selected-draw replay](#android-gles-finite-capture) also supports
`--shader-override`.

Each action first checks that the session is open, that the device is the session's device, that the
application is still running with the session's agent, and that the agent implements the protocol;
otherwise it fails with `no_session`, `wrong_device`, `app_not_running` or `missing_capability` before
writing anything. A cancelled action exits with code 5 and publishes nothing.

For each matching program the agent links a separate program with the original attribute locations.
It copies the original's uniform values and
block bindings on the first bind. Later `glUniform*` writes keep the original current and update the
matching uniforms in the replacement so clearing the rules restores the scene with up-to-date values.
A replacement that fails to compile or link leaves
the original program rendering; the status names the program, the view and the driver's message, and
the GL error the build caused is drained. A build never blocks a render thread: when another thread
holds the build lock the original is bound for that call and the replacement is built on a later bind.

Hook profile: a live session keeps the capture path's full coverage — all 3,043 generated EGL/GLES
entry points — so per-program draw counts are available. `--hook-profile live` opts into the narrow
profile, which registers only `glGet*`, `glUseProgram` and `glUniform*` (plus the loader entry points
`dlsym`, `dlopen`, `android_dlopen_ext`); replacement works under it, but per-program draw counts are
reported as unavailable (null), not zero. The agent reports the profile and the number of registered
entry points in its log and status, and refuses a mode whose required entry point the profile omits.

Source retention is enabled by default. Applications that compile their shaders from GLSL can take longer to launch.

`doctor gles` reports the protocol version, rule limit, palette size, color controls, custom stage
support, input inheritance, adaptive checker scaling, program and texture inspection, and draw-count availability.
Use a matching protocol-2 host and agent. Inheritance and automatic checker scaling require an agent
with the corresponding capability. With an older checkerboard agent, specify a numeric `--scale`.
Texture replacement and full-size exports have separate capability fields.

### Live triangle density

`live-density` samples one matching draw while the Android application is running. Use a full program identity from `live-list` and clear active shader and texture overrides before sampling.

```powershell
.\gfxrecon-cli.exe doctor gles --operation live_triangle_density
.\gfxrecon-cli.exe capture android-gles live-density --session $session --identity $program --tile-size 16
```

The agent samples a direct `GL_TRIANGLES` draw with a separate transform-feedback program and rasterizer discard. It restores the original GL bindings before the application's draw and returns binary32 clip-space positions in assembled triangle order. The CLI clips each triangle to the canonical GLES volume and counts triangles with projected area strictly between zero and one pixel squared. Each qualifying triangle contributes once to every viewport tile with a positive geometric overlap. The `density` result links the PNG heatmap, JSON counts and the raw positions under the session's `live` directory.

The sample is measured before culling, scissor, depth and rasterization. It includes triangles that cover no pixel center. Use draw interception, retained attached shader objects, and OpenGL ES 3.1 or newer. Indexed draws require GLES 3.2 with primitive restart disabled. The probe supports bounded, non-instanced direct draws with a monolithic vertex/fragment program and no shader storage or atomic side effects. Incompatible draw state, a timed-out sample and busy transform feedback return `density_unavailable`.

### GLES GLSL retention

Android GLES capture defaults to a source-retaining capability profile. It advertises program-binary caching as unavailable before engine startup so cooperating applications submit GLSL. Existing application caches remain intact and binary entry points still work. Use `capture android-gles --allow-program-binaries` (also supported on `start`) to opt out for compatibility. Initial shader compilation may take longer; the capture manifest's `shader_sources` records requested/supported/applied policy, not a guarantee of source for every program.

With `--allow-program-binaries`, the agent leaves the driver's program-binary extensions, format count and format list visible. This does not recover GLSL from cached binaries: live shader replacement (including `solid`, `tint` and `program_id`) needs readable fragment source and attached shader stages. If the application offers a debug launch option to skip bulk pipeline prewarming, that can reduce startup time **without** opting out of source retention; the option is application-specific.

For replayable on-demand capture, retain the existing `start --full-history` option so startup shader calls and initial state are included. Window-only slices may omit earlier source calls and remain non-replayable without complete initial state.

The profile advertises the no-cache capability while keeping existing program-binary calls usable. For a binary-only trace, import a trace-bound source companion to associate existing GLSL with the recorded program. Sources persist in `<trace>.sources/<trace-sha256>/program-sources.json`, load on reopening and travel through Save As. Unmatched binaries remain opaque.

### GLES program warm-up and binary cache

Source-backed device replay automatically warms supported programs in isolated native compiler processes and saves driver-compatible binaries for subsequent draws and reopenings. Original GLSL remains available for inspection and editing. Eight processes are the default; `--compiler-workers 4` reduces the worker memory footprint. The owned cache is checksum/driver/input-bound and quota-limited; missing, corrupt or rejected entries use genuine source compilation and are repaired.

```powershell
# Optional finite preparation without rendering a selected output.
gfxrecon-cli replay gles --device --capture capture.trace --prepare-programs --compiler-workers 8 --serial SERIAL
# Fresh GPU output using prepared programs; bypasses final-image caching.
gfxrecon-cli replay gles --device --capture capture.trace --execution 0 --fresh --profile --serial SERIAL
# Source reference for correctness/timing comparisons.
gfxrecon-cli replay gles --device --capture capture.trace --execution 0 --fresh --profile --no-program-cache --serial SERIAL
```

`program_cache` reports workers, preparation time, binary hits/misses/loads, skipped compilations and source fallback. Prepare-only returns `source=prepared_programs` with an empty image. `doctor gles --operation program_preparation` checks the runner capability. `replay gles-cleanup` also removes owned prepared programs. Older binary-backed full-history traces avoid another preparation scan by default. Complete resource-state checkpoints are a separate optimization.

See the [program-cache design](../openspec/changes/archive/2026-12-03-gui-opengl-es-support/PROGRAM_CACHE.md).

### Prepared GLES device state

Eligible indexed source-backed captures now prepare a bounded device-side state
checkpoint on first use. Later uncached CLI/GUI selections restore the original
window's mutable buffer/image contents, uniforms and bindings while retaining
loaded immutable resources and programs. Each host command remains finite.
Current coverage requires one window thread/context and a covered, fixed object
topology. When a prerequisite is missing or the runner rejects device state,
the default replay emits a warning as it switches to full history. The result
reports the reason in `timings.state_cache_fallback`.

```sh
# Real new GPU output using prepared state; final-image caching is bypassed.
gfxrecon-cli replay gles --device --capture capture.trace --call CALL --fresh --serial SERIAL
# Full-history correctness/reference replay, still using prepared PSO binaries.
gfxrecon-cli replay gles --device --capture capture.trace --call CALL --fresh --no-state-cache --serial SERIAL
```

`timings.state_cache` reports the resident PID, whether preparation was reused,
one-time preparation cost, restore time, selection/readback time and conservative
checkpoint byte accounting. Request reports use `program_cache.state_resident`
and `validation_policy=on_use`: no catalog binary loads are needed on a warm
selection. Cache source/binary bytes are checked when consumed. Corrupt or
rejected binaries take genuine source fallback and subsequent repair.

There is one active prepared capture per replay package. Idle state expires after
five minutes, with a thirty-minute hard process lifetime. Interrupted preparation
or loss of the active finite owner stops owned work. Input/runner replacement and
`replay gles-cleanup` stop owned sessions; explicit cleanup also removes owned
input/program caches. Host captures and unrelated ADB forwards are preserved.

Measure warm and fresh requests with `--fresh` and `--no-state-cache`. Portable compact initial-state capture remains separate.

To release only resident GPU state while retaining the uploaded trace and PSO
binaries, use `replay gles-cleanup --state-only --package PKG --serial SERIAL`.
The next eligible replay prepares state again from the retained input.
