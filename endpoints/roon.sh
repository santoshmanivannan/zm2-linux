#!/bin/sh
# Roon Bridge from Roon Labs (their installer and license)
set -e
cd /tmp && curl -sSfLO https://download.roonlabs.net/builds/roonbridge-installer-linuxarmv8.sh
chmod +x roonbridge-installer-linuxarmv8.sh && ./roonbridge-installer-linuxarmv8.sh
install -m644 "${ZM2_REPO:-$(dirname "$0")/..}/system/systemd/roonbridge.service" /etc/systemd/system/
cp -r "${ZM2_REPO:-$(dirname "$0")/..}/system/systemd/roonbridge.service.d" /etc/systemd/system/
systemctl daemon-reload; systemctl enable --now roonbridge zm2-usb-noroon zm2-roonmeta
