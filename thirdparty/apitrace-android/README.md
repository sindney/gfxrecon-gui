# Pinned apitrace 14.0 Android GLES backend

This directory contains the Inspector-owned native GLES tools, binding
generator, and vendored ELF hook bridge. The adjacent `thirdparty/apitrace`
submodule contains the upstream integration changes.

| Component | Version / identity |
| --- | --- |
| apitrace source | `gfxrecon-android-14.0` branch, based on tag `14.0`. Exact commit in `dependencies.json` and the submodule pin. |
| apitrace license | MIT (`licenses/APITRACE-LICENSE.txt`) |
| host validator | apitrace 14.0 `info --dump-frames`, SHA-256 `c22c5f546fd258f363cb84a095eba85dacd4b0fe8b57e8948b15e75ef3a38a46` |
| xHook bridge | 1.1.12, MIT (`licenses/XHOOK-LICENSE.txt`) |
| NDK / ABI | NDK r26 / `arm64-v8a`; `c++_static`; public `libdl/libz/libm/libc/log` only |
| agent schema | `gles-agent-config/1`, status `gles-agent-status/1`, manifest schema 1 |

`tools/generate_gles_agent.py` imports the pinned spec modules and emits all
`egl[A-Z]*`/`gl[A-Z]*` registration and dispatch bindings. It never edits the
pinned source tree. The build script verifies the source commit and submodule
revisions, stages a build copy and selects the fork's capture configuration. It emits a
checksum-bound `.capabilities.json` beside the ARM64 `.so`.

The generated copy enables only `ENABLE_EGL`; CLI, GUI, X11, Waffle, tests and
retrace features are OFF. No apitrace APK, Python/PYD runtime, RenderDoc
component, or Linux-only C++ runtime is a runtime dependency.

Provenance is also recorded in `dependencies.json`. The host validator sidecar
is `tools/apitrace.exe.capabilities.json`; release packaging verifies the
executable hash before copying it.
