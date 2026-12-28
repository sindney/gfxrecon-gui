## Context

Live Inspection has a paged observed-draw inventory, three-second agent-owned Locate, a single generation-checked shader edit, an ADB PNG preview, and single-sampler readback. Existing CLI `program_id` rules supply up to 32 palette colors but replace the persistent rule set; that is not a safe temporary browser mode. The base live-inspection change is still active.

## Goals / Non-Goals

**Goals:** Put the useful metadata and actions where the user looks; keep normal browsing passive; make a temporary, visibly attributable Program ID mode; replace the production PNG polling preview with a bundled scrcpy stream; make thumbnails automatic without stalling the scene.

**Non-Goals:** Exact mesh/draw-call attribution, palette assignment to every linked program at once, offline UI changes, Android input injection through the mirror, a separate scrcpy window, or changes to the game or its startup flags.

## Decisions

### Embed the stream, not the scrcpy window

Pin an upstream scrcpy release and verify the revision and any downloaded release assets. Build a small owned adapter that exposes decoded video frames to the inspector, preserving scrcpy's capture and transport. First verify whether the pinned release can feed the necessary decoded frames through a supported interface. If it cannot, add the pinned scrcpy source as a submodule and use a narrow frame-sink integration with its matching server build. Prefer the supported interface when equivalent; do not reparent the SDL window, scrape desktop pixels, or depend on an undocumented protocol from arbitrary installed versions. Ship the matching host component, server and decoder dependencies, and preserve their licenses. Users do not need scrcpy on PATH or a separate install.

Use the journal serial and configured ADB, own just one video-only stream per inspected session, and share it between Image and the Locate preview. Disable control, audio, recording and display power changes. Decode off the GUI thread and publish only the newest bounded frame, with a capability probe and startup timeout. Pause hidden consumption, release resources on disconnect/detach and never stop the borrowed application or the shared ADB server. Show missing/unsupported stream errors and retry guidance rather than silently replaying or polling PNGs. Keep explicit saved screenshots on the existing diagnostics path.

### Compact table and truthful replacement evidence

Move detach to File (and command palette); move session information, connection/completeness and counts below Events. Sort after assembling snapshot pages; use full identity for selection and keep unresolved/retired rows non-actionable. Avoid visually repeating the digest in the Shader toolbar. Put Revert alongside Apply below the selectors and clearly label the built-in options. Keep sampled original Inputs distinct from the device display.

Add per-identity replacement evidence for the current rule generation, including scoped variants; distinguish a replacement that drew from a pending, failed, retired, or not-observed row. A global counter, a cached executable or a stale snapshot is insufficient. Show separate palette swatches only for actual palette assignments and keep them stable across reorder and filtering. Use the existing palette definition as the source of truth and expose the batch limit (at most 32); a display transform or post-process can alter the pixels seen on the device.

### Compose temporary overlays at draw time

Add an advertised, exclusive, renewable overlay lease tied to the live session and owning host. Palette assignments are a bounded set of exact identities from a recent draw snapshot; enabling/disabling or renewing this mode does not rewrite persistent rules or increment their generation. Preserve texture overrides. Expire without host intervention and cancel on stop or an external persistent mutation, without restoring an older rule snapshot. Release only resources owned by the overlay in the correct render context.

Ordinary row clicks only inspect. Inside Program ID mode, clicking an eligible colored row triggers a short pulse for that exact identity: alternate the normal persistent/original rendering (temporarily bypassing the palette for that program only) with an orange solid highlight, then return it to its assigned color. Other rows remain colored. Run the phase clock on the agent, start timing from successful draw admission, bound arming and pulse duration, and cap flashing at two cycles per second. Use an optional currently verified framebuffer scope where available. Keep explicit Locate outside Program ID mode; it also uses bounded flashing on capable agents. UI interlocks prevent overlapping pulses and competing shader edits. Preserve the base capability behavior on older agents; do not emulate the overlay with repeated persistent apply/clear.

### Automatically sample visible bindings

Request one visible eligible missing thumbnail at a time through the existing single-sampler path, with a bounded cache and disposable readback artifacts. Key it by session, exact program, sampler, sampled object, target, level and relevant binding metadata. Cancel/discard stale work; apply short backoff to failed bindings and don't retry unsupported/unbound rows continuously. User actions and Locate status come first, and the video worker is independent. Keep the sampler name and thumbnail visible, put binding details and readback status in its tooltip, and use bounded automatic retries without resample controls. Do not batch-read all textures on selection.

## Risks / Trade-offs

- Bundled decoding libraries vary by platform → pin a tested pair, include licenses, test clean packaged launches on supported hosts, and provide actionable errors on platforms without a compatible bundle.
- Compiling a large palette can hurt responsiveness → cap the batch and time slice builds; expose pending or failed programs; compare frame latency and cadence on the fixture and Xiaomi before adjusting defaults.
- A host can disappear while coloring the scene → use a finite agent lease and expiry independent of host cleanup.
- Rapid thumbnails can compete with diagnostics → bound visible work, coalesce, and pause during capture or a pulse.

## Migration Plan

Complete the base change before archiving this delta. Ship the pinned host/server streaming components together and gate Program ID and flashing on agent support. Older attached sessions retain supported inspection and finite screenshot workflows; do not upgrade or reinject them in place.

## Open Questions

Confirm the supported scrcpy frame interface on Windows and macOS during the dependency probe. The choice of release asset versus source submodule is an implementation decision; the embedded, bundled experience is fixed.
