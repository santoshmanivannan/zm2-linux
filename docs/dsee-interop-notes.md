# DSEE Ultimate: interface notes

How `dsee/helper.c` calls Sony's library. Interface only: the library is used as shipped on the player and is not
modified, reimplemented or redistributed.

## Runtime
- Sony's Android 11 runtime runs on the Linux kernel inside a chroot (`/opt/zm2-android`) built from read-only copies of
  the player's own `system_a` and `vendor_a` partitions plus the `com.android.runtime` APEX payload (bionic linker and libc).
- `libIzmEffectProcessor.so` (vendor) is loaded with `dlopen` by a bionic program built without the NDK
  (`start.S` hands the stack to `__libc_init`).
- The DSX model and its config come from the vendor partition (`/vendor/etc/DseeAi_*.bin` / `.dcfg`); the dynamic range
  stage uses the `Drangepara*.bin` files from the same place.

## DSX (high-frequency / bit-depth restoration)
- `EffectInitDPFDSX(&unit{w1,w2}, w1, >=0x13d2c8, w2, >=0x30000)` with two caller-allocated work areas.
- `EffectSetParamDPFDSX(&unit, param, 0xeaa8, 1)`: param = 18 int32 header + the 60000-byte model.
  Header: `[0]=3 [1]=channels [2]=in fs [3]=out fs (1x/2x/4x) [4]=codec [5]=codec fs or -1 [6]=vbr or -1 [7]=kbps or -1
  [8..10]=dcfg[0..2] [11]=0 [12,13]=dcfg[3,4] [14..17]=0`.
  Codec values used: 16 lossless, 3 AAC, 2 MP3, -1 unknown.
- `EffectExecuteDPFDSX(&unit, &io)`: io is a 648-byte block with planar float (+-1.0) input and output pointers, channel
  count, frame count, bit depth and sample rate. 64 frames in give 256 out at 4x.

## DRX (dynamic range restoration)
- `EffectInitDPFDRX` with work areas of at least 0x10c2b0 and 0x8bd0 bytes.
- `EffectSetParamDPFDRX` with `{fs, codec (0 lossless, 2 AAC, 3 MP3), bitrate, source bits}` followed by a Drangepara file.
- `EffectExecuteDPFDRX` takes exactly 1024 frames, 2 channels.

## Observed behaviour
- Codec "unknown" behaves like MP3 192 (strong rebuild from about 15 kHz). Lossless is gentle.
- Processing time on one Cortex-A53 core at 1.2 GHz: about 6 ms per 23 ms block at 4x, 44.1 kHz in.
