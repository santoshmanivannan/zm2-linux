#!/bin/sh
# Runs inside the build container: Linux 6.18 for the ZM2, natively on arm64.
# NXP lf-6.18.37-2.1.0 + Capstan's 60 patches (pinned) + kernel618/patches, config from the fragments.
# Sources and objects live in the Docker volume zm2kernel (/k). Results go to /root/rel/kit (Image, dtb)
# and /root/rel/modules/<version> for the card build.
set -e
NXP_TAG=lf-6.18.37-2.1.0; CAPSTAN=191bfb5   # Capstan 0.8.0, the 60 patches v2.0 is built on
K=/k; REL=/root/rel; R=/repo/kernel618
export KBUILD_BUILD_USER=zm2 KBUILD_BUILD_HOST=zm2-linux KBUILD_BUILD_TIMESTAMP="$(git -c safe.directory=* -C /repo log -1 --format=%cd 2>/dev/null || date)"
cd $K
[ -d linux/.git ] || git clone -q --depth 1 -b $NXP_TAG https://github.com/nxp-imx/linux-imx.git linux
[ -d capstan/.git ] || git clone -q https://github.com/z1d0v/capstan capstan
git -C capstan fetch -q origin; git -C capstan checkout -q $CAPSTAN
git -C linux reset -q --hard $NXP_TAG; git -C linux clean -qfdx
git -C linux -c user.name=zm2 -c user.email=zm2@localhost am -q $K/capstan/kernel/patches/*.patch
echo "capstan tree $(git -C linux rev-parse 'HEAD^{tree}')"   # 68bcc425... for v2.0
git -C linux -c user.name=zm2 -c user.email=zm2@localhost am -q $R/patches/*.patch
mkdir -p fw/imx/sdma
[ -s fw/imx/sdma/sdma-imx7d.bin ] || curl -fsSL -o fw/imx/sdma/sdma-imx7d.bin \
  https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/imx/sdma/sdma-imx7d.bin
sed "s#^.*CONFIG_EXTRA_FIRMWARE_DIR=.*#CONFIG_EXTRA_FIRMWARE_DIR=\"$K/fw\"#" $R/zm2.fragment > zm2.fragment
mkdir -p obj; KCONFIG_CONFIG=obj/.config ARCH=arm64 linux/scripts/kconfig/merge_config.sh -O obj -m \
  linux/arch/arm64/configs/imx_v8_defconfig capstan/kernel/config/capstan618.fragment zm2.fragment >/dev/null
make -s -C linux O=$K/obj ARCH=arm64 olddefconfig
make -s -C linux O=$K/obj ARCH=arm64 -j$(nproc) Image freescale/imx8mp-icx1298-coldboot.dtb modules
KV=$(cat obj/include/config/kernel.release)
rm -rf $REL/modules; mkdir -p $REL/modules
make -s -C linux O=$K/obj ARCH=arm64 INSTALL_MOD_PATH=$K/mi INSTALL_MOD_STRIP=1 modules_install
mv $K/mi/lib/modules/$KV $REL/modules/; rm -rf $K/mi $REL/modules/$KV/build $REL/modules/$KV/source
cp obj/arch/arm64/boot/Image $REL/kit/Image; cp obj/arch/arm64/boot/dts/freescale/imx8mp-icx1298-coldboot.dtb $REL/kit/
echo $KV > $REL/kver; cp obj/.config $REL/kit/config
echo "kernel $KV, $(ls $REL/modules/$KV/kernel -R | grep -c '\.ko$') modules"; echo KERNEL_DONE
