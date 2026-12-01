#!/bin/sh
# Spotify Connect via Spotify's Soloist builds. Soloist needs a newer glibc than bookworm: it runs with
# Debian trixie's libc in /opt/soloist/glibc. You need your own Soloist API key (Spotify Premium):
# https://developer.spotify.com  -> store it with mac/zm2-spotify-setup or in /etc/soloist/env (root only).
set -e
mkdir -p /opt/soloist/glibc /etc/soloist /var/lib/soloist
cd /tmp && rm -rf g && mkdir g && cd g
curl -sSfL -o P.xz http://deb.debian.org/debian/dists/trixie/main/binary-arm64/Packages.xz
F=$(xzcat P.xz | awk '/^Package: libc6$/{p=1} p&&/^Filename:/{print $2; exit}')
curl -sSfLO http://deb.debian.org/debian/$F && dpkg-deb -x $(basename $F) root
cp -a root/usr/lib/aarch64-linux-gnu/. /opt/soloist/glibc/
cp -aL root/usr/lib/ld-linux-aarch64.so.1 /opt/soloist/glibc/ 2>/dev/null || cp -aL root/lib/ld-linux-aarch64.so.1 /opt/soloist/glibc/
curl -sSfL -o s.tgz https://soloist-builds.spotifycdn.com/soloist_release_arm64.tar.gz && tar xzf s.tgz && install -m755 soloist /opt/soloist/soloist
[ -f /etc/soloist/env ] || { umask 077; printf 'SOLOIST_API_KEY=\nSOLOIST_NAME="ZM2"\n' > /etc/soloist/env; }
systemctl daemon-reload; systemctl enable --now soloist soloist-update.timer zm2-arbiter
echo "Put your API key in /etc/soloist/env, then: systemctl restart soloist"
