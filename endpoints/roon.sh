#!/bin/sh
# Roon Bridge from Roon Labs (their installer and license)
set -e
cd /tmp && curl -sSfLO https://download.roonlabs.net/builds/roonbridge-installer-linuxarmv8.sh
# the installer asks "install? [Y/n]" on stdin; from the player UI stdin is empty and its set -e ends it there
chmod +x roonbridge-installer-linuxarmv8.sh && printf 'y\n' | ./roonbridge-installer-linuxarmv8.sh
install -m644 "${ZM2_REPO:-$(dirname "$0")/..}/system/systemd/roonbridge.service" /etc/systemd/system/
cp -r "${ZM2_REPO:-$(dirname "$0")/..}/system/systemd/roonbridge.service.d" /etc/systemd/system/
systemctl daemon-reload; systemctl enable roonbridge zm2-usb-noroon zm2-roonmeta
# the installer already started it without the zm2 drop-ins (20 ms blocks, core 2): restart with them
systemctl restart roonbridge; systemctl start zm2-usb-noroon zm2-roonmeta
