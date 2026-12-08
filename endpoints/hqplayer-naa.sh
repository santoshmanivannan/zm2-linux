#!/bin/sh
# HQPlayer NAA (networkaudiod) from Signalyst. Check signalyst.eu for the current version.
set -e
V=${NAA_VERSION:-5.1.5-67}
cd /tmp && curl -sSfLO https://www.signalyst.eu/bins/naa/linux/bookworm/networkaudiod_${V}_arm64.deb
DEBIAN_FRONTEND=noninteractive apt-get install -y -q -o Dpkg::Options::=--force-confdef -o Dpkg::Options::=--force-confold ./networkaudiod_${V}_arm64.deb
systemctl enable --now networkaudiod
