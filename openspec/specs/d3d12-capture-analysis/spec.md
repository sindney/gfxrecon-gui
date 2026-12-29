# d3d12-capture-analysis Specification

## Purpose
TBD - created by archiving change add-desktop-d3d12-capture-inspection. Update Purpose after archive.
## Requirements
### Requirement: Detect the capture API before import

Import SHALL detect Direct3D 12 before selecting the converter and store the detected API in the cached capture header. Classification SHALL read API-family IDs from the capture's own block stream, including compressed call blocks, without decompressing their parameters. A capture with no Direct3D 12 evidence SHALL use the existing import path. The cached index identity SHALL include the converter and extractor used for the detected API, and a change of either SHALL rebuild the index.

#### Scenario: D3D12 capture is opened
- **WHEN** a D3D12 `.gfxr` capture is opened for the first time
- **THEN** import detects Direct3D 12, converts it with the D3D12-enabled converter, and the capture header reports `api: "d3d12"`

#### Scenario: Compressed DXGI call before device creation
- **WHEN** a capture begins with a compressed DXGI factory call
- **THEN** import selects the D3D12-enabled converter from the clear call header without using a Vulkan converter as a probe

#### Scenario: Vulkan capture is unaffected
- **WHEN** an existing Vulkan `.gfxr` capture is opened
- **THEN** import detects Vulkan, uses the Vulkan converter, and the resulting index and replay behaviour are unchanged

#### Scenario: Reopen with a different converter
- **WHEN** a D3D12 capture is reopened after the D3D12 converter binary changed
- **THEN** the cached index is rebuilt rather than reused

#### Scenario: Import is interrupted
- **WHEN** conversion or indexing of a D3D12 capture fails or is cancelled before completion
- **THEN** no partial index is published as a completed cache entry

### Requirement: Frame and event navigation for D3D12

The application SHALL list D3D12 captures in the shared Frames and Events views. Frames SHALL follow the capture's frame markers. Events SHALL preserve block index, thread, object type and handle, arguments and return value, and SHALL be searchable by API name, object name and block index. Object names SHALL come from the recorded debug names.

#### Scenario: Browse a D3D12 capture
- **WHEN** a D3D12 capture is opened
- **THEN** Frames lists every captured frame and Events lists the recorded calls in block order with their arguments

#### Scenario: Search by object name
- **WHEN** the user searches Events for a name set through `ID3D12Object::SetName`
- **THEN** the calls that reference that object are found

### Requirement: D3D12 command recording and execution identity

The index SHALL track command-list recording generations and submission occurrences. `CreateCommandList` and `Reset` SHALL start a new generation for that command list. At `ID3D12CommandQueue::ExecuteCommandLists` each referenced list's recorded draws and dispatches SHALL become executions in submission order, each carrying the submit block, the recording's begin block and generation, and the list's ordinal within the submit. Draws recorded in a bundle invoked through `ExecuteBundle` SHALL become executions whose invocation path names the parent list and the bundle. A list submitted twice SHALL produce two sets of executions. For supported readback an execution SHALL identify the exact submit, command-list ordinal and draw ordinal used by the replay backend. Executions outside the backend's selector model SHALL remain visible with readback explicitly unavailable.

#### Scenario: A command list is submitted twice
- **WHEN** the same recorded draw executes in two `ExecuteCommandLists` calls
- **THEN** the index exposes two execution occurrences that differ in submit block and preserve the same recorded block

#### Scenario: A list is reset and re-recorded
- **WHEN** a command list is reset and recorded again before submission
- **THEN** executions from the later submission derive from the later generation and do not carry state from the earlier recording

#### Scenario: A bundle is executed
- **WHEN** a command list executes a bundle that records two draws
- **THEN** the bundle's draws appear as executions under the submitting list with an invocation path of parent list then bundle

#### Scenario: A recorded draw was never submitted
- **WHEN** a draw was recorded into a command list that was never submitted
- **THEN** it appears in the call list but has no execution, and requesting its resources explains that execution resources are unavailable

### Requirement: Selected-execution D3D12 state

For a selected D3D12 execution the application SHALL resolve the bound pipeline state, root signature, descriptor heaps, render targets and depth target, viewports and scissors, primitive topology, vertex and index buffer views, and root parameter bindings as recorded at that draw. State that was not recorded or cannot be resolved SHALL be labeled unavailable rather than substituted from another execution.

#### Scenario: Inspect a submitted draw
- **WHEN** the user selects a submitted D3D12 draw
- **THEN** Pipeline shows the bound pipeline state's stages, input layout, rasterizer, blend and depth state, and the render targets bound at that draw

#### Scenario: Render targets change within one list
- **WHEN** a command list binds different render targets before two draws
- **THEN** each execution reports the targets bound at its own draw

### Requirement: Read-only D3D12 shader identity

The application SHALL show the pipeline state handle and stage, plus the byte length and content hash when the captured bytecode was extracted. Shader identity SHALL distinguish multiple stages on the same pipeline state handle. If extraction does not support the pipeline creation path or bytecode is missing, it SHALL report the stage bytecode as unavailable rather than substitute another file. It SHALL state that shader editing and replacement are unavailable for D3D12 captures, and SHALL disable the shared edit, compile, apply and revert controls for them. It SHALL NOT present decompiled text as captured source.

#### Scenario: View a D3D12 shader
- **WHEN** the user opens a shader stage of a D3D12 pipeline state
- **THEN** the Shader panel shows the stage identity, byte length, hash and a read-only view of the DXIL container, and states that editing is unavailable

#### Scenario: Edit controls are disabled
- **WHEN** a D3D12 capture is open
- **THEN** the compile, apply and revert controls are disabled with the reason that the replay backend has no shader replacement path

### Requirement: Unsupported D3D12 operations fail explicitly

Operations that depend on Vulkan-only backend features SHALL fail with a stable `unsupported_capability` error and a reason before any replay is launched, and SHALL NOT return a partial or substituted result. These operations are the structured dump, relation index and relation queries, performance measurement and GPU counters, shader export/compile/check, replay overrides and baseline comparison, and the swapchain and memory-translation options.

#### Scenario: Structured dump of a D3D12 capture
- **WHEN** an agent runs `gfxrecon-cli dump --capture C` on a D3D12 capture
- **THEN** the command exits with code 4 and error code `unsupported_capability` naming the operation and the capture API

#### Scenario: Shader override on a D3D12 capture
- **WHEN** an agent runs `replay frame --capture C --override M=X.spv` on a D3D12 capture
- **THEN** the command fails with `unsupported_capability` and launches no replay process
