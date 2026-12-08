## 1. Reproducible evidence and decoder

- [x] 1.1 Pin the small Android fixture and the game-map RDC by checksum. Capture independent reference receipts and readbacks for frame end, an instanced or geometry draw, an intermediate pass, and a UI draw. Prefer the same Android GPU and driver; compare defined raw data exactly and document format/orientation and any GPU-dependent tolerances before accepting a result. Investigate the game-map cross-driver outliers before broadening the feature profile.
- [x] 1.2 Add optional RenderDoc 1.43 decoder discovery and capability reporting. Probe RDC container/producer/platform/API and frame schema independently; allow only the tested Android GLES `0x23` profile. Run a bounded decoder process in owned staging and test wrong version/API, malformed or oversized XML/ZIP, missing blobs, timeout and cancellation.

## 2. State lowering and native writer

- [x] 2.1 Model typed IDs, namespace/dependency resolution, EGL bootstrap, object/link state, uniform-name remaps, buffers, VAOs, framebuffers and initial context state. Give snapshots precedence. Test superseded VAO references separately from missing live bindings and verify defined byte ranges, allocation size and bound target identity.
- [x] 2.2 Lower texture and sampler state, packed depth/stencil and HDR contents, compressed ASTC/ETC2 mips and cube faces and texture array layers. Validate dimensions, upload alignment, blob sizes, format/target compatibility and unsupported states; preserve defined texture contents without relying on desktop emulation.
- [x] 2.3 Emit the original ordered frame operations through typed apitrace records, including instanced/indexed draws, render-target and blend state, frame-local writes and a standard EGL swap. Track source chunks to native calls and validate draw arguments and ordering. Fail on an unknown executable command or unreconstructable dependency; emit no extra draws.
- [x] 2.4 Wire `gfxrecon-cli convert rdc-to-trace` (or the equivalent existing CLI command structure) into discovery, help and `describe`. Use the pinned v6 writer and validator, no-clobber staging and publication, structured phase errors, timings and a provenance receipt. The `.trace` must replay alone; the receipt is not required at replay time.

## 3. Android and Inspector acceptance

- [x] 3.1 Convert the complete 17-draw fixture and 172-draw game-map frame without device I/O. Replay from output alone in fresh Android processes with replay caches off; compare ordered draw parameters (including the 43 instanced draws), defined resource bytes, geometry, intermediate and final color/depth where applicable. Require clean replay diagnostics and resolve localized differences before marking parity. Record conversion size and decode/lower/transfer/replay/readback times on the real capture before any all-draw or broader scope work.
- [x] 3.2 Add shared owned-package routing for bare `.trace` Android replay when capture metadata is absent. Preserve explicit CLI overrides and manifest-backed routing, cover GUI frame/draw/resource entry points, and verify helpful errors if the owned package is unavailable.
- [x] 3.3 Open both bare outputs in the GUI and CLI using normal Android replay settings. Verify frame view, selected draw images, retained GLSL and mesh/resources; add regression tests for normal `.trace`/`.gfxr` flows and document compatibility, invocation, limitations and failure recovery.

## 4. Deferred reverse direction (not a release dependency)

- [x] 4.1 After `RDC → .trace` is shipped or accepted, decide separately whether `trace → RDC` is worth pursuing. The desktop test recaptured a source-backed three-draw fixture as RenderDoc 1.43 GLES schema `0x24`; draw order and vertex bytes matched, and RGB matched within one level after orientation and sRGB normalization. Android recapture and real-game timing remain unverified. Do not implement reverse conversion or desktop capture in this change; record the follow-up decision separately without blocking forward acceptance.
