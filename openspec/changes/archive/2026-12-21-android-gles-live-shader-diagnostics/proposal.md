## Why

Android OpenGL ES inspection currently works on frozen captures. A trace is recorded, pulled, and replayed offline. Live shader diagnostics lets users attribute a rendered region to a program and inspect UVs while the application runs.

## What Changes

- Add a live shader diagnostics mode to the existing Android GLES session agent with built-in views for solid, tint, UV, UV density and program ID. Rules select programs while the game runs.
- Measure projected small-triangle density on saved draws and on supported live draws sampled before rasterization.
- Add a program inventory to the agent: the programs bound in recent frames, with per-program draw counts, a fragment source preview, and a stable identity for the session, so a shader can be picked from a list as well as by text match rules.
- Add host commands on top of the existing `capture android-gles start` session: list programs, apply or clear a diagnostic rule set, read replacement status, capture a device screenshot, and write a triangle-density heatmap.
- Provide a narrow hook profile as an option for live sessions with limited interception requirements.
- Keep source retention enabled by default and document the associated launch cost.
- Fail closed for shaders the injected diagnostic cannot compile: the original program keeps rendering and the status names the program and the driver message.
- Extend `doctor gles` and the capability manifest with the live diagnostics protocol version so a host never drives an agent that does not support it.
- **BREAKING**: none. Capture, trigger, stop and recovery keep their current behaviour.

## Capabilities

### New Capabilities
- `android-gles-live-shader-diagnostics`: live program inventory, diagnostic view rules, parallel-program replacement with uniform translation, replacement status, fail-closed compilation, and screenshot results from a running session.

### Modified Capabilities
- `android-gles-agent-injection`: the agent gains a selectable hook profile and a live diagnostics control channel; injection and cleanup behaviour are unchanged.
- `android-gles-capture-cli`: `capture android-gles` gains live diagnostics actions and `doctor gles` reports the live diagnostics capability; capture bounds, preflight and recovery are unchanged.
- `gui-gles-capture`: the OpenGL ES session gains a live diagnostics panel for listing programs, choosing a view, applying rules and saving screenshots; launch, trigger and end-session behaviour are unchanged.

## Impact

- Agent: `thirdparty/apitrace-android/tools/gles_agent.{hpp,cpp}` gains the diagnostics module; `scripts/build_gles_agent.py` emits a new protocol version in the capability manifest.
- Host: `src/capture/gles_capture.{h,cpp}` gains live diagnostics requests over the existing control and status files; `src/cli/commands_gles.cpp` gains the actions and capability reporting.
- GUI: `src/gui/capture_dialog.cpp`, `src/gui/capture_window.cpp` and `src/gui/workspace.{h,cpp}` gain the panel and its persisted settings.
- No new runtime dependency: screenshots use the existing ADB path, and the diagnostics run in the already injected agent.
