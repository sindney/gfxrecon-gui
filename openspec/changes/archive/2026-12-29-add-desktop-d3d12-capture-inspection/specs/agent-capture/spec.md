## MODIFIED Requirements

### Requirement: Capture verification

Existing capture flows that return a verified capture result SHALL continue to require successful conversion and indexing before returning it, and the result SHALL include frame count, draw/dispatch execution count and SHA-256. `capture desktop` publishes streaming session events rather than a verified capture result. For D3D12 it SHALL publish finalized capture evidence with a verified frame range and SHA-256, and SHALL NOT claim indexing success or an execution count until a separate import succeeds. The desktop controller may remain armed for more captures without waiting for conversion and indexing of each finalized file.

#### Scenario: Truncated capture
- **WHEN** a retrieved capture in a legacy verified capture flow cannot be converted or indexed
- **THEN** the command reports failure with the conversion diagnostic and retains the file for inspection

#### Scenario: D3D12 publication precedes import
- **WHEN** `capture desktop --api d3d12` emits `capture_complete`
- **THEN** the event identifies the finalized capture, frame range and SHA-256, not an indexed draw count; a later import reports any conversion or indexing failure separately
