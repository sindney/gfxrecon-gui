## 1. Protocol and rendering

- [x] 1.1 Expand the ordered rule and palette limits, add solid and tint color controls, and version the live wire protocol.
- [x] 1.2 Support explicit custom vertex and fragment overrides with compatible active interfaces, preserving the original on failure.

## 2. Host interface

- [x] 2.1 Validate and expose the options in the CLI, capability manifest and screenshot legend.
- [x] 2.2 Document examples, compatibility and the supported shader interface.

## 3. Verification

- [x] 3.1 Verify bounds, version mismatches and acknowledgement behavior in host tests.
- [x] 3.2 Rebuild the ARM64 agent and verify palette batches, numeric color and custom shader changes on a live device. Inspect the screenshot directly.
- [x] 3.3 Verify the live UV checkerboard on square and stretched UVs and provide screenshots of the built-in views.

## 4. Live program inspection

- [x] 4.1 Report the selected original program's interface and export full retained GLSL from the owning context.
- [x] 4.2 Expose the CLI action, compatibility check, artifact paths and workflow for wrapping the original stage.
- [x] 4.3 Verify reflected names and distinct sampler types on the Android fixture and test the source-export workflow.

## 5. Varying discovery and adaptive UV checks

- [x] 5.1 Report vertex outputs and fragment inputs with their declared types, sizes and locations.
- [x] 5.2 Support input inheritance and include source-detectable varying differences alongside the driver's custom link failure.
- [x] 5.3 Add adaptive UV scaling and a constant-UV indicator while preserving numeric scale control.
- [x] 5.4 Verify on a live Android fixture and package the updated CLI and agent.

## 6. Live texture inspection

- [x] 6.1 Report bound sampler textures and identify the active executable on a matching draw.
- [x] 6.2 Export a bounded PNG for a requested color texture subresource and document frame capture during a live edit.
- [x] 6.3 Verify ASTC and uncompressed previews, active shader state, and capture on the Android fixture and package the update.

## 7. Live texture replacement

- [x] 7.1 Add full-size PNG export and validated PNG and ASTC texture uploads.
- [x] 7.2 Apply and clear a scoped sampler binding while preserving the original texture and live shader rules.
- [x] 7.3 Verify PNG and ASTC replacement and restoration on the Android fixture, then package the tested agent.

## 8. Draw coverage inventory

- [x] 8.1 Retain draw identities and frame stamps across replacement-cache evictions and count additional GLES draw calls.
- [x] 8.2 Page a stable inventory snapshot and expose drawn, recent-frame and unlisted filters and coverage counters.
- [x] 8.3 Verify overflow, indirect draws, history and recovered identity selection on the Android fixture and package the update.

## 9. Draw-framebuffer shader scope

- [x] 9.1 Validate and expose the framebuffer selector in the CLI, rules, capability and screenshot metadata.
- [x] 9.2 Match ordered rules per draw, synchronize the scoped program and restore the application program after drawing.
- [x] 9.3 Verify a shared program across scene, offscreen post-processing and composite draws. Check unscoped behavior and package the tested agent.

## 10. Uniform array preservation

- [x] 10.1 Read each array element separately before writing a contiguous destination run.
- [x] 10.2 Reject all-zero transform feedback positions and make the scoped and density fixture paths depend on nonzero array elements.
- [x] 10.3 Reproduce the scoped no-op failure on the previous agent, verify the fixed fixture and density on Android, and package the tested agent.
