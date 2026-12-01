#!/bin/sh
# UPnP / OpenHome renderer: MPD from Debian, upmpdcli from its author's repository (lesbonscomptes.com)
set -e
curl -sSfL -o /usr/share/keyrings/lesbonscomptes.gpg https://www.lesbonscomptes.com/pages/lesbonscomptes.gpg
echo 'deb [signed-by=/usr/share/keyrings/lesbonscomptes.gpg] http://www.lesbonscomptes.com/upmpdcli/downloads/raspbian/ bookworm main' > /etc/apt/sources.list.d/upmpdcli.list
apt-get update -q
DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends -o Dpkg::Options::=--force-confold mpd upmpdcli
install -m644 "${ZM2_REPO:-$(dirname "$0")/..}/system/etc/mpd.conf" "${ZM2_REPO:-$(dirname "$0")/..}/system/etc/upmpdcli.conf" /etc/
usermod -aG audio mpd
systemctl enable --now mpd upmpdcli
