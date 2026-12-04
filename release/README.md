# Building the release image

The card image is built on a ZM2 that already runs zm2-linux (it is a native arm64 Debian system):

1. Copy this repository to `/root/rel/stage/repo` and the built binaries (`zm2-ui`, `zm2-dsp`, `zm2-batd`, `zm2-slot`, `zm2-novol.so`) to `/root/rel/stage/relbin`.
2. `build-stage1.sh`: debootstrap a clean bookworm arm64 root in `/root/rel/rootfs`.
3. `build-stage2.sh`: packages, AirPlay 2 built from source, zm2 programs and services, then scrub (no SSH host keys, no machine id, root locked, no Wi-Fi or Spotify credentials).
   Later releases where only zm2's own files changed can run `build-refresh.sh` on the existing stage-2 root instead.
4. `build-stage3.sh`: pack into `zm2-linux-card.img` (one ext4 partition labelled `ZM2ROOT`).

Nothing from Sony and no vendor endpoint binaries go into the image. On first boot `zm2-firstboot` grows the card and copies
Sony's firmware, DAC tables and the DSEE sandbox images from the player's own Android partitions. `boot.img` is the
kernel from `kernel/` with a busybox-only initramfs.
