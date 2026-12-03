# android-gles-trace-artifact Specification

## Purpose
Validate captured apitrace files and companion metadata before publishing completed captures.

## Requirements
### Requirement: Atomic completion evidence
The agent SHALL write trace data to an app-private staging path and SHALL publish a versioned `complete.json` only after the trace has been flushed and closed. Completion evidence SHALL contain `complete`, `backend`, `api`, `serial`, `package`, `pid`, `agent_version`, `serializer_version`, `frame_count`, `call_count`, `bytes`, `sha256`, `status_path`, `trace_path`, limiting reason, and error code. A trace without valid completion evidence SHALL be treated as incomplete.

#### Scenario: Successful finalization
- **WHEN** the trace reaches its configured frame bound and the writer closes successfully
- **THEN** `complete.json` reports `complete: true`, nonzero frame and call counts, byte count, and the SHA-256 of the finalized trace

#### Scenario: Truncated or header-only trace
- **WHEN** the on-device file contains only a container header or fewer recorded calls than the minimum successful capture threshold
- **THEN** the agent does not write successful completion evidence and the host reports `trace_incomplete`

#### Scenario: Native writer failure
- **WHEN** the trace writer cannot open, flush, or close its output
- **THEN** completion evidence records the failure, preserves diagnostic logs, and no successful local artifact is published

### Requirement: Verified trace retrieval and publication
The host SHALL poll for completion using bounded ADB commands, copy the finalized trace and completion evidence to private local staging, verify lengths and SHA-256, validate the trace with a pinned official apitrace tool, and atomically publish only a validated artifact. A disconnected device, missing completion record, checksum mismatch, parse failure, or partial transfer SHALL NOT produce a completed capture.

#### Scenario: Intact bounded trace
- **WHEN** completion evidence and trace bytes match their recorded SHA-256 and the host validator reports nonzero calls and frames
- **THEN** the CLI publishes the trace, manifest, and diagnostic log to the requested output directory and returns their paths

#### Scenario: Device disconnect during transfer
- **WHEN** ADB connectivity is lost while copying the trace
- **THEN** the CLI reports transfer interruption, discards local staging, and does not present a partial file as a completed capture

#### Scenario: Validator rejects the trace
- **WHEN** the pinned apitrace validator cannot parse the file or reports zero frames/calls
- **THEN** the CLI returns `trace_incomplete` with validator output in diagnostics and does not publish the trace

### Requirement: GLES trace manifest
Every published successful capture SHALL include a machine-readable manifest with schema version, backend `apitrace`, graphics API `gles`, target device and app identities, ABI, Android version, actual launch command or launch-hook identity, requested and achieved bounds, trace path, bytes, SHA-256, call/frame counts, agent and serializer versions, timestamps, and capability information. The manifest SHALL state whether replay depends on full startup history and distinguish conditional operations from unsupported capabilities.

#### Scenario: Manifest consumed by an agent
- **WHEN** an automation client reads the published manifest
- **THEN** it can distinguish the trace from a `.gfxr` Vulkan capture, verify its integrity, and determine which downstream operations are supported

#### Scenario: Partial capture metadata
- **WHEN** a required identity, version, hash, or call/frame count is absent from completion evidence
- **THEN** publication fails with `invalid_manifest` and the staged trace remains unpublished

### Requirement: Diagnostics and artifact ownership
The host SHALL retain agent logs, native linker diagnostics, validator output, recovery journal status, transfer errors, and cleanup warnings as job diagnostics. Cleanup SHALL remove only files created by the job and SHALL preserve prior completed artifacts and application data. Failed jobs SHALL return paths to retained diagnostics in the JSON result or error detail when available.

#### Scenario: Injection succeeds but recording fails
- **WHEN** native hooks are installed and no calls are recorded before the bound expires
- **THEN** the CLI returns a failure containing symbol-install counts, module refresh events, agent log path, and the trace-incomplete diagnostic

#### Scenario: Retry after failure
- **WHEN** a new capture job uses the same output directory after an earlier failed job
- **THEN** it uses a unique job ID and does not overwrite or delete the earlier diagnostics or any completed capture

### Requirement: Small GLES APK acceptance gate
The first release SHALL be gated by a real-device smoke test using a small debuggable GLES APK that records context creation, state setup, draw calls, and frame swaps. The test SHALL verify nonzero call and frame counts, successful host parsing, bounded finalization, cleanup, and repeated invocation. A successful JDWP load, a non-null library handle, or a trace header alone SHALL NOT satisfy the gate.

#### Scenario: Repeated small-app captures
- **WHEN** two bounded captures are run sequentially on the same small GLES app and device
- **THEN** both produce independently validated traces with distinct job IDs and no leftover debug-app or port-forward state

#### Scenario: Only a trace header is produced
- **WHEN** the small-app test writes the serializer header but records no context or draw/frame calls
- **THEN** the release gate fails with `trace_incomplete` even if JDWP injection returned successfully
