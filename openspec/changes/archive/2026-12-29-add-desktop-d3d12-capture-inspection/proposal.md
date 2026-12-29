## Why

GFXReconstruct already captures and replays Direct3D 12 on Windows, but our tool builds the pinned backend with `-DD3D12_SUPPORT=OFF` and exposes only Vulkan, desktop OpenGL and Android OpenGL ES. A Windows D3D12 application therefore cannot be captured, indexed or inspected with either our CLI or our GUI, even though the pinned upstream revision supports it.

## What Changes

- Build a D3D12-enabled set of the pinned GFXReconstruct tools beside the existing Vulkan set, discover it through new tool settings, and report D3D12 capability and its absence reason from `doctor desktop`. The validated Vulkan tools stay as they are.
- Add on-demand D3D12 bursts to `capture desktop` and scheduled ranges plus on-demand capture to the GUI Capture dialog. Launch a chosen Windows executable with arguments and a working directory, and publish only finalized captures.
- Stage the three capture libraries (`d3d12.dll`, `dxgi.dll`, `d3d12_capture.dll`) beside the target executable for the lifetime of the session and remove only what the session placed. A session journal records what was staged so an interrupted session can be cleaned up.
- Import and index D3D12 `.gfxr` files in the shared workspace: frames, searchable call order, command-list recordings and `ExecuteCommandLists` submissions, bundle invocations, draws and dispatches with counts, pipeline state objects, render targets, and read-only shader identity from extracted DXIL.
- Replay D3D12 captures on the local Windows host to a frame screenshot, and read back a selected draw through upstream `--dump-resources`: render targets, depth, bound descriptor resources and vertex/index data, translated into the shared Image, Buffer, Mesh, Pipeline and Events inspectors.
- Verify the whole path against `fury3d`: run the stock D3D12 runtime with a populated city shader cache, use a DXC-enabled cooker if that cache is missing, capture the city running with `--rhi=d3d12`, and exercise both the CLI and GUI on that capture.

Out of scope for this change: shader editing and replacement (the pinned replay binary registers `--replace-shaders` for Vulkan only), GPU visualization modes (solid, wireframe, depth, UV, outline), post-vertex mesh evaluation, indirect subdraw isolation, Android replay of D3D12 captures, display decoding of block-compressed textures, D3D12 performance measurement and GPU counters, and the Vulkan-shaped structured `dump` tree and relation index/queries. Unsupported requests fail before replay with `unsupported_capability`, or `visualization_unsupported` for a non-original draw visualization.

## Capabilities

### New Capabilities

- `desktop-d3d12-capture`: capability reporting, capture-library staging and restoration, launch-configured scheduled and on-demand D3D12 capture sessions, and publication of finalized captures.
- `d3d12-capture-analysis`: opening and indexing D3D12 `.gfxr` files into the shared capture model with honest D3D12 semantics and read-only shader identity.
- `d3d12-replay-inspection`: local D3D12 replay to a frame and selected-draw resource readback, including request translation, verification and artifact translation into the shared inspectors.

### Modified Capabilities

- `agent-capture`: distinguish D3D12 desktop streaming publication of a finalized file from successful conversion and indexing in the legacy verified capture flows.
- `agent-replay`: add local D3D12 frame/draw replay and Direct3D validation without changing the Vulkan options, optimizer or validation behavior.
- `replay-resource-inspection`: make the compatible replay target and optimizer availability depend on the capture API; preserve Vulkan target preferences and behavior.

## Impact

- **Backend build**: `scripts/setup_backend.py` gains a D3D12-enabled tools build in its own directory (MSVC, Windows SDK 10.0.26100.0, AGS off). Upstream stages the Agility SDK runtime beside `gfxrecon-replay`; DXC is optional and fetched at configure time. The validated Vulkan tools build is not reconfigured.
- **Tool discovery and packaging**: new `d3d12_tools` and `d3d12_capture` entries in `src/core/tools.cpp`, `local-tools.json`, and the Windows package scripts, with the Agility runtime and third-party notices.
- **Core**: `src/analysis/capture.cpp`, `state.cpp`, `index.*` (schema bump), `import.cpp`, `resources.cpp`, `mesh.cpp`, `src/replay/replay.cpp` (a D3D12 argument set that omits Vulkan-only options), `src/capture/*` (staging and session), and configure-time patches of upstream's D3D12 dump writer so dumped resources carry format, extent, row pitch and buffer-view identity.
- **Front ends**: `src/cli/commands_desktop.cpp` and the replay/dump/query commands accept D3D12 captures; `src/gui/capture_dialog.cpp`, `capture_window.cpp` and `workspace.cpp` gain the D3D12 choice and read-only shader handling.
- **Application directory**: a capture session places three libraries and a private staging directory beside the executable. Normal cleanup removes those owned entries after the target releases them; otherwise it reports a recoverable journal.
- **Sample application**: `fury3d` needs a DXC-enabled build and a D3D12 shader cache before the city scene runs on D3D12. Its sources are not modified.
