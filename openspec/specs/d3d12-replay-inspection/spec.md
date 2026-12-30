# d3d12-replay-inspection Specification

## Purpose
TBD - created by archiving change add-desktop-d3d12-capture-inspection. Update Purpose after archive.
## Requirements
### Requirement: Local D3D12 replay to a frame

The application SHALL replay a D3D12 capture on the local Windows host to a selected frame and return the frame image, replay log and replay manifest. It SHALL pass only options applicable to D3D12 replay, even when the same binary accepts Vulkan-only options. Frontend-launched replay SHALL exit without waiting for console input, on success or failure. It SHALL verify that the Agility SDK runtime is beside the replay binary before launching, and SHALL report the backend's own error when replay fails. D3D12 captures SHALL resolve to the local host; a request for an Android target SHALL fail with `unsupported_capability`. A new frontend session SHALL execute the replay rather than restoring a previous session's image.

#### Scenario: Replay a frame from the CLI
- **WHEN** an agent runs `gfxrecon-cli replay frame --capture C --frame 2` on a D3D12 capture
- **THEN** the command replays on the local host and returns the frame image path, its PNG conversion, the replay log and the manifest

#### Scenario: Replay fails without a console
- **WHEN** the frontend starts replay without a console and the backend cannot open the input
- **THEN** the backend exits promptly and the frontend reports the file-open failure, not a timeout

#### Scenario: Replay a frame in the GUI
- **WHEN** the user opens a D3D12 capture and selects a frame tile
- **THEN** the frame renders asynchronously, the Image panel shows it, and the filmstrip tile is populated

#### Scenario: Vulkan-only option on a D3D12 capture
- **WHEN** an agent passes `--swapchain offscreen` or `--memory-translation remap` for a D3D12 capture
- **THEN** the command fails with `unsupported_capability` before launching replay

#### Scenario: Agility SDK runtime is missing
- **WHEN** replay is requested and the Agility SDK runtime is not beside the replay binary
- **THEN** the request fails with a reason naming the runtime and the indexed capture remains usable

#### Scenario: Android target requested
- **WHEN** `--target android` is given for a D3D12 capture
- **THEN** the command fails with `unsupported_capability` and no device is contacted

### Requirement: D3D12 validation replay

`--validate` on a D3D12 replay SHALL run a fresh replay with the Direct3D debug layer and write a validation report with status, counts and native message IDs from backend diagnostics. If the debug layer or its message collection is unavailable, the report SHALL say `unavailable` and SHALL NOT report a clean pass. The report SHALL state that it covers the work actually replayed, not only the selected frame or draw and not unreplayed frames.

#### Scenario: Debug layer reports errors
- **WHEN** a D3D12 replay runs with `--validate` and the debug layer emits errors
- **THEN** the report records the error and warning counts with the backend messages and the replay result is not described as validation-clean

#### Scenario: Debug layer unavailable
- **WHEN** the Direct3D debug layer cannot be enabled on the host
- **THEN** the command exits with code 4 and the report status is `unavailable`

### Requirement: Exact D3D12 draw selection for resource readback

The application SHALL request resource readback for a selected D3D12 execution by the zero-based submit, command-list and draw ordinals that the backend counts. It SHALL verify the echoed triple, the execute block, and the backend's reported draw block (the parent `ExecuteBundle` block for a bundle child). A mismatch, out-of-range index, unsupported call or ambiguous selection SHALL fail explicitly without substituting another draw. An execution whose recording was never submitted SHALL fail with an explanation.

#### Scenario: Read back a supported draw
- **WHEN** the user requests resources for a resolved D3D12 draw occurrence
- **THEN** replay receives the submit, command-list and draw indices for that occurrence, and the returned metadata identifies the same draw block and execute block

#### Scenario: Backend reports a different draw
- **WHEN** the backend's returned draw block does not match the selected execution
- **THEN** the job fails with a reason and no artifacts from the other draw are presented

#### Scenario: Bundle children share a parent block
- **WHEN** a bundle has two draw children in the same submission and the dump reports the right parent and submit blocks but the other child's ordinal
- **THEN** the job fails and presents neither child's artifacts as the selected result

#### Scenario: Unsubmitted recording
- **WHEN** resources are requested for a draw whose command list was never submitted
- **THEN** the request fails with an explanation and raw call inspection remains available

### Requirement: D3D12 image and buffer artifacts

The application SHALL translate a D3D12 resource dump into the shared resource model. Render targets and the depth target SHALL be outputs, and vertex and index buffers SHALL be mesh data. Root-parameter descriptor resources SHALL retain their graphics or compute stage group and actual binding identity: root parameter index and, for tables, descriptor range ordinal and position within that range. SRV/CBV resources SHALL be inputs; UAV resources SHALL be identified as read/write. Indices SHALL NOT be inferred from compacted dump-array positions. Each artifact SHALL carry its resource identity, format, dimensions or byte range, subresource index, and the dump position it was read at. Uncompressed colour formats the shared viewer understands SHALL be decoded to a displayable image with the raw bytes retained. Depth formats SHALL retain native samples. Formats without a decoder SHALL remain raw with the format named and an explicit unavailable status. A dump that contains only the state after the draw SHALL be labeled as such.

#### Scenario: Inspect a draw's render target
- **WHEN** a selected D3D12 draw is read back and its render target uses an uncompressed format the viewer understands
- **THEN** Image shows the decoded target with its format and dimensions, pixel readout works, and the raw bytes are retained

#### Scenario: Inspect a depth target
- **WHEN** the selected draw has a readable depth target
- **THEN** the viewer offers the depth output and preserves native depth samples rather than only a quantized colour image

#### Scenario: Block-compressed texture
- **WHEN** a bound texture uses a block-compressed format
- **THEN** its raw bytes and format are listed, its display status is unavailable with the reason, and no other draw's image is shown in its place

#### Scenario: Bound buffer
- **WHEN** a root parameter binds a constant buffer or a shader resource buffer
- **THEN** the Pipeline stage view lists it with its root parameter index, range and byte range, and the buffer inspector shows its bytes

#### Scenario: Inspect D3D12 pipeline stages
- **WHEN** a D3D12 capture is open in the Pipeline panel
- **THEN** it uses the shared stage navigation and resource tables with D3D12 stage labels and native state, links recorded shader bytecode, buffers and attachments to their inspectors, and does not imply per-shader visibility for bindings that are only known at graphics or compute scope

#### Scenario: Nothing readable was returned
- **WHEN** the backend returns a dump with no readable resources for the selected draw
- **THEN** the panels state that no readable resources were returned and keep the last valid view out of the current selection

### Requirement: D3D12 input geometry

The application SHALL show input-space geometry for supported direct graphics draws using the recorded vertex and index buffer views, the recorded input layout and the draw arguments. Dispatches SHALL NOT be treated as mesh draws. It SHALL resolve per-slot stride, attribute offset and format, first vertex, base vertex, start index, instance count and index format, and SHALL report submitted triangle counts where the arguments establish them. Indirect draws SHALL report counts as unavailable until read back. Post-vertex evaluation SHALL be unavailable with an explanation. Missing or unsupported vertex formats SHALL be diagnosed without inventing vertices.

#### Scenario: Inspect indexed input geometry
- **WHEN** a selected D3D12 indexed draw is read back with its vertex and index buffers
- **THEN** the Mesh panel shows the input geometry with a vertex table and reports the submitted triangle count from the draw arguments

#### Scenario: Explicitly preview another vertex input
- **WHEN** no readable `POSITION0` is available and the user chooses a decoded input by its recorded semantic in Mesh
- **THEN** the shared input preview uses that attribute's recorded values as coordinates, without automatically substituting an attribute or presenting it as post-vertex geometry

#### Scenario: Indirect draw
- **WHEN** the selected draw is an `ExecuteIndirect` call
- **THEN** the Mesh panel reports geometry counts as unavailable with the reason that indirect arguments require readback

#### Scenario: Unsupported vertex format
- **WHEN** an input attribute uses a format the mesh preview cannot decode
- **THEN** the Mesh panel names the format and does not substitute another attribute as the position

### Requirement: Unsupported D3D12 replay features

GPU visualization modes, shader overrides, baseline comparison, performance measurement, GPU counters, swapchain selection and memory translation SHALL be unavailable for D3D12 captures. A request for any of them SHALL fail with a stable error and a reason before launching replay, and the shared controls for them SHALL be disabled or hidden with the reason while a D3D12 capture is open.

#### Scenario: Visualization mode requested
- **WHEN** an agent runs `replay draw --capture C --execution 3 --visualize wireframe` on a D3D12 capture
- **THEN** the command fails with `visualization_unsupported` before launching replay

#### Scenario: GUI controls
- **WHEN** a D3D12 capture is open in the GUI
- **THEN** the visualization, shader edit, performance and GPU counter controls are unavailable with a stated reason, and frame and draw inspection remain usable

### Requirement: D3D12 replay provenance

Every D3D12 replay result SHALL include a manifest with the capture hash, the replay backend hash, the local target, the requested frame or draw selection, the effective command line, and hashes of the produced artifacts. It SHALL record whether the Agility SDK runtime was present and whether validation was requested.

#### Scenario: Reproduce a result
- **WHEN** a user inspects a replay result directory produced for a D3D12 capture
- **THEN** the manifest identifies the capture, the backend binary, the selection and the artifact hashes

#### Scenario: New session does not restore a rendered result
- **WHEN** a new frontend session requests the same D3D12 frame as an earlier session
- **THEN** it performs a real replay and reports no result-cache hit
