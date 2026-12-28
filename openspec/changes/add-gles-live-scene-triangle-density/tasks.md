## 1. Gate on real-frame feasibility

- [x] 1.1 Identify a verified primary scene color scope on the sample game using existing live inspection or a representative trace. Record its target/program exclusions and whether the primary target maps onto the submitted EGL surface. Leave game and engine sources untouched.
- [ ] 1.2 Use a local, unadvertised prototype to time bounded feedback enqueue plus closing-swap baseline readback on the designated Xiaomi device (ADB serial `5dc63c3e`). Compare uninstrumented and sampled frame time; record added render-thread time, end-to-end latency and attempted/measured/unsupported work across several independently requested frames. Check the design's 100 ms and 5 s initial acceptance targets, and confirm a hotspot can be attributed to separate draws in a representative scope before proceeding.
- [ ] 1.3 If a broad scope fails the time or usefulness check, repeat with a narrower verified scene pass and record the actual coverage. If no useful scope passes, stop rollout and leave the scene capability unadvertised. Otherwise record practical budgets and observed GLES, draw-family and presentation limitations before implementing the production path.

## 2. Agent protocol and sample lifecycle

- [ ] 2.1 Add the independently versioned scene capability, bounded scope/request validation and mutual exclusion with replacements and other conflicting requests. Test that older agents, the bind-only hook profile and active/pending overrides cannot arm a sample, and that single-draw density remains unchanged.
- [ ] 2.2 Implement the EGL swap-bounded state machine and per-sample draw ordinals. Account for intercepted API families, original pass membership, exclusions and skip reasons even after detailed observation capacity is exhausted. Reject ambiguous context/surface changes or failed presentation without retrying a different frame.
- [ ] 2.3 Implement per-draw private transform-feedback enqueue for the supported direct triangle subset. Verify program lifecycle, original state and primitive counts; bound links, attempts, vertex bytes and issue time. Preserve GL state and original draw behavior on both successful and refused probes.
- [ ] 2.4 Queue a pre-swap default-framebuffer baseline read into an owned PBO and harvest it with the bounded frame-level feedback readback. Test success, failed swap, unsafe baseline, expiry, cancellation and context loss, including artifact/resource cleanup and the ability to make a second request in a still-running session.

## 3. Host projection, attribution and CLI artifacts

- [ ] 3.1 Validate `--scene-scope` and tile size, add `doctor gles`/session capability reporting, and verify sample metadata and exact bounded payload lengths without trusting paths supplied by the agent. Test stable usage, missing-capability, cancellation and unavailable-result errors.
- [ ] 3.2 Share canonical clip/area/overlap helpers with single-draw density. Test the strict one-source-pixel threshold, clipped/zero-area triangles and null fractions, viewport origin, scaled offscreen mapping, edge-only tile contacts, and rejection of an unmappable viewport.
- [ ] 3.3 Aggregate per-draw and per-tile counts with whole-draw budget handling. Test draw ordinal independence from programs, ranking by count rather than ratio, deterministic ties, sparse tile attribution reconciliation, and coverage accounting (including unknown and truncated observations).
- [ ] 3.4 Stage and publish the aligned baseline/overlay PNGs and JSON report as one logical result. Keep zero tiles untinted, validate the sequential ramp before shipping, and inspect the rendered overlay on light and dark content. Test invalid/mismatched payloads leave no published result; a valid partial sample remains explicitly partial.

## 4. Device acceptance and documentation

- [ ] 4.1 Extend the GLES fixture and acceptance script with a changing frame marker, two meshes sharing a program but differing in count and fraction, known tile overlaps, post-processing and HUD exclusions, one unsupported draw, an exhausted budget and an offscreen mapping. Verify the same-frame baseline and exact ranking, compare submitted pixels and observable GL state with the uninstrumented fixture, and exercise regular and damage swap paths.
- [ ] 4.2 Re-run on the sample game with the production path and record timings, pass scope, coverage and resulting hotspot attribution. Keep the capability opt-in, and do not advertise it if the feasibility gate no longer passes. Run existing single-draw density and live diagnostic regression tests.
- [ ] 4.3 Document scope discovery and an example scope file, sample invocation, result schema, tested limits, failure modes and how to follow a tile to a draw. Explain what the submitted baseline includes and that the measurement is pre-rasterization geometry, not visible overdraw or GPU cost.
