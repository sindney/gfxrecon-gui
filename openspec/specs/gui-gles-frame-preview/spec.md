# gui-gles-frame-preview Specification

## Purpose
Show frame previews derived from the corresponding GLES capture or validated replay output.

## Requirements
### Requirement: Display rendered frame images for OpenGL ES traces
The GUI SHALL display rendered frame thumbnails and full frame images for OpenGL ES `.trace` captures in the `Frames` and `Image` panels.

#### Scenario: Select a frame in an agent-captured OpenGL ES trace
- **WHEN** the user opens a `.trace` captured by the Android GLES agent and selects frame `N`
- **THEN** the GUI performs a finite replay through that frame's exact native swap using complete startup state, loads the validated replay output into `Image`, and populates that frame's thumbnail; selecting a draw instead replays its native call without substituting a screenshot or replacing the full-frame thumbnail
