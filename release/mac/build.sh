#!/bin/sh
# Build the release card image on a Mac with Apple silicon (Docker or OrbStack).
#   sh release/mac/build.sh init ZM2_TOOLS ARCHIVE.tar   one time: stage-2 base, kernel kit and modules from a player's archive
#   sh release/mac/build.sh kernel ZM2_TOOLS             Linux 6.18 Image, dtb and modules into the build volume
#   sh release/mac/build.sh build ZM2_TOOLS              card image, boot.img, dtbo.img into ZM2_TOOLS/release-out
# The rootfs lives in the Docker volume zm2rel, never on the Mac's (case-insensitive) disk.
set -e
CMD=${1:?init or build}; TOOLS=$(cd "${2:?zm2-tools folder}" && pwd); REPO=$(cd "$(dirname "$0")/../.." && pwd)
docker build -q -t zm2-build "$REPO/release/mac" >/dev/null
docker volume create zm2rel >/dev/null; docker volume create zm2kernel >/dev/null
RUN="docker run --rm --privileged -v zm2kernel:/k -v zm2rel:/root/rel -v $TOOLS:/host -v $REPO:/repo:ro zm2-build"
case $CMD in
init)
  A=$(cd "$(dirname "${3:?archive}")" && pwd)/$(basename "$3")
  $RUN sh -c "set -e; cd /root/rel; rm -rf rootfs stage kit modules prebuilt
    tar --numeric-owner -xpf /host/${A#$TOOLS/} --strip-components=3 ./root/rel/rootfs ./root/rel/stage2.log
    tar --numeric-owner -xpf /host/${A#$TOOLS/} --strip-components=2 ./boot/zm2-618 && mv zm2-618 kit
    K=\$(tar -tf /host/${A#$TOOLS/} './usr/lib/modules/' | sed -n 's#^\./usr/lib/modules/\([^/]*-nohz+\)/\$#\1#p' | head -1); echo \$K > kver
    mkdir -p prebuilt; tar --numeric-owner -xpf /host/${A#$TOOLS/} -C prebuilt --strip-components=5 ./root/rel/stage/relbin/dsee-helper
    mkdir -p modules; tar --numeric-owner -xpf /host/${A#$TOOLS/} -C modules --strip-components=4 ./usr/lib/modules/\$K
    du -sh rootfs kit modules; echo kernel \$K; echo INIT_DONE" ;;
kernel)
  $RUN sh /repo/release/mac/kernel.sh ;;
build)
  $RUN sh /repo/release/mac/inside.sh ;;
esac
