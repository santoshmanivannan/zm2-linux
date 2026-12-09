# zm2-linux build environment: native arm64 Debian bookworm (Apple silicon runs it without emulation)
FROM debian:bookworm
RUN apt-get update -q && DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends \
    gcc libc6-dev make git cmake pkg-config libasound2-dev ca-certificates curl xz-utils e2fsprogs fdisk \
    python3 lz4 file && rm -rf /var/lib/apt/lists/*
