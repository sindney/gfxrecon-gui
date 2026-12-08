## Why

Android GLES RenderDoc captures already contain the resources and state needed to replay a frame, but Inspector accepts apitrace files for GLES workflows. A one-shot offline conversion lets users analyze those frames with our CLI and GUI without reconstructing game startup history or maintaining a RenderDoc connection.

## What Changes

- Add a bounded CLI conversion from one supported Android OpenGLES `.rdc` to an ordinary, independently replayable EGL/GLES apitrace v6 `.trace`.
- Preserve the captured frame’s ordered GPU work, retained GLSL, and necessary resource state. Identify synthesized setup separately from frame calls and provide a source-to-output draw map.
- Start with the Android GLES frame schema `0x23` decoded by a pinned RenderDoc 1.43 worker. Leave unsupported schemas, state, and calls explicit rather than silently producing partial frames.
- Validate the full-frame conversion on the Android fixture and real game-map capture in existing CLI and GUI workflows. The prototype executes all 17 and 172 draws respectively on Android. The clean game-map replay has no observed GL warnings, but localized differences against the desktop reference need same-device validation before release.
- Do not add desktop capture, Vulkan conversion, or `trace → RDC`. Record the reverse-direction fixture result as a separate post-release decision, not a dependency.

## Capabilities

### New Capabilities

- `android-gles-rdc-to-trace`: offline conversion, native trace publication, diagnostics, and Android replay acceptance for supported Android GLES RDC captures.

### Modified Capabilities

None. Existing native `.trace` import/replay and portable checkpoint behavior stay unchanged.

## Impact

Adds an Inspector CLI command, an optional pinned structured-data decoder, a typed GLES lowering worker using the existing apitrace writer, and test fixtures. Conversion is local and file-based; Android is used for replay and validation, not for conversion. The GUI already opens the bare trace; route Android replay through an owned replay package when capture metadata is absent, without making a sidecar or RenderDoc a replay dependency.
