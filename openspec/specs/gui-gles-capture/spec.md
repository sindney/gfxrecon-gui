# gui-gles-capture Specification

## Purpose
Expose Android GLES capture through the Inspector's shared capture dialog and backend lifecycle.

## Requirements
### Requirement: Android OpenGL ES backend selector in Capture dialog
The GUI Capture Application dialog SHALL allow selecting between `Vulkan (GFXReconstruct)` and `OpenGL ES (apitrace)` when the target device is Android.

#### Scenario: Probe and launch an OpenGL ES on-demand session from the GUI
- **WHEN** the user selects an Android device, chooses `OpenGL ES (apitrace)`, enters a debuggable package, and clicks `Launch`
- **THEN** the GUI verifies `adb`, `gles_agent`, and `apitrace` without requiring the Vulkan replay APK, launches via `StartAndroidGles`, and transitions to `Ready`; the displayed replayable mode records full startup history within explicit byte/time limits, while the optional browse-only mode leaves the agent idle

#### Scenario: Adjust OpenGL ES startup history limits
- **WHEN** the user expands Advanced capture options before launch
- **THEN** the GUI shows GLSL source retention, the current capture mode, and the history limits directly, with defaults of 3072 MiB of compressed device trace storage and 1800 elapsed seconds
- **AND** edits to the disk or time limits apply at launch for a replayable full-history capture

#### Scenario: Trigger bounded OpenGL ES capture and surface the trace
- **WHEN** the session is `Ready` and the user clicks `Capture`
- **THEN** the GUI runs `TriggerAndroidGles` for the configured frame count and appends the validated `.trace` with `Open`, `Save`, and `Save As...`; replayable full-history mode requires ending/relaunching after one trigger, while browse-only mode permits repeated triggers and clearly reports missing startup state

#### Scenario: End OpenGL ES capture session
- **WHEN** the user clicks `End session` on an active OpenGL ES session
- **THEN** the GUI runs `StopAndroidGles`, restores owned device state, and marks the session ended
