## Context

GFXReconstruct (pinned `a20d3db`) already captures and replays Direct3D 12 on Windows. The capture side is three DLLs (`d3d12.dll`, `dxgi.dll`, `d3d12_capture.dll`) placed beside the target executable; capture options come from `GFXRECON_*` environment variables; frame boundaries are `IDXGISwapChain::Present` calls that are not `DXGI_PRESENT_TEST`. The replay side is `gfxrecon-replay` with `--screenshots`, `--quit-after-frame` and `--dump-resources <submit,command,draw>` plus `--dump-resources-dir`.

This repository currently configures the backend with `-DD3D12_SUPPORT=OFF`, so none of that exists in our tools. The host has VS 2022, Windows SDK 10.0.26100.0 (which upstream requires), an already-fetched DXC payload under `build-tools/external/DXC`, and no Detours. `fury3d` has a D3D12 RHI backend (`FURY_RHI_D3D12`), but its staged binaries were built with DXC off and no D3D12 shader cache exists.

Facts from the pinned sources that shape the design:

- `gfxrecon-convert --format jsonl` emits `method` records (`object.type`, `object.handle`, `name`, `thread`, `args`, `return`) for D3D12; `meta` records (`DxgiAdapterInfo`, `Dx12RuntimeInfoCommandHeader`, `DriverInfo`); `frame` markers; and no API name in the header. Handles are JSON numbers; `HRESULT` is a string such as `"S_OK"`; binary blobs are the placeholder text `"[Binary data]"`.
- The pinned `gfxrecon-replay` parser collects options from all registered features, not from the capture's API. The staged D3D12 build reports both D3D12 and Vulkan. A local parser probe with `--swapchain offscreen --memory-translation remap` reaches file open; an unknown option fails in the parser. Accepting an option does not make it meaningful for D3D12, and the custom Vulkan visualization hooks are not built into this tool set. `--validate`, `--sync` and `--screenshots` are shared.
- In normal frame replay both Vulkan and D3D12 consumers are created and registered: Vulkan starts enabled, `DxReplayOptions::enable_d3d12` defaults to true, and neither enables its pre-pass without a dump. With `--dump-resources S,C,D`, both consumers are initially created, then the Vulkan pre-pass disables Vulkan registration if it does not detect Vulkan. Decoder dispatch is API-family-specific. This establishes coexistence in source, not an observed frame replay failure or success on a D3D12 capture.
- D3D12 `--dump-resources S,C,D` uses zero-based submit, list and draw ordinals. The pre-pass tracks `DrawInstanced`, `DrawIndexedInstanced`, `Dispatch` and `ExecuteIndirect` per recording. At submission it expands each `ExecuteBundle` in place into the bundle's tracked calls; the invocation itself does not consume an extra ordinal. The dump JSON reports the **parent `ExecuteBundle` block** for a bundle child, not the child block.
- The dump writes `<capture>_dr.json` plus raw `.bin` files in `--dump-resources-dir`. Its `draw_call` object contains `block_index`, `execute_block_index`, `drawcall_type`, resource bindings and `subs[]` (`index`, `offset`, `size`, `modifiable`, `file`); its header echoes the selector triple. Without `--dump-resources-before-draw` the files are post-draw only. Upstream lacks the copy-footprint and view metadata needed by the shared inspectors. The Vulkan reader in `src/analysis/resources.cpp` expects a different schema.
- Both compressed and uncompressed call blocks carry `ApiCallId` immediately after the 12-byte, pack(4) `BlockHeader`; only parameters are compressed. `FileHeader` is 16 bytes before its option pairs. The API family is the upper 16 bits of the ID (Vulkan = 1, DXGI = 2, D3D12 = 3). See `framework/format/format.h` and `framework/decode/block_parser.cpp` in the pinned backend.
- D3D12 replay needs the Agility SDK runtime at `D3D12\D3D12Core.dll` beside `gfxrecon-replay.exe`, and checks for it on every replay.
- The upstream capture manager (shared by Vulkan and D3D12) already honours this repository's GUI event bridge (`GFXRECON_GUI_CONTROL_EVENT`, `GFXRECON_GUI_DESKTOP_CONTROLLER`), the "GfxReconGui recording first/ended" log lines, and `_trim_trigger_<frame>` file naming.
- D3D12 replay implements an info-queue message callback, but the fury3d notes record that release v1.0.4 could not replay an engine callback's external object; the pinned revision must be tested for this.

## Goals / Non-Goals

**Goals:** Capture a Windows D3D12 application from our CLI and GUI; open and index its `.gfxr` in the shared workspace with honest D3D12 semantics; replay a frame and read back a selected draw on the local host; present the results through the existing Frames/Events/Image/Resources/Pipeline/Shader/Mesh inspectors; verify the whole path with the fury3d city scene.

**Non-Goals:** Shader editing or replacement; GPU visualization modes; post-vertex evaluation; indirect subdraw isolation; Android replay; block-compressed texture decoding; D3D12 perf/GPU-counter measurement; the Vulkan-shaped `dump` tree and relation queries; using the D3D12-enabled tools for Vulkan work; any change to fury3d sources.

## Decisions

### Build a second, D3D12-enabled backend tool set

`scripts/setup_backend.py` gains a `host-d3d12` target that configures the pinned source into `build-tools-d3d12/` with `-DD3D12_SUPPORT=ON -DGFXRECON_AGS_SUPPORT=OFF`, builds `gfxrecon-convert`, `gfxrecon-info`, `gfxrecon-extract`, `gfxrecon-replay` and the `d3d12`, `dxgi`, `d3d12_capture` libraries, and writes two new keys to `local-tools.json`: `d3d12_tools` (directory holding the four executables and the `D3D12/` runtime folder) and `d3d12_capture` (directory holding the three capture DLLs). AGS is off because the fury3d evidence staged an AGS capture DLL and the engine does not need AGS capture; without it the capture DLL exports a stub `InitializeAgsCapture` that returns false.

The existing `build-tools/` configuration is left untouched, so the validated Vulkan layer, its `capture-control.json`, and the replay capability sidecar stay exactly as they are. The D3D12 build applies the shared capture-control hook and D3D12-specific hooks, not the project's Vulkan inspection patches. Tool resolution uses the existing precedence: bundled `tools/d3d12/` for executables and `tools/d3d12/capture/` for capture libraries, then `local-tools.json`, then `<settings>/gfxrecon_tools.json`. Keep the capture proxies out of the executable directory: `gfxrecon-replay.exe` imports `d3d12.dll` and `dxgi.dll` and must not resolve to the capture proxies.

Why a separate set: isolate build configuration, patches, runtime dependencies and validation for the two product paths. D3D12 support is not exclusive with Vulkan support; we route by capture API rather than inferring it from which flags the binary recognizes.

Alternative considered: enabling D3D12 in the existing build. Rejected for the reason above. Alternative considered: a separate `gfxrecon-replay-d3d12.exe` only. Rejected because import needs a D3D12-aware converter and extractor too.

### Capability probe by binary marker, not by version string

`gfxrecon-replay --version` lists the features compiled into the tool. Doctor parses that list for `D3D12` and checks that `D3D12/D3D12Core.dll` exists beside the executable and that the three capture DLLs exist and are x64. A mismatch between the configured directories (for example a Vulkan replay binary in `d3d12_tools`) is reported as unavailable with the reason.

### Capture: stage the three DLLs, own only what we place

Staging and recovery serialize on the target directory's filesystem identity, independently of `--out`. A private `.gfxrecon-d3d12-stage` directory beside the executable keeps the exclusive claim and prepared files. The session journal and claim record each file's identity and SHA-256 before a no-replace move publishes it. Cleanup verifies both before removal, retries sharing violations within a bounded interval, and leaves changed or foreign files untouched. The private directory is removed after successful restoration; interrupted custom-output journals remain discoverable through the settings sessions directory. `doctor desktop` distinguishes active claims from pending cleanup; `capture restore --session` can recover a pending claim but refuses an active controller. Digest-only journals are not automatically restored.

The launcher/interceptor alternative (`BUILD_LAUNCHER_AND_INTERCEPTOR`) needs Microsoft Detours, which is not installed and is an extra third-party dependency; DLL substitution is the documented mechanism and the one fury3d already uses by hand.

Scheduled mode uses `GFXRECON_CAPTURE_FRAMES=<range>` and `GFXRECON_QUIT_AFTER_CAPTURE_FRAMES=true`, with the capture file inside the session directory. On-demand mode uses the existing trigger mechanism (`GFXRECON_CAPTURE_TRIGGER=GFXRECON_GUI`, the named event from `GameProcess`, `GFXRECON_CAPTURE_TRIGGER_FRAMES=N`), the same one the Vulkan desktop controller uses, because D3D12 shares `CommonCaptureManager`. Completeness is judged from the layer log lines "Recording graphics API capture to" / "Finished recording graphics API capture"; a `.gfxr` without the finishing line is retained but not published.

Environment changes are confined to the launched process. `GFXRECON_CAPTURE_FILE_TIMESTAMP=false` keeps file names deterministic. The capture log goes to `<session>/layer.log`.

### Detect the capture's API before importing

`ImportCapture` detects the API **before** choosing or hashing the converter and extractor. Validate the supported file header and option table, then walk bounded block headers and read the `ApiCallId` of compressed and uncompressed function/method blocks without reading their parameters. DXGI can precede D3D12 device creation and belongs to the pinned D3D12 decoder; Vulkan selects the existing path. Ignore unrelated families for routing and retain the existing path if no D3D12 evidence is found. Reject truncated or invalid lengths rather than seeking outside the file or treating a malformed header as API evidence. The Vulkan-only converter is not a reliable fallback detector for D3D12 records.

The result is stored in the cache entry and in `Capture::header["api"] = "d3d12"`. `Capture::IsD3D12()` joins `IsGles()`/`IsDesktopGl()`. The capture cache identity for a `.gfxr` adds the D3D12 converter/extractor hashes when the capture is D3D12, and the index schema is bumped because `Execution` and `Event` gain D3D12 fields.

Why not `gfxrecon-info`: it decodes the entire file. Why not the first-1000-block scan: it still decompresses and dispatches blocks and does not exist as a standalone tool.

### Index D3D12 with its own call model

A new D3D12 path in `ReadCapture` (and a D3D12 state tracker alongside `StateTracker`) builds the shared model with D3D12 semantics:

- **Objects**: command lists, command allocators, queues, pipeline states, root signatures, descriptor heaps, resources, swap chains, from their creation calls. `ID3D12Object::SetName` supplies names. QueryInterface/AddRef/Release are ignored.
- **Recordings**: `CreateCommandList` and `Reset` start a recording generation for a command list; `Close` ends it.
- **Frame**: the capture's `frame` end markers, which correspond to non-test `Present` calls.
- **Executions**: at `ExecuteCommandLists`, each referenced list's recorded draws/dispatches become executions in submission order, carrying the submit block, the recording's begin block and generation, and the list's ordinal in the submit. `ExecuteBundle` in a list appends the bundle's recorded draws as executions with an invocation path of `[parent, bundle]`, mirroring Vulkan secondary command buffers. `ExecuteIndirect` is one execution with unknown counts until readback.
- **Per-execution state**: bound pipeline state (`SetPipelineState`), root signature, descriptor heaps, `OMSetRenderTargets`/`BeginRenderPass` targets, viewports/scissors, topology, vertex/index buffer views, and root parameter bindings, snapshotted at the draw.
- **Pipelines**: `CreateGraphicsPipelineState`/`CreateComputePipelineState` fill `pipelines` and `pipelineInfo` with the stages found in the description (VS/PS/DS/HS/GS/CS) and the recorded DXIL identity.

The index keeps occurrence identity separate from dump addressing. `Capture::DumpRequest` returns the zero-based triple and the expected backend block identities. Verify the echoed triple as well as `block_index` and `execute_block_index`: bundle siblings can share the same parent and submit blocks, and repeated list slots can also share block identities. For a bundle child, retain the child's recorded block and invocation path in the index but compare the dump's `block_index` to the parent `ExecuteBundle` block. Do not send unsupported, ambiguous or out-of-range selectors to the backend, whose pre-pass can assert on bad indices. Calls the pre-pass does not count (for example `DispatchRays`) must not shift ordinals or be presented as directly addressable.

### Shaders are read-only

For the graphics and compute PSO creation calls in scope, `gfxrecon-extract` writes `sh<pipelineStateHandle>.{vso,pso,dso,hso,gso,cso}`. Key the read-only shader view by PSO handle **and stage**; stages on one PSO share the handle but not the file or bytecode hash. If a pipeline creation path does not yield extracted bytecode, show it as unavailable rather than assigning another stage's file. The Shader panel shows identity, stage, byte length and hash, and a hex/strings view of the captured bytecode container. `ModuleEditLimitation` disables edit controls because upstream has no D3D12 replacement path. No attempt is made to decompile shader bytecode to HLSL or GLSL.

### Replay with a D3D12 argument set

`RunLocal` gains a D3D12 branch that builds only D3D12-applicable arguments: shared screenshot, quit-after-frame, sync and logging options; `--validate` when requested; and the numeric dump triple for readback. Vulkan-only options are omitted and the optimizer and Vulkan pipeline-cache paths are skipped. Reject explicitly requested unsupported options in the frontend, not the resolved Vulkan defaults carried by shared request structs. D3D12 captures resolve to Local in Auto or Local mode; an explicit Android target fails with `unsupported_capability` before querying ADB. Check for the Agility runtime before launch and preserve backend diagnostics on failure.

The D3D12 build's `cmake/gui_d3d12_replay_console.cmake` removes the end-of-process keypress wait from this noninteractive backend. Checking the console process count was not reliable under `CREATE_NO_WINDOW`, the launch mode used by `RunProcess`. The missing-input smoke test exercises that production launcher and requires a prompt exit with the backend's file-open diagnostic. `--version` and `--help` do not exercise replay shutdown; also verify normal exit with a real capture in 6.2.

Validation uses the Direct3D debug layer, not Khronos validation. Treat failure to enable the debug layer **or** failure to obtain `IDXGIInfoQueue` as `unavailable`. Parse the queue's `D3D12 ERROR/WARNING/CORRUPTION` lines and native message IDs (not VUIDs); do not treat absent or truncated diagnostics as a clean pass without evidence of collection. The pinned code drains the queue in `PostPresent`, not `PostReplay`. Verify that diagnostics are drained at completion when the replay boundary does not coincide with a present; add a final drain if needed. Report the scope as the replay actually executed, including state load and all executed work, not the selected event alone or frames never replayed.

Frame output is `<prefix>_frame_<N>.bmp`, the same name the shared code already expects.

### Selected-draw readback through an owned dump translation

Selected-draw inspection runs `--dump-resources S,C,D --dump-resources-dir <run>` and then translates `<capture>_dr.json` plus the `.bin` files into `ResourceArtifact`s with the metadata the shared inspectors need:

- **Role and category** come from the binding path: render/depth targets are outputs, vertex/index views are mesh, and descriptor resources are grouped under graphics or compute root parameters. SRV/CBV are inputs; UAVs are read/write, not assumed read-only. Use the actual range ordinal and descriptor position within the range; `range_type` is not an ordinal, and a compacted `descs[]` index is not a reliable position after a failed copy.
- **Images**: use per-subresource copy footprints, not resource-level dimensions or row pitch. Rows are pitch-padded except the final row (`(rows-1)*RowPitch + rowSize` for a 2D subresource). Use the compatible view/plane format to interpret typeless resources, preserve native depth samples, and retain the raw bytes behind any RGBA8 display image. Keep unsupported layouts raw (for example BC formats or an unresolved typeless view); do not infer format from bytes per pixel.
- **Buffers**: distinguish allocation size from the dumped byte offset and size. Match vertex/index artifacts to recorded binding slots and views; the compacted `vertices[]` position is not the input slot. If the binding or byte range cannot be verified, show the raw data with an unavailable interpretation rather than assigning a different slot or bytes.

The configure-time hook `cmake/gui_d3d12_dump.cmake` already adds resource and per-subresource footprint fields plus some buffer metadata. It is a starting point, not proof of exact binding identity: the pinned writer can compact vertex and descriptor arrays after failed copies, and its buffer SRV/UAV range calculation must be verified against the selected view. Extend the dump metadata or cross-check it against recorded bindings before calling a format, slot, or byte range exact. Verify the contract on a real dump; fail configuration when the pinned source no longer matches.

An adapter in `src/analysis/mesh.cpp` reads D3D12 vertex data from the translated artifacts using the recorded input layout (`D3D12_INPUT_ELEMENT_DESC` semantic, format, slot, offset, slot class/step rate) and the draw arguments, and reports input-space geometry only. Post-vertex evaluation stays unavailable (it would need a DXIL interpreter).

### GUI: one selector, shared inspectors

The Capture dialog's desktop API combo gains `Direct3D 12 (GFXReconstruct)`. The chosen API decides the tool set and the staging step; the recording-style controls (N frames, manual, scheduled) and the live session flow are shared with desktop Vulkan. The workspace's API branches use `IsD3D12()` to route replay and to keep shader editing, visualization and diagnostics unavailable with a stated reason. Panel layouts, stage flow, image viewer, mesh viewer, events and frames filmstrip are unchanged.

### CLI surface

- `doctor desktop` reports `apis.d3d12` with `supported`, `available`, `code`, `reason`, and the staged-tool paths.
- `capture desktop --api d3d12` joins the existing OpenGL/Vulkan controller (same JSONL events: `armed`, `recording`, `capture_complete`, `capture_failed`, `session_ended`).
- `info`, `frames`, `events`, `draw`, `pipeline`, `object`, `replay frame`, `replay draw` accept D3D12 captures. `replay draw` supports `--visualize original` and rejects the other modes with `visualization_unsupported`.
- `dump`, relation `index *`/`query *`, `perf`, `shader *`, `--override`, `--baseline`, `--swapchain`, `--memory-translation` and indirect subdraw selection fail with `unsupported_capability` and a reason on D3D12 captures, before replay is launched. `--validate` is supported with D3D12 semantics; `--no-optimize` is redundant (D3D12 always uses the original capture).

### fury3d as the acceptance application

The stock `examples/fury.exe` is sufficient when the city DDC has compatible signed D3D12 shaders. The stock CLI on this host has DXC compiled out; use a separate DXC-enabled `furye-cli` to run `shaderc --all --rhi=d3d12` (or `cook --rhi=d3d12`) if needed, without replacing the existing binaries. Point the runtime at that DDC and launch `fury.exe Player.lua Projects/city/city.bin --rhi=d3d12` with `examples/` as its working directory. For a test run, a scratch copy of the stock executable and its DLLs keeps capture staging out of the original examples directory. Retain CLI and GUI evidence and the capture under `reports/`.

## Risks / Trade-offs

- **Staging files in the application directory** → refuse on any pre-existing name, journal every placement, remove only what was placed, verify SHA-256 before removal, and report a leftover journal from a dead session.
- **The capture DLLs load the real runtime through `%APPDATA%\GFXReconstruct\dx-runtimes`** on first use (upstream copies `d3d12_ms.dll`/`dxgi_ms.dll` there) → document it; the session records that the directory was created; no cleanup of that copy is attempted because it is outside the application directory and harmless.
- **Dump index counting drifts** → use the pre-pass's flattening rules and verify the echoed triple together with the reported block identities.
- **Unoptimized indirect/DXR submissions may not dump** → the pinned `Dx12DumpResources::ExecuteCommandLists` declines readback if that submission needs additional resource-value mapping. The acceptance probe must choose and record a supported direct draw and report any indirect limitation separately. If the city workload blocks even that target, retain the backend diagnostic and report the acceptance gap; do not silently substitute another draw or run a Vulkan optimizer.
- **The pinned D3D12 dump writer has no format metadata** → configure-time patch with a hard failure when the pinned text changes.
- **Agility SDK runtime missing or the OS too old** → doctor checks the file; replay reports the upstream error verbatim and the GUI keeps the indexed capture usable.
- **Info-queue callback in the engine may not replay** (the fury3d notes hit this with v1.0.4) → the acceptance run sets `FURY_D3D12_DISABLE_INFO_CALLBACK=1` if the pinned revision still fails, and records which was used.
- **Both replay consumers register on ordinary replay** → keep the API-specific frontend arguments and verify a real D3D12 screenshot with and without validation before assuming runtime compatibility or changing backend routing. Separately verify the numeric dump path. Only change backend feature activation if a reproduced failure warrants it.
- **Reusing a Vulkan-built tool by mistake** → marker-based capability probe plus a `--version` feature check.
- **Import cost**: the host-side API detector adds one header walk per uncached capture; negligible next to conversion.
- **Large city captures**: JSONL conversion and indexing of a full city frame is heavy → import stays cancellable, the detector avoids a second full decode, and only the first selected frame is replayed (existing behaviour).

## Migration Plan

1. Build the D3D12 tool set and add the two tool keys; existing configurations keep working because empty keys mean unavailable.
2. Ship core changes behind `IsD3D12()`; no Vulkan or GLES behaviour changes. Index schema bump invalidates old cache entries, which are rebuilt on next open.
3. Package: `tools/d3d12/` contains the executables and `D3D12/` runtime; the three capture proxies go in `tools/d3d12/capture/`. Include the Agility SDK license notices and DXC notices if bundled.
4. Rollback: remove the D3D12 bundle or unconfigure both D3D12 tool paths, and restore any pending staging journals first. Opening a D3D12 capture then reports `missing_tool`; existing Vulkan and GLES configuration stays unchanged.

## Open Questions

- Whether the pinned revision's D3D12 replay handles an engine info-queue callback; decide during the fury3d acceptance run.
- Whether `--dump-resources` can read a swapchain back buffer that belongs to a different queue than the draw (upstream logs a TODO); if the city scene hits it, render-target readback for those draws is reported unavailable with the upstream message.
- Whether the D3D12 `meta` records carry enough to show the adapter and runtime version in `info`; otherwise read them from `gfxrecon-info`.
