#!/bin/sh
# UPnP / OpenHome renderer: MPD + upmpdcli from Debian
set -e
DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends -o Dpkg::Options::=--force-confold mpd upmpdcli
install -m644 "$(dirname "$0")/../system/etc/mpd.conf" "$(dirname "$0")/../system/etc/upmpdcli.conf" /etc/
usermod -aG audio mpd
systemctl enable --now mpd upmpdcli
