#!/bin/sh
# PGGB-Audio-Link (PAL) endpoint from Remastero. PAL is kept off the USB network link (zm2-usb-nopal);
# over a Mac's USB-Ethernet it arrives too slowly. zm2-novol.so stops it setting the DAC to 0 dB.
set -e
# the image already holds our /etc/pggb-audio-link.conf: keep it instead of stopping at dpkg's conffile question
cd /tmp && curl -sSfL -o pggb-audio-link_arm64.deb https://github.com/remastero/pggb-downloads/releases/latest/download/pggb-audio-link_arm64.deb
DEBIAN_FRONTEND=noninteractive apt-get install -y -q -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold ./pggb-audio-link_arm64.deb
install -m644 "${ZM2_REPO:-$(dirname "$0")/..}/system/etc/pggb-audio-link.conf" /etc/
cp -r "${ZM2_REPO:-$(dirname "$0")/..}/system/systemd/pggb-audio-link.service.d" /etc/systemd/system/
systemctl daemon-reload; systemctl enable --now zm2-usb-nopal pggb-audio-link
