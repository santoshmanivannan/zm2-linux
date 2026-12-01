# Kernel

Base: Sony's published GPL kernel source for the NW-WM1ZM2 (`wm1zm2_kernel_src.tar.gz`, i.MX8MP, Linux 5.4.233),
from Sony's open source download page for this model.

| Patch | Purpose |
|---|---|
| 0001 | Restores upstream netfilter files that collide by case (lost when the tarball was made on a case-insensitive file system) |
| 0002 | Adds Sony's GPL panel (ST7703), backlight (LM3630A, PWM) and hold-switch drivers from the same GPL package, built in |
| 0003 | Build fixes: duplicate `mxsfb_fb_create`, missing `imx_lpa_is_enabled` |
| 0004 | fsl_sai: send DSD MSB-first (standard ALSA DSD). Without it DSD plays as hiss. Module parameter `zm2_dsd_msb_first` |
| 0005 | cxd3778gf: `Master Playback Volume` ALSA control, volume limit, optional soft start (`zm2_soft_ms`, set to 0 at boot) |
| 0006 | bq25898: Direct DC (`zm2_direct_dc` sysfs: stop charging, run from USB) |

Build (aarch64 cross toolchain, GCC 13 needs the relaxed warnings):

```sh
tar xzf wm1zm2_kernel_src.tar.gz && cd nxp-opensource/kernel_imx
for p in /path/to/zm2-linux/kernel/patches/*.patch; do patch -p1 < "$p"; done
mkdir -p ../out && cp /path/to/zm2-linux/kernel/config ../out/.config
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- O=../out olddefconfig
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- O=../out -j$(nproc) Image modules \
  KCFLAGS="-Wno-error=incompatible-pointer-types -Wno-error=int-conversion -Wno-error=implicit-function-declaration"
```

Pack (header v3; the device tree and base command line come from the unchanged `vendor_boot`):

```sh
python3 mkbootimg_v3.py --kernel ../out/arch/arm64/boot/Image --ramdisk initramfs.cpio.gz \
  --cmdline "$(cat cmdline.txt)" -o boot.img
```

The bootloader joins its own command line to ours without a space (`buildvariant=user` + our first word), so our first parameter is swallowed. Start `cmdline.txt` with a throwaway word if you add anything that matters at the front.
`isolcpus` / `nohz_full` / `CONFIG_NO_HZ_FULL` were tried and hung the board at boot; do not add them.
