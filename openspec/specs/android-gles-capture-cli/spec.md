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
The CLI's `describe`, `doctor gles`, and capture capability results SHALL identify GLES as a separate backend with API, agent version, apitrace-derived serializer version and supported ABIs. They SHALL distinguish implemented capture, validation and browsing from replay and inspection operations that depend on a compatible backend, complete initial state or selected-call coverage. GPU counters, compact initial state and repeated replayable triggers SHALL remain explicitly unsupported until verified. Requests for unsupported operations SHALL return a stable `unsupported_capability` error with exit code 4. They SHALL additionally report the live shader diagnostics protocol version the agent implements, the hook profile a live session uses, and the built-in views available; an agent without that protocol SHALL be reported as not supporting live shader diagnostics.

#### Scenario: Query supported operations
- **WHEN** an agent runs the GLES capability query on a host with a compatible agent and validator
- **THEN** the result lists capture, trace validation and offline browsing as supported, and describes the prerequisites for replay, inspection, shader editing, and resident state reuse

#### Scenario: Probe a configured backend operation
- **WHEN** an agent explicitly probes a supported operation with missing tools or runner protocol support
- **THEN** `doctor gles` reports the missing prerequisite with exit code 4

#### Scenario: Unsupported operation
- **WHEN** an agent probes an unsupported operation such as GLES GPU counters or compact initial-state capture
- **THEN** the CLI returns `ok: false`, error code `unsupported_capability`, and exit code 4 without contacting the device

#### Scenario: Live diagnostics capability is reported
- **WHEN** an agent runs `doctor gles` with an agent that implements live shader diagnostics
- **THEN** the result names the live diagnostics protocol version, the available built-in views, and whether per-program draw counts are available under the session's hook profile

#### Scenario: Live triangle density capability is reported
- **WHEN** an agent runs `doctor gles --operation live_triangle_density`
- **THEN** the CLI reports the independent density protocol version or fails with `missing_capability`

#### Scenario: Agent without live diagnostics
- **WHEN** an agent runs `doctor gles` with an agent that does not implement live shader diagnostics
- **THEN** the result reports live shader diagnostics as unsupported, and the capture capabilities are reported as before

### Requirement: Recovery journal and state restoration
Each GLES capture job SHALL create a versioned recovery journal before changing debug-app state, forwarding ports, copying native libraries, or launching the app. The journal SHALL record serial, package, job ID, prior debug-app state, owned remote paths, port forward, agent identity, and cleanup state. Success, failure, cancellation, timeout, and CLI restart SHALL restore only owned changes and SHALL report restoration conflicts without overwriting external state.

#### Scenario: Restart during paused launch
- **WHEN** the CLI process exits after the app was launched with debug-wait and before injection completes
- **THEN** a subsequent restore operation reads the journal, removes the owned port forward and debug-app setting, and reports that the incomplete job was not published

#### Scenario: External debug-app setting exists
- **WHEN** a journal restorer finds that the debug-app setting changed after the job journal was written
- **THEN** it does not overwrite the current value and returns a conflict describing the observed value and the journaled prior value

### Requirement: Live shader diagnostics actions
The CLI SHALL expose live shader diagnostics actions on an open session started by `capture android-gles start`: list the programs the application has bound, apply a diagnostic rule set, clear it, read replacement status, and capture a screenshot. Each action SHALL be a finite command that writes exactly one JSON document to stdout with `ok`, `command`, and either `result` or `error`, and SHALL use the documented exit codes. Each action SHALL check that the session is open, that the device is the session's device, that the application is still running with the session's agent, and that the agent implements the live diagnostics protocol version; otherwise it SHALL fail with the existing `no_session`, `wrong_device`, `app_not_running` or `missing_capability` errors before changing anything.

#### Scenario: List programs
- **WHEN** an agent runs the list action against an open session whose application is rendering
- **THEN** the result contains the recently active programs with identities, draw counts where available, source digests and previews where resolved, and the status counters; no replacement is installed for discovery

#### Scenario: Write a searchable inventory without expanding stdout
- **WHEN** an agent supplies `--inventory-file` to `live-list`
- **THEN** the CLI writes the full bounded status JSON under the session and returns its path, program count and summary metadata without the program rows

#### Scenario: Apply a rule set from a file
- **WHEN** an agent supplies a rule-set file naming built-in views and match text
- **THEN** the CLI validates the file, hands it to the agent, and returns the resulting status including how many programs are replaced and any compile failures

#### Scenario: Clear the rule set
- **WHEN** an agent runs the clear action
- **THEN** the CLI returns the status showing zero active replacements and the number of replacement programs deleted

#### Scenario: Screenshot while a view is active
- **WHEN** an agent runs the screenshot action with a label while a rule set is active
- **THEN** the CLI writes the image under the session directory together with a record of the rule set in effect and the status counters, and returns both paths

#### Scenario: Sample a selected live draw for triangle density
- **WHEN** `live-density` receives a full program identity in an open session with a capable agent and draw interception
- **THEN** the CLI samples one supported matching draw, writes the heatmap, counts and sample positions under the session directory, and returns their paths and summary

#### Scenario: Live triangle density is unavailable
- **WHEN** `live-density` is requested with an old agent or the running draw state cannot be sampled safely
- **THEN** the CLI reports `missing_capability` for the old agent or `density_unavailable` for the draw and leaves the session open

#### Scenario: Invalid rule file
- **WHEN** the rule-set file is unreadable, exceeds the size bound, names an unknown view, or carries shader source
- **THEN** the CLI exits with usage error code 2 and does not contact the device

#### Scenario: Session is not open
- **WHEN** an agent runs a live diagnostics action against a session that was stopped, restored, or belongs to another device
- **THEN** the CLI fails with `no_session` or `wrong_device` and changes nothing on the device

#### Scenario: Application was restarted
- **WHEN** the application is no longer running with the session's agent
- **THEN** the CLI fails with `app_not_running` and the session journal stays intact for the existing stop or restore commands

#### Scenario: Agent without live diagnostics
- **WHEN** the session's agent does not implement the live diagnostics protocol version
- **THEN** the CLI fails with `missing_capability` and exit code 4 before writing any request

#### Scenario: Cancellation
- **WHEN** a live diagnostics action is cancelled while waiting for the agent's answer
- **THEN** the CLI exits with code 5, does not publish a result for that request, and leaves the session open with its previous rule set
