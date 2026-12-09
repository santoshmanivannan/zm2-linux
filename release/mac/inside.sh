#!/bin/sh
# Runs inside the build container. /root/rel is a Docker volume (ext4 in the VM, case-sensitive),
# /host is zm2-tools on the Mac, /repo is this repository.
set -e
REL=/root/rel; OUT=/host/release-out; KVER=$(cat $REL/kver)
[ -d $REL/rootfs/usr ] || { echo "no stage-2 base: run 'build.sh init' first"; exit 1; }
rm -rf $REL/stage/repo; mkdir -p $REL/stage; cp -a /repo $REL/stage/repo; rm -rf $REL/stage/repo/.git
echo "== binaries"; DSEE_HELPER=$REL/prebuilt/dsee-helper sh $REL/stage/repo/release/build-binaries.sh $REL/stage/relbin
echo "== refresh"; ZM2_KVER=$KVER ZM2_MODULES=$REL/modules/$KVER sh $REL/stage/repo/release/build-refresh.sh
echo "== pack"; sh $REL/stage/repo/release/build-stage3.sh
echo "== boot images"
K=$REL/kit; [ -e $K/dtbo-template.img ] || cp /host/release-v2.0/dtbo-618.img $K/dtbo-template.img   # table layout of Sony's dtbo, from our own v2.0 dtbo
export ZM2_DTBO_TEMPLATE=$K/dtbo-template.img; cp $REL/stage/repo/kernel618/cmdline-direct $REL/stage/repo/kernel618/make-direct-boot.py $K/
(cd $K && python3 make-direct-boot.py Image initramfs.cpio.lz4 imx8mp-icx1298-coldboot.dtb cmdline-direct $REL --release)
rm -f $REL/vendor_boot-618.img
echo "== compress"; rm -f $REL/zm2-linux-card.img.xz; xz -T0 -6 -k $REL/zm2-linux-card.img
mkdir -p $OUT; cp $REL/zm2-linux-card.img.xz $OUT/; cp $REL/boot-618.img $OUT/boot.img; cp $REL/dtbo-618.img $OUT/dtbo.img
(cd $OUT && sha256sum zm2-linux-card.img.xz boot.img dtbo.img > SHA256SUMS && cat SHA256SUMS)
echo BUILD_DONE
