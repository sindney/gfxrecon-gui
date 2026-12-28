## Why

`live-density` samples one draw by program identity. Repeating it can miss meshes that share a program and combine unrelated frames, so it cannot reliably tell which draw caused a scene hotspot.

## What Changes

- Add an opt-in `live-scene-density` action that samples one complete presented Android GLES frame in an open live session with shader and texture overrides inactive. Preserve the existing `live-density` command for investigating a known draw.
- Measure original draws in explicitly selected scene passes. Exclude post-processing, HUD and auxiliary passes from the metric; report exclusions, unsupported draws, budget skips and coverage instead of treating missing work as zero density.
- Save the matching unmodified EGL surface image, a spatially aligned heatmap overlay, and machine-readable tile counts and draw attribution. Keep draws distinct even when they share a program. Rank by subpixel triangle count and show the fraction of positive-area projected triangles that were subpixel.
- Bound collection, readback, and output. Label the metric as pre-rasterization projected geometry; it does not measure fragment coverage, visible overdraw or GPU cost. Do not add an always-on overlay.

## Capabilities

### New Capabilities

None.

### Modified Capabilities

- `android-gles-capture-cli`: Discover and invoke the one-frame scene-density action, validate its scope, and publish frame-linked results or explicit errors.
- `android-gles-live-shader-diagnostics`: Sample original draws within one presentation interval, account for measurement coverage, and attribute hotspot tiles to the contributing draws.

## Impact

- Android GLES live agent draw and EGL swap hooks, temporary GL resources, and the live request protocol.
- Host CLI capability reporting, session artifact handling, triangle-density projection and aggregation, and CLI documentation.
- Host tests, Android GLES fixture, and a timed feasibility check on the project's sample game. No game or engine source changes, no offline replay requirement, and no changes to the existing single-draw protocol.
