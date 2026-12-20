#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0+
"""Pack this loader and a fallback copy of ROM 1 into one boot image for Odin.

usage: mb-pack.py --uboot u-boot.bin --rom1 boot.img --out boot-mb.img [--max-size N]

Layout of the result (it goes to the boot partition from its first byte):

  Android boot image, header 1, page size 2048, ROM 1's addresses and command
  line: "kernel" = u-boot.bin, "ramdisk" = a 512 byte descriptor, then
  SEANDROIDENFORCE.  This is what the first loader loads and starts.
  At the next 1 MiB boundary: the fallback, ROM 1's own boot image with its
  kernel compressed (gzip, which the loader unpacks).

The descriptor: "MBFB1" padded to 8 bytes, the fallback's offset in the
partition and its size (32 bit little endian each), and its sha256 as 64 hex
digits and a NUL.  The first loader of these phones keeps 16 MiB for a ramdisk
(ramdisk at 0x89000000, its tree at 0x8a000000), far less than the fallback, so
only the descriptor travels as the ramdisk; the loader reads the fallback from
the partition itself (mbread) and checks the hash.

Nothing is written anywhere but --out.  ROM 1's boot image must be a header 0
to 2 image without a second stage; anything else is refused.
"""
import argparse, gzip, hashlib, struct, sys

PAGE_DEFAULT = 2048
SEANDROID = b"SEANDROIDENFORCE"

def parse(img):
    if img[:8] != b"ANDROID!":
        raise SystemExit("not an Android boot image")
    (ks, ka, rs, ra, ss, sa, ta, pg, ver, osv) = struct.unpack("<10I", img[8:48])
    if ver > 2:
        raise SystemExit("boot image header version %d is not supported (0 to 2)" % ver)
    if ss:
        raise SystemExit("boot image has a second stage; not supported")
    name = img[48:64]; cmd = img[64:576]; ident = img[576:608]; extra = img[608:1632]
    ko = pg
    ro = ko + ((ks + pg - 1) // pg) * pg
    return dict(ks=ks, ka=ka, rs=rs, ra=ra, sa=sa, ta=ta, pg=pg, ver=ver, osv=osv, name=name,
                cmd=cmd, ident=ident, extra=extra, kernel=img[ko:ko + ks], ramdisk=img[ro:ro + rs],
                tail=img[ro + ((rs + pg - 1) // pg) * pg:])

def build(h, kernel, ramdisk, cmd=None, extra=None, ver=1):
    pg = h["pg"]
    pad = lambda b: b + b"\0" * (-len(b) % pg)
    hdr = b"ANDROID!" + struct.pack("<10I", len(kernel), h["ka"], len(ramdisk), h["ra"], 0, h["sa"], h["ta"], pg, ver, h["osv"])
    hdr += h["name"] + (cmd if cmd is not None else h["cmd"]) + b"\0" * 32 + (extra if extra is not None else h["extra"])
    if ver >= 1:
        hdr += struct.pack("<IQI", 0, 0, 1648)
    return pad(hdr[:max(len(hdr), pg)]) + pad(kernel) + pad(ramdisk)

def make_fallback(rom1_img):
    h = parse(rom1_img)
    kern = gzip.compress(h["kernel"], 9, mtime=0)
    if len(h["kernel"]) > 10 * len(kern):
        raise SystemExit("kernel compresses more than 10 to 1; the loader's unpacking limit would be exceeded")
    return build(h, kern, h["ramdisk"], ver=max(h["ver"], 1)), h

DESC_SIZE = 512
ALIGN = 1 << 20
RAMDISK_SLOT = 16 << 20

def descriptor(off, blob):
    d = b"MBFB1\0\0\0" + struct.pack("<II", off, len(blob)) + hashlib.sha256(blob).hexdigest().encode() + b"\0"
    return d.ljust(DESC_SIZE, b"\0")

def pack(ub, rom1, max_size):
    blob, h = make_fallback(rom1)
    # the outer header takes the addresses and the command line of ROM 1's header: it is the image
    # the first loader already knows how to start
    n = len(build(h, ub, descriptor(0, blob), ver=1) + SEANDROID)
    off = -(-n // ALIGN) * ALIGN
    outer = build(h, ub, descriptor(off, blob), ver=1) + SEANDROID
    img = outer.ljust(off, b"\0") + blob
    if len(img) > max_size:
        raise SystemExit("image is %d bytes, the partition holds %d" % (len(img), max_size))
    return img, blob, h, off

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--uboot", required=True); ap.add_argument("--rom1", required=True)
    ap.add_argument("--out", required=True); ap.add_argument("--max-size", type=int, default=57671680)
    a = ap.parse_args()
    ub = open(a.uboot, "rb").read(); rom1 = open(a.rom1, "rb").read()
    img, blob, h, off = pack(ub, rom1, a.max_size)
    open(a.out, "wb").write(img)
    # check what was written the way the two loaders will read it
    chk = parse(img)
    d = chk["ramdisk"]
    fo, fz = struct.unpack("<II", d[8:16])
    assert chk["kernel"] == ub and len(d) <= RAMDISK_SLOT and d[:5] == b"MBFB1"
    assert img[fo:fo + fz] == blob and d[16:80] == hashlib.sha256(img[fo:fo + fz]).hexdigest().encode()
    assert fo % 4096 == 0 and img[fo:fo + 8] == b"ANDROID!"
    print("u-boot %d B, fallback %d B at %#x (kernel %d -> %d B gzip), image %d B of %d (%.1f%% free)" %
          (len(ub), len(blob), fo, len(h["kernel"]), len(blob) - len(h["ramdisk"]), len(img), a.max_size,
           100 * (a.max_size - len(img)) / a.max_size))

if __name__ == "__main__":
    main()
