## 1. Bundled scrcpy preview

- [ ] 1.1 Pin and obtain the upstream scrcpy release; verify source/archive provenance and license obligations. Probe a decoded-frame path on Windows/macOS. If a compatible packaged release does not expose decoded frames, add a pinned source submodule and a narrow frame-sink adapter. Package the matching server, decoder dependencies and license notices; verify the package without scrcpy on PATH.
- [x] 1.2 Build the cancellable video-only stream controller using the journal's serial and configured ADB. Bound decoder dimensions, frame memory and the latest-frame queue; expose startup, ready, stale, lost and retry states. Test process ownership, serial selection, disconnect, resize/rotation, hidden panels and detach without stopping the game or ADB server.
- [ ] 1.3 Embed the stream in Image and the Shader Locate preview. Remove replay-style image controls and the live Image screenshot button. Retain the explicit screenshot and receipt workflow in Capture and CLI. Test freshness before, during, and after Locate; no screenshot loop, replay or external window.

## 2. Live panel usability

- [x] 2.1 Move detach to File/command palette, shift session details and counts to the Events footer, and implement stable sortable columns with search, recent filtering and selection retention. Compact the Shader toolbar, place Revert next to Apply below selectors, and use readable view labels while preserving full identity copy/search.
- [x] 2.2 Expose exact-identity, generation-tagged replacement evidence in the host and agent, including framebuffer-scoped variants. Add the replacement column and test observed, pending, failed, retired, unsupported and stale evidence. Verify ordinary selection causes no shader change.
- [x] 2.3 Automatically schedule visible supported Inputs thumbnails one at a time. Test cached/changed bindings, unbound and unsupported rows, retry backoff, late results, artifact bounds and independent uninterrupted screen streaming.

## 3. Program ID and flashing Locate

- [ ] 3.1 Implement and advertise the temporary Program ID overlay with exact identities, reusable palette slots, finite lease, exclusive ownership, and generation-safe invalidation. Verify normal rules and texture overrides survive expiry and another client's mutation is not undone.
- [ ] 3.2 Add bounded render-side flashing to Locate; keep continuous highlight requests compatible. Within Program ID, bypass the palette only for the selected identity as it alternates normal/orange, then resume its slot without touching other rows. Test timing, optional FBO scope, owner loss, context teardown, and absent or incompatible programs.
- [x] 3.3 Wire Events Program ID controls, a verified context-local base-pass framebuffer scope, batch limits, row swatches and selected-row pulse. Keep the swatch-to-identity mapping stable when sorting/filtering and handle older agents, rejected assignments, pending states and lease loss safely.

## 4. Verification and documentation

- [ ] 4.1 Run host/fake-agent coverage, GLES fixture checks for palette isolation and restoration, and offline inspector regression. Verify a clean packaged build with only the bundled stream tooling and document limits, capabilities and cleanup.
- [ ] 4.2 On the pinned Xiaomi `5dc63c3e`, use a matching agent and the default `-WithAutoTest -opengl` launch in Farmland; report launch stalls separately. Verify smooth camera-motion streaming and multiple fresh frames during a single pulse, visible swatch-to-program correlation, exact restore, automatic thumbnail loading, and that detaching leaves the borrowed game running. Record effective cadence and evidence locally.
