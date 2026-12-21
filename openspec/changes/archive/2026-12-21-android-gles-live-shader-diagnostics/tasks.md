## 2. Agent: configuration, hook profile, protocol

- [x] 2.1 Add a hook profile to `gles-agent-config/1` (keep the schema number only if old hosts still parse it; otherwise introduce a new schema) and thread it through `Config`, `ValidConfig` and `InstallHooks` in `thirdparty/apitrace-android/tools/gles_agent.{hpp,cpp}`.
- [x] 2.2 Make `InstallHooks` register only the selected entry points while always intercepting `dlsym`, `dlopen` and `android_dlopen_ext`; report the profile and the registered count in the agent log and status.
- [x] 2.3 Refuse to start a session mode whose required entry points the profile omits, naming the missing entry point.
- [x] 2.4 Add the live diagnostics module (`gles_live_diagnostics.{hpp,cpp}`) to the agent sources and to `scripts/build_gles_agent.py`; bump the agent capability manifest with a `live_shader_diagnostics_protocol` version.
- [x] 2.5 Implement the diagnostics control channel: poll `diag-control.json` at a bounded interval, apply requests, answer with `diag-status.json` that names the request and the rule generation; reject an unknown schema or protocol version with an explicit error record.
- [x] 2.6 Add host-side tests for the config parsing, profile selection and request validation that run without a device.

## 3. Agent: program inventory

- [x] 3.1 Track every program bound through `glUseProgram` per EGL context: identity (context, name, fragment source digest), bind count, and, when draw interception is on, draw count.
- [x] 3.2 Read the fragment source through the real driver only for programs the inventory needs (bounded per poll and per session); store byte length, digest and a bounded preview.
- [x] 3.3 Publish the inventory in the diagnostics status with a bounded number of entries, most used first, and the total number of programs seen; report draw counts as unavailable when draw interception is off.
- [x] 3.4 Drop entries whose program is no longer valid; keep the inventory size bounded.

## 4. Agent: replacement

- [x] 4.1 Implement the rule set: view name, match text or explicit identity, enable flag; reject unknown views, missing fields and any shader source text.
- [x] 4.2 On first bind of a matching program in a rule generation, build the replacement from the application's shader objects (original vertex and modified fragment), link with the original's attribute locations, and delete the previous replacement for that program.
- [x] 4.3 Build the original-location to replacement-location table by uniform name from both programs' active uniforms; copy active uniform values and uniform block bindings into the replacement on first bind.
- [x] 4.4 Intercept `glUniform*` (scalar, vector and matrix forms) and remap locations for the current thread's replaced program; drop writes to uniforms the replacement lacks; pass negative locations through.
- [x] 4.5 Use a try-lock for builds and pass through to the original program when the lock is held; never block a render thread on another thread's build.
- [x] 4.6 On compile or link failure, keep the original program, drain the GL error, and record program identity, view and driver message; do not stop other programs from being replaced.
- [x] 4.7 Generate fragment-stage views for `float`, `vec2`, `vec3` and `vec4` colour outputs, or refuse cleanly for a shape the view cannot support.
- [x] 4.8 Verify solid, tint, UV, UV density and program ID on the device before listing them as available.
- [x] 4.9 Clear a rule set: delete every replacement program, bind originals again, and report zero active replacements and the number deleted.
- [x] 4.10 Bound the number of live replacement programs and the number built per generation; report when a bound is hit.
- [x] 4.11 Publish the status counters required by the specs, including unavailable draw counts.
- [x] 4.12 Remove every replacement and all diagnostics files when the session ends or the application exits.

## 5. Host: session plumbing and CLI

- [x] 5.1 Add `GlesLiveDiagnosticsOptions` and result types to `src/capture/gles_capture.h`, and implement list, apply, clear, status and screenshot in `src/capture/gles_capture.cpp` over the diagnostics control files, reusing session validation, device locking and the existing error codes.
- [x] 5.2 Make `StartAndroidGles` write the hook profile for a live session and record it in the journal; keep capture sessions on full coverage.
- [x] 5.3 Validate rule-set files on the host: readable, within a size bound, known views, no shader source; reject with usage error code 2 before contacting the device.
- [x] 5.4 Write each screenshot and a JSON record (rule set, counters, time) under the session directory; report a failed screenshot without ending the session.
- [x] 5.5 Add the live diagnostics actions to `capture android-gles` in `src/cli/commands_gles.cpp` and to `describe`; map failures to the existing exit codes.
- [x] 5.6 Extend `doctor gles` with the live diagnostics protocol version, hook profile, available views and draw-count availability; report `missing_capability` for an agent without the protocol.
- [x] 5.7 Add CLI tests with a fake device for: list, apply, clear, screenshot, invalid rule file, closed session, wrong device, restarted application, unsupported agent, cancellation.

## 6. GUI panel

- [x] 6.1 Add the live diagnostics panel to the OpenGL ES session in `src/gui/capture_window.cpp` and `src/gui/capture_dialog.cpp`: program list with source preview, view selection, selection from the list or by text match, apply and clear.
- [x] 6.2 Show replacement status and compile failures with the program identity; show draw counts as unavailable when they are.
- [x] 6.3 Save screenshots with the rule-set record and show where they were written; state that the image is a device screenshot, not a replayed frame.
- [x] 6.4 Hide the panel for an agent without live diagnostics; keep launch, capture and end-session behaviour unchanged.
- [x] 6.5 Persist the panel's last view and match text in `src/gui/workspace.{h,cpp}`.

## 7. Device acceptance

- [x] 7.1 Run all five live views on the repository's GLES fixture and record inventory, counters, screenshots, clear and stop.
- [x] 7.2 Check that the frame after clearing matches a baseline taken before applying, within the scene's own frame-to-frame change.
- [x] 7.3 Check that shader replacement leaves no GL errors in the fixture workflow.
- [x] 7.5 Document how to reproduce the public fixture acceptance and record the verified results.

## 8. Documentation

- [x] 8.1 Document the live diagnostics actions, the rule-set file format, the views, the hook profile and the launch cost in `docs/CLI.md`.
- [x] 8.2 Document the GUI panel and the screenshot result in `docs/GUI.md`.
- [x] 8.3 Add the agent protocol version and the hook profile to `docs/BUILD.md`.

## 9. Agent-oriented shader attribution

- [x] 9.1 Parse complete ordered rule arrays, and reject an acknowledgement that silently drops rules; exercise single, empty, multi-rule and bounded requests in host tests.
- [x] 9.2 Verify on a live scene that read-only `live-list` finds recently drawn programs and selectable identities, and that `--inventory-file` keeps the full inventory off stdout.
- [x] 9.3 Verify the selected-program `program_id` view on the device with distinct color slots and a screenshot legend; leave unselected UI and postprocessing unchanged.
- [x] 9.4 Build a projected triangle-density reference from a saved post-VS draw and verify a triangle that overlaps tiles but produces no fragments.
- [x] 9.5 Sample live triangle density from supported direct draws before rasterization. Compare array and indexed fixture results with the exact saved-draw reference.
