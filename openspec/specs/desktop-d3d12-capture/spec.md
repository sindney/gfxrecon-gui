# desktop-d3d12-capture Specification

## Purpose
TBD - created by archiving change add-desktop-d3d12-capture-inspection. Update Purpose after archive.
## Requirements
### Requirement: D3D12 capability reporting

The CLI and GUI SHALL resolve a D3D12-enabled GFXReconstruct tool set and a D3D12 capture library directory through the same tool-discovery precedence used for the other backends, separately from the Vulkan tool set. `doctor desktop` SHALL report a `d3d12` API entry with `supported`, `available`, `code`, and a `reason` when unavailable, and SHALL report the resolved paths when available. A host that is not Windows x64 SHALL report `unsupported_platform`. An unconfigured, missing, or non-D3D12 tool set SHALL report `missing_tool` with the reason. Availability SHALL require a replay binary that lists D3D12 among its compiled features, the Agility SDK runtime beside it, and the three x64 capture libraries.

#### Scenario: Configured D3D12 tools
- **WHEN** an agent runs `gfxrecon-cli doctor desktop` on Windows with a D3D12-enabled tool set and capture libraries configured
- **THEN** `result.apis.d3d12` reports `supported: true`, `available: true`, `code: "available"`, and the tool and capture library paths

#### Scenario: Tool set is the Vulkan build
- **WHEN** the configured D3D12 tool directory holds a replay binary that does not list D3D12 among its compiled features
- **THEN** `result.apis.d3d12` reports `available: false`, `code: "missing_tool"`, and a reason naming the missing feature

#### Scenario: Agility SDK runtime is absent
- **WHEN** the D3D12 replay binary is present but the Agility SDK runtime is not beside it
- **THEN** `result.apis.d3d12` reports `available: false` with a reason naming the runtime

#### Scenario: Non-Windows host
- **WHEN** `doctor desktop` runs on macOS
- **THEN** `result.apis.d3d12` reports `supported: false`, `code: "unsupported_platform"`, and leaves the OpenGL entry unchanged

### Requirement: D3D12 capture library staging and restoration

A D3D12 capture session SHALL place `d3d12.dll`, `dxgi.dll` and `d3d12_capture.dll` beside the target executable before launch and SHALL remove the files it placed and its private staging directory when the session ends, or report pending cleanup. It SHALL record a journal in the session directory naming the target directory, the three files, their SHA-256 digests and the owning process. It SHALL refuse to start when any of the three names already exists in the target directory, when the target directory is not writable, or when another session's journal names the same directory. Removal SHALL be limited to files the session actually placed, verify each placed digest before deleting, and retry during a bounded cleanup interval when a file is still held. Concurrent sessions SHALL NOT stage or remove files under one another's claim, including when their output roots differ. Cleanup that cannot finish SHALL be reported as pending. The session SHALL NOT modify, rename or remove a pre-existing file in the application directory.

#### Scenario: Clean application directory
- **WHEN** a D3D12 capture session starts for an executable whose directory holds none of the three library names
- **THEN** the session writes its journal, places the three libraries, launches the application, and on End removes the three files it placed and marks the journal restored
- **AND** every other file in the application directory is unchanged

#### Scenario: A library name is already present
- **WHEN** the application directory already contains `d3d12.dll`, `dxgi.dll` or `d3d12_capture.dll`
- **THEN** the session does not start, places nothing, and reports which name conflicts

#### Scenario: Concurrent requests target the same directory
- **WHEN** two sessions with different output roots try to stage the same application directory
- **THEN** at most one acquires the staging claim, and the losing session does not remove any of the winner's files

#### Scenario: Application still holds a library at End
- **WHEN** End is requested while the application is still running and keeps the session alive
- **THEN** the session waits for the process to exit before removing the libraries, and reports a pending restoration instead of leaving the files silently

#### Scenario: Session dies before restoration
- **WHEN** the controller process is killed while the libraries are placed
- **THEN** the journal remains in the session directory and the next `doctor desktop` or session reports the pending restoration with the target directory

### Requirement: Launch-configured D3D12 capture

The CLI and GUI SHALL launch a chosen Windows executable with literal arguments, a working directory, an output session directory and a frame option using the D3D12 capture libraries. Capture environment changes SHALL be confined to the launched process. The GUI SHALL support scheduled frame ranges that close the application after recording. The CLI desktop controller and GUI SHALL support an on-demand mode that records a bounded burst while the application keeps running and can be triggered again. The session SHALL publish a capture only after the capture library reports that recording finished, and SHALL keep an unfinished file out of the published captures.

#### Scenario: On-demand burst from the CLI
- **WHEN** an agent runs `gfxrecon-cli capture desktop --api d3d12 --exe E --arg A --frames 3 --out D`, waits for the `armed` event, and writes a request file into the session inbox
- **THEN** the controller emits `recording` and then `capture_complete` with the absolute capture path and an inclusive frame range of three frames
- **AND** the application keeps running and accepts a second request with a new ID

#### Scenario: Scheduled frame range from the GUI
- **WHEN** the user selects Direct3D 12 in the Capture dialog, enters an executable, arguments, a working directory and a frame range, and starts capture
- **THEN** the GUI launches the application with the capture libraries, records the range, closes the application, restores the application directory, and offers the completed capture for opening

#### Scenario: Application exits during recording
- **WHEN** the application exits while a burst is being recorded
- **THEN** the controller reports `capture_failed`, keeps the partial file out of the published captures, and restores the application directory

#### Scenario: Capture never starts recording
- **WHEN** the application launches but never reports the start of recording within the timeout
- **THEN** the controller reports `capture_failed` with the layer log path and ends the session without publishing a capture

#### Scenario: Unsupported host
- **WHEN** `capture desktop --api d3d12` runs on a host that is not Windows
- **THEN** the command exits with code 4 and error code `unsupported_platform` before creating a session directory
