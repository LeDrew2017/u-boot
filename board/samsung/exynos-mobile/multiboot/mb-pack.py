#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0+
"""Pack this loader and a fallback copy of ROM 1 into one boot image for Odin.

usage: mb-pack.py --uboot u-boot.bin --rom1 boot.img --out boot-mb.img [--max-size N]

The image is an Android boot image (header 1, page size 2048) like the one the
first loader of these phones starts: the "kernel" is u-boot.bin.  The "ramdisk"
is a fallback: ROM 1's own boot image with its kernel compressed (gzip, which
the loader unpacks), followed by the sha256 of that image as 64 hex digits and
a NUL.  The loader finds the ramdisk through /chosen of the tree it is handed,
checks the hash, and starts it when the card or its folder is missing.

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
    inner = build(h, kern, h["ramdisk"], ver=max(h["ver"], 1))
    return inner + hashlib.sha256(inner).hexdigest().encode() + b"\0", h

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--uboot", required=True); ap.add_argument("--rom1", required=True)
    ap.add_argument("--out", required=True); ap.add_argument("--max-size", type=int, default=57671680)
    a = ap.parse_args()
    ub = open(a.uboot, "rb").read(); rom1 = open(a.rom1, "rb").read()
    blob, h = make_fallback(rom1)
    # the outer header takes the addresses and the command line of ROM 1's header: it is the image
    # the first loader already knows how to start
    outer = build(h, ub, blob, ver=1) + SEANDROID
    if len(outer) > a.max_size:
        raise SystemExit("image is %d bytes, the partition holds %d" % (len(outer), a.max_size))
    open(a.out, "wb").write(outer)
    chk = parse(outer[:-len(SEANDROID)])
    assert chk["kernel"] == ub and chk["ramdisk"][-65:-1] == hashlib.sha256(chk["ramdisk"][:-65]).hexdigest().encode()
    print("u-boot %d B, fallback %d B (kernel %d -> %d B gzip), image %d B of %d (%.1f%% free)" %
          (len(ub), len(blob), len(h["kernel"]), len(blob) - len(h["ramdisk"]), len(outer), a.max_size,
           100 * (a.max_size - len(outer)) / a.max_size))

if __name__ == "__main__":
    main()
