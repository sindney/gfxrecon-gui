## Context

The Android GLES agent is loaded through JDWP into a debuggable application. A finite CLI action sends a request to the agent through the session's app-private job directory. Rendering and draw selection stay in the application process, and artifacts are written under the host session directory.

## Goals

- Discover recently active programs and select them by session-local identity or fragment source text.
- Apply built-in diagnostic shader rules, clear them, and save device screenshots with the rule and color legend.
- Sample projected triangle density before rasterization for a bounded, supported direct draw.
- Keep original application shaders and program contents intact and restore the current application state before forwarding calls.

## Decisions

### Hook profiles and requests

Live sessions use full hook coverage by default. Draw interception provides per-program draw counts and the callback for triangle density. The narrow profile observes binds and uniforms and can add draw hooks explicitly. The agent reports its profile and protocol versions.

Diagnostics use atomic `diag-control.json` and `diag-status.json` files. Each response identifies its request and active rule generation. Hosts hold the device lock across each finite action. Capture control uses separate files.

### Program identity and inventory

Use the EGL context, linked program name, and fragment source digest. The identity is scoped to the current session. A list request samples recent draws, or binds when draw hooks are unavailable, and reads source only within the sample budget. Its compact receipt points to the bounded inventory artifact.

### Parallel shader programs

The agent links the application's vertex shader and a generated fragment shader into a separate program. It binds the original attribute locations and seeds uniforms and uniform-block bindings from the original. Later `glUniform*` writes keep the original current and translate locations for the diagnostic program. A renderer encountering a busy build lock uses its original program for that call. Failed or unsupported views preserve the original program and report their reason. Clearing a rule set restores originals and withdraws diagnostic programs.

The available views are solid, tint, UV, UV density and program ID. Rules are evaluated in order. `program_id` maps up to three explicitly selected programs to distinct fixed colors. A screenshot records the rules, color legend and counters in a sibling JSON file. The displayed colors include any blending, tonemapping and compositor conversion. Selection operates on programs and can affect multiple draws that share a program.

### Live projected triangle density

`live-density` selects the next supported direct `GL_TRIANGLES` draw by full program identity. With draw interception enabled, the agent clones the attached vertex and fragment stages, preserves vertex inputs and uniform bindings, and collects `gl_Position` in a private transform-feedback object with rasterizer discard. It verifies the written primitive count and restores original program and buffer bindings before forwarding the application's draw. GPU fence waits and vertex counts are bounded.

The host clips the assembled triangles against the canonical GLES volume. The viewport defines their projected area. For each triangle with area strictly between zero and one square pixel, the host increments every 2D tile it overlaps by positive area. It writes a PNG heatmap, JSON counts, and binary32 clip positions. The exact saved-draw reference checks the same positions and threshold on the public fixture.

The sample requires GLES 3.1, or GLES 3.2 for indexed draws. Geometry, tessellation, instanced draws, primitive restart, separable programs, writable shader resources, conflicting queries and active transform feedback are outside the supported path. The active app remains running and the density result is a standalone heatmap.

## Compatibility

Depending on the app's program cache, source retention can increase launch time. An agent without live diagnostics can still be used for ordinary capture. The live density capability is checked independently of the shader rule protocol. The packaged runtime computes and writes the heatmap without Python.
