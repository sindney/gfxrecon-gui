## Context

Live diagnostics uses ordered rules to select session-local program identities, builds parallel GL programs, and saves screenshots with rule metadata.

## Decisions

- Use 32 fixed slots and 32 rules per generation. Keep the original three colors. Vary hue, saturation and luminance to preserve separation under color grading.
- Accept `#RRGGBB` for solid and tint and a tint strength from zero through one. Default to magenta and 0.6. Generate GLSL literals from parsed numbers. Report resolved colors at shader output, where the mapping is defined.
- Keep the live `uv_density` rule name and render gray checker cells using the interpolated UV input. Interpret `scale` as cells per UV unit and prefer a declared UV0 or TEXCOORD0 input. An explicit `varying` selects other inputs.
- Accept one stage per `custom` rule, selected using a full program identity. Link the submitted stage with the application's other attached stage. Check active vertex inputs, fragment outputs, and uniform and buffer interfaces against the original. Allow unused inputs and uniforms to drop out. Keep fragment output bindings and retained resource layouts compatible.
- Reject unsupported interfaces, link failures and interface changes while preserving the original executable. The custom path requires GLES 3.1 reflection. Screenshot records contain a source digest for a custom stage.
- Run read-only program inspection on the owning context. Report driver-reflected attributes, fragment outputs and resources. Label fragment inputs parsed from the retained GLSL as declarations. Transfer the full sources to a local session artifact with a bounded JSON receipt.
- Read vertex output and fragment input declarations with the same GLSL parser used for custom link diagnostics. Report implicit locations as null. Retain the driver's link log alongside the source comparison.
- With `inherit_inputs`, insert the retained fragment input declarations and precision statements after the replacement preamble. Conditional interfaces can be supplied explicitly.
- Request automatic UV scaling explicitly on the wire when no scale is provided. The shader estimates a common scale from local UV gradients, marks effectively constant UVs and uses a fixed scale on GLSL ES 1.00.
- Query texture units and object bindings on a requested draw. Keep the original program's material inventory and record the active replacement separately.
- Sample one requested color subresource into a bounded RGBA8 preview on the owning context. Use a temporary sampler, compute program and unused SSBO binding with state restoration. Transfer preview pixels to the host for PNG encoding.
- Accept validated PNG or LDR ASTC for one scalar `sampler2D` bound to an existing RGBA8, sRGB RGBA8, or ASTC texture. Retain the base level and color space in a separate single-level texture. Apply the binding only around a matching draw and retire the owned texture on its EGL context.
- Transfer pixel payloads through the verified app-private ADB upload, independently of the control JSON. Keep a previous working override until a matching draw accepts the new upload. Keep live shader rules independent.
- Track compact draw records by EGL context and observed program lifetime. Reconnect a live entry to its history after eviction. Capture successful EGL presentations and additional draw variants. Bound source discovery per time interval and keep only source digests and a short preview.
- Snapshot the coverage rows for paging on the control thread. Report the complement of the ordinary first page from the same sample, including historical and recently omitted rows. A new inventory snapshot invalidates earlier cursors.
- Evaluate ordered rules at the draw when any enabled rule specifies a draw framebuffer. Cache replacement decisions for each selected program and requested framebuffer, including the unscoped fallback. Synchronize uniform values and restore the original program before returning from the draw.
- Read each active uniform array element by its location and pack it for the replacement setter. Share the copier across shader seeding, draw-scoped synchronization and the triangle density probe. Reject all-zero clip streams from transform feedback.
- Bump the live diagnostics wire protocol to version 2. Keep the rule-file format readable with updated tools. Use the existing ADB file transfer for requests that exceed a short shell command.

## Verification

Exercise a complete palette batch, tint, custom replacement and refusal cases on the public Android fixture. Inspect the resulting device screenshot directly. Application grading can alter displayed palette separation.
