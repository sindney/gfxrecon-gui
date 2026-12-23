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
The CLI SHALL provide live inventory, shader rule application and clearing, status, screenshot, triangle density, program and texture inspection, and texture override actions for an open GLES session. Each action SHALL return one JSON receipt or error and validate the session, device, process and agent capabilities before sending a request.

#### Scenario: List programs
- **WHEN** the host requests the ordinary live inventory
- **THEN** the result reports recent observed activity with identities and available source metadata without installing replacements

#### Scenario: Write a searchable inventory page
- **WHEN** the host supplies `--inventory-file` to `live-list`
- **THEN** the CLI saves one inventory page under the session and returns its path, row count, summary and next cursor when available

#### Scenario: Apply a rule file
- **WHEN** the host supplies a valid ordered rule file
- **THEN** the CLI returns the accepted rules and any compilation or link failures

#### Scenario: Clear shader rules
- **WHEN** the host clears live shader rules
- **THEN** the CLI returns the status with zero active shader replacements

#### Scenario: Screenshot while a view is active
- **WHEN** the host requests a screenshot
- **THEN** the CLI writes the image and its rule and counter record under the session

#### Scenario: Sample live triangle density
- **WHEN** the host requests a supported matching direct draw with a full program identity
- **THEN** the CLI returns the heatmap, sample positions and counts

#### Scenario: Live triangle density is unavailable
- **WHEN** the agent lacks density support or the draw cannot be sampled safely
- **THEN** the CLI reports `missing_capability` or `density_unavailable` respectively

#### Scenario: Reject a malformed rule file
- **WHEN** the rule file is unreadable, exceeds its size limit, names an unknown view, or supplies source outside a custom rule
- **THEN** the CLI exits with usage error code 2 before contacting the device

#### Scenario: Session is not open
- **WHEN** a live action targets a stopped or restored session, or a different device
- **THEN** the CLI reports `no_session` or `wrong_device`

#### Scenario: Application was restarted
- **WHEN** the application no longer runs with the session's agent
- **THEN** the CLI reports `app_not_running` and retains the recovery journal

#### Scenario: Agent lacks the required live capability
- **WHEN** the session agent does not support the requested live protocol or feature
- **THEN** the CLI reports `missing_capability` before sending a request

#### Scenario: Cancellation
- **WHEN** a live action is cancelled while waiting for its response
- **THEN** the CLI exits with code 5 and leaves the session open

### Requirement: Live color and custom stage controls
The live diagnostics CLI SHALL expose the agent's supported palette size, rule limit, color controls, custom stages and protocol version. It SHALL validate color and strength values and accept a single file-backed custom stage for an explicit full program identity. It SHALL check the agent's protocol before sending a request.

#### Scenario: Use a larger palette
- **WHEN** the host applies an ordered set of program IDs with distinct slots and requests a screenshot
- **THEN** the receipt and screenshot record preserve the order, slot and effective color of each rule

#### Scenario: Use a custom stage from a file
- **WHEN** the host supplies one readable vertex or fragment override for an explicit full program identity
- **THEN** the CLI submits the bounded source as a custom rule and records its digest without including its source in stdout or screenshot records

#### Scenario: Reject a mismatched protocol
- **WHEN** the host and agent use different live diagnostics protocol versions
- **THEN** the command fails explicitly before any rule is applied

### Requirement: Inspect a live program before editing a stage
The CLI SHALL accept a full program identity and save its original retained shader sources and interface in the session directory. The receipt SHALL identify reflected fragment outputs, sampler names and types, and the vertex outputs and fragment inputs declared in the source. It SHALL include declared names, types, array sizes and explicit locations and report unknown or implicit locations as null. It SHALL report unavailable source or reflection explicitly. Inspection SHALL NOT install replacements or change existing rules.

#### Scenario: Inspect a program with several sampler types
- **WHEN** a program in the live inventory is inspected and its original stage sources are retained
- **THEN** the CLI reports the output, sampler and varying names and saves complete GLSL for editing

#### Scenario: Inspect textures while a shader replacement is active
- **WHEN** the selected live program draws with a replacement active and draw interception is available
- **THEN** the inspection reports the original sampler bindings, effective executable bindings and the rule generation without withdrawing the replacement

#### Scenario: Export a selected live texture preview
- **WHEN** the host requests a supported bound color texture subresource
- **THEN** the CLI saves a bounded PNG sampled on the device and records the selected sampler and subresource

### Requirement: Page observed live draw coverage
The live inventory SHALL preserve the identity, draw counts and last observed frame of programs that drew during the session independently of the replacement cache. It SHALL provide a paged snapshot, report coverage omissions, and support filtering by observed draw history, recent presentation intervals and absence from the ordinary first page.

#### Scenario: Discover a program whose cache entry was evicted
- **WHEN** a program has drawn and its replacement-cache entry is later evicted
- **THEN** a drawn inventory includes its history and any resolved source digest

#### Scenario: Continue a bounded listing
- **WHEN** the host follows a cursor from an inventory response
- **THEN** the CLI returns the next page from the same snapshot or reports that the snapshot has expired
