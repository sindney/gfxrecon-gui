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

### Requirement: Live shader diagnostics panel in an OpenGL ES session
When an OpenGL ES session is `Ready` and its agent implements live shader diagnostics, the GUI SHALL offer a live diagnostics panel. The panel SHALL list the programs the application has bound, with draw counts where available and a source preview; SHALL let the user choose a built-in view and select programs from the list or by text match; SHALL apply and clear the rule set; SHALL show whether replacement is in effect and any compile failures with the program's identity; and SHALL save a screenshot of the device with the rule set recorded beside it. The panel SHALL state that the image is a device screenshot of the running game and not a replayed frame.

#### Scenario: List and select a program
- **WHEN** the session is `Ready` and the user refreshes the program list
- **THEN** the panel shows the programs bound so far, and the user can select one or more of them for a view

#### Scenario: Apply a view
- **WHEN** the user picks a built-in view and applies it
- **THEN** the GUI sends the rule set to the agent and shows how many programs are replaced, the uniforms translated, and any program that failed to compile with the driver message

#### Scenario: Clear the view
- **WHEN** the user clears the rule set
- **THEN** the GUI shows zero active replacements and the number of replacement programs deleted

#### Scenario: Save a screenshot
- **WHEN** the user saves a screenshot while a view is active
- **THEN** the GUI writes the image and a record of the rule set and counters under the session directory and shows where they were written

#### Scenario: Agent without live diagnostics
- **WHEN** the session's agent does not implement live shader diagnostics
- **THEN** the panel is not offered and the session keeps its existing launch, capture and end behaviour

#### Scenario: Session ends with a view active
- **WHEN** the user ends the session while a view is active
- **THEN** the GUI runs the existing end-session path, which removes every replacement and restores owned device state
