#!/bin/sh
# AirPlay 2: nqptp + shairport-sync (Mike Brady), built from source with metadata and D-Bus control for the UI
set -e
export DEBIAN_FRONTEND=noninteractive
apt-get install -y -q --no-install-recommends build-essential git autoconf automake libtool pkg-config libpopt-dev libconfig-dev \
  libasound2-dev libavahi-client-dev libssl-dev libsoxr-dev libplist-dev libplist-utils libsodium-dev libavutil-dev libavcodec-dev \
  libavformat-dev uuid-dev libgcrypt20-dev libglib2.0-dev xxd
cd /usr/local/src && rm -rf nqptp && git clone -q --depth 1 https://github.com/mikebrady/nqptp.git && cd nqptp \
  && autoreconf -fi && ./configure --with-systemd-startup && make -j3 && make install
cd /usr/local/src && rm -rf shairport-sync && git clone -q --depth 1 https://github.com/mikebrady/shairport-sync.git && cd shairport-sync \
  && autoreconf -fi && ./configure --sysconfdir=/etc --with-alsa --with-soxr --with-avahi --with-ssl=openssl --with-airplay-2 \
     --with-metadata --with-dbus-interface --with-systemd-startup && make -j3 && make install
install -m644 "${ZM2_REPO:-$(dirname "$0")/..}/system/etc/shairport-sync.conf" /etc/
systemctl daemon-reload; systemctl enable --now nqptp shairport-sync zm2-airmeta
