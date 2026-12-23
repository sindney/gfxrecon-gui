## Why

Three program colors require many screenshots to identify materials in a busy scene. Numeric color and blend controls make individual shader probes easier to read.

## What Changes

- Expand live program attribution to 32 fixed colors and 32 ordered rules per generation. Preserve the original three slot assignments.
- Add a numeric RGB color for solid and tint, plus a tint strength. Record the resolved colors and strengths beside the screenshot.
- Use the live UV density view to show a checkerboard sampled from the program's UV coordinates.
- Accept an explicit GLSL vertex or fragment stage override for a selected live program. Link and validate a separate program before binding it.
- Inspect a selected live program's interface and export full retained vertex and fragment GLSL so overrides can use the actual names and bindings.
- Report vertex output declarations, inherit fragment inputs on request, and collect source-detectable varying differences when linking fails.
- Adapt the default checker scale to local UV gradients so low-range mappings show a useful pattern.
- Inspect actual texture bindings on a matching live draw and export one selected texture subresource while a shader edit stays active.
- Upload a PNG or ASTC base image as a reversible texture override for a selected live sampler and texture object.
- Retain session draw coverage independently of replacement-cache evictions and expose paged recent and historical inventories.
- Scope a live shader rule to a draw framebuffer so scene diagnostics can preserve downstream passes and UI.
- **BREAKING** Bump the live diagnostics wire protocol so a host and agent must agree on the color rules. Existing rule files remain valid with matching updated binaries.

## Capabilities

### Modified Capabilities

- `android-gles-live-shader-diagnostics` expands program attribution and adds validated color and tint controls.
- `android-gles-capture-cli` exposes the new options, capability metadata and screenshot legend.

## Impact

Updates the Android agent, host validation, CLI help, capability manifest and device acceptance. Built-in rules accept numeric parameters. Custom stage overrides use a separate explicit rule type.
