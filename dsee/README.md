# DSEE Ultimate on Linux

The player runs **Sony's own, unmodified** DSEE Ultimate library (`libIzmEffectProcessor.so`) inside a minimal Android 11
runtime sandbox (a chroot made from read-only copies of the player's own `system_a` / `vendor_a` partitions).
`dsee-helper` is a small bionic program that loads the library, feeds it audio from `zm2-dsp` and returns the result.
Nothing of Sony's is in this repository: `fetch-from-device.sh` copies what is needed from **your** player.

| File | Purpose |
|---|---|
| `helper.c`, `start.S` | dsee-helper source (built without the NDK, see `build.sh`) |
| `sandbox/assemble.sh`, `sandbox/lpls.py` | Copy `system_a` and `vendor_a` out of the Android `super` partition |
| `sandbox/sandbox-up.sh`, `sandbox/run-android` | Mount the images under `/opt/zm2-android` and run a bionic program there |
| `fetch-from-device.sh` | Run on the player once: builds the sandbox images, extracts the runtime APEX, copies firmware and DAC tables |
| `../docs/dsee-interop-notes.md` | How the library is called (interface only) |

Interoperability only: the library is called as shipped. It is not modified, reimplemented or redistributed.
