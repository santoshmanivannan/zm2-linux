# Out-of-tree modules

Build against the patched kernel tree (`O=` your kernel build directory).

| Module | Source | Change |
|---|---|---|
| `aloop2/` (`snd-aloop`) | Linux v5.10 `sound/drivers/aloop.c`, backported to 5.4 | Advances the loopback by elapsed DAC time when loaded with `timer_source=imxaudiocxd3778.0.0`, so the DSP path is clocked by the DAC |
| `qcacld/` (`wlan.ko`) | Sony GPL package: `vendor/nxp-opensource/kernel_imx/drivers/net/wireless/qcacld-2.0` | `qcacld-zm2.patch`, build flags in `build.sh` |
| `touch/` (`cyttsp5`, `touchscreen`) | Sony GPL package: `vendor/sony/drivers/drivers/input/touchscreen` | Built out of tree with `touch/Kbuild` |

```sh
make -C <kernel_imx> O=<kernel out> M=$PWD/aloop2 ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules
```

Modules are installed per kernel build under `/usr/local/lib/zm2/kmods/<build number>/`; `zm2-kmods` picks the set
that matches the running kernel, so an old kernel keeps working with its own modules.
