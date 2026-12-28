## ADDED Requirements

### Requirement: Open a live Android GLES session

The inspector SHALL provide a Live Inspection entry point for a running Android GLES diagnostics session. It SHALL accept an existing session job directory or recovery journal, including sessions started outside the GUI, and validate the journal, device serial, app PID, and supported capabilities before making live requests. Opening or closing a borrowed session in the GUI SHALL NOT launch, stop, or reconfigure its application. Live Inspection SHALL be distinct from opening or replaying a capture file.

#### Scenario: Open an externally launched session
- **WHEN** the user opens the journal of a compatible diagnostics session on the correct device
- **THEN** the live workspace shows the session's device, application, and connection state without relaunching the application

#### Scenario: Session is no longer usable
- **WHEN** the device disconnects, the application exits or restarts, or the session journal is closed
- **THEN** the workspace reports the failure, marks retained data stale, and disables live mutation until a valid session is confirmed

### Requirement: Browse observed live programs

Events in Live Inspection SHALL show programs observed by the session's draw inventory, including historical and cache-evicted entries, across all pages of the inventory snapshot. It SHALL identify programs by full session-local identity when resolved and show draw counts, last observed frame, and unresolved or retired state. Searching and recent-draw filtering SHALL NOT present a partial result as the full inventory. Selecting a row SHALL drive the Shaders and Inputs panels; late replies for a different session, selection, or superseded request SHALL NOT update them.

#### Scenario: Inventory is larger than the first page
- **WHEN** the observed program inventory spans multiple pages
- **THEN** Events makes those pages available and indicates incomplete coverage while they are loading or if a cursor expires

#### Scenario: A program cannot be inspected
- **WHEN** the selected program is retired, its identity is unresolved, or its retained source is missing
- **THEN** the row remains visible with the reason and source-dependent actions are disabled instead of fabricating source or reusing another program's data

### Requirement: Inspect and edit live shader stages

Shaders SHALL show retained original vertex and fragment GLSL when available. It SHALL allow a supported built-in view or an explicit edit to one stage at a time for the selected full live program identity. Editing a draft SHALL NOT change rendering until Apply is requested. The panel SHALL distinguish a submitted edit from an edit that is actually drawing, show driver or compatibility failures, and provide a way to revert the GUI-owned edit without clearing unrelated rules or texture overrides. The GUI SHALL NOT silently overwrite rules changed by another client.

#### Scenario: Apply and revert a custom stage
- **WHEN** a compatible custom shader stage is applied to a program that draws
- **THEN** the GUI reports the edit as active after it observes replacement draws, and Revert restores the previous view for that program

#### Scenario: Custom GLSL fails
- **WHEN** the replacement is rejected or fails to compile or link
- **THEN** the GUI reports the error, retains the draft for correction, and does not mark the replacement active or change the application's shader objects

### Requirement: Locate the draws of a selected program

The workspace SHALL offer a Locate action for an eligible selected program. It SHALL request a temporary solid highlight limited to that program, optionally using a verified draw framebuffer scope, and show pending, active, restored, or failure state. The active interval SHALL be three seconds beginning with the first confirmed highlighted draw. Shaders SHALL remain readable but non-editable and Apply, Revert, and repeat Locate SHALL be disabled while a pulse is pending or active. At expiry the prior diagnostic view SHALL resume; the GUI SHALL NOT describe a program highlight as an isolated mesh or draw call.

#### Scenario: Visibly locate a program
- **WHEN** the user clicks Locate on a compatible program drawing into the visible scene
- **THEN** the device feed shows the affected draw region in solid color during the interval and shows the prior view again afterward, at which point shader editing is re-enabled

#### Scenario: No matching draw arrives
- **WHEN** the target stops drawing or cannot build a highlight
- **THEN** the GUI exits pending state with a reason after a bounded wait and does not report a successful pulse

### Requirement: Display the live device screen and program inputs

The Image panel SHALL default to refreshing samples of the selected session's device screen, labeled as live and distinct from any replay result. Refreshing SHALL be asynchronous and bounded, SHALL NOT build an unbounded queue or save each update as an artifact, and SHALL indicate an unavailable or stale feed. A separate Inputs area SHALL show the selected program's sampled original sampler bindings, with bounded thumbnails when the session can read them back. It SHALL indicate that bindings are sampled on a matching draw, not necessarily the draw in the displayed screen image, and distinguish unavailable metadata or image readback from an empty binding list.

#### Scenario: Follow the live scene
- **WHEN** the game image changes while Live Inspection is open
- **THEN** the Image panel updates independently of program selection without generating a trace or invoking replay

#### Scenario: Inspect a sampled input
- **WHEN** the selected program uses a supported sampler on a matching draw
- **THEN** its binding appears with identifying metadata and the GUI can display a bounded thumbnail for that binding

#### Scenario: Input readback is not supported
- **WHEN** an input binding is known but its texture cannot be read back
- **THEN** the binding remains visible with its readback reason and the device feed continues
