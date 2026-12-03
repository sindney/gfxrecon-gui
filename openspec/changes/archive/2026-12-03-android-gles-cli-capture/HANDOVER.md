# Android GLES capture handover

See the [Inspector handover](../2026-12-03-gui-opengl-es-support/HANDOVER.md) for supported workflows and release acceptance.

- Finite capture uses a short native JDWP session to load the agent and closes the owned forward before recording. The agent finalizes a trace in app-private storage. The host validates and atomically publishes the result.
- Launch-time and idle/start/trigger/stop capture passed on an Android fixture and a real game. Bounded full-history capture produces a replayable trace. Repeated idle slices support browsing.
- Real-device tests covered one-shot and on-demand cancellation, disconnect, and journal recovery.
- GUI capture, browsing, replay and resource inspection passed in the Inspector change.

Keep hooks scoped to target app modules and load real dispatch through the Android EGL/GLES libraries. Preserve the real program binary entry points. Keep recording counters, relative frame indices and native replay call IDs distinct. Recovery journals retain owned paths and temporary debugger settings for cleanup when a device reconnects.
