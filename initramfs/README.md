# initramfs

`init` mounts the microSD card labelled `ZM2ROOT` and switches to it. It counts boot attempts on the card
(`/.zm2-boot-attempt`); after two failures it stays in a RAM rescue system with a USB network link
(`telnet 172.16.42.1`, no password, reachable only over the USB cable). A successful boot clears the counter
(`zm2-boot-ok.service`) and refreshes the bootloader's slot B retry count.

To build the cpio, create this tree and pack it with `find . | cpio -o -H newc | gzip > ../initramfs.cpio.gz`:

| Path | Source |
|---|---|
| `/init` | this directory |
| `/bin/busybox` + applet links | Debian `busybox-static` (arm64) |
| `/lib/firmware/*` | the player's own `/vendor/firmware` (Wi-Fi, DAC microcode, DSD FPGA). Copied by `dsee/fetch-from-device.sh` |
| `/dev`, `/proc`, `/sys`, `/tmp` | empty directories |

Nothing from Sony is in this repository; the firmware comes from your unit.
