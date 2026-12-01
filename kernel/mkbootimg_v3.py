#!/usr/bin/env python3
"""Minimal Android boot image (header v3) packer: kernel + ramdisk.

Header v3 is what the WM1ZM2 uses (it has a separate vendor_boot partition,
which supplies the device tree and base command line).
"""
import argparse, struct

PAGE = 4096

def os_version(major, minor, patch, year, month):
    return (((major << 14) | (minor << 7) | patch) << 11) | ((year - 2000) << 4) | month

def pad(b):
    return b + b"\0" * ((-len(b)) % PAGE)

ap = argparse.ArgumentParser()
ap.add_argument("--kernel", required=True)
ap.add_argument("--ramdisk", required=True)
ap.add_argument("--cmdline", default="")
ap.add_argument("--os", default="11.0.0")
ap.add_argument("--patch", default="2024-04")
ap.add_argument("-o", "--output", required=True)
a = ap.parse_args()

kernel = open(a.kernel, "rb").read()
ramdisk = open(a.ramdisk, "rb").read()
maj, mi, pa = map(int, a.os.split("."))
y, m = map(int, a.patch.split("-"))
cmd = a.cmdline.encode()
assert len(cmd) < 1536

header = struct.pack(
    "<8s4I4I I1536s",
    b"ANDROID!",
    len(kernel), len(ramdisk), os_version(maj, mi, pa, y, m), 1580,
    0, 0, 0, 0,          # reserved
    3,                   # header version
    cmd,
)
assert len(header) == 1580, len(header)
with open(a.output, "wb") as f:
    f.write(pad(header) + pad(kernel) + pad(ramdisk))
print(f"{a.output}: kernel {len(kernel)} B, ramdisk {len(ramdisk)} B")
