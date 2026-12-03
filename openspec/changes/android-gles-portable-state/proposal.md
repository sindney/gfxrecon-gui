## Why

Current GLES captures and the resident replay path support established workflows. A complete portable initial state would let a new process replay a captured window independently of the startup trace. It also enables smaller replayable captures and repeated triggers.

## What Changes

- Finish the serialized state and real-window format and restore it through shared device replay.
- Preserve exact resource contents, native call IDs, typed mappings, and replay compatibility evidence.
- Integrate compact capture and repeated triggers after standalone replay passes.
- Retain the full-history path as the reference and fallback.

## Capabilities

### New Capabilities

- `android-gles-portable-state` provides standalone state reconstruction, real window replay, and compact capture with bounded recovery.

## Impact

The owned native Android GLES backend, capture transport, shared replay service and CLI/GUI integration are involved. Numerical speed targets are deferred. Correctness and measured phase costs remain acceptance criteria.
