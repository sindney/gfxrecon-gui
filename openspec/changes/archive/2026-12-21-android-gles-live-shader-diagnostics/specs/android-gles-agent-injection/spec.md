## MODIFIED Requirements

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

## ADDED Requirements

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
