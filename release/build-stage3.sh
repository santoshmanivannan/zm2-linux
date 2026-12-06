#!/bin/sh
# zm2-linux release, stage 3: pack /root/rel/rootfs into a card image (one ext4 partition, label ZM2ROOT)
set -e
RF=/root/rel/rootfs; IMG=/root/rel/zm2-linux-card.img
USED=$(du -sm $RF | cut -f1); SZ=$(( USED * 13 / 10 + 400 ))   # MiB with headroom; first boot grows it to the card
[ -f $IMG ] && rm -f $IMG
truncate -s $(( SZ + 1 ))M $IMG
echo 'start=2048, type=83' | sfdisk -q $IMG
mke2fs -q -t ext4 -O ^orphan_file -L ZM2ROOT -E offset=1048576 -d $RF -m 1 $IMG ${SZ}M
sync; ls -l $IMG; echo STAGE3_DONE
