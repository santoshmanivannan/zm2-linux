#!/bin/sh
# zm2-linux release, refresh: re-apply the repository and new binaries to an existing stage-2 rootfs, then scrub.
# Use instead of stage 1 + 2 when only zm2's own files changed. Then run build-stage3.sh.
# Expects the new repository in /root/rel/stage/repo and binaries in /root/rel/stage/relbin (as stage 2).
set -e
RF=/root/rel/rootfs; S=/root/rel/stage; L=$RF/usr/local/lib/zm2
grep -q STAGE2_DONE /root/rel/stage2.log || { echo "stage 2 never finished"; exit 1; }
for m in proc sys dev dev/pts; do mountpoint -q $RF/$m || mount --bind /$m $RF/$m; done
C(){ chroot $RF /usr/bin/env DEBIAN_FRONTEND=noninteractive LC_ALL=C "$@"; }

echo "== zm2 programs"
rm -rf $RF/usr/local/share/zm2-linux; cp -r $S/repo $RF/usr/local/share/zm2-linux
for f in $S/repo/system/bin/*; do install -m755 "$f" $L/; done
install -m755 $S/relbin/zm2-ui $S/relbin/zm2-dsp $S/relbin/zm2-batd $S/relbin/zm2-slot $S/relbin/zm2-usbdac $L/
install -m644 $S/relbin/zm2-novol.so $L/
install -m644 $S/relbin/zm2-alsa.so $L/
install -D -m644 $S/relbin/libasound_module_pcm_zm2route.so $RF/usr/lib/aarch64-linux-gnu/alsa-lib/libasound_module_pcm_zm2route.so   # zm2route: Spotify/AirPlay/UPnP switch path while playing
mkdir -p $RF/opt/soloist/shim; install -m755 $S/relbin/libpulse.so.0 $RF/opt/soloist/shim/; ln -sf libpulse.so.0 $RF/opt/soloist/shim/libpulse.so   # Soloist audio shim (release/build-shim.sh)
install -m755 $S/relbin/dsee-helper $RF/opt/zm2-android/bin/
install -m755 $S/repo/tools/zm2-shot.py $RF/usr/local/bin/zm2-shot
mkdir -p $RF/usr/local/share/zm2-web; install -m644 $S/repo/web/zm2-web.py $S/repo/web/index.html $RF/usr/local/share/zm2-web/

echo "== kernel modules and packages for the running kernel"
rm -rf $RF/lib/modules; mkdir -p $RF/lib/modules; KV=${ZM2_KVER:-$(uname -r)}; cp -a ${ZM2_MODULES:-/lib/modules/$KV} $RF/lib/modules/$KV   # kernel module tree (GPL); the Mac build passes ZM2_KVER and ZM2_MODULES
rm -rf $L/kmods $L/touch $L/wlan.ko $L/zm2-kmods                                                   # 5.4 only
grep -q non-free-firmware $RF/etc/apt/sources.list || sed -i 's/ main contrib$/ main contrib non-free-firmware/' $RF/etc/apt/sources.list
mv $RF/etc/resolv.conf $RF/etc/resolv.conf.zm2keep; cp /etc/resolv.conf $RF/etc/resolv.conf
C apt-get update -q >/dev/null
C apt-get install -y -q --no-install-recommends -o Dpkg::Options::=--force-confold hostapd firmware-atheros >/dev/null
rm -f $RF/etc/resolv.conf; mv $RF/etc/resolv.conf.zm2keep $RF/etc/resolv.conf

echo "== configuration (repository defaults)"
find $RF/etc/zm2 -maxdepth 1 -type f -delete; cp $S/repo/system/etc/zm2/* $RF/etc/zm2/
echo care > $RF/etc/zm2/power_mode
cp $S/repo/system/etc/asound.conf $S/repo/system/etc/shairport-sync.conf $S/repo/system/etc/mpd.conf $S/repo/system/etc/upmpdcli.conf $S/repo/system/etc/pggb-audio-link.conf $RF/etc/
cp $S/repo/system/etc/logind.conf.d/* $RF/etc/systemd/logind.conf.d/
cp $S/repo/system/etc/modprobe.d/* $RF/etc/modprobe.d/
mkdir -p $RF/etc/udev/rules.d; cp $S/repo/system/etc/udev/rules.d/* $RF/etc/udev/rules.d/
mkdir -p $RF/etc/sysctl.d; cp $S/repo/system/etc/sysctl.d/* $RF/etc/sysctl.d/
cp $S/repo/system/etc/journald.conf.d/* $RF/etc/systemd/journald.conf.d/
for u in $(ls $RF/etc/systemd/system/ | grep -E '^zm2-.*\.service$'); do   # services no longer in the repository
  [ -e $S/repo/system/systemd/$u ] || { C systemctl disable $u >/dev/null 2>&1; rm -f $RF/etc/systemd/system/$u; }; done
cp $S/repo/system/systemd/zm2-*.service $RF/etc/systemd/system/
for d in $S/repo/system/systemd/*.service.d; do [ -d "$d" ] && cp -r "$d" $RF/etc/systemd/system/; done
for u in $(ls $RF/etc/systemd/system/ | grep -E '^zm2-.*\.service$' | grep -vE '^zm2-(web|hostapd)'); do C systemctl enable $u >/dev/null 2>&1 || echo "enable $u failed"; done
C systemctl disable zm2-web zm2-bootanim >/dev/null 2>&1 || true
C systemctl mask systemd-backlight@backlight:pwm_backlight.service systemd-binfmt.service >/dev/null 2>&1 || true

echo "== scrub"
C apt-get clean
for f in $RF/etc/ssh/ssh_host_*; do [ -e "$f" ] && rm -f "$f"; done
rm -rf $RF/root/.ssh
rm -f $RF/etc/zm2/web-pin $RF/var/lib/zm2/web-tokens; : > $RF/etc/machine-id; rm -f $RF/var/lib/dbus/machine-id $RF/root/.bash_history $RF/root/.lesshst
(umask 077; printf 'SOLOIST_API_KEY=\nSOLOIST_NAME="ZM2"\n' > $RF/etc/soloist/env)
printf 'ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\nupdate_config=1\n' > $RF/etc/wpa_supplicant/wpa_supplicant-wlan0.conf; chmod 600 $RF/etc/wpa_supplicant/wpa_supplicant-wlan0.conf
find $RF/var/lib/zm2 $RF/tmp $RF/var/tmp -mindepth 1 -delete 2>/dev/null || true
find $RF/var/log -type f -exec truncate -s 0 {} \;
C passwd -l root >/dev/null
for m in dev/pts dev sys proc; do umount $RF/$m; done
du -sh $RF; echo REFRESH_DONE
