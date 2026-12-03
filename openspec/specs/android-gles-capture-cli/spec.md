# android-gles-capture-cli Specification

## Purpose
Provide finite CLI operations for Android GLES capture, including scheduled capture, on-demand triggers and recovery.

## Requirements
### Requirement: Finite Android GLES capture command
The CLI SHALL expose a bounded `capture android-gles` command that accepts device serial, package, launch activity or launch hook, frame count, duration, byte limit, output directory, and optional launch arguments. The command SHALL complete preflight, launch, injection, on-device recording, finalization, retrieval, validation, and restoration before returning. It SHALL write exactly one JSON document to stdout containing `ok`, `command`, and either `result` or `error`, and SHALL use documented exit codes for operation failure, usage error, human action required, missing capability, and timeout or cancellation.

#### Scenario: Successful bounded capture
- **WHEN** an agent runs a bounded GLES capture against a ready debuggable app with a valid launch configuration
- **THEN** the CLI returns one successful JSON document with the local trace path, backend identity, device and package identity, recorded frame/call counts, integrity hash, and completion status

#### Scenario: Invalid capture bounds
- **WHEN** an agent supplies a zero frame count, conflicting frame and duration bounds, or an output directory that already contains a completed artifact for the same job
- **THEN** the CLI exits with usage error code 2 and does not launch the app or mutate device state

#### Scenario: Cancellation
- **WHEN** the command is cancelled while the app is waiting for a debugger or while a trace is recording
- **THEN** the CLI stops recording, restores owned device state, preserves diagnostics, does not publish a partial trace, and exits with code 5

### Requirement: GLES-specific preflight
GLES capture preflight SHALL verify the selected ADB device, authorization, lock state, ABI, Android version, target debuggability, app-private writability, compatible agent checksum, host trace validator, launch configuration, and absence of a conflicting per-serial operation. It SHALL NOT require root, `wrap.<package>` properties, GPU debug-layer settings, APK repackaging, or a Python runtime.

#### Scenario: Non-debuggable target
- **WHEN** preflight finds that the selected package is not debuggable
- **THEN** capture fails before launch with a human-actionable error naming the package and the missing prerequisite

#### Scenario: ABI mismatch
- **WHEN** the selected app's ABI differs from the bundled native agent ABI
- **THEN** capture fails with `missing_capability` or `missing_tool` and exit code 4 without copying the agent

#### Scenario: Device already in use
- **WHEN** another GUI or CLI capture/replay operation holds the selected serial lock and no wait option was provided
- **THEN** capture fails immediately with `device_busy` and does not touch the device

### Requirement: Explicit GLES capability reporting
The CLI's `describe`, `doctor gles`, and capture capability results SHALL identify GLES as a separate backend with API, agent version, apitrace-derived serializer version and supported ABIs. They SHALL distinguish implemented capture, validation and browsing from replay and inspection operations that depend on a compatible backend, complete initial state or selected-call coverage. GPU counters, compact initial state and repeated replayable triggers SHALL remain explicitly unsupported until verified. Requests for unsupported operations SHALL return a stable `unsupported_capability` error with exit code 4.

#### Scenario: Query supported operations
- **WHEN** an agent runs the GLES capability query on a host with a compatible agent and validator
- **THEN** the result lists capture, trace validation and offline browsing as supported, and describes the prerequisites for replay, inspection, shader editing, and resident state reuse

#### Scenario: Probe a configured backend operation
- **WHEN** an agent explicitly probes a supported operation with missing tools or runner protocol support
- **THEN** `doctor gles` reports the missing prerequisite with exit code 4

#### Scenario: Unsupported operation
- **WHEN** an agent probes an unsupported operation such as GLES GPU counters or compact initial-state capture
- **THEN** the CLI returns `ok: false`, error code `unsupported_capability`, and exit code 4 without contacting the device

### Requirement: Recovery journal and state restoration
Each GLES capture job SHALL create a versioned recovery journal before changing debug-app state, forwarding ports, copying native libraries, or launching the app. The journal SHALL record serial, package, job ID, prior debug-app state, owned remote paths, port forward, agent identity, and cleanup state. Success, failure, cancellation, timeout, and CLI restart SHALL restore only owned changes and SHALL report restoration conflicts without overwriting external state.

#### Scenario: Restart during paused launch
- **WHEN** the CLI process exits after the app was launched with debug-wait and before injection completes
- **THEN** a subsequent restore operation reads the journal, removes the owned port forward and debug-app setting, and reports that the incomplete job was not published

#### Scenario: External debug-app setting exists
- **WHEN** a journal restorer finds that the debug-app setting changed after the job journal was written
- **THEN** it does not overwrite the current value and returns a conflict describing the observed value and the journaled prior value
