## MODIFIED Requirements

### Requirement: Open a live Android GLES session

The inspector SHALL provide a Live Inspection entry point for a running Android GLES diagnostics session. It SHALL accept an existing session job directory or recovery journal, including sessions started outside the GUI, and validate the journal, device serial, app PID, and supported capabilities before making live requests. Opening or closing a borrowed session in the GUI SHALL NOT launch, stop, or reconfigure its application. Live Inspection SHALL be distinct from opening or replaying a capture file. The File menu SHALL provide a detach action while attached. Events SHALL place session and connection details below the table rather than above it.

#### Scenario: Open an externally launched session
- **WHEN** the user opens the journal of a compatible diagnostics session on the correct device
- **THEN** the live workspace shows the session's device, application, and connection state without relaunching the application

#### Scenario: Session is no longer usable
- **WHEN** the device disconnects, the application exits or restarts, or the session journal is closed
- **THEN** the workspace reports the failure, marks retained data stale, and disables live mutation until a valid session is confirmed

### Requirement: Browse observed live programs

Events in Live Inspection SHALL show programs observed by the session's draw inventory, including historical and cache-evicted entries, across all pages of the inventory snapshot. It SHALL identify programs by full session-local identity when resolved and show sortable draw counts, last observed frame, and unresolved or retired state, with a separate per-program replacement column. That column SHALL distinguish a current-generation replacement draw from pending, failed, stale, and unavailable evidence. Searching, sorting and recent-draw filtering SHALL NOT present a partial result as the full inventory or change which program is selected. Selecting a row SHALL drive the Shaders and Inputs panels; late replies for a different session, selection, or superseded request SHALL NOT update them. Selection outside Program ID mode SHALL NOT flash the application.

#### Scenario: Inventory is larger than the first page
- **WHEN** the observed program inventory spans multiple pages
- **THEN** Events makes those pages available and indicates incomplete coverage while they are loading or if a cursor expires

#### Scenario: A program cannot be inspected
- **WHEN** the selected program is retired, its identity is unresolved, or its retained source is missing
- **THEN** the row remains visible with the reason and source-dependent actions are disabled instead of fabricating source or reusing another program's data

#### Scenario: A replacement was accepted but has not drawn
- **WHEN** a replacement rule exists for an identity but no corresponding draw has been observed in the current generation
- **THEN** that row is not marked as observed-replaced

### Requirement: Inspect and edit live shader stages

Shaders SHALL show retained original vertex and fragment GLSL when available. It SHALL allow a supported built-in view or an explicit edit to one stage at a time for the selected full live program identity. Editing a draft SHALL NOT change rendering until Apply is requested. The panel SHALL distinguish a submitted edit from an edit that is actually drawing, show driver or compatibility failures, and provide a way to revert the GUI-owned edit without clearing unrelated rules or texture overrides. The GUI SHALL NOT silently overwrite rules changed by another client. Apply and Revert SHALL appear together below the stage and view selectors. Display labels SHALL use Solid, Tint, UV, UV Checker and Custom stage as applicable. The full identity SHALL remain accessible from Events without repeating its digest in the Shader toolbar.

#### Scenario: Apply and revert a custom stage
- **WHEN** a compatible custom shader stage is applied to a program that draws
- **THEN** the GUI reports the edit as active after it observes replacement draws, and Revert restores the previous view for that program

#### Scenario: Custom GLSL fails
- **WHEN** the replacement is rejected or fails to compile or link
- **THEN** the GUI reports the error, retains the draft for correction, and does not mark the replacement active or change the application's shader objects

### Requirement: Locate the draws of a selected program

The workspace SHALL offer a Locate action for an eligible selected program. A capable session SHALL offer a temporary pulse alternating the program's normal view with a solid highlight, optionally using a verified draw framebuffer scope, and show pending, active, restored, or failure state. The active interval SHALL be three seconds beginning with the first confirmed highlighted draw. Older agents supporting only the continuous solid pulse SHALL retain that Locate behavior with an explanation. Shaders SHALL remain readable but non-editable and Apply, Revert, and repeat Locate SHALL be disabled while a pulse is pending or active. At expiry the prior diagnostic view SHALL resume; the GUI SHALL NOT describe a program highlight as an isolated mesh or draw call.

#### Scenario: Visibly locate a program
- **WHEN** the user explicitly clicks Locate on a compatible program drawing into the visible scene
- **THEN** the device feed shows the highlight during the interval and the prior view again afterward, at which point shader editing is re-enabled

#### Scenario: No matching draw arrives
- **WHEN** the target stops drawing or cannot build a highlight
- **THEN** the GUI exits pending state with a reason after a bounded wait and does not report a successful pulse

### Requirement: Display the live device screen and program inputs

The Image panel SHALL embed the selected session's device display from bundled scrcpy and label it as live, distinct from replay. The stream SHALL use the validated session serial without requiring a separate scrcpy installation or window. Decode SHALL be asynchronous and bounded, SHALL NOT build an unbounded queue or save each update as an artifact, and SHALL indicate an unavailable or stale feed. The live display SHALL omit replay image controls and save buttons; explicit screenshot evidence SHALL remain available through the existing diagnostics workflow. A separate Inputs area SHALL show selected-program sampled original sampler bindings and automatically request bounded thumbnails for supported visible bindings. It SHALL indicate that bindings are sampled on a matching draw, not necessarily the draw in the displayed stream, and distinguish unavailable metadata or image readback from an empty binding list.

#### Scenario: Follow the live scene
- **WHEN** the game image changes while Live Inspection is open
- **THEN** the embedded video updates independently of program selection without generating a trace, invoking replay, or launching a separate mirror window

#### Scenario: Inspect a sampled input
- **WHEN** the selected program uses a supported sampler on a matching draw and its Inputs row is visible
- **THEN** its name and the automatically loaded thumbnail remain visible without resample controls, and hovering shows binding metadata and readback state

#### Scenario: Input readback is not supported
- **WHEN** an input binding is known but its texture cannot be read back
- **THEN** the binding remains visible with its readback reason and the device feed continues

#### Scenario: Stream lost or unavailable
- **WHEN** the stream cannot start, stops delivering frames, or disconnects
- **THEN** the live panels indicate the condition and allow reconnect without falling back to replay or stopping the borrowed app

## ADDED Requirements

### Requirement: Attribute live programs by color in Events

Events SHALL offer an explicit Program ID mode on capable sessions, color a bounded batch of resolved drawing programs, and show a matching swatch beside each assigned row. Assignment SHALL remain stable while sorting or filtering. Clicking an eligible assigned row while the mode is on SHALL select it and briefly alternate its normal rendering with a solid highlight before resuming its palette color. Other assigned programs SHALL remain colored throughout. Unassigned and unresolved rows SHALL NOT imply an attribution.

Program ID SHALL require a verified, observed base-pass draw framebuffer in the current EGL context. It SHALL admit only programs observed drawing into that target and constrain both palette and row pulses to matching draws there. It SHALL NOT assume the default framebuffer is the base pass or silently color all passes if evidence is missing. Geometry state MAY help the user identify the target without claiming engine-pass semantics.

#### Scenario: Distinguish similarly placed programs
- **WHEN** two programs in the selected batch draw into the visible scene and the user clicks one colored row
- **THEN** only its matching draws pulse, and the original palette view and both row colors are unchanged after the pulse
