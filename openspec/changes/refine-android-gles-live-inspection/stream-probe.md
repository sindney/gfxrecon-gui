## scrcpy integration probe (2026-12-24)

Pin: Genymobile/scrcpy `v3.3.4`, annotated tag `b64fca97d5ac86bc2233327ee634fed40a2823bc`, peeled source commit `fb6381f5b9bb96f3fa823d899f4c32de2ec84ab3`. Both resolved from the official Git repository. The following artifacts matched the release's published `SHA256SUMS.txt`:

| Artifact | SHA-256 |
| --- | --- |
| `scrcpy-server-v3.3.4` | `8588238c9a5a00aa542906b6ec7e6d5541d9ffb9b5d0f6e1bc0e365e2303079e` |
| `scrcpy-win64-v3.3.4.zip` | `d8a155b7c180b7ca4cdadd40712b8750b63f3aab48cb5b8a2a39ac2d0d4c5d38` |
| `scrcpy-macos-aarch64-v3.3.4.tar.gz` | `8fef43520405dd523c74e1530ac68febcc5a405ea89712c874936675da8513dd` |
| `scrcpy-macos-x86_64-v3.3.4.tar.gz` | `cf9b3453a33279b6009dfb256b1a84c374bd4c30a71edd74bacab28d72a5d929` |

The upstream decoded frame sink is explicitly Linux-only (Meson gates the V4L2 sink on `host_machine.system() == 'linux'`). The Windows archive has a GUI client, a server and FFmpeg/SDL/libusb DLLs; the macOS archive has a client and a server. `--no-playback` still does not feed decoded frames to a consumer on either platform; recording exposes an encoded stream in a container, not the required decoded-frame interface. The selected plan is a pinned source submodule and an owned frame sink at the host decoder boundary, not an external window or undocumented protocol used directly by the inspector.

The checked upstream source license is Apache-2.0. The pin's FFmpeg build recipe uses 7.1.1. Before publishing, verify the exact shipped FFmpeg configuration and license, supply its corresponding source/build instructions and applicable notices as required, and include the notices for any SDL2 and libusb redistributed with the host component. Archive checksums do not establish license compliance. Windows and native macOS adapter runtime tests and clean packaging checks remain unverified. The pinned source submodule has been added with approval. The owned video-only adapter has a Windows build recipe and verified staging inputs, but linking and the runtime probe still require authorization for the pinned FFmpeg 7.1.1 headers and Windows release decoder DLLs. The native macOS relink-kit staging is a scaffold, not a validated release.
