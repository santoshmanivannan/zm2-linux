# Building the release image

The card image is built on a ZM2 that already runs zm2-linux on Linux 6.18 (it is a native arm64 Debian system; the
kernel module tree of the running kernel goes into the image):

1. Copy this repository to `/root/rel/stage/repo` and the built binaries (`zm2-ui`, `zm2-dsp`, `zm2-batd`, `zm2-slot`, `zm2-novol.so`) to `/root/rel/stage/relbin`,
   and build Soloist's audio shim into it: `sh release/build-shim.sh /root/rel/stage/relbin`.
2. `build-stage1.sh`: debootstrap a clean bookworm arm64 root in `/root/rel/rootfs`.
3. `build-stage2.sh`: packages, AirPlay 2 built from source, zm2 programs and services, then scrub (no SSH host keys, no machine id, root locked, no Wi-Fi or Spotify credentials).
   Later releases where only zm2's own files changed can run `build-refresh.sh` on the existing stage-2 root instead.
4. `build-stage3.sh`: pack into `zm2-linux-card.img` (one ext4 partition labelled `ZM2ROOT`).

5. Boot images, from the kernel kit in `/boot/zm2-618` (see `kernel618/README.md`):
   `cd /boot/zm2-618 && python3 make-direct-boot.py Image initramfs.cpio.lz4 imx8mp-icx1298-coldboot.dtb cmdline-direct /root/rel --release`,
   then publish `boot-618.img` as `boot.img` and `dtbo-618.img` as `dtbo.img`. Users flash `boot_b` and `dtbo_b`;
   the bootloader takes the device tree from `dtbo`, so `vendor_boot` stays Sony's and is never touched.

Nothing from Sony and no vendor endpoint binaries go into the image. On first boot `zm2-firstboot` grows the card, copies
Sony's firmware (Wi-Fi calibration, DAC and FPGA firmware), DAC tables and the DSEE sandbox images from the player's own
Android partitions, and restarts once so the Wi-Fi and DAC drivers load with them. `boot.img` is Linux 6.18 (NXP
lf-6.18 with Capstan's patches and ours, see `kernel618/`) with a busybox-only initramfs; `dtbo.img` holds the 6.18
device tree only.

## Building on a Mac (Apple silicon)

The same steps run in a native arm64 Debian container (Docker or OrbStack), with no card swaps and no load on the player.
The root filesystem stays in the Docker volume `zm2rel` (case-sensitive ext4), never on the Mac's own disk.

1. One time, from a full archive of a player's root filesystem that holds `/root/rel/rootfs` (a finished stage 2),
   `/boot/zm2-618` and the kernel's module tree: `sh release/mac/build.sh init ZM2_TOOLS ZM2_TOOLS/path/to/rootfs.tar`
2. Each release: `sh release/mac/build.sh build ZM2_TOOLS`. It builds every zm2 program from this repository
   (`release/build-binaries.sh`), refreshes the root, packs the card image, makes `boot.img` and `dtbo.img` from the kit
   and writes them with `SHA256SUMS` to `ZM2_TOOLS/release-out`.
