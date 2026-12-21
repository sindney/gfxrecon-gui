# android-gles-agent-injection Specification

## Purpose
Load the native GLES capture agent into an installed debuggable Android app and release the debugger connection once capture is ready.
## Requirements
### Requirement: Bounded native JDWP injection
The host SHALL use a native JDWP client to launch an unmodified debuggable app with wait-for-debugger, resolve its PID, forward a bounded local port to `jdwp:<pid>`, set a breakpoint on an early application lifecycle method, copy a checksum-verified ARM64 agent into app-private storage, and call `Runtime.load()` through the breakpoint thread. The host SHALL close the JDWP connection after load succeeds and SHALL NOT depend on the connection during recording. The distributed runtime SHALL NOT require Python or PYD bindings.

#### Scenario: Early lifecycle injection
- **WHEN** a debuggable app reaches `Application.onCreate` while waiting for a debugger
- **THEN** the host stages the verified agent, calls `Runtime.load()`, observes successful native initialization, resumes the VM, and closes the JDWP connection before capture completion is polled

#### Scenario: Missing early lifecycle breakpoint
- **WHEN** the app does not expose a reachable `Application.onCreate` breakpoint within the handshake timeout
- **THEN** the host uses the documented `Activity.onResume` fallback only if configured and fails with `jdwp_unavailable` when no supported breakpoint can be established

#### Scenario: JDWP port occupied
- **WHEN** another process owns the selected JDWP forward or debug connection
- **THEN** the CLI reports `jdwp_unavailable`, restores any owned debug-app state, and does not publish a capture

### Requirement: Autonomous on-device agent
The injected agent SHALL initialize from a versioned configuration containing output path, frame bound, duration bound, byte bound, flush interval, completion path, and package identity. After initialization, it SHALL record EGL/GLES calls without host supervision, SHALL flush at configured intervals and at frame boundaries, and SHALL stop accepting new recorded calls when any bound is reached. It SHALL keep forwarding intercepted calls to their real implementations.

#### Scenario: Frame bound reached
- **WHEN** the configured number of completed frame swaps is reached
- **THEN** the agent flushes and closes the trace, writes completion evidence, and stops recording while leaving the app running

#### Scenario: Duration or byte bound reached
- **WHEN** the configured duration or maximum trace bytes is reached before the frame bound
- **THEN** the agent finalizes at a consistent frame boundary, records the limiting reason, and does not exceed the configured byte bound by more than one flush interval

#### Scenario: App remains rendering
- **WHEN** the app continues making GL calls after the agent has finalized its trace
- **THEN** calls continue to reach their real implementations and are not appended to the finalized trace

### Requirement: Complete EGL/GLES symbol coverage
The agent SHALL patch ELF PLT jump slots and GLOB_DAT/ABS relocations for generated EGL/GLES entry points in the target process and relevant late-loaded modules. It SHALL use RELRO-safe temporary page protection, avoid patching its own libraries and libc, and preserve original function pointers for onward calls. It SHALL additionally intercept `dlopen`, `android_dlopen_ext`, `dlsym`, and `eglGetProcAddress` so dynamically requested EGL/GLES symbols resolve to tracer wrappers. It SHALL validate every `dlsym` result explicitly and SHALL NOT infer successful symbol resolution from a stale `dlerror()` state. The agent SHALL accept a hook profile in its configuration that selects which generated entry points are patched; the default profile SHALL remain full coverage, and a narrower profile SHALL still patch every entry point the selected session mode needs. The agent SHALL report the profile in effect and how many entry points it registered.

#### Scenario: Direct draw call
- **WHEN** a caller imports `glDrawElements` through a PLT or GLOB_DAT relocation
- **THEN** the agent records the call and forwards it to the real GLES implementation

#### Scenario: Dynamic extension lookup
- **WHEN** a caller obtains a GL or EGL entry point through `eglGetProcAddress` or `dlsym` after initial hook installation
- **THEN** the returned function pointer is the matching tracer wrapper and subsequent calls are recorded

#### Scenario: Late module load
- **WHEN** a module that imports EGL/GLES symbols is loaded after `JNI_OnLoad`
- **THEN** the agent refreshes matching relocations before that module's first graphics call is recorded

#### Scenario: Unresolved JNI symbol
- **WHEN** loading the tracer reports a stale unresolved JNI symbol but a requested EGL/GLES symbol can be resolved explicitly
- **THEN** hook installation proceeds only for validated symbols and records the load diagnostic without treating the stale message as success

#### Scenario: Default profile is full coverage
- **WHEN** the agent is configured without a hook profile
- **THEN** it registers every generated EGL/GLES entry point, as before

#### Scenario: Narrow profile for a live session
- **WHEN** the agent is configured with a hook profile that selects a subset of entry points
- **THEN** only those entry points are patched, the loader entry points are still intercepted, and the agent reports the profile and the number of registered entry points

#### Scenario: Profile omits an entry point a mode needs
- **WHEN** a session mode requires an entry point that the configured profile does not select
- **THEN** the agent refuses to start that mode, reports which entry point is missing, and leaves the application unmodified

### Requirement: Android-native tracer packaging
The agent SHALL be built as a position-independent Android shared library with a pinned apitrace-derived EGL/GLES wrapper generator, static C++ runtime, and only public Android dependencies. It SHALL expose an ABI/version compatibility manifest consumed by host preflight. It SHALL NOT depend on Linux-specific C++ runtime names such as `libstdc++.so.6`, historical gnustl libraries, or an installed retrace APK.

#### Scenario: Linker compatibility
- **WHEN** the agent is loaded into an ARM64 Android 16 app linker namespace
- **THEN** dynamic loading succeeds without missing private or Linux-host C++ runtime libraries

#### Scenario: Version mismatch
- **WHEN** host preflight finds an agent whose schema, ABI, or serializer version is unsupported
- **THEN** it fails with `missing_capability` before copying files or launching the app

### Requirement: Injection state cleanup
The host SHALL remove its owned JDWP port forward, staged agent copy, temporary status files not retained as diagnostics, and wait-for-debugger state after success, failure, cancellation, or timeout. It SHALL preserve application data and SHALL NOT require root privileges or global system properties.

#### Scenario: Failed native initialization
- **WHEN** `Runtime.load()` succeeds at the Java layer but native initialization reports a missing prerequisite
- **THEN** the CLI resumes or closes the debug session, restores state, retains the native diagnostic, and reports capture failure

#### Scenario: Completed capture
- **WHEN** a validated trace has been pulled and published locally
- **THEN** the device has no owned port forward or debug-app mutation, and only explicitly retained on-device diagnostics remain

### Requirement: Live diagnostics control channel
The agent SHALL accept versioned live diagnostics requests through the session's job directory while the application is running, without a debugger connection or any host-controlled thread inside the application. Each request SHALL be answered with a status record that names the request. The agent SHALL reject a request whose schema or protocol version it does not implement and SHALL answer with an explicit error rather than ignoring it. The agent SHALL poll for requests at a bounded interval and SHALL NOT take a lock that a render thread holds while waiting.

#### Scenario: Request is applied while rendering
- **WHEN** the host writes a valid live diagnostics request while the application is rendering
- **THEN** the agent applies it within its poll interval and publishes a status record naming the request

#### Scenario: Unsupported protocol version
- **WHEN** the host writes a request with a schema or protocol version the agent does not implement
- **THEN** the agent answers with an error record naming the unsupported version and changes nothing

#### Scenario: Request arrives while a replacement build is running
- **WHEN** a new request arrives while a replacement program is being compiled
- **THEN** the request is picked up after the current build finishes, and neither the render thread nor the agent's own thread waits on the other

### Requirement: Agent keeps the application render path intact
Every intercepted entry point SHALL forward to the validated real implementation when no diagnostic rule applies to the call, and SHALL leave no GL error behind that the application did not cause. The agent SHALL NOT install a signal handler, change the application's GL context attributes, or alter the application's shader objects.

#### Scenario: No rule active
- **WHEN** no diagnostic rule is enabled
- **THEN** every intercepted call reaches the real implementation with its original arguments and the application's rendering is unchanged
