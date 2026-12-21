#!/usr/bin/env python3
"""Build the test fixtures for the multi-OS boot script.

usage: mkfixture.py <outdir> <base.dtb> <overlay.dtbo> <first-loader-tree.dtb>
Makes, in <outdir>:
  card.img        GPT disk: p1 FAT32 "card" with /u-boot/..., p2 "misc" (1 MiB),
                  p3 "boot" holding an image made by mb-pack.py (fallback "ROM 1"
                  behind it)
  nocard.img      the same disk with the card's file system wiped
  fallback.bin    what a first loader hands over as the ramdisk of that image:
                  the descriptor of the fallback
  fallback-bad.bin  the descriptor with a wrong hash
  tree.dtb        the first loader's tree with /chosen/linux,initrd-* pointing
                  at the descriptor loaded at FALLBACK_ADDR, the end rounded up
                  to a page as the phone's first loader does
The "kernels" are tiny arm64 Images that print a marker on the QEMU UART.
"""
import gzip, hashlib, os, shutil, struct, subprocess, sys

out, base, ov, tree = [os.path.abspath(a) for a in sys.argv[1:5]]
os.makedirs(out, exist_ok=True)
FALLBACK_ADDR = 0x62000000
ASM = r'''
.text
.global _start
_start:
  b start
  .word 0
  .quad 0
  .quad %d
  .quad 0xa
  .quad 0, 0, 0
  .ascii "ARM\x64"
  .word 0
start:
  ldr x1, =0x09000000
  adr x2, msg
1: ldrb w3, [x2], #1
  cbz w3, 2f
  strb w3, [x1]
  b 1b
2: wfe
  b 2b
msg: .asciz "KERNEL-RUNNING %s\n"
'''

def kernel(tag, pad=1 << 20):
    src = os.path.join(out, "k.s")
    open(src, "w").write(ASM % (pad + 4096, tag))
    subprocess.run(["aarch64-linux-gnu-as", src, "-o", src + ".o"], check=True)
    subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", src + ".o", src + ".bin"], check=True)
    k = open(src + ".bin", "rb").read()
    # incompressible-ish padding so the gzip step has something to do
    import random
    return k + random.Random(tag).randbytes(pad)

def bootimg(kern, ramdisk, cmdline, extra=""):
    page = 2048
    def pad(b): return b + b"\0" * (-len(b) % page)
    h = b"ANDROID!" + struct.pack("<10I", len(kern), 0x10008000, len(ramdisk), 0x11000000, 0, 0, 0x10000100, page, 1, 0)
    h += b"\0" * 16 + cmdline.encode().ljust(512, b"\0") + b"\0" * 32 + extra.encode().ljust(1024, b"\0")
    h += struct.pack("<I", 0) + struct.pack("<Q", 0) + struct.pack("<I", 1648)
    return pad(h) + pad(kern) + pad(ramdisk)

files = {}
def add(path, data):
    files[path] = data

def entry(name, title, image, extra=""):
    data = files[image]
    add("entries/%s.conf" % name,
        ("e_title=%s\ne_image=%s\ne_sha256=%s\n%s" % (title, image, hashlib.sha256(data).hexdigest(), extra)).encode())

def dttable(blobs_ranges):
    """An Android DT table as Samsung builds it: entry i covers board
    revisions custom[0] >> 24 .. custom[1] >> 24 (all fields big endian)."""
    n = len(blobs_ranges)
    off = 32 + 32 * n
    head = struct.pack(">8I", 0xd7b7ab1e, 0, 32, 32, n, 32, 2048, 0)
    ents, data = b"", b""
    for blob, lo, hi in blobs_ranges:
        ents += struct.pack(">8I", len(blob), off + len(data), 0, 0, lo << 24, hi << 24, 0, 0)
        data += blob
    t = head + ents + data
    return t[:4] + struct.pack(">I", len(t)) + t[8:]

rd = os.urandom(8192)
long_arg = " ".join("x%d=%s" % (i, "y" * 20) for i in range(60))
add("rom1/boot.img", bootimg(gzip.compress(kernel("ROM1-FROM-CARD")), rd, " androidboot.super_partition=system"))
add("rom2/boot.img", bootimg(kernel("ROM2-FROM-CARD"), rd, " androidboot.super_partition=super2 androidboot.dtbo_idx=9"))
add("rom2/base.dtb", open(base, "rb").read())
add("rom2/overlay.dtbo", open(ov, "rb").read())
add("bad/boot.img", bootimg(kernel("BAD-SHOULD-NOT-RUN"), rd, ""))
add("long/boot.img", bootimg(kernel("LONG-CMDLINE"), rd, " " + long_arg[:500], long_arg[500:1500]))
entry("rom1", "ROM 1 Infinity", "rom1/boot.img")
entry("rom2", "ROM 2 second Android", "rom2/boot.img",
      "e_dt=build\ne_base=rom2/base.dtb\ne_overlay=rom2/overlay.dtbo\ne_dtbo_idx=3\ne_cmdline=rom2.extra=1\n")
entry("bad", "Corrupted entry", "bad/boot.img")
entry("long", "Long command line", "long/boot.img", "e_cmdline=%s\n" % long_arg)
files["bad/boot.img"] = files["bad/boot.img"][:-1] + bytes([files["bad/boot.img"][-1] ^ 1])   # hash no longer matches
add("entries/nohash.conf", b"e_title=No hash\ne_image=rom1/boot.img\n")
add("rom2/test/boot.img", bootimg(kernel("ROM2-TEST-FROM-CARD"), rd, " androidboot.super_partition=super2"))
entry("rom2test", "ROM 2 test kernel", "rom2/test/boot.img", "e_dt=slot\ne_slot=2\n")
add("boot.txt", b"mb_entries=rom1 rom2 bad nohash long rom2test\nmb_default=rom1\n")

# the boot partition: this loader (any bytes will do) and the fallback, packed by mb-pack.py
import importlib.util
here = os.path.dirname(os.path.abspath(__file__))
sp = importlib.util.spec_from_file_location("mbpack", os.path.join(here, "..", "..", "board", "samsung", "exynos-mobile", "multiboot", "mb-pack.py"))
mbpack = importlib.util.module_from_spec(sp); sp.loader.exec_module(mbpack)
rom1 = bootimg(kernel("ROM1-FALLBACK-IN-BOOT"), rd, " androidboot.super_partition=system")
bootpart, _, _, _ = mbpack.pack(os.urandom(300000), rom1, 60 << 20)
desc = mbpack.parse(bootpart)["ramdisk"]
blob = desc
open(os.path.join(out, "fallback.bin"), "wb").write(desc)
bad = bytearray(desc); bad[20] ^= 1
open(os.path.join(out, "fallback-bad.bin"), "wb").write(bytes(bad))

# first loader's tree with the initrd range of the fallback blob
t2 = os.path.join(out, "tree.dtb")
shutil.copy(tree, t2)
end = FALLBACK_ADDR + -(-len(blob) // 2048) * 2048
subprocess.run(["fdtput", "-t", "x", t2, "/chosen", "linux,initrd-start", "%x" % FALLBACK_ADDR], check=True)
subprocess.run(["fdtput", "-t", "x", t2, "/chosen", "linux,initrd-end", "%x" % end], check=True)

# the card
root = os.path.join(out, "cardroot", "u-boot")
shutil.rmtree(os.path.join(out, "cardroot"), ignore_errors=True)
for p, d in files.items():
    fp = os.path.join(root, p); os.makedirs(os.path.dirname(fp), exist_ok=True); open(fp, "wb").write(d)
MIB = 1 << 20
total = 520 * MIB
disk = os.path.join(out, "card.img")
open(disk, "wb").truncate(total)
subprocess.run(["sfdisk", "-q", disk], input=("label: gpt\nstart=2048, size=%d, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7, name=card\n"
               "size=2048, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=misc\n"
               "size=%d, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=boot\n"
               "size=16384, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=boot2\n"
               "size=16384, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=recovery2\n"
               "size=2048, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=dtb2\n"
               "size=4096, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name=dtbo2\n"
               % ((400 * MIB) // 512, (64 * MIB) // 512)).encode(), check=True)
part = os.path.join(out, "p1.img"); open(part, "wb").truncate(400 * MIB)
subprocess.run(["mkfs.vfat", "-F", "32", "-n", "CARD", part], check=True, stdout=subprocess.DEVNULL)
subprocess.run(["mcopy", "-s", "-i", part, root, "::/"], check=True)
with open(disk, "r+b") as f, open(part, "rb") as p:
    f.seek(2048 * 512); shutil.copyfileobj(p, f)
os.unlink(part)
starts = [int(m) for m in __import__("re").findall(r"start=\s*(\d+)", subprocess.run(["sfdisk", "-d", disk], capture_output=True, text=True).stdout)]
# ROM 2 installed in slot 2: its boot and recovery images and its own trees
ov_blob = open(ov, "rb").read()
slot = [bootimg(kernel("ROM2-SLOT"), rd, " androidboot.super_partition=super2"),
        bootimg(kernel("ROM2-RECOVERY"), rd, " androidboot.super_partition=super2"),
        dttable([(open(base, "rb").read(), 0x00, 0xff)]),
        dttable([(ov_blob, 0x04, 0x0f), (ov_blob, 0x10, 0x19), (ov_blob, 0x1a, 0xff)])]
with open(disk, "r+b") as f:
    f.seek(starts[2] * 512); f.write(bootpart)
    for i, blob in enumerate(slot):
        f.seek(starts[3 + i] * 512); f.write(blob)
nocard = os.path.join(out, "nocard.img")
subprocess.run(["cp", "--sparse=always", disk, nocard], check=True)
with open(nocard, "r+b") as f:
    f.seek(starts[0] * 512); f.write(b"\0" * MIB)
# the same without a card and with the fallback damaged (one byte of it flipped), and with no boot image at all
fo = __import__("struct").unpack("<I", desc[8:12])[0]
bad = os.path.join(out, "nocard-badfb.img")
subprocess.run(["cp", "--sparse=always", nocard, bad], check=True)
with open(bad, "r+b") as f:
    f.seek(starts[2] * 512 + fo + 5000); b = f.read(1); f.seek(-1, 1); f.write(bytes([b[0] ^ 1]))
noimg = os.path.join(out, "nocard-noimg.img")
subprocess.run(["cp", "--sparse=always", nocard, noimg], check=True)
with open(noimg, "r+b") as f:
    f.seek(starts[2] * 512); f.write(b"\0" * 4096)
# misc: BCB, command at offset 0 (32 bytes)
print("fallback %d bytes at %#x, card %s" % (len(blob), FALLBACK_ADDR, disk))
