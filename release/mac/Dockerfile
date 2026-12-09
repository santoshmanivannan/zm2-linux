# zm2-linux build environment: native arm64 Debian bookworm (Apple silicon runs it without emulation)
FROM debian:bookworm
RUN apt-get update -q && DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends \
    gcc libc6-dev make git cmake pkg-config libasound2-dev ca-certificates curl xz-utils e2fsprogs fdisk \
    python3 lz4 file bzip2 bc bison flex libssl-dev libelf-dev cpio kmod && rm -rf /var/lib/apt/lists/*
# static alsa-lib for zm2-ui and zm2-dsp (Debian ships no libasound.a); same options as the player builds
RUN curl -fsSL https://www.alsa-project.org/files/pub/lib/alsa-lib-1.2.10.tar.bz2 | tar -xj -C /tmp \
 && cd /tmp/alsa-lib-1.2.10 && ./configure -q --prefix=/opt/alsa-static --enable-static --disable-shared \
    --disable-python --disable-topology --disable-ucm --with-configdir=/usr/share/alsa \
 && make -s -j$(nproc) && make -s install && rm -rf /tmp/alsa-lib-1.2.10
