# gui-gles-trace-browser Specification

## Purpose
Import Android GLES traces into the Inspector's frame and event views while preserving native call identity.

## Requirements
### Requirement: Open and index apitrace `.trace` files in Workspace
The GUI Workspace SHALL open `.trace` files through the capture cache and populate the `Frames` and `Events` panels with OpenGL ES frames, calls, and draw executions.

#### Scenario: Open a captured `.trace` file
- **WHEN** the user opens a `.trace` file from disk or clicks `Open` on a completed GLES capture
- **THEN** `ImportCapture` parses the trace with the pinned `apitrace` tool into cached `capture.jsonl` and `index.bin` artifacts, labels the capture as OpenGL ES, lists all frames in `Frames`, and lists all GL/EGL calls and draw executions in `Events`
