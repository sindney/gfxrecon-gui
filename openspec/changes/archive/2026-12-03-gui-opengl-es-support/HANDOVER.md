# Android GLES capture and replay handover

The Inspector supports genuine Android GLES capture, frame and selected-draw replay, and shared Pipeline, Shader, Mesh and resource views. The CLI and GUI use the same capture/replay services. Capture requires an installed debuggable app and a brief JDWP connection to load the native agent.

## Current implementation

- The [architecture note](../../../../docs/OPENGL_ARCHITECTURE.md) covers the Vulkan and GLES backend boundaries. Native apitrace integration hooks live in the pinned fork.
- Launch-time capture and bounded on-demand capture are implemented. A full-history session allows one replayable trigger per launch. Ordinary repeated slices support browsing.
- Selected-call replay, shader source retention, compatible program binary reuse, and resident state restore were exercised on real Android gameplay. Frame and numeric-resource comparisons match independent full-history replay on the covered path.
- Native window indexing avoids a full textual startup dump. The measured reference open went from 49.49 s to 12.16 s, with a cached reopen of 1.32 s. Same-size rewrite detection and index cancellation/retry passed. Save As retains the hash-scoped companion metadata.
- The GUI's Screen (post-VS) selection requests real device transform feedback. Waiting and unsupported draws report status inline.

## Current acceptance

- GUI launch, trigger, and open passed automated real-device checks and the user's manual capture of a three-frame gameplay window.
- The user confirmed visual replay on reopening the manual capture. Automatic fallback to startup-history replay logs a warning with the reason in Console and CLI stderr.
- The CLI checks passed for real on-demand cancellation, physical disconnect and journal recovery, and capability reporting.
- The old RenderDoc feasibility probe is retired. The native runner is the replay backend.
- Provisional latency targets and further transport tuning are deferred. The verified resident checkpoint and full-history fallback remain available.

## Portable follow-up

See [portable state reconstruction](../../android-gles-portable-state/proposal.md) and the [prototype evidence](../../android-gles-portable-state/NEXT_STATE_RECONSTRUCTION.md). Fresh processes restored storage from two real traces. The canonical terminal draw and its swap executed with zero startup calls and matched all seven draw artifacts plus the final frame. Full-window replay and repeated compact triggers remain follow-up work.

The benchmark samples and raw device receipts remain private. Use a local reference capture to reproduce the workflows in [the CLI guide](../../../../docs/CLI.md).
