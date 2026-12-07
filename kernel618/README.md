# Linux 6.18 for the ZM2

The ZM2 Linux 6.18 kernel is NXP's `lf-6.18.37-2.1.0` with the **Capstan** kernel patch series by z1d0v
([github.com/z1d0v/capstan](https://github.com/z1d0v/capstan), `kernel/patches`, GPL-2.0) and two ZM2 Linux
patches on top. Capstan's series carries the hardware work, including Sony's audio drivers ported to 6.18;
credit for it goes to its author. The earlier independent 6.12 bring-up is kept in `../kernel6` for reference.

## Status on the NW-WM1ZM2 (kexec from Sony's 5.4, Dec 6 2026)

| Part | State |
|---|---|
| Boot, microSD Debian root, USB network, SSH | works |
| Screen, backlight, touch, buttons, power key | works |
| Wi-Fi (ath10k_sdio, QCA9377) | works |
| Battery gauge, BQ25898 charger, USB-C (tcpm) | drivers load; battery reads 100%, charging |
| CPU scaling 1.2/1.6/1.8 GHz | works |
| Sony DAC card (`imx-audio-cxd3778gf`, card 0) | PCM 44.1-384 kHz and DSD64/128/256 play (digital silence, volume 0) |
| PCM 705.6 / 768 kHz | fails with an I/O error (not yet compared with 5.4) |
| `zm2-volume-limit` | fails: its module parameter comes from ZM2 Linux's 5.4 cxd3778gf change, not ported yet |
| Listening test | Spotify plays through the 4.4 mm output (Dec 7 2026) |
| Loopback (Soloist -> zm2-dsp) | 6.18 refuses a DAC-clocked loopback whose period differs from the DAC's; on 6.18 it runs on the system timer (`zm2-aloop.conf`) |
| Boot timing | UI waits for the framebuffer and DAC card (display and audio are modules on 6.18) |

## ZM2 Linux additions

| File | What |
|---|---|
| `patches/0001-Input-cyttsp5-...` | touch: ignore the controller's reset sentinel except after launch-app, clear stale replies, retry sysinfo (without it touch fails at random boots) |
| `patches/0002-arm64-dts-...` | backlight node named `pwm_backlight` as on Sony's tree (our scripts use that path) |
| `zm2.fragment` | on top of `capstan618.fragment`: version tag, iptables, /proc/kcore, schedutil, SDMA firmware dir |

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
  Image freescale/imx8mp-icx1298.dtb modules
```

Install the modules on the card (`modules_install INSTALL_MOD_PATH=... INSTALL_MOD_STRIP=1`), then from the
running 5.4 system:
`zm2-kexec-test Image imx8mp-icx1298.dtb initramfs.cpio.gz` (see `../kernel6/zm2-kexec-test`; add
`snd.slots=imx_cxd3778gf` to its command line).
