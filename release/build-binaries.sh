#!/bin/sh
# Build zm2's own programs from this repository into $1 (arm64 Debian bookworm with gcc, make, git,
# cmake, pkg-config, libasound2-dev). Used by the Mac build; works the same on a player.
set -e
OUT=${1:?output dir}; R=$(cd "$(dirname "$0")/.." && pwd); mkdir -p $OUT
CC=${CC:-gcc}; T=$(mktemp -d)
AS=${ALSA_STATIC:-/opt/alsa-static}   # static alsa-lib (Debian has no libasound.a)
$CC -O2 -static -o $OUT/zm2-batd $R/system/zm2-batd.c
$CC -O2 -static -o $OUT/zm2-slot $R/system/zm2-slot.c
$CC -O2 -shared -fPIC -o $OUT/zm2-novol.so $R/system/zm2-novol.c
$CC -O2 -shared -fPIC -o $OUT/zm2-alsa.so $R/system/zm2-alsa.c -ldl
$CC -O2 -Wall -o $OUT/zm2-usbdac $R/system/zm2-usbdac.c -lasound
$CC -O2 -Wall -shared -fPIC -DPIC -o $OUT/libasound_module_pcm_zm2route.so $R/system/zm2-route.c -lasound
$CC -O3 -mcpu=cortex-a53 -o $OUT/zm2-dsp $R/engine/zm2-dsp.c -lasound -lm -lpthread -ldl   # dynamic, like the player-built v2.0 one
# UI: LVGL 9.2.2 next to the sources, linked statically
cp -r $R/ui $T/ui; git clone -q --depth 1 -b v9.2.2 https://github.com/lvgl/lvgl.git $T/ui/lvgl
make -s -C $T/ui -j$(nproc) CC=$CC SYS=$AS zm2-ui; cp $T/ui/zm2-ui $OUT/
# dsee-helper links against Android's bionic, which is not in the repository: dsee/build.sh when bionic's libc.so and
# libdl.so are in dsee/bionic, otherwise the binary from an earlier build ($DSEE_HELPER, kept by the Mac build's init)
if [ -e $R/dsee/bionic/libc.so ]; then (cd $T && cp -r $R/dsee d && sed -i "s/aarch64-linux-gnu-gcc/$CC/" d/build.sh && sh d/build.sh >/dev/null && cp d/dsee-helper $OUT/)
else install -m755 ${DSEE_HELPER:?no bionic in dsee/bionic and no DSEE_HELPER} $OUT/dsee-helper; fi
sh $R/release/build-shim.sh $OUT
rm -rf $T; ls -la $OUT
