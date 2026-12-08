# Android replay acceptance

The native inputs below were decoded offline with RenderDoc 1.43
`286e07140d96bf3acda4059e085e8f5eb0e92608`. For independent readbacks,
RenderDoc replayed each RDC on an Adreno 840 running
OpenGL ES 3.2 driver `V@0842.14.2`. Inspector replayed copies of the
resulting standalone traces on the same device with validation enabled and
with `--fresh --no-program-cache --no-state-cache`.

| Input | Draws | Selected RenderDoc events |
| --- | ---: | --- |
| Android fixture | 17 | Geometry 31, intermediate 107, UI 210, present 212 |
| Game-map capture | 172 | Instanced geometry 32, intermediate 246, UI 3266, last present 3271 |

The ordered draw counts, instance counts and element offsets matched the
RenderDoc action lists, including all 43 instanced game-map draws. The native
validator also checked primitive mode, index type, byte offsets and call IDs
against the conversion receipt. All 27 selected index and vertex-buffer
ranges matched the independent reference bytes exactly. The six selected
draws returned retained GLSL and mesh resources. Both runners reported clean
replay diagnostics.

## Attachment comparisons

Compare the final and UI RGB images as RGB8 in top-down orientation. Flip
RenderDoc's raw GL rows before comparison. Compare the packed R11G11B10
reference previews after decoding the float channels, clamping to the unit
interval, and rounding to RGB8. Allow up to two RGB8 levels per channel in
the presented image. Compare D24 and D24S8 using RenderDoc's depth-remapped
EXR red channel and Inspector's top-down float32 readback. Require matching
coverage and agreement within one binary16 step at the sample value for the
shadow depth and exact equality for the intermediate depth readback.

| Selection | Fixture | Game map |
| --- | --- | --- |
| Geometry | All HDR preview pixels exact | D24 coverage matched. 1,747,195 of 2,097,152 depth samples exact, remainder within one local binary16 step |
| Intermediate | All HDR preview pixels exact | All HDR preview pixels exact. All 1,132,336 D24S8 depth samples exact |
| UI and frame end | All RGB pixels within one level | 99.99265% of RGB pixels exact and 99.99953% within one level. Maximum difference two levels |

The standard Inspector capture of the EGL surface exposes color readback.
The offscreen probes cover depth, including packed D24S8. RenderDoc's raw
Android D24S8 readback for event 246 returned all zero bytes, while its
depth-remapped EXR matched the trace at every pixel. Raw depth comparison
for that RenderDoc readback would have reported a false discrepancy.

The desktop reference had 6,913 game-map pixels outside a 32-level RGB
threshold. The same-device reference measured zero such outliers, with only
12 pixels outside a one-level threshold. The change is scoped to the measured
Android profile.

## Timing and sizes

| Measurement | Fixture | Game map |
| --- | ---: | ---: |
| Native trace bytes | 2,424,957 | 45,662,587 |
| Structured decode | 0.223 s | 2.100 s |
| State lowering and native write | 0.080 s | 1.111 s |
| Native validation and hash | 0.133 s | 0.289 s |
| Cold Android input preparation and transfer | 2.046 s | 2.882 s |
| Frame-end runner | 0.368 s | 1.945 s |
| Frame-end readback, transfer, validation and cleanup | 1.040 s | 1.117 s |
| Fresh frame-end replay total with resident input | 2.504 s | 4.406 s |

The acceptance inputs, their fingerprints, and the raw readbacks are kept
with the private test data. To repeat a selected replay with a local capture,
pass the corresponding native call ID from its conversion receipt to
`replay gles --call`.

## Regression checks

- Both traces opened by themselves in the GUI with Android selected. The
  regular frame and first-draw views rendered, the pipeline exposed both
  GLSL stages, and the Mesh view loaded the original input vertices.
- The converter tests rejected unsupported container profiles and decoder
  versions, malformed XML and ZIP, missing blobs, oversized worker artifacts,
  timeout, and cancellation. The full Inspector core suite passed, including
  the CLI package-override and manifest-routing regression checks.
- The original fixture includes superseded references to omitted buffers in
  its setup VAO history. The same structured export with an unresolved live
  vertex-buffer binding, an update beyond its buffer allocation, an unknown
  frame command, or a missing texture blob failed at the corresponding
  chunk. Repeating conversion at an existing output path left both published
  files byte-for-byte intact.

## Follow-up decision

Defer trace-to-RDC work until an Android recapture workflow needs it. The
desktop result remains limited to a three-draw fixture. Android recapture
and cost on a real game remain open for a separate change.
