# Linux 6.18 for the ZM2

The ZM2 Linux 6.18 kernel is NXP's `lf-6.18.37-2.1.0` with the **Capstan** kernel patch series by z1d0v
([github.com/z1d0v/capstan](https://github.com/z1d0v/capstan), `kernel/patches`, GPL-2.0) and two ZM2 Linux
patches on top. Capstan's series carries the hardware work, including Sony's audio drivers ported to 6.18;
credit for it goes to its author. The earlier independent 6.12 bring-up is kept in `../kernel6` for reference.

## Status on the NW-WM1ZM2 (Dec 2026)

| Part | State |
|---|---|
| Boot, microSD Debian root, USB network, SSH | works |
| Screen, backlight, touch, buttons, power key | works |
| Wi-Fi (ath10k_sdio, QCA9377) | works |
| Battery gauge, BQ25898 charger, USB-C (tcpm) | drivers load; battery reads correctly, charging |
| Power modes (Battery, Care, Direct DC) | work: Capstan's charger has `care_mode` and `direct_dc` (our 5.4 name is `zm2_direct_dc`); `zm2ctl` and `zm2-topup` use whichever exists |
| CPU scaling 1.2/1.6/1.8 GHz | works |
| Sony DAC card (`imx-audio-cxd3778gf`, card 0) | PCM 44.1-384 kHz and DSD64/128/256 play (digital silence, volume 0) |
| PCM 705.6 / 768 kHz | fails with an I/O error, same as 5.4 (the player's spec is 384 kHz PCM, DSD256) |
| `zm2-volume-limit` | works: patch 0003 ports the volume cap, soft start and "Master Playback Volume" to Capstan's cxd3778gf driver |
| Listening test | Spotify and AirPlay play through the 4.4 mm output (Dec 7 2026) |
| CPU while playing Spotify with DSEE | 8.1% of 4 cores at 1.2 GHz, against 10.3% at 1.6 GHz on 5.4 (same track, 20 ms blocks) |
| Loopback (sources -> zm2-dsp) | DAC-clocked; 6.18 requires both ends to use the DAC's block length, so every source runs in 20 ms blocks (`zm2-alsa.so`, `ZM2_ALSA_PERIOD_MS=20`) |
| Boot timing | UI waits for the framebuffer and DAC card (display and audio are modules on 6.18); UI up 6 s after 6.18 starts |
| Default boot | **direct from Sony's bootloader** (Dec 7 2026): `boot_b` = 6.18 Image + LZ4-legacy initramfs, `dtbo_b` and the device-tree block of `vendor_boot_b` = Capstan's cold-boot tree (M7 started by the bootloader, `clk_imx8mp.mcore_booted=1`, RPMsg audio channel up). Built by `make-direct-boot.py`, command line `cmdline-direct`. UI 5.5 s after the kernel starts. If 6.18 fails, the bootloader falls back to Android after its tries; restore slot B with fastboot. The kexec path used during bring-up (5.4 in `boot_b` handing over with `zm2-boot618`) was removed on Dec 8 2026 |
| Power | unused clocks and power domains switched off (no `clk_ignore_unused`/`pd_ignore_unused`); GPU idles off via its driver; Bluetooth and accelerometer drivers never load |

## ZM2 Linux additions

| File | What |
|---|---|
| `patches/0001-Input-cyttsp5-...` | touch: ignore the controller's reset sentinel except after launch-app, clear stale replies, retry sysinfo (without it touch fails at random boots) |
| `patches/0002-arm64-dts-...` | backlight node named `pwm_backlight` as on Sony's tree (our scripts use that path) |
| `patches/0004-power-bq25898_icx-...` | charging and Direct DC keep a 1.5 A / 3 A USB-C offer when a dock suspends the idle USB link (`zm2_ignore_usb_suspend`, default on) |
| `patches/0003-ASoC-cxd3778gf-...` | volume cap (`zm2_volume_limit`), optional soft start and a standard "Master Playback Volume" for Roon, AirPlay, NAA and MPD |
| `zm2.fragment` | on top of `capstan618.fragment`: version tag, iptables, /proc/kcore, schedutil, tickless core 3 (`NO_HZ_FULL`, `RCU_NOCB_CPU`), SDMA firmware dir |

Boot parameter: `snd.slots=imx_cxd3778gf` keeps the DAC at ALSA card 0 (the microphone card otherwise
registers first), which the rest of ZM2 Linux expects (`hw:0,0`).

## Build

```sh
git clone https://github.com/z1d0v/capstan
capstan/kernel/fetch-and-apply.sh linux-imx          # NXP lf-6.18.37-2.1.0 + 60 Capstan patches
git -C linux-imx am $PWD/patches/*.patch             # ZM2 Linux additions
mkdir -p fw/imx/sdma && cp <linux-firmware>/imx/sdma/sdma-imx7d.bin fw/imx/sdma/
# set CONFIG_EXTRA_FIRMWARE_DIR in zm2.fragment to that fw directory, then:
KCONFIG_CONFIG=kobj/.config ARCH=arm64 linux-imx/scripts/kconfig/merge_config.sh -O kobj -m \
  linux-imx/arch/arm64/configs/imx_v8_defconfig capstan/kernel/config/capstan618.fragment zm2.fragment
make -C linux-imx O=../kobj ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
make -C linux-imx O=../kobj ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j$(nproc) \
  Image freescale/imx8mp-icx1298-coldboot.dtb modules
```

Install the modules on the card (`modules_install INSTALL_MOD_PATH=... INSTALL_MOD_STRIP=1`), recompress the
initramfs as LZ4 legacy (`zcat initramfs.cpio.gz | lz4 -l -12 > initramfs.cpio.lz4`), copy `Image`,
`initramfs.cpio.lz4`, `imx8mp-icx1298-coldboot.dtb`, `cmdline-direct`, `make-direct-boot.py` and
`../kernel/mkbootimg_v3.py` to `/boot/zm2-618/` on the card, and on the player run

```
python3 make-direct-boot.py Image initramfs.cpio.lz4 imx8mp-icx1298-coldboot.dtb cmdline-direct out
```

It reads the player's own `dtbo_b` and `vendor_boot_b` and writes `out/boot-618.img`, `out/dtbo-618.img` and
`out/vendor_boot-618.img` for `boot_b`, `dtbo_b` and `vendor_boot_b`. Keep a copy of those three partitions first.
