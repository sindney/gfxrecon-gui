## Why

Android OpenGL ES live inspection can already discover programs, inspect shaders and bindings, and apply diagnostic views from the CLI. The GUI should bring those actions together so users can identify what a program draws, see its inputs, and try a shader edit without juggling command output and device screenshots.

## What Changes

- Add an Android GLES Live Inspection workspace that can open a compatible running session, including one started by the CLI or test automation. Reuse the inspector's Events, Shaders, and Image layout where the controls fit; use live-specific models and controls where replay semantics do not apply.
- In Events, list all programs observed by the session's draw inventory, including older and evicted entries, with search, refresh and recent-draw filtering. Selection is by full live program identity, not by a recorded draw event.
- In Shaders, show the retained vertex and fragment GLSL. Support built-in diagnostics such as Solid and UV Checker and explicit custom edits to either stage. Show apply/revert state and compiler or compatibility errors without changing the application's original shaders.
- Add **Locate**: temporarily show a solid diagnostic on draws of the selected program for three seconds, then restore the previous view. Lock shader editing during the pulse and make restoration independent of the GUI staying connected.
- Default the Image panel to a bounded, refreshing device-screen feed clearly labeled as live, not replay. Show selected-program sampler bindings alongside it, with bounded thumbnails when readback is supported and a reason when it is not.
- Validate the finished GUI against the installed `com.tencent.mf.uam` with its default `-WithAutoTest -opengl` startup. Use `build/private-gles-acceptance/hand_live_launch.py` to enter Farmland, then open the resulting session in the GUI and exercise the workflow.

## Capabilities

### New Capabilities

- `gui-gles-live-inspection`: Open a live Android GLES session and browse its programs, inspect and edit shaders, locate rendered draws, and view the live device screen and sampled texture inputs.

### Modified Capabilities

- `android-gles-live-shader-diagnostics`: Add a session-owned, expiring solid highlight that leaves persistent shader rules and texture overrides intact, and support generation-checked rule edits so the GUI cannot overwrite a newer rule set.

## Impact

- GUI capture/session entry points, shared inspector chrome and image widgets, and live-specific program, shader, and binding models.
- Shared Android GLES host capture and inspection services, plus a capability-gated agent extension for temporary highlights. Existing CLI commands and offline Vulkan/GLES capture inspection keep their behavior.
- Host/controller tests, an Android GLES fixture, and installed-game GUI acceptance. No changes to the game, engine, or APK; no GUI texture replacement or triangle-density workflow in this change.
