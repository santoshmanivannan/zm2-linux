#!/bin/sh
# Run ON THE PLAYER (Linux side, as root) once after installing the card system.
# Copies, from this player's own Android partitions, what the Linux side needs:
#   - system_a / vendor_a images for the DSEE sandbox (/root/android)
#   - the Android runtime APEX payload (bionic linker and libc)
#   - Wi-Fi / DAC / DSD-FPGA firmware (/lib/firmware) and Sony's DAC tables (/usr/share/audio_dac)
# Nothing here leaves the device. Untested on a clean install; read before running.
set -e
SUPER=$(readlink -f /dev/disk/by-partlabel/super 2>/dev/null || echo /dev/mmcblk2p10)
A=/root/android; mkdir -p $A/rt; cd $A
cp "$(dirname "$0")/sandbox/lpls.py" /root/lpls.py
sh "$(dirname "$0")/sandbox/assemble.sh"                    # writes system_a.img, vendor_a.img
mkdir -p /mnt/zm2s /mnt/zm2v
mount -o loop,ro system_a.img /mnt/zm2s; mount -o loop,ro vendor_a.img /mnt/zm2v
APEX=$(find /mnt/zm2s -name 'com.android.runtime*.apex' | head -1)
unzip -p "$APEX" apex_payload.img > rt/apex_payload.img
mkdir -p /lib/firmware /usr/share/audio_dac
cp -a /mnt/zm2v/firmware/. /lib/firmware/
for t in ov_1298.tbl ov_dsd_1298.tbl tc_1298.tbl; do f=$(find /mnt/zm2v -name $t | head -1); [ -n "$f" ] && cp "$f" /usr/share/audio_dac/; done
umount /mnt/zm2s /mnt/zm2v
install -m755 "$(dirname "$0")/sandbox/sandbox-up.sh" "$(dirname "$0")/sandbox/run-android" $A/
$A/sandbox-up.sh
ls /opt/zm2-android/vendor/lib64/libIzmEffectProcessor.so && echo "DSEE library present"
ls /usr/share/audio_dac
