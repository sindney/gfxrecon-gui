# gui-gles-replay-latency Specification

## Purpose
Reduce GLES replay latency through isolated program preparation, native indexing and resident state while preserving full-history correctness.

## Requirements
### Requirement: Prepare reusable programs in isolated processes
Source-backed GLES replay SHALL support finite compilation/link preparation in bounded separate native processes with independent EGL contexts. CLI and GUI SHALL share automatic preparation and subsequent binary reuse. Original captured/associated GLSL SHALL remain available for inspection and overrides.

#### Scenario: First and subsequent source-backed replay
- **WHEN** replay encounters source-backed programs without compatible prepared binaries
- **THEN** isolated workers compile/link exact supported inputs, publish checksum-verified device/driver-compatible binaries atomically, and replay uses those executables through the normal object/location mappings
- **AND** later fresh replay reuses the binaries without repeating those source compile/link calls

#### Scenario: Corrupt binary, worker failure or cancelled preparation
- **WHEN** a cache entry is incompatible, corrupt, incomplete or rejected by the driver, or preparation is interrupted
- **THEN** invalid binaries are never trusted, supported completed entries remain reusable, genuine source compilation remains the correctness fallback, and owned worker processes terminate with their coordinator
- **AND** bounded quotas/recovery apply and no persistent host connection or application shader-cache mutation is required

### Requirement: Separate and optimize cold-load costs safely
The implementation SHALL measure and optimize indexing, content validation, upload, checkpoint preparation, restoration, native execution and resource readback separately. Window indexing SHALL retain the startup inspection metadata needed by Pipeline/Shader/Mesh without repeated huge textual startup dumps. Content-change detection SHALL remain sound for same-size rewrites.

#### Scenario: Open and prepare a large uncached trace
- **WHEN** the reference trace has no host index or prepared device state
- **THEN** the operation reports cold indexing/hash/upload/preparation costs and cancellation progress separately from subsequent selections, while preserving resource/program provenance

### Requirement: Verify correctness and report latency
The implementation SHALL benchmark uncached selected replay independently of final-image cache hits and report preparation, transfer and replay phases separately.

#### Scenario: Switch views after preparation
- **WHEN** covered draws and frames are replayed in forward and backward order on the reference device
- **THEN** images and relevant numeric resources match full-history replay, and measured latency identifies cache mode and workload

### Requirement: Reuse a bounded resident state checkpoint
The shared CLI/GUI replay service SHALL support a bounded device-side prepared session for explicitly covered windows. Each finite request SHALL restore mutable resource bytes, context/container bindings, uniforms and inspection-mutated state before executing the original window. Immutable objects, program executables and typed mappings MAY remain resident. Unsupported lifecycle, state or storage classes SHALL retain full-history fallback. Resident state SHALL be distinguished from portable initial-state capture serialization.

#### Scenario: Switch forward and backward after preparation
- **WHEN** a user selects uncached draws in forward, backward and repeated order within a covered window
- **THEN** every request restores the same pre-window state, retains original call identities and produces image/numeric resources equal to full-history reference replay without reexecuting the prefix or reloading all program binaries

#### Scenario: Report automatic full-history fallback

- **WHEN** an uncached replay using the default resident path falls back to full history because a prerequisite is missing or the runner rejects preparation
- **THEN** the Inspector Console and CLI diagnostics surface a warning with the reason as replay switches paths

#### Scenario: Bound resident work and ownership
- **WHEN** preparation or a request loses its finite owner, a prepared session expires, the input/runner identity changes, or explicit cleanup runs
- **THEN** owned processes/resources are stopped or evicted within bounded deadlines, incomplete state is not reused, and unrelated applications, captures and ADB state are preserved

### Requirement: Validate prepared payloads when consumed
The program cache SHALL validate its immutable plan descriptor on reuse and validate individual source/binary payloads when consumed. Preparation SHALL NOT reread all source and binary payloads merely to prove unused entries. Missing entries MAY trigger isolated preparation; corrupt or driver-rejected consumed binaries SHALL take genuine source fallback and safe repair.

#### Scenario: Unused corruption versus consumed corruption
- **WHEN** an unused source file is corrupt while a compatible program binary is available
- **THEN** binary replay need not consume that source; if a later source operation consumes it, its checksum is checked and genuine trace-backed recovery is required before use
