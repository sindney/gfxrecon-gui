# gui-gles-draw-inspection Specification

## Purpose
Inspect selected Android GLES draws through the shared pipeline, shader, resource, image and mesh views.

## Requirements
### Requirement: Default source retention and portable associations
New CLI and GUI captures SHALL request a source-retaining capability profile by default, with an explicit compatibility opt-out. The profile SHALL encourage source submission without destroying application caches or fabricating GLSL. Actual recorded source availability SHALL remain distinct from the requested policy.

#### Scenario: Existing binary-only game trace
- **WHEN** a previously collected, checksum-verified application source cache contains exact matches for observed driver binaries
- **THEN** the backend resolves matches in one bounded scan, persists genuine sources under the capture digest, reuses them on later selections/reopen, and preserves them through Save As
- **AND** ordinary replay does not relaunch the source application, and unmatched binaries retain a precise missing-source explanation

### Requirement: Inspect actual selected-call GLES pipeline state
The GUI SHALL populate Pipeline from genuine selected-call GLES state and expose working links to applicable shader, geometry and resource views. It SHALL preserve context/share-group and typed trace/replay object identity and distinguish unknown state from unbound state.

#### Scenario: Inspect a replayable game draw
- **WHEN** the user selects a GLES draw and opens Pipeline
- **THEN** the inspector shows its actual program/interfaces, vertex input, rasterization, viewport/scissor, depth/stencil/blend/multisample state and attachments, with matching resource and stage navigation rather than a generic observed-state placeholder

#### Scenario: Supersede an inspection request
- **WHEN** the user selects another call or context while inspection is running
- **THEN** obsolete results cannot replace the new selection's state, resources or shader document

### Requirement: Inspect genuine GLSL and binary program information
Shader inspection SHALL retain relevant startup program/shader metadata even when Events indexes only the capture window. It SHALL show actual recorded/retained GLSL and reflection when available, correctly handling source arrays and escaping. Binary-only programs SHALL expose real binary/interface information and precise missing-source provenance without inventing GLSL or stages.

#### Scenario: Follow a source-backed stage from Pipeline
- **WHEN** the user opens a stage whose source was recorded before the capture window
- **THEN** Shader displays the correct source and available interface metadata for that program/stage/share group

#### Scenario: Inspect an opaque program binary
- **WHEN** the selected program was loaded from a binary and no genuine source is available
- **THEN** Shader remains useful through its actual program/binary/interface metadata, explicitly identifies the source limitation, and does not present comment-only placeholder text as recovered GLSL

### Requirement: Edit and replay source-backed GLES stages
The owned backend SHALL support compiling, applying and resetting supported source-backed GLSL overrides without modifying the original capture. Errors and override identities SHALL belong to the selected program/stage/share group, and cache reuse SHALL include override content.

#### Scenario: Apply and reset a real shader change
- **WHEN** the user applies a valid stage edit and later resets it
- **THEN** genuine selected replay output changes according to the edit and Reset restores the baseline, while invalid code surfaces native compiler/linker diagnostics

### Requirement: Inspect GLES input and transformed geometry
Mesh SHALL use actual selected-call vertex/index/indirect buffers and VAO layouts, with correct topology, formats, offsets, base vertex and instancing semantics. Supported post-VS views SHALL use genuine transformed shader output, separately identified from input geometry.

#### Scenario: Inspect indexed instanced input geometry
- **WHEN** the user opens Mesh for a supported indexed instanced GLES draw
- **THEN** Mesh and linked buffer tables use real data and update correctly for the selected instance and draw parameters

#### Scenario: Inspect transformed positions
- **WHEN** a supported post-VS path is selected
- **THEN** positions reflect the actual vertex-stage transform/deformation, and opaque or unsupported paths cannot substitute guessed transforms or input vertices as post-VS data

### Requirement: Produce genuine GLES draw diagnostic views
Applicable GLES draws SHALL support Original, Solid coverage, Wireframe, Depth pass & fail, UV density and Orange outline through the owned replay backend. Mode contracts and genuine limits SHALL be explicit; depth comparison SHALL use actual pre-draw depth, and switching back SHALL restore the original view.

#### Scenario: Change diagnostic mode on an occluded draw
- **WHEN** the user switches a supported GLES draw among diagnostic modes and back to Original
- **THEN** each mode produces the corresponding selected-call result without invoking Vulkan replay or silently retaining an unrelated image, and Original returns to its baseline

### Requirement: Select actual GLES subdraws
Applicable multi-draw and indirect GLES events SHALL expose their actual command count and subdraw parameters. Results SHALL identify the native event and subdraw ordinal and preserve the effects of earlier subdraws.

#### Scenario: Inspect differing subdraw outputs
- **WHEN** the user selects two distinct subdraws and then All draws
- **THEN** each result corresponds to the requested real subdraw or aggregate event, with no stale reuse between those identities

#### Scenario: Select an ordinary single draw
- **WHEN** the event is one ordinary glDrawElements or glDrawArrays call
- **THEN** the control explains its single-draw nature and does not invent subdraws from the instance count

### Requirement: Navigate genuine GLES texture subresources
The mip control SHALL report actual source allocation separately from exported levels and fetch supported mip/layer/face/slice data on demand through GLES. It SHALL preserve source/view identity, format/depth interpretation and selection cancellation semantics.

#### Scenario: Change mip level on a mipmapped texture
- **WHEN** the user requests another allocated level of a replayed GLES texture
- **THEN** its real data and dimensions are returned for that level, not a resized mip-0 preview or a Vulkan replay result

#### Scenario: View a single-level attachment
- **WHEN** the selected view genuinely has only one allocated applicable level
- **THEN** the control explains that limitation without misreporting all GLES textures as single-level

### Requirement: Complete GUI parity with operation-specific evidence
Completion SHALL require positive real fixture/game behavior for applicable controls, pure contract coverage, Vulkan regression checks and the user's functional verification. Merely enabling a control or replacing a blank panel with a blanket unsupported message SHALL NOT satisfy implementation acceptance.

#### Scenario: Review the highlighted feature set
- **WHEN** Pipeline, Shader, Mesh and Image toolbar support is presented for acceptance
- **THEN** the review includes actual populated data/output, cross-panel navigation, stale-result handling and documented genuine per-selection limitations

### Requirement: Share the established inspector UI across APIs
Pipeline and Shader SHALL reuse the established Vulkan visualization and common UI rendering code for GLES. Backend-specific data preparation SHALL preserve actual API semantics. Separate independently styled GLES inspectors do not satisfy parity.

#### Scenario: Compare the real Vulkan and GLES game captures
- **WHEN** the user switches between the supplied Vulkan capture and the GLES game trace
- **THEN** both use the same stage-flow control, resource/buffer table layout and Shader editor toolbar, search and references, with accurate API-specific identities and source availability

#### Scenario: The game loaded a cached binary program
- **WHEN** a useful game draw has no captured GLSL association and its diagnostics are unavailable
- **THEN** the implementation investigates and supplies a validated source-retaining capture or genuine source association where possible, rather than treating a disabled control alone as completed game acceptance
