#!/bin/sh
# Install the zm2 system onto a Debian bookworm arm64 root (run as root on the player, or in a chroot of the card).
# Expects the repo at the current directory and these already built (see each directory's README):
#   ui/zm2-ui  ui/zm2-bootanim  engine/zm2-dsp  system/zm2-batd  system/zm2-slot  system/zm2-novol.so  system/zm2-alsa.so  system/zm2-usbdac
#   kernel: Linux 6.18 with its modules in /lib/modules and /boot/zm2-618 (see kernel618/README.md)
# NOTE: assembled from a working, hand-built player; not yet tested on a clean card. Read it first.
set -e
[ -f system/install.sh ] || { echo "run from the repo root"; exit 1; }
export DEBIAN_FRONTEND=noninteractive
L=/usr/local/lib/zm2

echo "== packages"
apt-get update
apt-get install -y --no-install-recommends $(grep -vE '^(linux-|grub|firmware-)' system/packages.txt | tr '\n' ' ') \
  fonts-dejavu-core fonts-wqy-zenhei systemd-timesyncd iptables jq python3 alsa-utils wpasupplicant avahi-daemon

echo "== programs"
install -d $L
for f in system/bin/*; do install -m755 "$f" $L/; done
for f in ui/zm2-ui ui/zm2-bootanim engine/zm2-dsp system/zm2-batd system/zm2-slot system/zm2-usbdac; do [ -f "$f" ] && install -m755 "$f" $L/ || echo "missing $f (build it first)"; done
[ -f system/zm2-novol.so ] && install -m644 system/zm2-novol.so $L/
[ -f system/zm2-alsa.so ] && install -m644 system/zm2-alsa.so $L/
install -m755 tools/zm2-shot.py /usr/local/bin/zm2-shot
install -d /usr/local/share/zm2-web; install -m644 web/zm2-web.py web/index.html /usr/local/share/zm2-web/
ln -sf $L/zm2ctl /usr/local/bin/zm2ctl; ln -sf $L/zm2-wifi /usr/local/bin/zm2-wifi; ln -sf $L/zm2-android /usr/local/bin/zm2-android

echo "== configuration"
install -d /etc/zm2
for f in system/etc/zm2/*; do [ -e /etc/zm2/$(basename $f) ] || install -m644 "$f" /etc/zm2/; done
install -m644 system/etc/asound.conf system/etc/shairport-sync.conf system/etc/mpd.conf system/etc/upmpdcli.conf system/etc/pggb-audio-link.conf /etc/
install -m644 system/etc/modprobe.d/* /etc/modprobe.d/
install -d /etc/systemd/journald.conf.d; install -m644 system/etc/journald.conf.d/* /etc/systemd/journald.conf.d/
install -d /etc/systemd/logind.conf.d; install -m644 system/etc/logind.conf.d/* /etc/systemd/logind.conf.d/
install -m644 system/etc/avahi/avahi-daemon.conf /etc/avahi/
install -m644 system/etc/systemd/network/* /etc/systemd/network/

echo "== services"
cp -r system/systemd/* /etc/systemd/system/
systemctl daemon-reload
for u in system/systemd/zm2-*.service; do case "$u" in *zm2-web*|*zm2-bootanim*) continue ;; esac; systemctl enable "$(basename $u)" || true; done   # web control stays off until switched on in Settings
systemctl enable systemd-networkd systemd-resolved systemd-timesyncd avahi-daemon wpa_supplicant@wlan0 || true
systemctl mask systemd-backlight@backlight:pwm_backlight.service systemd-binfmt.service || true   # faster boot: nothing here needs binfmt   # the player app owns the brightness; this only dimmed the boot animation
/usr/local/lib/zm2/zm2ctl dsp migrate >/dev/null 2>&1 || true   # player app 1.0: Sony's DSEE setup, old engine extras neutral

cat <<'M'
Done. Next:
  1. system/ssh-setup.sh <your-public-key>   (optional remote access)
  2. dsee/fetch-from-device.sh                (Sony files from this player)
  3. endpoints/*.sh                           (the streaming services you want)
  4. reboot
M
