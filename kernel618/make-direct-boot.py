#!/usr/bin/env python3
"""Build the images that let Sony's bootloader start Linux 6.18 directly from slot B (no 5.4, no kexec).

Run on the player. Reads the current dtbo_b and vendor_boot_b, writes three files into OUT:
  boot-618.img         header v3: 6.18 Image + initramfs + command line          -> boot_b
  dtbo-618.img         Sony's DT table layout, every entry replaced by the 6.18 tree -> dtbo_b
  vendor_boot-618.img  vendor_boot_b with only its device tree block replaced       -> vendor_boot_b
Nothing is written to the eMMC here. Sony's partitions hold full device trees (one per board revision)
in both dtbo and vendor_boot; the 6.18 cold-boot tree goes into every slot of both.

The initramfs must be LZ4 legacy (`zcat irfs.cpio.gz | lz4 -l -12`): the bootloader puts Sony's vendor ramdisk
(LZ4 legacy) in front of ours, and 6.18 cannot decode an LZ4 stream followed by gzip ("Initramfs unpacking failed:
Decoding failed", then "Unable to mount root fs"). 5.4 tolerates gzip there; 6.18 does not.

usage: make-direct-boot.py IMAGE INITRAMFS DTB CMDLINE_FILE OUT_DIR [--release]
  --release: only boot-618.img and dtbo-618.img (no vendor_boot image: that one holds Sony's vendor ramdisk).
  The bootloader takes the device tree from dtbo, so boot + dtbo are all a release install needs.
"""
import hashlib, os, struct, sys, subprocess

img, rd, dtbf, cmdf, out = sys.argv[1:6]
release = "--release" in sys.argv[6:]
P = "/dev/disk/by-partlabel/"
here = os.path.dirname(os.path.abspath(__file__))
dtb = open(dtbf, "rb").read()
assert dtb[:4] == b"\xd0\x0d\xfe\xed", "not a device tree"
os.makedirs(out, exist_ok=True)

# boot.img (header v3)
cmd = open(cmdf).read().strip()
subprocess.check_call([sys.executable, os.path.join(here, "mkbootimg_v3.py"), "--kernel", img, "--ramdisk", rd,
                       "--cmdline", cmd, "-o", os.path.join(out, "boot-618.img")])

# dtbo: same table header and entry fields (id, rev, custom), every blob = the 6.18 tree
d = open(os.environ.get("ZM2_DTBO_TEMPLATE", P + "dtbo_b"), "rb").read()   # off the player: an earlier dtbo-618.img has the same layout
mag, tot, hs, es, cnt, eo, pg, ver = struct.unpack(">8I", d[:32])
assert mag == 0xd7b7ab1e, hex(mag)
entries = [list(struct.unpack(">8I", d[eo + i * es:eo + i * es + 32])) for i in range(cnt)]
blob_off = eo + cnt * es
new = bytearray()
for i, e in enumerate(entries):
    e[0], e[1] = len(dtb), blob_off + i * len(dtb)
total = blob_off + cnt * len(dtb)
new += struct.pack(">8I", mag, total, hs, es, cnt, eo, pg, ver) + d[32:eo]
for e in entries:
    new += struct.pack(">8I", *e)
new += dtb * cnt
open(os.path.join(out, "dtbo-618.img"), "wb").write(new)

# vendor_boot: keep header, vendor ramdisk and command line; replace the device tree block
outs = ["boot-618.img", "dtbo-618.img"]
if release:
    v = None
else:
    v = open(P + "vendor_boot_b", "rb").read()
    outs.append("vendor_boot-618.img")
if v is not None:
    assert v[:8] == b"VNDRBOOT" and struct.unpack("<I", v[8:12])[0] == 3
    page = struct.unpack("<I", v[12:16])[0]
    rsz = struct.unpack("<I", v[24:28])[0]
    hsz, dsz = struct.unpack("<II", v[2096:2104])
    r = lambda x: (x + page - 1) // page * page
    doff = r(hsz) + r(rsz)
    old = v[doff:doff + dsz]
    assert old[:4] == b"\xd0\x0d\xfe\xed"
    ndtb = dtb * cnt   # same number of trees as Sony's (one per board revision)
    nv = bytearray(v[:doff]) + ndtb
    nv[2100:2104] = struct.pack("<I", len(ndtb))
    nv += b"\0" * ((-len(nv)) % page)
    open(os.path.join(out, "vendor_boot-618.img"), "wb").write(nv)

for f in outs:
    b = open(os.path.join(out, f), "rb").read()
    print(f, len(b), hashlib.sha256(b).hexdigest()[:16])
print("device tree", len(dtb), "x", cnt, hashlib.sha256(dtb).hexdigest()[:16])
