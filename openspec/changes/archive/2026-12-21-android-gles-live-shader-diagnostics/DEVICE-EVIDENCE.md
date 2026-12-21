# Public fixture acceptance

The repository's GLES fixture exercised the live session on an ARM64 Android
device with OpenGL ES 3.2. `live-list` found the drawing program and its fragment
digest without building any replacements. Solid, tint, UV, UV density and program
ID each produced a replacement and a screenshot. Clear restored the original
fixture pixels, and stop restored device state.

Both direct array and indexed triangle draws returned two assembled triangles,
one subpixel triangle, two tile overlaps and a peak tile count of one. The
subpixel triangle crosses a tile boundary between pixel-center rows. The complete
4 × 4 tile grid and totals matched the exact saved-draw reference on both paths.
The fixture checks also cover a density request while shader rules are active.

Build and install the [repository fixture](../../../../tests/gles_apk/README.md),
then run the acceptance script with the built or bundled CLI and a connected
device. Use `--tools` when the CLI needs a development agent override.

```powershell
python scripts/gles_live_acceptance.py --cli build/Release/gfxrecon-cli.exe --serial SERIAL --out build/gles-live-check
```
