## MODIFIED Requirements

### Requirement: Replay to frame

`gfxrecon-cli replay frame --capture C --frame N` SHALL replay on the resolved compatible target and return the frame image path, replay log, target, timings, cache-hit status and replay manifest using the shared replay core. Vulkan SHALL retain existing optimization and pipeline cache handling. Direct3D 12 SHALL replay only on the local Windows host using original capture bytes and no Vulkan pipeline cache handling. Each CLI invocation SHALL execute its replay rather than restoring a previous session's rendered results.

#### Scenario: Android capture with automatic target
- **WHEN** `replay frame` runs on an Android capture with one authorized phone connected and `--target auto`
- **THEN** the frame is replayed on that phone and the result records the device serial and the PNG frame image

#### Scenario: D3D12 capture with automatic target
- **WHEN** `replay frame` runs on a D3D12 capture with `--target auto`
- **THEN** the frame is replayed on the local Windows host from the original capture without invoking ADB or the optimizer

### Requirement: Replay to draw

`gfxrecon-cli replay draw` SHALL accept a draw by block number or by global zero-based execution index, and SHALL replay with exact resource readback at that execution. Vulkan SHALL retain dump-directory selection, output attachments and `--full` for bound inputs and vertex/index data, its existing visualization modes, and supported indirect subdraw selection. Outline SHALL preserve original interior color and draw an orange boundary. UV SHALL use the effective fragment interface. D3D12 SHALL support `original` only, using the supported execution selectors and resource readback defined by `d3d12-replay-inspection`. Unsupported capabilities SHALL fail explicitly.

#### Scenario: Draw from a dump path
- **WHEN** an agent runs `replay draw --draw D/frames/0002/passes/003-renderpass-b5120/draws/0017-b5188-vkCmdDrawIndexed`
- **THEN** the CLI resolves the capture and selector from the dump and returns that draw's output images

#### Scenario: Wireframe visualization
- **WHEN** `replay draw --block B --visualize wireframe` runs on a supported backend
- **THEN** the output shows the selected draw's wireframe and the result verifies the visualization provenance

#### Scenario: Outline inspection
- **WHEN** a supported draw is replayed with `--visualize outline`
- **THEN** its output shows an orange boundary with original interior color and records auxiliary source manifests

#### Scenario: Unsupported UV interface
- **WHEN** UV mode is requested for a fragment interface without a compatible UV input
- **THEN** the command returns `visualization_unsupported` before launching the diagnostic replay

### Requirement: Validation replay

`--validate` on replay commands SHALL run a fresh, unoptimized, uncached replay with the capture API's validation layer and write `validation.json` with status, error and warning counts and native message identifiers. Vulkan SHALL use Khronos validation and retain VUID reporting. D3D12 SHALL use the Direct3D debug layer and native message IDs. Missing validation SHALL be reported as unavailable, never as a clean pass.

#### Scenario: Validate a modified shader
- **WHEN** `replay frame --override M=X.spv --validate` runs on a supported Vulkan capture
- **THEN** the result includes the validation report path, counts per VUID, and notes that validation covers the whole replay

#### Scenario: Validation layer missing
- **WHEN** validation is requested and the layer cannot be enabled on the target
- **THEN** the command exits with code 4 and the report status is `unavailable`
