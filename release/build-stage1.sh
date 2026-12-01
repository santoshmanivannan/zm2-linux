#!/bin/sh
# zm2-linux release, stage 1: clean Debian bookworm arm64 rootfs (runs on a ZM2 already running zm2-linux, writes only /root/rel)
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get install -y -q debootstrap busybox-static
debootstrap --arch=arm64 --variant=minbase --include=systemd,systemd-sysv,udev,dbus,kmod,iproute2,iputils-ping,wpasupplicant,iw,avahi-daemon,libnss-mdns,systemd-resolved,systemd-timesyncd,alsa-utils,ca-certificates,curl,jq,python3,python3-requests,python3-websocket,python3-ifaddr,iptables,e2fsprogs,fdisk,util-linux-extra,unzip,xz-utils,fonts-dejavu-core,fonts-wqy-zenhei,busybox-static,openssh-server,openssh-sftp-server,locales,tzdata,less,nano bookworm /root/rel/rootfs http://deb.debian.org/debian
echo STAGE1_DONE >> /root/rel/stage1.log
