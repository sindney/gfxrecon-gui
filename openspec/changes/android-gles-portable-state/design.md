## Context

Current full-history capture and resident GLES replay are documented in the [architecture note](../../../docs/OPENGL_ARCHITECTURE.md). The [checkpoint contract](CHECKPOINT.md) and [reconstruction handover](NEXT_STATE_RECONSTRUCTION.md) describe the format and measured prototypes.

## Goals

- Restore complete, covered state in a fresh process with zero startup history calls.
- Match real selected outputs and raw resources against independent full-history replay.
- Publish validated, bounded artifacts with explicit compatibility and failure handling.
- Capture equivalent initial state at trigger time once offline preparation and replay are proven.

## Decisions

First verify the standalone window on an existing real capture using one-time legacy conversion. Then use the same artifact and restore path for live capture. Resource dependencies require exact contents and proven identity, including GPU-produced storage. Unsupported dependencies retain a clear fallback. Resident acceleration remains optional.

The first runnable terminal draw and swap prove a narrow suffix. General window coverage still needs complete programs and bindings, texture coverage, and context state. Preserve the current shared Inspector views.
