# Prepared Android GLES state

The owned runner keeps a single bounded resident session for a compatible source-backed trace. It captures the supported boundary by executing full history once, then restores mutable buffers and images, uniforms and bindings before each finite selection. Original native call identities and immutable resources remain available. Unsupported or changed inputs switch to the full-history fallback with a recorded reason.

The replay service validates cache data on use and expires idle or over-age sessions. Explicit cleanup can release resident state alone or release owned input and program caches. A portable disk checkpoint remains a separate feature. See the [CLI workflow](../../../../docs/CLI.md#prepared-gles-device-state) and [checkpoint contract](../../android-gles-portable-state/CHECKPOINT.md).
