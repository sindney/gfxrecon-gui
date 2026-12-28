## Why

The Farmland walkthrough exposed two practical limits in Live Inspection: the program list is hard to scan, and the screenshot-based feed can miss a short highlight. Make the normal inspection flow quieter and add an explicit color-ID workflow for finding which programs contribute to the image.

## What Changes

- Tighten the live Events layout: move detach to File, move session details and counts below the list, add sortable columns, and show a truthful per-program replacement marker. Keep full identities available for copy, search, and targeting without repeating the hash in the Shader toolbar.
- Keep ordinary row selection passive. Add an explicit Events **Program ID** mode: assign stable colors to a bounded batch of eligible programs, show matching swatches beside their rows, and briefly alternate a clicked program between its normal appearance and a solid highlight. Then resume the existing Program ID view. Explicit **Locate** remains available outside this mode.
- Put Apply and Revert together below the Shader selectors; present **Solid**, **Tint**, **UV**, **UV Checker**, and **Custom stage** as readable labels.
- Bundle a pinned scrcpy build and embed its serial-pinned decoded stream in the live Image and Locate previews. End users will not need a separate scrcpy installation. Remove replay-oriented image controls and the screenshot button from the live Image panel; keep explicit screenshot evidence available through the existing capture diagnostics and CLI.
- Automatically sample supported visible Inputs rows with bounded background work, while keeping clear unsupported, unbound, stale, and retry states.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `gui-gles-live-inspection`: Refines the workspace introduced by the active `add-android-gles-live-inspection-gui` change. Adds sortable replacement-aware Events, explicit Program ID discovery, a scrcpy-backed device display, and automatic thumbnail sampling.
- `android-gles-live-shader-diagnostics`: Adds temporary palette and flashing selection overlays without changing persistent rules or texture overrides.

## Impact

Changes the live workspace, host streaming/tool configuration, and shared GLES diagnostics host/agent. Adds pinned scrcpy and its required build/runtime dependencies to our distribution; source can be linked as a Git submodule if needed to expose decoded frames. Interactive Program ID and flashing require an updated GLES agent. Existing offline inspection, conditional shader edits, CLI `program_id`, screenshot receipts, and Capture/End Session behavior remain supported. Depends on `add-android-gles-live-inspection-gui`; apply and archive the base change before archiving this one. No game, engine, APK or startup-flag changes.
