# android-gles-live-shader-diagnostics Specification

## Purpose
TBD - created by archiving change android-gles-live-shader-diagnostics. Update Purpose after archive.
## Requirements
### Requirement: Live program inventory
A live diagnostics session SHALL publish an inventory of the GL programs the application has bound through `glUseProgram` since the session started. Each entry SHALL carry a stable identity for the session, the EGL context it was bound on, the number of draw calls issued with it, the fragment shader's byte length and digest, and a bounded fragment source preview. The inventory SHALL be readable while the application is rendering and SHALL NOT require a trace to be recording.

#### Scenario: Inventory reflects the running scene
- **WHEN** the application has rendered several frames with a set of programs bound
- **THEN** the inventory lists those programs with their draw counts and source previews, ordered so the most used programs are visible first

#### Scenario: Bounded inventory size
- **WHEN** the application binds more distinct programs than the inventory's configured maximum
- **THEN** the inventory keeps a bounded number of entries and reports how many programs were seen in total, without growing the on-device status file without limit

#### Scenario: Source preview is unavailable
- **WHEN** a program's fragment source cannot be read from the driver
- **THEN** the entry is listed without a preview and with an explicit reason, and the session continues

### Requirement: Diagnostic view rules
A live diagnostics session SHALL accept a versioned rule set that assigns a built-in diagnostic view to selected programs. A rule SHALL select programs by a text match on the fragment source or by an explicit program identity, and SHALL name an available built-in view: solid, tint, UV, UV density, or program ID. The rule set SHALL be replaceable while the application is running, and an empty or disabled rule set SHALL restore every replaced program to its original shader.

#### Scenario: Apply a view to every program
- **WHEN** a rule set enables one view with a match that applies to every fragment shader
- **THEN** every program bound afterwards is drawn with that view and the status reports how many programs were replaced

#### Scenario: Apply a view to selected programs
- **WHEN** a rule set names one program identity, or a source text that only some fragment shaders contain
- **THEN** only the matching programs are replaced and every other program keeps its original shader

#### Scenario: Attribute selected programs by color
- **WHEN** the user selects individual full program identities with distinct `program_id` color slots
- **THEN** the agent colors only those selected programs and records the identity-to-color mapping with the screenshot; the composed screenshot is not an exact ID buffer

#### Scenario: Replace the rule set
- **WHEN** a new rule set is written while a previous one is active
- **THEN** programs that no longer match are restored to their original shader on their next bind, programs deleted by the application are not retained, and programs matching the new rules are rebuilt

#### Scenario: Clear the rule set
- **WHEN** the rule set is emptied or disabled
- **THEN** every replacement program is deleted, the original programs are bound again on their next use, and the status reports zero active replacements

#### Scenario: Unknown view or malformed rule
- **WHEN** a rule names a view that is not built in, or is missing required fields
- **THEN** the session rejects the rule set, keeps the previous one, and reports the reason without changing any program

#### Scenario: User-supplied shader source is not accepted
- **WHEN** a rule carries shader source text
- **THEN** the session rejects it and reports that this version supports built-in views only

### Requirement: Live projected triangle density

An agent with live triangle density SHALL sample assembled triangle positions from a bounded, supported direct draw of a selected program before rasterization. The host SHALL count each triangle with clipped projected area strictly between zero and one square pixel once per viewport tile with positive overlap. The result SHALL include a heatmap, tile counts, and the sample positions. Unsupported draws and conflicting state SHALL fail explicitly.

#### Scenario: Tiny triangle without pixel-center coverage
- **WHEN** a selected live draw contains a subpixel triangle that overlaps two tiles and covers no pixel center
- **THEN** the sample counts the triangle in both tiles and the application's original draw proceeds with its original program and bindings

### Requirement: Parallel-program replacement with uniform translation
For each program that matches an enabled rule, the session SHALL link the original vertex shader and a modified fragment shader into a replacement program with the original program's attribute locations. On the first bind after a rule change the session SHALL copy the original program's active uniform values and uniform block bindings into the replacement. It SHALL keep the original uniform values current and translate subsequent `glUniform*` writes by uniform name for the replacement. The session SHALL NOT recompile the application's shader objects or relink the original program.

#### Scenario: First bind of a matching program
- **WHEN** a program that matches an enabled rule is bound for the first time since the rule change
- **THEN** the replacement is compiled, linked, bound in place of the original, seeded with the original's uniform values and block bindings, and counted in the status

#### Scenario: Later uniform writes
- **WHEN** the application writes a uniform for the replaced program
- **THEN** the original receives the write, and the replacement receives it at the location for the same uniform name when that uniform exists

#### Scenario: Application program is never altered
- **WHEN** replacements have been built and then removed
- **THEN** the application's own shader objects and original programs are unchanged and continue to render as before the session

#### Scenario: Replacement build must not stall rendering
- **WHEN** a replacement cannot be started immediately because another thread holds the session's build lock
- **THEN** the original program is bound for that call and the replacement is built on a later bind, without blocking the application's render thread

#### Scenario: Application queries about the replaced program
- **WHEN** the application queries uniform locations, program status, or any property of the original program
- **THEN** the answer comes from the original program and is unchanged by the replacement

### Requirement: Fail-closed diagnostic compilation
If a replacement's shader fails to compile or link, the session SHALL keep the original program bound for that program, SHALL leave no GL error for the application, and SHALL record the program identity, the view, and the driver's message in the status. One failing program SHALL NOT stop other programs from being replaced.

#### Scenario: Shader the view cannot compile for
- **WHEN** a matching program's fragment shader has an output the view's code cannot be generated for
- **THEN** that program renders with its original shader, the status names it with the driver message, and other programs are still replaced

#### Scenario: No GL error leaks to the application
- **WHEN** a replacement build fails
- **THEN** the session drains the GL error it caused before returning to the application

### Requirement: Live replacement status
The session SHALL publish status that lets the host tell whether replacement is in effect. The status SHALL include the rule-set generation, the number of programs seen, binds through originals and replacements, replacement programs built and deleted, draw calls through replacements, uniform writes translated, seeded, dropped and unmapped, builds that failed, GL errors drained, the newest failure message, and the most used programs with whether each is replaced.

#### Scenario: Status while a view is active
- **WHEN** a view is active and the application is rendering
- **THEN** the status shows replacement binds and draws increasing and no failures

#### Scenario: Status after clearing
- **WHEN** the rule set has been cleared
- **THEN** the status shows zero active replacements, the number of replacement programs deleted, and later binds counted as original

#### Scenario: Counts that need draw interception are unavailable
- **WHEN** the session runs with a hook profile that does not intercept draw calls
- **THEN** the status reports per-program draw counts as unavailable rather than zero, and replacement itself still works

### Requirement: Screenshot results from a live session
The result of a live diagnostic view SHALL be a screenshot of the device taken by the host, with the view's rule set recorded alongside it. A screenshot SHALL be capturable while a view is active and after it is cleared. The session SHALL NOT present a screenshot as a replayed frame.

#### Scenario: Capture a view
- **WHEN** the host takes a screenshot while a view is active
- **THEN** the result records the image, the rule set that was in effect, and the status counters at that moment

#### Scenario: Capture the restored scene
- **WHEN** the rule set has been cleared and the host takes a screenshot
- **THEN** the result records the image with an empty rule set and the restored counters

#### Scenario: Device screen cannot be captured
- **WHEN** the device screenshot fails or returns an empty image
- **THEN** the command reports a failure for that screenshot, the session keeps running, and no image is published

### Requirement: Bounded device footprint
A live diagnostics session SHALL keep its on-device state inside the session's own job directory and SHALL bound it: the status file, the inventory, any dumped source previews, and the number of replacement programs are all limited. Ending the session SHALL remove all of it and SHALL restore every replaced program.

#### Scenario: Session end
- **WHEN** the session is stopped
- **THEN** every replacement program is deleted, the rule set and inventory files are removed with the job directory, and owned device state is restored as for a capture session

#### Scenario: Application exits with replacements active
- **WHEN** the application exits or is killed while replacements are active
- **THEN** the session reports that the application is no longer running and the host command fails with the existing `app_not_running` error, without leaving device state behind
