# Linux 6.12 for the ZM2 (work in progress)

Moving the ZM2 from Sony's 5.4 kernel to NXP's lf-6.12.y (linux-imx 6.12.49).

The test path changes nothing on the eMMC: the running 5.4 kernel (built with `CONFIG_KEXEC`) loads 6.12 with
kexec. A reboot or power-off brings back 5.4. The kernel log of the test boot is kept in Sony's 64 KiB pmem area
(ramoops), so a crash can be read from 5.4 afterwards via `/dev/pmem0`.

## Status

| Step | State |
|---|---|
| 5.4 with kexec on boot_b | done |
| 6.12 boots to the Debian system on the microSD | done |
| microSD, eMMC, USB network, watchdog, 4 CPUs, ramoops | working |
| CPU frequency scaling (1.2/1.6/1.8 GHz, schedutil), PMIC (CPU rail only) | done: idles at 0.85 V vs 0.95 V on 5.4 |
| Side buttons, hold switch, power key (gpio-keys / snvs-powerkey, names the UI expects) | done; power key needs `0001-snvs_pwrkey-trusty-snvs.patch` |
| Display: LCDIF1 + MIPI-DSI + ST7703 (`panel-sony-icx1298.c`, port of Sony's driver), PWM backlight | driver up, UI renders; panel output being confirmed |
| Touch (mainline cyttsp5 + `0002-cyttsp5-sentinel-and-sysinfo.patch`) | works (5 points, 720x1280, sensor flipped 180° in DT) |
| Wi-Fi: QCA9377 SDIO with mainline `ath10k_sdio` (modules), linux-firmware `firmware-sdio-5.bin` + Sony `bdwlan30.bin` as `board.bin` | works: 5 GHz, same network setup as 5.4 |
| Audio (cxd3778gf, SAI, FPGA) | todo, the hard part |
| Battery gauge (`lc709204-zm2.c`, port of Sony's driver) | works: capacity, voltage, temperature, status |
| Charger (BQ25898) | no driver needed for now: it keeps Sony's settings (1.98 A, 4.32 V, watchdog off) |
| USB-C controller (fusb307) | todo |

## Lessons so far

- The hardware watchdog keeps running across kexec. `zm2-kexec-test` raises systemd's timeout to 128 s first.
- NXP's busfreq, HDMI/media/VPU/GPU blocks, the audio-domain mailbox and CAAM must be off: one of them hangs
  the chip or raises an SError on this board.

- The card's ext4 must not have the `orphan_file` feature (e2fsprogs 1.47 turns it on by default). 6.12 sets the
  `orphan_present` flag while it runs, and if it is cut off uncleanly, 5.4 refuses to mount the card read-write
  and stays in the RAM rescue system. Fix: `e2fsck -fy` then `tune2fs -O ^orphan_file` on the card.
  `release/build-stage3.sh` now creates the filesystem without it.

- Power key: the SNVS low-power registers belong to Trusty. Without the Trusty SNVS calls (`sony,trusty-snvs`)
  a short press leaves the power-off request pending and the chip cuts power.
- Touch: mainline cyttsp5 treated the controller's reset sentinel as a command reply, so later replies arrived
  one command late (zero HID descriptor / zero sysinfo, every touch dropped). The patch fixes that.

- Wi-Fi firmware on the card: `/lib/firmware/ath10k/QCA9377/hw1.0/firmware-sdio-5.bin` (linux-firmware) and
  `board.bin` (copy of Sony's `/lib/firmware/bdwlan30.bin`). ath10k is built as modules (ATH_COMMON, ATH10K,
  ATH10K_SDIO =m) so it loads after the card's root filesystem is mounted.
- `zm2-kmods` must only act on 5.4 kernels: a 6.12 build number matching an old 5.4 build installed that
  build's 5.4 modules and broke Wi-Fi on the next 5.4 boot (fixed).

## Build

```
git clone --depth 1 -b lf-6.12.y https://github.com/nxp-imx/linux-imx
cp imx8mp-zm2.dts linux-imx/arch/arm64/boot/dts/freescale/
echo 'dtb-$(CONFIG_ARCH_MXC) += imx8mp-zm2.dtb' >> linux-imx/arch/arm64/boot/dts/freescale/Makefile
make -C linux-imx O=out ARCH=arm64 imx_v8_defconfig
cp panel-sony-icx1298.c linux-imx/drivers/gpu/drm/panel/   # plus Kconfig/Makefile entries (DRM_PANEL_SONY_ICX1298)
cp lc709204-zm2.c linux-imx/drivers/power/supply/   # plus Kconfig/Makefile entries (BATTERY_LC709204_ZM2)
# then enable, as built-in: DRM_PANEL_SONY_ICX1298 TOUCHSCREEN_CYTTSP5 BATTERY_LC709204_ZM2 IP_NF_IPTABLES IP_NF_FILTER IP_NF_TARGET_REJECT USB_DWC3 USB_DWC3_IMX8MP PHY_FSL_IMX8MQ_USB USB_CONFIGFS_ECM
#   MMC_SDHCI_ESDHC_IMX EXT4_FS PSTORE_RAM IMX2_WDT KEXEC CPU_FREQ_DEFAULT_GOV_SCHEDUTIL; LOCALVERSION="-zm2"
make -C linux-imx O=out ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- Image freescale/imx8mp-zm2.dtb
```

On the player: `zm2-kexec-test Image imx8mp-zm2.dtb initramfs.cpio.gz`
