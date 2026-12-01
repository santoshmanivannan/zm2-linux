#!/bin/sh
# Copy each logical partition (all its extents, in order) out of Android super into an image file
cd ${ZM2_ANDROID:-/root/android}
python3 "$(dirname "$(readlink -f "$0")")/lpls.py" /dev/mmcblk2p10 | grep -E "^(system_a|vendor_a) " | while read name exts; do
  rm -f $name.img
  for e in $exts; do off=${e%%:*}; sz=${e##*:}
    dd if=/dev/mmcblk2p10 bs=4096 skip=$((off/4096)) count=$((sz/4096)) 2>/dev/null >> $name.img
  done
  echo $name $(stat -c %s $name.img)
done
echo ASSEMBLED
