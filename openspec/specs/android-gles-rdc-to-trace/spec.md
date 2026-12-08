# android-gles-rdc-to-trace Specification

## Purpose

Convert a supported Android OpenGLES RenderDoc frame offline into a standalone
apitrace file for replay and inspection in the Inspector CLI and GUI.

## Requirements
### Requirement: Bounded Android GLES RDC conversion
The Inspector CLI SHALL provide a one-shot, file-based command for a supported single-frame Android OpenGLES RDC. The input profile SHALL accept binary RDC container versions `0x100` through `0x102` and GL frame schemas `0x1A` through `0x24`, inclusive, using the supported decoder identity. Conversion SHALL NOT require a connected device, a long-lived RenderDoc session, or startup trace history.

#### Scenario: Decode a supported Android capture offline
- **WHEN** a supported Android OpenGLES RDC in the supported range and a compatible configured decoder are available
- **THEN** the CLI converts one complete captured frame without device or network I/O and reports the decoded API, frame schema, and decoder identity

#### Scenario: Decoder or input profile is unsupported
- **WHEN** the configured decoder is unavailable or incompatible, or the input uses an unsupported API, platform, or frame schema
- **THEN** the CLI reports the failed capability or input classification and does not publish an output trace

#### Scenario: Convert a legacy capture or a capture with RenderDoc annotations
- **WHEN** an otherwise supported frame uses legacy context, framebuffer, or resource records or contains RenderDoc annotations
- **THEN** conversion restores the captured GLES state using the rules for the source schema and emits only the captured GPU work in the trace

### Requirement: Explicit portable decoder setup
The Windows CLI SHALL offer a separate setup command for the supported RenderDoc release. Setup SHALL verify the downloaded archive and verify the decoder version before publishing the portable tool directory. Conversion SHALL remain offline and SHALL continue to accept an explicitly configured compatible decoder.

#### Scenario: Set up RenderDoc 1.43 from the official portable archive
- **WHEN** the user explicitly requests setup for the supported release
- **THEN** Inspector installs the verified portable bundle in its versioned tools directory, discovers it for later conversions, and reuses a valid existing installation on subsequent setup requests

### Requirement: Independently replayable native trace
The converter SHALL emit an ordinary EGL/GLES apitrace v6 `.trace` with the necessary EGL bootstrap, defined initial contents and state, original frame GPU operations in order, and a frame boundary. The emitted trace SHALL be independently playable by the existing Android runner and SHALL NOT depend on the source RDC, an apitrace checkpoint, converter-specific sidecars, or image substitution. The conversion receipt SHALL identify synthesized setup, map each captured draw to its output call, and carry source and output fingerprints.

#### Scenario: Convert a real Android frame with intermediate dependencies
- **WHEN** the covered frame has an offscreen pass followed by dependent draws and final presentation
- **THEN** the output replays the original ordered draw work and preserves dependent attachment contents instead of substituting an image, omitting a pass, or emitting only selected draws

#### Scenario: Sample a buffer texture
- **WHEN** a supported frame binds a buffer texture backed by an entire buffer or a recorded range
- **THEN** the native trace attaches the original buffer with the recorded format and byte range, and ordered buffer writes remain visible through that attachment

#### Scenario: Resolve a missing vertex attribute offset
- **WHEN** a draw enables a vertex attribute whose captured offset is a placeholder and a recorded format or SHA-256-bound repair supplies a matching offset
- **THEN** the converter restores the offset immediately before the draw, emits a warning, and records the repair's provenance in the conversion receipt

#### Scenario: Reject an unresolved or mismatched vertex layout
- **WHEN** a used placeholder lacks a matching format and repair, or a supplied repair fails its capture fingerprint or layout check
- **THEN** conversion reports the missing or mismatched state before publishing a trace

#### Scenario: Inspect the derivative in the standard clients
- **WHEN** the generated `.trace` is opened by itself in Inspector CLI or GUI
- **THEN** it is indexed as one normal GLES frame; frame and mapped draws replay on a compatible Android GPU and expose retained shader source, geometry, and covered resources through the normal views

#### Scenario: Use an owned replay package for a bare trace
- **WHEN** a standalone output has no capture manifest or source-app package and the GUI target is Automatic or Android, or the CLI requests Android replay
- **THEN** Inspector uses the configured or bundled owned replay package without requiring the original game, and reports how to configure replay if no suitable package is available

### Requirement: Explicit failure and safe artifact publication
The CLI SHALL bound decode, lowering and output work. It SHALL preserve the input and existing outputs, validate staged native trace data, and only publish successful outputs after validation. Unsupported state, missing live resources, malformed data, timeout and cancellation SHALL NOT publish a trace as complete. Failure diagnostics SHALL identify the failing phase and relevant chunk/resource or capability where known.

#### Scenario: Missing live frame dependency
- **WHEN** a frame consumes a resource or state that has no supported definition or exact restoration path
- **THEN** conversion fails with actionable diagnostics, rather than dropping the draw, inserting placeholder contents, or silently publishing a partial frame

#### Scenario: Interrupted conversion or existing output
- **WHEN** a job is interrupted, or another file already exists at the requested output
- **THEN** the converter leaves the input and existing outputs intact and does not publish a partial result

### Requirement: Real Android replay acceptance
Release SHALL require fresh independent replay of complete converted Android fixture and game-map frames, with replay caches disabled and no source RDC available to the trace runner. Validation SHALL check original draw ordering and parameters, defined raw resource bytes, and selected intermediate and final GPU outputs against independent reference replay. It SHALL record conversion, transfer, replay, and readback timings and shall not count a parse, zero process exit code, screenshot match by substitution, or unexplained GL errors as a pass.

#### Scenario: Validate converted game-map geometry and final output
- **WHEN** the game-map RDC used for acceptance is converted and the generated trace is opened and replayed by the stock Inspector CLI and GUI
- **THEN** all 172 draws, including the 43 instanced draws, are mapped in order; selected geometry and resource bytes match where defined; intermediate and final images meet documented format- and GPU-aware parity checks with no unexplained errors or material differences
