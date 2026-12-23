# android-gles-live-shader-diagnostics Specification

## Purpose
TBD - created by archiving change android-gles-live-shader-diagnostics. Update Purpose after archive.
## Requirements
### Requirement: Live program inventory
A session with draw interception SHALL record observed draws by program identity, track draw counts and last observed frames, and retain coverage across eviction from the replacement cache. A bind-only profile SHALL report recent binds. Both profiles SHALL report source digests and bounded previews when available.

#### Scenario: Inventory reflects the running scene
- **WHEN** an application draws with several programs during an inventory sample
- **THEN** the session lists the newly observed work with draw counts and reports the cursor if more rows are available

#### Scenario: Inventory history survives eviction
- **WHEN** a drawn program's replacement-cache entry is evicted
- **THEN** the history retains its draw count, last draw frame and any resolved digest

#### Scenario: Source preview is unavailable
- **WHEN** a program's fragment source cannot be read from the driver
- **THEN** the session reports the reason and retains any observed coverage

### Requirement: Diagnostic view rules
A live diagnostics session SHALL accept a versioned ordered rule set that assigns a built-in diagnostic view or an explicit custom stage override to selected programs. Built-in views SHALL support selection by text or identity where applicable. Changing rules SHALL keep the original application shader objects intact. An empty or disabled rule set SHALL restore replaced programs.

#### Scenario: Apply a view to every program
- **WHEN** an enabled built-in rule selects every program
- **THEN** matching programs use the view and the status reports replacement coverage

#### Scenario: Apply a view to selected programs
- **WHEN** a rule selects programs by identity or source match
- **THEN** only matching programs use the view

#### Scenario: Attribute selected programs by color
- **WHEN** a rule set selects up to 32 full program identities with distinct `program_id` slots
- **THEN** the agent preserves the first three slot colors and records each slot and its shader-output color beside the screenshot

#### Scenario: Choose solid and tint colors
- **WHEN** a solid or tint rule supplies a validated RGB value and a tint rule optionally supplies a strength from zero through one
- **THEN** the agent generates numeric shader literals and reports the effective color and tint strength

#### Scenario: Inspect UV layout in a live program
- **WHEN** a selected live program has a recognized UV input or the rule names its UV input explicitly
- **THEN** `uv_density` repeats a grayscale checkerboard in that UV space at the requested cell scale so changes in mapping remain visible

#### Scenario: Adapt the UV checker to low-range mappings
- **WHEN** a live UV checker rule selects a GLSL ES 3.x fragment stage and the host omits a fixed scale
- **THEN** the agent adjusts the cells using the local UV gradient and distinctly marks effectively constant UVs

#### Scenario: Replace the rule set
- **WHEN** a new rule set is applied to a running session
- **THEN** unmatched programs return to the original program on their next bind and matched programs use the new rules

#### Scenario: Clear the rule set
- **WHEN** the rules are empty or disabled
- **THEN** the agent removes the replacements and restores original programs

#### Scenario: Unknown view or malformed rule
- **WHEN** a rule names an unknown view or contains invalid values
- **THEN** the agent rejects the rule set and retains the previous one

#### Scenario: Built-in rules reject shader source
- **WHEN** a built-in rule carries shader source text
- **THEN** the session rejects it

#### Scenario: Apply an explicit custom stage
- **WHEN** a custom rule selects a full program identity and supplies a single vertex or fragment stage that links with a compatible active interface
- **THEN** the agent binds a separate program and records the stage digest, preserving the original program and matching application bindings

#### Scenario: Refuse an incompatible custom interface
- **WHEN** a custom stage introduces an active resource, changes a retained resource's layout or changes a render output binding
- **THEN** the original program continues drawing and the status records the refusal

#### Scenario: Inherit the original fragment inputs
- **WHEN** a custom fragment rule requests inheritance for a directly declared input interface
- **THEN** the agent supplies the original fragment input declarations so the replacement can use those inputs

#### Scenario: Report custom varying differences after a link failure
- **WHEN** linking a custom stage fails and the GLSL declarations reveal varying differences
- **THEN** the status includes the driver's log and a list of detected differences with expected types and locations

### Requirement: Live projected triangle density

An agent with live triangle density SHALL sample assembled triangle positions from a bounded, supported direct draw of a selected program before rasterization. The host SHALL count each triangle with clipped projected area strictly between zero and one square pixel once per viewport tile with positive overlap. The result SHALL include a heatmap, tile counts, and the sample positions. Unsupported draws and conflicting state SHALL fail explicitly.

#### Scenario: Tiny triangle without pixel-center coverage
- **WHEN** a selected live draw contains a subpixel triangle that overlaps two tiles and covers no pixel center
- **THEN** the sample counts the triangle in both tiles and the application's original draw proceeds with its original program and bindings

### Requirement: Parallel-program replacement with uniform translation
For each matching program the session SHALL build a separate program with the original program's attribute locations. Built-in views use the original vertex shader and a generated fragment shader. A custom rule replaces its selected stage and reuses the original companion stage. The session SHALL seed compatible uniforms and blocks and translate subsequent `glUniform*` writes by name. It SHALL keep original uniform values current. It SHALL NOT recompile the application's shaders or relink the original program.

#### Scenario: First bind of a matching program
- **WHEN** a program first matches an enabled rule in a generation
- **THEN** the replacement is linked, seeded and bound only after a successful build and interface checks where applicable

#### Scenario: Later uniform writes
- **WHEN** the application writes a uniform to a replaced program
- **THEN** the original receives the write and the replacement receives it only if it has a matching uniform

#### Scenario: Application program is never altered
- **WHEN** replacements are built and removed
- **THEN** the original application programs continue rendering with their own objects and values

#### Scenario: Replacement build must not stall rendering
- **WHEN** the build lock is held by another render thread
- **THEN** the current thread uses the original and can retry on a later bind

#### Scenario: Application queries about the replaced program
- **WHEN** the application queries program properties or uniform locations on its original handle
- **THEN** the queries reflect the original program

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
A live diagnostics session SHALL keep its files in its job directory. It SHALL bound each published page, retained source preview, readback artifact and the number of active replacement programs. The coverage history SHALL retain compact metadata for observed program lifetimes. Ending the session SHALL remove its owned files and restore device state.

#### Scenario: Session end
- **WHEN** the session is stopped
- **THEN** the agent's replacements and owned files are released and device settings are restored

#### Scenario: Application exits with replacements active
- **WHEN** the application exits or is killed while replacements are active
- **THEN** the host reports `app_not_running` and retains the session journal for recovery

### Requirement: Reversible live texture replacement
The live agent SHALL accept PNG or ASTC base images for explicit program identities, samplers and expected original texture objects. It SHALL validate dimensions and formats against the original bound image and limit the active set to eight overrides and 128 MiB of upload payloads. It SHALL use separate replacement textures, apply uploads atomically, and restore application bindings after matching draws. The host SHALL be able to list overrides and clear one or the entire set independently of shader rules.

#### Scenario: Replace multiple material textures
- **WHEN** a valid batch selects textures used by separate draws
- **THEN** both replacements become active and clearing one preserves the other

#### Scenario: Reject an incompatible batch
- **WHEN** an upload is invalid or two entries request different replacements for the same unit on an observed draw
- **THEN** the agent rejects the batch and preserves the previous set

#### Scenario: A later draw introduces a sampler alias
- **WHEN** two active overrides later resolve to the same unit on one draw
- **THEN** the agent preserves the original binding on that unit for the affected draw and reports the conflict

#### Scenario: Clear the texture overrides
- **WHEN** the host clears the whole set
- **THEN** later draws use their original texture bindings with the current shader rules

### Requirement: Scope live shader diagnostics by draw framebuffer
An enabled live shader rule MAY specify a session-local `draw_fbo` framebuffer name, including zero for the default framebuffer. On intercepted draws the agent SHALL apply the first matching rule for the program and current draw framebuffer and restore the application program afterward. A batch of unscoped rules SHALL retain the existing behavior.

#### Scenario: One program draws to the scene and a separate post-process framebuffer
- **WHEN** a checkerboard rule scopes the shared program to the scene framebuffer
- **THEN** only the scene draw uses the checkerboard, and the offscreen post-process and final composite draws use their original shader

#### Scenario: A scoped no-op uses uniform arrays
- **WHEN** the original draw depends on values in later elements of active uniform arrays and a zero-strength tint applies
- **THEN** the scoped draw preserves those values and displays the original shading
