# GUI guide

## Prerequisites

For local replay on macOS, install the
[LunarG Vulkan SDK](https://vulkan.lunarg.com/sdk/home#mac) and
[configure the Vulkan loader, MoltenVK and host tools](BUILD.md#macos).
The GUI and offline inspection do not need a local Vulkan runtime; opening
`.gfxr` files still needs `gfxrecon-convert` and shader extraction uses
`gfxrecon-extract`. Replaying on an Android phone does not require Vulkan on
the host Mac.

Android capture/replay needs SDK Platform-Tools (`adb`), USB or wireless debugging
with this host authorized, and a compatible debug replay/layer APK installed on
an unlocked Vulkan device. Capture targets must be debuggable Vulkan apps.
NDK, JDK and the remaining SDK build tools are only needed when building the APKs; the test sample APK and
validation layers are optional. See [Android setup](BUILD.md#android-device-capture-and-replay).

### Direct3D 12 on Windows

In **Capture application**, choose **Local Windows** and **Direct3D 12
(GFXReconstruct)**. Choose an executable and working directory, then a bounded
burst, manual recording, or a scheduled frame range. **Probe** shows why a
configured tool set is unavailable. End closes the launched application to
release the staged capture DLLs. Use **Open** next to a finalized capture.

Opening a D3D12 `.gfxr` uses the D3D12 converter and replays locally without
changing stored Vulkan or Android preferences. **Frames** shows presented
images; an executed draw in **Events** loads its own post-draw resources.
**Pipeline** uses the same stage strip and resource tables as Vulkan and OpenGL.
Select **VTX**, **Rasterizer**, or **FB** to inspect input assembly, raster state,
or attachments; select a shader stage to see root bindings and open its read-only
bytecode in **Shader**. Graphics root bindings are shown together rather than
attributed to individual shader stages. Raw PSO and execution state remain under
**Capture details**. **Mesh** reuses the input preview and vertex table. If no
readable `POSITION0` is available, choose a captured vertex input by semantic and
slot in **Position** to preview it as coordinates. This is an input-space
preview, not shader output. Post-vertex evaluation, shader editing,
visualization modes, performance and GPU counters are unavailable. Use
**Direct3D debug validation** in replay settings for a fresh diagnostic run.

For Android OpenGL ES, configure `gles_agent`, pinned `apitrace`, and the owned
`gles_retrace` runner instead of the Vulkan replay APK. In **Capture application**,
choose **OpenGL ES (apitrace)** and **N frames (on-demand)**. Replayable capture
records startup history from launch and supports one capture per launch. End
the session before relaunching.

The GUI defaults to **3 GiB of compressed trace data on the device's disk** or
**30 minutes of elapsed recording time**, whichever comes first. The time
includes reaching the scene and recording the selected window. Use
**Advanced capture options** to see and edit both values. This section also
contains **Retain GLSL shader sources**. Disable
**Replayable capture (full startup history)** in Advanced for repeatable
browse-only slices. Full-history recording can add overhead and create large
trace files.

Open the resulting `.trace`, choose Android replay, and select a frame or draw
to run genuine replay on the device. Draw output is separate from a complete
frame thumbnail. The event list uses internal block numbers; replay diagnostics
name the exact native apitrace call. Save As also writes `<trace>.assets/<sha256>/`
with replay metadata and sidecars; keep it beside the saved trace.
GLES image Inputs/Outputs show bound texture previews and color/depth attachments
from the selected replay call, including depth-only passes. Depth readbacks retain
float samples; **Auto** fits their display range without changing the values.
Texture preview tooltips distinguish decoded pixels from source storage formats.
GLES Events groups draws by FBO, with program and debug-marker information kept
out of the group title.

The optional `gles_index` tool accelerates first open of full-history traces using
the shared native window indexer. Existing validated indexes remain reusable;
ambiguous asynchronous frame boundaries use full decoding. This changes import
cost independently of device replay latency.

Both APIs now use the established **Pipeline** stage-flow and resource/buffer/sampler table renderer, and the same **Shader** toolbar, editor, Find, Undo/Redo and reference table. GLES supplies normalized API data; it has no separate inspector rendering code.

The GLES **Pipeline** panel reads actual selected-call program interfaces, VAO
and buffers, rasterizer, viewport/scissor, depth/stencil/blend, samplers and FBO
attachments. Object IDs from the device are labelled separately from recorded
program/context/share-group identities. Stage, buffer, Mesh and attachment links
open the corresponding views. Separate program pipelines retain distinct stage
executables, sources/interfaces and resource references; their editors are read-only.

**Shader** shows recorded GLSL retained from startup, or the genuine opaque
program-binary provenance and active interface. Complete source-backed
vertex/fragment programs support **Compile**, **Apply**, and **Reset shader**
through the replay device's compiler. Edits affect the selected native draw;
earlier draws retain captured shaders. Compile validates a candidate without
changing the displayed output, Apply replays it, and Reset restores the original.
Edits and compiled candidates survive switching stages/draws. If a trace lacks GLSL for a program, **Import shader sources** can add a trace-bound source companion. Associated GLSL stays distinguishable from source recorded in the trace. Source-free binary,
separable-stage and storage-block replacement paths have explicit limits.

**Mesh** decodes pre-draw GPU buffer copies, including indices, normalized/half
attributes, binding offsets, base vertex and instance divisors. Buffer links open
actual bytes. Switching to **Screen (post-VS)** requests bounded device
transform feedback for supported source-backed programs. Mesh shows progress
and unsupported-draw reasons inline. **Fetch post-VS** can retry the device
readback. It preserves shader deformation and identifies GLES clip coordinates
separately from Vulkan. Opaque binaries, tessellation/geometry, shader side
effects, base-instance and oversized capture paths have explicit limits.

The Image **Original** selector also offers Solid coverage, Wireframe, Depth pass
& fail, UV density and Orange outline for retained monolithic vertex/fragment
GLSL. These render actual geometry and instances into an independent GPU target;
depth uses an exact copy from before the draw. Red fails, green passes. Original
restores exactly, and input textures/raw numeric depth stay unchanged. Fragment
discard, shader depth writes and stencil are not emulated; opaque binaries,
separate pipelines, multisample and shader storage side effects report limits.
UV density prefers an actual UV0/TEXCOORD0 input where present; its tooltip identifies the selected varying and reference texture. It requires a supported actual fragment input and reports its
reference texture/base mip and texels-per-pixel metric.

**All draws** selects real multi-draw command prefixes, including GPU-written
indirect parameters; ordinary instanced calls still contain one draw. **Mip**,
layer, cube face and volume slice controls request actual allocated subresources
on demand. Base level, source allocation count and exported levels are distinct.
Selecting another draw cancels/discards stale requests. Only the bound output
attachment subresource is currently exposed. A driver must support the captured
multi-draw API; explicit derived regression fixtures have separately declared
owned emulation and are not evidence of hardware extension support.

## Open and navigate

Use **File > Open** for a `.gfxr` capture, or **File > Samples** for the bundled
triangle, indexed cube and indirect triangles. Click a frame tile to render it;
click a submitted draw in **Events** to inspect that execution.

Search Events by API name, label or object. Pipeline/resource links open the
corresponding inspector. **View > Reset Layout** restores the default docks.

A draw click fetches shaders, geometry, images and the selected view in the
background. Previous images stay visible under the refresh overlay. Select a
different draw to supersede a query, or **File > Cancel current operation**.
Event/frame dots show progress; **Console** contains diagnostics.
Operation failures can open a **Problem** dialog
with one **OK** button. Long messages scroll inside the dialog; details are also
logged in Console. Dismissing a warning keeps it closed while that view remains
unchanged. Unsupported draw visualizations return to **Original**.

Console's **Auto-scroll** follows every line of multiline messages. Scrolling up
pauses following so you can read earlier output; return to the bottom or re-enable
Auto-scroll to resume.

## GPU performance

Click the Events clock button or **View > Perf** to open Perf alongside
the Pipeline/Image inspector tabs. It remains dockable; existing docked layouts
are retained, and older floating Perf windows join the inspector on reopening.
**Settings** contains **Frame**, **Counters**, **Runs**, and **Swapchain**.
Leave **Counters** unchecked for GPU duration only, or enable it to collect all
advertised provider counters supported together. There is no precision/bandwidth
filter. Provider co-collection limits leave explicit unavailable rows rather
than hiding metrics. **Counter us** appears while counters are enabled.
Adreno and Mali use this same flow when the phone exposes an accessible OEM
Perfetto counter producer. Names and units come from that device's catalog.

**Probe** optionally checks the GPU backend and provider. **Start** validates the
current settings and launches fresh
replay processes and becomes **Cancel** while running. Each process loads the
capture and renders the selected frame once. **Runs** controls repetitions;
with applied shader overrides, baseline and modified processes alternate.
Changing frame, counter capture, swapchain, or counter period does not require
another probe before starting. Invalid inputs disable Start. **Shader Override**
on the first settings row compares applied overrides against original shaders.
Unsupported counters
remain unavailable while supported GPU timing can still run.

The table shows each metric's unit, mean, minimum and maximum. With shader
overrides, paired values are original / modified. Hover a metric for sample
count, P95, standard deviation, coverage and measurement limitations. Select rows
to display their graphs; a single click toggles one row without changing others,
and Shift-click adds a range. Right-click the table for **Select all** / **Deselect all**
(matching rows when filtered). Any number of metrics can be selected, including GPU timing. The fixed-width
**Filter** input matches metric names/units in both the table and graphs. Filtering
preserves the selection, so clearing it restores previously selected graphs.
Bandwidth and other rates use readable SI units (KB/s, MB/s, GB/s, etc.) shared
by each metric's baseline/modified statistics, graph and tooltip. Saved reports
and exports retain the original provider units and raw values; 1 MB is 1000000 B.
Mali's explicit dimensionless unit factors are simplified for display:
`PERCENT/NONE` becomes `%`, `BYTE/NONE` uses B/KB/MB, and `NONE/NONE` becomes `1`.
Byte counts retain count semantics; they are not converted into bandwidth rates.
Plots use milliseconds from each frame window's start, and each outer run is a
separate overlay. Points and lines preserve real zeros and missing-data gaps;
short windows may contain few counter samples. Right-click a graph for **Fit**.
The GPU timing graph's horizontal-axis tooltip explains milliseconds from frame
start. Wheel zoom changes only the shared time axis; vertical ranges stay fitted
to each metric's full data.

Hover the phone button in Events to see the selected replay target. Saved reports
retain device/GPU/driver information. Progress,
errors, and artifact paths go to **Console** and the panel status dot.
**Open...** reopens a saved `result.json`; new results appear automatically.
Saved older reports remain inspectable. See [CLI measurement usage](CLI.md#gpu-frame-measurements).

## Replay memory compatibility

**Settings > Replay > Memory translation** selects the backend allocation policy.
For a capture made on another GPU/driver, try **Remap** to choose compatible memory
types. **Realign** and **Rebind** adapt allocations further but have different
limitations. The selected policy is explicit, saved, applied to frame/draw/shader
and Perf replay, and recorded in provenance with separate caches. Changing it
clears replay-derived views; render again to apply it.

**Default** preserves existing platform behavior: local macOS uses Rebind,
Windows/Android use None. Explicit None is honored everywhere. Cross-device replay
remains dependent on supported features/resources; successful replay is not a
promise of pixel-identical output or comparable GPU performance on different GPUs.

## Images

Click an **Inputs** or **Outputs** thumbnail to open its image tab. **Frame
presentation** shows the completed frame. Image identity, format, mip and slice
are in the footer; hover it for details. Image previews have two stable rows:

- Draw visualization, indirect-subdraw selection and the **Mip** dropdown share
  the same compact width,
  then **| Rotate / Flip H/V | Fit / scale**.
- RGB mask, sRGB and display range, including Auto/Reset.

During previews, unavailable controls stay visible and gray. Empty views show
only their placeholder, without a toolbar. Narrow panels scroll horizontally;
selecting a normal or indirect draw does not change the toolbar layout.

| Control | Use |
| --- | --- |
| Fit / zoom | Fit the canvas or choose a scale; wheel zooms at the pointer |
| Middle drag | Pan |
| RGB / sRGB | Inspect channels or encode the displayed linear RGB values for sRGB |
| Rotate / Flip | Change display orientation without changing source bytes |
| Range / Auto / Reset | Adjust black/white points or restore the display range |
| Mip | Select an image level; missing input levels are read on demand |

**Mip 0** means the base level, not zero mip levels. The dropdown always stays
visible alongside the other preview controls and uses a short label such as
**Mip 2**. It is gray when there is no usable choice, including frame presentation
and single-level images. Hover it for the total level count from image metadata.
Selecting an input mip fetches only that binding's requested level; subsequent
visits reuse it in the current draw snapshot. Compressed ASTC levels are decoded
at their own dimensions. Output previews expose the levels present in their
readback; other levels are disabled. The selection describes the image being inspected, not a shader's
per-fragment LOD. If creation metadata is unavailable, the count is shown as unknown.
The bundled **File > Samples > mip-depth-stencil.gfxr** capture provides four
distinctly colored levels for trying the controls.

Draw diagnostics can also appear over **Depth** and **Stencil** previews when a
matching color diagnostic is available. The annotation is a separate display
layer: source scalar data, full-precision depth readout and range controls remain
unchanged. Geometry coverage is not evidence that the draw wrote depth or stencil.
**Depth pass & fail** compares geometry against depth before the selected draw;
it does not emulate fragment discard, stencil tests or shader-written depth.
Passes without a compatible color target, unsupported diagnostic pipelines and
attachments with mismatched extents retain the original image and explain the
limitation in a **Problem** dialog.

**sRGB** is enabled by default. The viewer first interprets source pixels using
the captured resource format, applies the display range in linear RGB, then
encodes the result for an sRGB display when checked. For example, a linear value
of 0.5 appears near byte 188 when checked and byte 128 when unchecked. Existing
`_SRGB` resources are decoded before this transform, so their encoded values do
not receive gamma twice. Presentation images without resource-format metadata
keep the existing sRGB interpretation. Known UNORM and floating-point color
resources are treated as linear; an application that manually gamma-encoded
colors into UNORM may need the checkbox disabled to inspect its stored encoding.

This control changes the display transfer function; it does not apply exposure
or HDR tone mapping. Current backend color previews are clipped 8-bit images, so
the viewer cannot recover HDR values above that preview range. **Auto** fits the
range in linear space regardless of the checkbox. Alpha and raw pixel readouts
remain unchanged, and depth/stencil views use their scalar range without an sRGB
transfer. Thumbnails use the same source-format interpretation as the full view.

For HDR inspection, range mapping can be sufficient; a filmic tone mapper is
optional. [RenderDoc's texture viewer](https://github.com/baldurk/renderdoc/blob/v1.x/docs/window/texture_viewer.rst)
offers adjustable black/white points, Auto-fit and gamma display, as well as
custom visualization shaders. Complete HDR inspection here first requires a
float-preserving readback path, so values above 1 reach the viewer before any
display mapping. Adding exposure or a tone mapper to the current RGB8 preview
cannot recover highlights or precision already lost during export. Inspect
**Frame presentation** to see the application's final rendering; an intermediate
HDR attachment need not include its final tone mapping or color grading.

Modes: **Original**, **Solid coverage**, **Wireframe**, **Depth pass & fail**,
**UV density**, **Orange outline**. **Settings > Replay > Draw replay** defaults to
**Light (on demand)**: fetch the selected view and its required passes only.
**Full (all views)** preloads all six views. Both keep fetched views cached for
instant switching; selecting an unfetched view in Light starts a new query.
Completed draw inspections retain geometry, shaders and fetched views in an LRU
cache (up to 16 selections and 128 MiB of resource files). Revisiting a retained
draw restores it locally; reselecting the displayed draw starts no work. Capture,
shader, target and replay-policy changes invalidate reuse. Changed or missing
resource files fall back to the regular replay path.
Indirect calls also offer All or one argument record.

Depth uses green for passing coverage and red for failing coverage. UVs are
selected automatically. Outline preserves original pixels inside the boundary.
These modes show geometry coverage: fragment discard, stencil and shader-written
depth are not reproduced.

## Shader editing

1. Select a pipeline stage and **View shader**.
2. Choose reconstructed GLSL or SPIR-V assembly; enable **Edit**.
3. Change the text and **Compile**. Read diagnostics in Console.
4. **Apply** replays and compares matching original/modified frames.

**Undo/Redo** change text only. Use Cmd+Z and Cmd+Shift+Z on macOS, or
Ctrl+Z and Ctrl+Y on Windows and Linux. **Reset shader** restores original text and the exact captured binary,
clears this module's candidate/override and replays automatically. Other module
overrides remain applied. A failed reset retains edits and the last working result.

**More**, beside Edit, contains copy/export and text-only revert. Export authored
text before switching documents when you need to retain it. A shared module
replacement affects every pipeline that uses that module.

## Meshes

Choose **Local (input)** or **Screen (post-VS)**, then solid, wireframe or points.
Left drag orbits local geometry; middle drag pans; wheel zooms; **Fit** restores
the view. **Position** chooses an attribute; **Instance** chooses a relative instance.
Indirect batches default to **All drawable meshes**, with local record selection.
The Vertices table shows original IDs and coordinates.

Post-VS positions are evaluated locally in OpenGL using replay-readback inputs,
not instrumented on the replay device. Unsupported formats, shaders and missing
resources are explained in the panel.

## Capture and settings

For desktop OpenGL, configure [apitrace](BUILD.md#desktop-opengl-capture-and-replay).
In **File > Capture application**, select **Local macOS** or **Local Windows**
and **OpenGL (apitrace)**. Choose the executable, set its arguments and
working directory, then click **Launch**. Close the app to finish recording.
Open the resulting `.trace` and select a draw. The Inspector's glretrace
populates **Image** with the draw's sampled textures and framebuffer attachments,
**Pipeline** and **Shader** with native state and retained GLSL, and **Mesh**
with vertex and index data from before the draw. Use the Image toolbar to
switch a supported draw between Original, Solid coverage, Wireframe, Depth pass
& fail, UV density, and Orange outline. The original attachments and raw
samples stay available. The chosen mode carries over to the next draw.
A draw that cannot use that mode shows Original and the next compatible draw
uses the chosen mode again. Hover over a disabled mode to see its replay limitation.

To replace GLSL for a selected draw, open **Shader**, choose the vertex or
fragment stage, and enable **Edit**. **Compile** checks the edit against the
captured program on the local OpenGL driver. **Apply** presents the draw with
your replacement. **Reset shader** restores the captured stage. This workflow
requires retained GLSL for both stages of a linked vertex/fragment program.
Draw diagnostics are available after resetting the active shader overrides.

Open **File > Capture application**, choose a device and app, then click **Launch**.
Click **Capture** once the scene is ready. Launch checks the environment automatically;
missing prerequisites open focused setup guidance. **Probe** is optional.
The first ready connected phone is selected when opening idle capture controls,
independently of the saved replay device. An explicit selection stays while connected.

Windows sample: `tools/gfxrecon-gui-live.exe`, working directory `samples/test-res`.

For Android:

1. Connect and unlock an authorized phone. The target must be a debuggable app
   actively using Vulkan; the bundled layer must match the target process ABI.
2. In **Settings > Tools and devices > Capture environment**, click **Install replay APK**. This APK supplies the
   capture layer even when capturing a different app. **Install test sample** is
   optional and only needed to try our sample workload.
3. On Android 11+, the installer automatically uses `--force-queryable` so the
   target can see the layer APK. If it was installed manually without that flag,
   use **Install replay APK** again; target manifest changes are usually unnecessary.
4. Choose the app in capture controls and click **Launch**, then **Capture** when
   ready. The default records the selected number of **Frames**. Timing and arguments
   are inline, with a working directory for Windows: **Manual** records until **End session**; **Scheduled**
   records its configured startup frame range and closes the launched app afterward.

**Launch**, **Capture**, and **End session** stay visible;
unavailable actions are gray, with tooltips explaining their purpose and availability.
**Capture** disables immediately when clicked and becomes available again after a
bounded recording finishes and is retrieved. A failed capture requires a new launch.
**End session** finishes and retrieves any recording, then restores settings. It asks whether to close the
app: **Yes** ends capture and closes it; **No** ends capture while keeping it running.
After choosing Yes or No, End session stays disabled until the operation finishes or fails.
End session remains available while the app runs, so you can later choose Yes.
Closing that question with its X cancels the request. The capture dialog's title-bar
X only hides controls; reopening preserves the session. Completed captures offer **Open**,
**Save**, and **Save As...**; **Save** becomes disabled after confirmation and its
tooltip retains the destination.

Advanced manual start/stop without ending the session is available through the
[CLI](CLI.md#capture) and capture API.

Use capture's **Settings** button or open **Settings > Tools and devices** directly
to edit the environment, probe a device, install APKs, or configure tool paths.
Setup repair offers **Retry** after fixing its reported prerequisite.

The inspector writes to the target's private storage and retrieves captures with
`run-as`; no embedded capture SDK or extra target storage permissions are needed.
If the log reports a missing layer APK or `VK_ERROR_LAYER_NOT_PRESENT`, check
[package visibility and capture troubleshooting](BUILD.md#android-11-package-visibility-shortcut).
Starting recording can pause the game while its existing GPU resources are saved.
Android sessions retain `layer.log`, game-scoped `layer-logcat.log`, and a merged
`capture-events.log`; recording still completes when only logcat receives the
layer's start/finish messages. A missing start event reports a timeout. Partial
files are retained for diagnosis and are not imported as completed captures.

Use the Events phone button, immediately after the clock button, to select the
replay device. Its tooltip shows the selected target. Choose Automatic, the local
GPU, or an authorized Android phone; opening the dialog refreshes connected phones.
Automatic uses Android for OpenGL ES traces, including standalone converted traces.
Device selection is shared by normal replay and Perf.

**File > Settings > General** holds theme, replay options (draw views, memory
translation, optimization, validation and screen-off replay), and logging.
**Settings > Tools and devices** holds tool paths, version checks and device
recovery. The dialog keeps its size when switching tabs or expanding sections;
resize it by dragging its edges. Long content scrolls while the tabs and Close
button stay visible. The chosen dialog size and position are saved. Saved preferences apply to future replays. Right-click a frame for replay
actions. Unlock secure locks on the phone, then choose **Retry replay**.

Portable shader source companions bind GLSL to exact driver binary identities and the capture digest. The replay runner uses recorded device definitions from the same share group where available. Save As preserves the source companion.
### Live shader diagnostics panel

Enable **Live shader diagnostics** in **Advanced capture options** and launch an OpenGL ES session.
While the session is ready and its agent implements the protocol, **Live shader diagnostics** appears in
the capture dialog. The panel is not offered for an agent without the protocol, and launch, capture and
end-session behaviour are unchanged.

- **Refresh programs** lists the programs the game has bound, most used first, with a source preview.
  Draw counts are shown when the session intercepts draw calls and shown as unavailable otherwise.
- Choose a **View** (`solid`, `tint`, `uv`, **UV checkerboard**), tick
  programs in the list or type **Match text**, then **Apply view**. The panel shows how many programs
  are replaced, how many uniform writes were translated, and any program that failed to compile with
  its identity and the driver's message.
- **UV checkerboard** (`uv_density` in the live CLI) displays repeated squares on the selected programs' UVs. GLSL ES 3.x shaders adapt the scale to the local UV gradient by default. GLSL ES 1.00 shaders default to eight cells per UV unit. Selected-draw replay's **UV density** measures texels per pixel.
- **Clear view** deletes every replacement program and shows the number deleted.
- **Save screenshot** writes the image and a record of the rule set and counters under the session's
  `live` directory and shows where they were written. The panel states that the image is a device
  screenshot of the running game, not a replayed frame.
- The last view and match text are saved in preferences.

The session keeps the capture path's full hook coverage, so draw counts are shown. An optional checkbox
switches to the narrow hook profile, which leaves draw counts unavailable.

### GLES shader source persistence

**Retain GLSL shader sources** in **Advanced capture options** is enabled by default in Android GLES capture and saved in preferences. This asks the application to compile from source by advertising binary caching as unavailable. It may increase the first compilation time. Disable it for compatibility with applications requiring their binary-cache capability view.

Replayable on-demand captures currently still require the full startup-history option, which includes startup shader calls. A window-only slice can omit earlier shader creation and still lacks replay initial state; complete compact snapshots remain unfinished.

For an existing binary-only trace, **Import shader sources** accepts a trace-bound GLSL companion. The inspector stores sources beside the trace under its content digest and includes them in Save As. The Shader editor distinguishes captured GLSL from associated sources. Programs without a matching source remain unavailable.

### GLES first-open program warm-up

Opening a source-backed trace with Android replay selected automatically warms all supported programs before rendering the first frame. Compiler processes have independent EGL contexts and save actual program binaries for later selections and reopenings. A cached frame image also checks/warm ups missing binaries, so the first preview cannot silently skip preparation for later draws. Actual GLSL remains in the shared Shader view, and edit/compile/apply/reset retain their source behavior.

The existing **Replay device** dialog exposes **Prepare and reuse program binaries** (enabled by default) and **Compiler processes**, with persisted4/8 choices. Eight is the default and measured faster on the reference phone; four uses less worker memory. Cancellation stops the coordinator and its workers; retry reuses completed valid entries. A damaged or incompatible binary falls back to source and is repaired. Historical binary-backed traces already supply executable binaries and avoid an unnecessary startup plan scan.

Compiler ABI 2 reads source files on demand in workers and retains GLSL for later inspection. Startup resource reconstruction is a separate cost. [Program-cache implementation](../openspec/changes/archive/2026-12-03-gui-opengl-es-support/PROGRAM_CACHE.md)


Eligible indexed, source-backed GLES captures prepare device state during the
shared first-open replay/warm-up path. New draw selections restore covered mutable
state and replay the actual window, retaining loaded programs and immutable
resources. Pipeline, Shader, Mesh, diagnostics and texture views continue to use
the established shared UI. The prepared device session expires after five idle
minutes or thirty minutes total; the next replay prepares it again. When the
default resident path falls back to full-history replay, Console shows a warning
with the reason as replay switches paths. This covers missing prerequisites and
device-side preparation rejection. Portable initial-state artifacts are in
development. See the CLI's `--no-state-cache` reference control and
[checkpoint contract](../openspec/changes/android-gles-portable-state/CHECKPOINT.md).
