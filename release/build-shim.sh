#!/bin/sh
# Build the PulseAudio-to-ALSA shim Soloist plays through (foonerd/alsa_soloist_connect, MIT) with zm2's patch
# (raw S32 output when the device has no float; float to S32 scaled by exactly 2^31, so 16/24-bit stays bit-exact).
# Needs git, cmake, gcc, pkg-config, libasound2-dev. Output: $1/libpulse.so.0
set -e
OUT=${1:?output dir}; REF=b39e14b95d537a55a942166667d0ad737b2d8873
R=$(cd "$(dirname "$0")/.." && pwd); T=$(mktemp -d)
git clone -q https://github.com/foonerd/alsa_soloist_connect.git $T/src
git -C $T/src checkout -q $REF
git -C $T/src apply $R/endpoints/soloist-shim/zm2.patch
cmake -S $T/src/shim -B $T/b >/dev/null && cmake --build $T/b -j2 >/dev/null
mkdir -p $OUT; cp -L $(find $T/b -name 'libpulse.so.0*' -type f | head -1) $OUT/libpulse.so.0; chmod 755 $OUT/libpulse.so.0
rm -rf $T; echo "shim: $OUT/libpulse.so.0 ($REF + zm2.patch)"
