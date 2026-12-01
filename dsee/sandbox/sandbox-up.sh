#!/bin/sh
# Android 11 runtime sandbox for Sony libraries (read-only images copied from the Android side)
A=/root/android; R=/opt/zm2-android
mkdir -p $A/mnt_system_a $A/mnt_vendor_a $A/mnt_rt $R/apex/com.android.runtime $R/system $R/vendor $R/dev $R/proc $R/tmp $R/bin
mountpoint -q $A/mnt_system_a || mount -o loop,ro $A/system_a.img $A/mnt_system_a
mountpoint -q $A/mnt_vendor_a || mount -o loop,ro $A/vendor_a.img $A/mnt_vendor_a
mountpoint -q $A/mnt_rt || mount -o loop,ro $A/rt/apex_payload.img $A/mnt_rt
mountpoint -q $R/system || mount --bind $A/mnt_system_a/system $R/system
mountpoint -q $R/vendor || mount --bind $A/mnt_vendor_a $R/vendor
mountpoint -q $R/apex/com.android.runtime || mount --bind $A/mnt_rt $R/apex/com.android.runtime
mountpoint -q $R/dev || mount --bind /dev $R/dev
mountpoint -q $R/proc || mount -t proc proc $R/proc
