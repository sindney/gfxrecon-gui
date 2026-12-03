## ADDED Requirements

### Requirement: Prepare complete replay-state checkpoints
The owned backend SHALL prepare versioned checkpoints at an exact pre-window/pre-call boundary using complete supported GPU/CPU resource contents, context/share-group/object identity, program state, bindings and synchronization. It SHALL retain the full-history reference path for state that cannot be represented correctly.

#### Scenario: Prepare a checkpoint from a full-history trace
- **WHEN** the user prepares a replayable gameplay trace
- **THEN** one finite native operation replays the necessary prefix, validates complete supported state and atomically publishes a checksum-bound checkpoint and minimal replay payload, with measured time/bytes/peak storage

#### Scenario: Encounter an unsupported live dependency
- **WHEN** mapped/external/MSAA/aliased or other state cannot be represented correctly
- **THEN** preparation reports the exact unsupported dependency and cannot publish a partial checkpoint as complete or obtain a speedup by dropping earlier resource-writing draws

### Requirement: Restore state for fresh selected replay
CLI and GUI SHALL share a finite owned-device restore/replay service that executes newly selected real calls without reconstructing the whole startup prefix on every request. Checkpoint use SHALL preserve native call IDs, relative frames and relevant override/subdraw/view identities.

#### Scenario: Inspect previously unrequested calls in arbitrary order
- **WHEN** a prepared trace is used to replay new calls in forward and backward order with final-image cache bypassed
- **THEN** the results and relevant resources match full-history reference replay and identify the original native calls

#### Scenario: Restore portable state without a host service
- **WHEN** a later CLI invocation or GUI request uses prepared state
- **THEN** no RenderDoc/Python runtime or cross-command host connection is required, and trace/runner/schema/device/driver compatibility is checked before use

#### Scenario: Report fallback to full-history replay
- **WHEN** automatic replay cannot use a portable checkpoint and switches to available startup history
- **THEN** the shared replay service emits a warning with the reason as replay switches paths

### Requirement: Support compact repeated replayable captures
The capture lifecycle SHALL support compact complete initial state and repeated replayable triggers where coverage is sufficient. It SHALL preserve standalone artifacts, configured bounds, recovery and explicit full-history fallback.

#### Scenario: Capture two gameplay windows in one session
- **WHEN** the user triggers two supported compact captures in the running game
- **THEN** each published artifact independently replays its actual window in CLI and GUI with correct initial contents and measured idle/trigger overhead

### Requirement: Bound and recover prepared-state storage and work
Prepared inputs, checkpoints and derived outputs SHALL have appropriate version/content/selection keys, byte quotas, transactional publication, eviction and recovery. Cancellation SHALL stop owned native work, and cleanup SHALL preserve host captures and unrelated device/ADB state.

#### Scenario: Interrupt checkpoint preparation or restoration
- **WHEN** cancellation, disconnection or process termination interrupts the operation
- **THEN** no incomplete state is reused, owned work has a bounded lifetime, and a later operation can recover without an orphaned worker or unbounded background preparation

### Requirement: Verify standalone replay against full history
Portable replay SHALL preserve real frame output and selected-call resource data. Acceptance SHALL compare fresh selections in both directions with the full-history reference and report preparation, restoration, replay time and payload size separately.

#### Scenario: Compare a restored gameplay window
- **WHEN** CLI and GUI execute previously unrequested calls from the standalone bundle
- **THEN** frames, images, buffers and applicable shader, mesh, and subresource inspection match the reference
- **AND** the test runs without access to the original trace and verifies that zero startup frames executed
