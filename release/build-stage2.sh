#!/bin/sh
# zm2-linux release, stage 2: turn /root/rel/rootfs into the release system (runs on the player, as root)
set -e
RF=/root/rel/rootfs; S=/root/rel/stage; L=$RF/usr/local/lib/zm2
grep -q STAGE1_DONE /root/rel/stage1.log || { echo "stage 1 not finished"; exit 1; }
[ -d "$RF/usr" ] || { echo "no rootfs"; exit 1; }
for m in proc sys dev dev/pts; do mountpoint -q $RF/$m || mount --bind /$m $RF/$m; done
cp /etc/resolv.conf $RF/etc/resolv.conf.zm2tmp && mv $RF/etc/resolv.conf.zm2tmp $RF/etc/resolv.conf
C(){ chroot $RF /usr/bin/env DEBIAN_FRONTEND=noninteractive LC_ALL=C "$@"; }

echo "== apt sources (Debian + security updates + firmware; upmpdcli from its author's repository)"
printf 'deb http://deb.debian.org/debian bookworm main contrib non-free-firmware\ndeb http://deb.debian.org/debian bookworm-updates main contrib non-free-firmware\ndeb http://deb.debian.org/debian-security/ bookworm-security main contrib non-free-firmware\n' > $RF/etc/apt/sources.list
mkdir -p $RF/usr/share/keyrings $RF/etc/apt/sources.list.d
C sh -c 'curl -sSfL -o /usr/share/keyrings/lesbonscomptes.gpg https://www.lesbonscomptes.com/pages/lesbonscomptes.gpg' || cp /usr/share/keyrings/lesbonscomptes.gpg $RF/usr/share/keyrings/
echo 'deb [signed-by=/usr/share/keyrings/lesbonscomptes.gpg] http://www.lesbonscomptes.com/upmpdcli/downloads/raspbian/ bookworm main' > $RF/etc/apt/sources.list.d/upmpdcli.list

echo "== packages"
C apt-get update -q
C apt-get install -y -q --no-install-recommends -o Dpkg::Options::=--force-confold mpd upmpdcli python3-pip hostapd firmware-atheros \
  build-essential git autoconf automake libtool pkg-config libpopt-dev libconfig-dev libasound2-dev libavahi-client-dev libssl-dev \
  libsoxr-dev libplist-dev libplist-utils libsodium-dev libavutil-dev libavcodec-dev libavformat-dev uuid-dev libgcrypt20-dev libglib2.0-dev xxd
C pip3 install -q --break-system-packages roonapi

echo "== AirPlay 2 (nqptp + shairport-sync from source)"
C sh -c 'mkdir -p /usr/local/src && cd /usr/local/src && git clone -q --depth 1 https://github.com/mikebrady/nqptp.git && cd nqptp && autoreconf -fi >/dev/null 2>&1 && ./configure --with-systemd-startup >/dev/null && make -j2 >/dev/null && make install >/dev/null'
C sh -c 'cd /usr/local/src && git clone -q --depth 1 https://github.com/mikebrady/shairport-sync.git && cd shairport-sync && autoreconf -fi >/dev/null 2>&1 && ./configure --sysconfdir=/etc --with-alsa --with-soxr --with-avahi --with-ssl=openssl --with-airplay-2 --with-metadata --with-dbus-interface --with-systemd-startup >/dev/null && make -j2 >/dev/null && make install >/dev/null'
C sh -c 'id shairport-sync >/dev/null 2>&1 || useradd -r -M -g audio -s /usr/sbin/nologin shairport-sync; id nqptp >/dev/null 2>&1 || useradd -r -M -s /usr/sbin/nologin nqptp; usermod -aG audio mpd'

echo "== remove build tools"
C apt-mark manual libplist-utils >/dev/null
# keep the runtime libraries the source-built binaries link against (not tracked by dpkg otherwise)
C sh -c 'for b in /usr/local/bin/shairport-sync /usr/local/bin/nqptp; do ldd $b | awk "/=> \\//{print \$3}"; done | sort -u | while read l; do dpkg -S "$(readlink -f $l)" 2>/dev/null || dpkg -S "$l" 2>/dev/null; done | cut -d: -f1 | sort -u | xargs -r apt-mark manual' >/dev/null
C apt-get purge -y -q build-essential git autoconf automake libtool pkg-config libpopt-dev libconfig-dev libasound2-dev libavahi-client-dev \
  libssl-dev libsoxr-dev libplist-dev libsodium-dev libavutil-dev libavcodec-dev libavformat-dev uuid-dev libgcrypt20-dev libglib2.0-dev xxd >/dev/null || true
C apt-get autoremove -y -q --purge >/dev/null || true
C sh -c 'ldd /usr/local/bin/shairport-sync | grep "not found" && echo MISSING_LIBS || echo libs_ok'
rm -rf $RF/usr/local/src/nqptp $RF/usr/local/src/shairport-sync

echo "== zm2 programs"
mkdir -p $RF/usr/local/share $RF/opt/zm2-android/bin $RF/var/lib/zm2 $RF/root/android
cp -r $S/repo $RF/usr/local/share/zm2-linux
for f in $S/repo/system/bin/*; do install -m755 "$f" $L/; done
install -m755 $S/relbin/zm2-ui $S/relbin/zm2-dsp $S/relbin/zm2-batd $S/relbin/zm2-slot $S/relbin/zm2-usbdac $L/
install -m644 $S/relbin/zm2-novol.so $L/
install -m644 $S/relbin/zm2-alsa.so $L/
install -D -m644 $S/relbin/libasound_module_pcm_zm2route.so $RF/usr/lib/aarch64-linux-gnu/alsa-lib/libasound_module_pcm_zm2route.so   # zm2route: Spotify/AirPlay/UPnP switch path while playing
mkdir -p $RF/opt/soloist/shim; install -m755 $S/relbin/libpulse.so.0 $RF/opt/soloist/shim/; ln -sf libpulse.so.0 $RF/opt/soloist/shim/libpulse.so   # Soloist audio shim (release/build-shim.sh)
install -m755 /opt/zm2-android/bin/dsee-helper $RF/opt/zm2-android/bin/
mkdir -p $RF/lib/modules; cp -a /lib/modules/$(uname -r) $RF/lib/modules/   # kernel module tree for this kernel build (GPL)
ln -sf /bin/busybox $L/busybox
install -m755 $S/repo/tools/zm2-shot.py $RF/usr/local/bin/zm2-shot
mkdir -p $RF/usr/local/share/zm2-web; install -m644 $S/repo/web/zm2-web.py $S/repo/web/index.html $RF/usr/local/share/zm2-web/   # web control, off by default
for b in zm2ctl zm2-wifi zm2-android zm2-part zm2-slot; do ln -sf /usr/local/lib/zm2/$b $RF/usr/local/bin/$b; done

echo "== configuration"
mkdir -p $RF/etc/zm2 $RF/etc/soloist $RF/etc/wpa_supplicant $RF/etc/systemd/journald.conf.d $RF/etc/systemd/network $RF/etc/ssh/sshd_config.d $RF/etc/systemd/logind.conf.d
cp $S/repo/system/etc/zm2/* $RF/etc/zm2/
echo care > $RF/etc/zm2/power_mode
cp $S/repo/system/etc/asound.conf $S/repo/system/etc/shairport-sync.conf $S/repo/system/etc/mpd.conf $S/repo/system/etc/upmpdcli.conf $S/repo/system/etc/pggb-audio-link.conf $RF/etc/
cp $S/repo/system/etc/logind.conf.d/* $RF/etc/systemd/logind.conf.d/
cp $S/repo/system/etc/modprobe.d/* $RF/etc/modprobe.d/
mkdir -p $RF/etc/udev/rules.d; cp $S/repo/system/etc/udev/rules.d/* $RF/etc/udev/rules.d/
mkdir -p $RF/etc/sysctl.d; cp $S/repo/system/etc/sysctl.d/* $RF/etc/sysctl.d/
cp $S/repo/system/etc/journald.conf.d/* $RF/etc/systemd/journald.conf.d/
cp $S/repo/system/etc/avahi/avahi-daemon.conf $RF/etc/avahi/
cp $S/repo/system/etc/systemd/network/* $RF/etc/systemd/network/
printf 'ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\nupdate_config=1\n' > $RF/etc/wpa_supplicant/wpa_supplicant-wlan0.conf
chmod 600 $RF/etc/wpa_supplicant/wpa_supplicant-wlan0.conf
(umask 077; printf 'SOLOIST_API_KEY=\nSOLOIST_NAME="ZM2"\n' > $RF/etc/soloist/env)
echo 'LABEL=ZM2ROOT / ext4 defaults,noatime 0 1' > $RF/etc/fstab
echo zm2 > $RF/etc/hostname; printf '127.0.0.1 localhost\n127.0.1.1 zm2\n' > $RF/etc/hosts
cp $S/repo/system/systemd/zm2-*.service $RF/etc/systemd/system/
for d in $S/repo/system/systemd/*.service.d; do cp -r "$d" $RF/etc/systemd/system/; done
cp $S/repo/system/systemd/roonbridge.service $S/repo/system/systemd/soloist.service $S/repo/system/systemd/soloist-update.service $S/repo/system/systemd/soloist-update.timer $RF/etc/systemd/system/
printf 'PasswordAuthentication no\nKbdInteractiveAuthentication no\nPermitRootLogin prohibit-password\n' > $RF/etc/ssh/sshd_config.d/zm2.conf

echo "== services"
for u in $(ls $RF/etc/systemd/system/ | grep -E '^zm2-.*\.service$' | grep -vE '^zm2-(web|hostapd)'); do C systemctl enable $u >/dev/null 2>&1 || echo "enable $u failed"; done
C systemctl enable systemd-networkd systemd-resolved systemd-timesyncd avahi-daemon ssh nqptp shairport-sync wpa_supplicant@wlan0 >/dev/null 2>&1 || true
C systemctl disable mpd upmpdcli zm2-bootanim >/dev/null 2>&1 || true   # boot animation needs the player's own animation file
C systemctl set-default multi-user.target >/dev/null
C systemctl mask systemd-backlight@backlight:pwm_backlight.service systemd-binfmt.service >/dev/null 2>&1 || true
ln -sf /run/systemd/resolve/stub-resolv.conf $RF/etc/resolv.conf

echo "== scrub"
C apt-get clean
for f in $RF/etc/ssh/ssh_host_*; do [ -e "$f" ] && rm -f "$f"; done
rm -f $RF/etc/zm2/web-pin $RF/var/lib/zm2/web-tokens; : > $RF/etc/machine-id; rm -f $RF/var/lib/dbus/machine-id $RF/root/.bash_history
find $RF/var/lib/zm2 $RF/tmp $RF/var/tmp -mindepth 1 -delete 2>/dev/null || true
find $RF/var/log -type f -exec truncate -s 0 {} \;
C passwd -l root >/dev/null
for m in dev/pts dev sys proc; do umount $RF/$m; done
du -sh $RF; echo STAGE2_DONE
