#!/bin/sh
# Build dsee-helper (bionic, arm64) without the Android NDK.
# Needs bionic's libc.so and libdl.so to link against: copy them from the player's sandbox
# (/opt/zm2-android/apex/com.android.runtime/lib64/bionic/) into ./bionic first.
set -e; cd "$(dirname "$0")"
aarch64-linux-gnu-gcc -O2 -fPIE -pie -nostdlib -nostartfiles -fno-stack-protector -ffreestanding \
  -Wl,--dynamic-linker=/system/bin/linker64 -Wl,-z,noexecstack -Wl,--allow-shlib-undefined \
  start.S helper.c -Lbionic -l:libc.so -l:libdl.so -o dsee-helper
echo "copy dsee-helper to /opt/zm2-android/bin/ on the player"
