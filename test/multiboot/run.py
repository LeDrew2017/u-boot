#!/usr/bin/env python3
"""Regression suite for the multi-OS boot script, run on QEMU.

usage: run.py <workdir> <qemu-u-boot.bin> <base.dtb> <overlay.dtbo> <first-loader-tree.dtb>

Build the QEMU U-Boot with CONFIG_ENV_SOURCE_FILE="mbtest" (see README) and the
options in README.  The three trees are the phone's stored base tree, the
overlay chosen for the phone's revision, and the tree the first loader passed
on (/sys/firmware/fdt).  They are device data and stay out of the repository.
Exit status is the number of failed cases.
"""
import json, os, re, subprocess, sys

work, uboot, base, ov, tree = [os.path.abspath(a) for a in sys.argv[1:6]]
here = os.path.dirname(os.path.abspath(__file__))
os.makedirs(work, exist_ok=True)
subprocess.run([sys.executable, here + "/mkfixture.py", work + "/fx", base, ov, tree], check=True,
               stdout=subprocess.DEVNULL)
fx = work + "/fx"
card = fx + "/card.img"

def run(cmds, disk=card, fb="fallback.bin", stop="KERNEL-RUNNING", dump=None, timeout=100):
    spec = {"uboot": uboot, "load": [[fx + "/tree.dtb", "0x60500000"], [fx + "/" + fb, "0x62000000"]],
            "disk": disk, "cmds": ["setenv prevbl_fdt_addr 60500000"] + cmds, "dump": dump or [],
            "timeout": timeout, "stop_on": stop}
    json.dump(spec, open(work + "/spec.json", "w"))
    r = subprocess.run([sys.executable, here + "/qemu_uboot.py", work + "/spec.json"],
                       capture_output=True, text=True)
    return r.stdout + r.stderr

failed = 0
def check(name, out, must=(), mustnot=(), problems=()):
    global failed
    bad = [m for m in must if not re.search(m, out)] + ["unexpected: " + m for m in mustnot if re.search(m, out)] + list(problems)
    print("%-34s %s" % (name, "ok" if not bad else "FAILED " + "; ".join(bad)))
    failed += bool(bad)

out = run(["run mb_auto"])
check("default entry from the card", out, ["mb: hash ok", "KERNEL-RUNNING ROM1-FROM-CARD", r"mbarena: mb_a_k +0x80200000"],
      ["Moving Image", "Error"])

out = run(["setenv mb_name rom2", "run mb_init", "run mb_card", "run mb_boot"],
          dump=[["@mb_a_fdt", "0x200000", fx + "/rom2.dtb"]])
check("second OS, tree built from files", out, ["KERNEL-RUNNING ROM2-FROM-CARD"])
cmp_ = subprocess.run([sys.executable, here + "/dtcompare.py", fx + "/rom2.dtb", tree], capture_output=True, text=True).stdout
paths = set(re.findall(r"^(/\S*|/) :: (\S+)$", cmp_, re.M))
allowed = {("/chosen", "bootargs"), ("/chosen", "linux,initrd-start"), ("/chosen", "linux,initrd-end"),
           ("/chosen", "smbios3-entrypoint"), ("/chosen", "u-boot,version"), ("/", "/memreserve/")}
unexpected = [p for p in paths if p not in allowed and not p[0].startswith("/memory@")]
check("second OS tree = first loader's tree", cmp_, problems=["differs at %s" % sorted(unexpected)] if unexpected else [])
args = subprocess.run(["fdtget", fx + "/rom2.dtb", "/chosen", "bootargs"], capture_output=True, text=True).stdout.split()
live = subprocess.run(["fdtget", tree, "/chosen", "bootargs"], capture_output=True, text=True).stdout.split()
ok = (args.count("androidboot.super_partition=super2") == 1 and "androidboot.dtbo_idx=9" not in args and
      "androidboot.dtbo_idx=3" in args and "rom2.extra=1" in args and len(args) == len(live) + 3 and
      [a for a in args if "serialno" in a] == [a for a in live if "serialno" in a])
check("second OS command line", "", problems=[] if ok else ["command line wrong"])

out = run(["setenv mb_name bad", "run mb_init", "run mb_card", "run mb_boot", "echo STEP-DONE"], stop="STEP-DONE")
check("wrong hash is refused", out, ["HASH MISMATCH"], ["KERNEL-RUNNING"])
out = run(["setenv mb_name nohash", "run mb_init", "run mb_card", "run mb_boot", "echo STEP-DONE"], stop="STEP-DONE")
check("entry without hash is refused", out, ["no e_sha256"], ["KERNEL-RUNNING"])
out = run(["run mb_auto"], disk=None)
check("no card: fallback in boot", out, ["no /u-boot/boot.txt", "KERNEL-RUNNING ROM1-FALLBACK-IN-BOOT"])
out = run(['setenv mb_cfg "setenv mb_entries bad; setenv mb_default bad"', "run mb_auto"])
check("failing default: fallback in boot", out, ["HASH MISMATCH", "KERNEL-RUNNING ROM1-FALLBACK-IN-BOOT"])
out = run(["setenv mb_default nonexistent", "run mb_auto", "echo STEP-DONE"], disk=None, fb="fallback-bad.bin", stop="STEP-DONE")
check("damaged fallback is refused", out, ["fallback image is damaged"], ["KERNEL-RUNNING"])
out = run(["run mb_menu", "printenv bootmenu_0 bootmenu_5 bootmenu_6", "echo STEP-DONE"], stop="STEP-DONE")
check("menu from the card", out, ["bootmenu_0=ROM 1 Infinity=", "bootmenu_5=ROM 1 from the boot partition", "bootmenu_6=Continue Boot"])
out = run(["setenv mb_name long", "run mb_init", "run mb_card", "run mb_boot"], dump=[["@mb_a_fdt", "0x200000", fx + "/long.dtb"]])
n = len(subprocess.run(["fdtget", fx + "/long.dtb", "/chosen", "bootargs"], capture_output=True, text=True).stdout.strip())
check("command line over 5000 characters", out, ["KERNEL-RUNNING LONG-CMDLINE"], problems=[] if n > 5000 else ["only %d characters" % n])

# boot-once through the BCB on the misc partition: the first boot is ROM 2, the second the default
import shutil
bcb = fx + "/card-bcb.img"
shutil.copy(card, bcb)
sec = [int(m) for m in re.findall(r"start=\s*(\d+)", subprocess.run(["sfdisk", "-d", bcb], capture_output=True, text=True).stdout)][1]
with open(bcb, "r+b") as f:
    f.seek(sec * 512); f.write(b"bootonce-rom2\0".ljust(32, b"\0"))
out = run(["run mb_auto"], disk=bcb)
check("boot-once request starts ROM 2", out, ["KERNEL-RUNNING ROM2-FROM-CARD"])
out = run(["run mb_auto"], disk=bcb)
check("and is gone on the next boot", out, ["KERNEL-RUNNING ROM1-FROM-CARD"], ["ROM2"])
# the card switch: with the card off the phone starts the fallback and the menu offers to turn it on
out = run(["setenv mb_use_card 0", "run mb_auto"])
check("card off: fallback in boot", out, ["KERNEL-RUNNING ROM1-FALLBACK-IN-BOOT"], ["hash ok", "boot.txt"])
out = run(["setenv mb_use_card 0", "run mb_menu", "printenv bootmenu_0", "echo STEP-DONE"], stop="STEP-DONE")
check("card off: menu offers the card", out, ["bootmenu_0=Use the card now"])

# the packing tool: a raw-kernel image through make_fallback is accepted by the script as the fallback in boot
import importlib.util
sp = importlib.util.spec_from_file_location("mbpack", os.path.join(here, "..", "..", "board", "samsung", "exynos-mobile", "multiboot", "mb-pack.py"))
mbpack = importlib.util.module_from_spec(sp); sp.loader.exec_module(mbpack)
rom1 = open(fx + "/cardroot/u-boot/rom2/boot.img", "rb").read()
blob, _ = mbpack.make_fallback(rom1)
open(fx + "/fallback-packed.bin", "wb").write(blob)
subprocess.run(["fdtput", "-t", "x", fx + "/tree.dtb", "/chosen", "linux,initrd-end", "%x" % (0x62000000 + len(blob))], check=True)
out = run(["run mb_auto"], disk=None, fb="fallback-packed.bin")
check("packed fallback (mb-pack.py)", out, ["KERNEL-RUNNING ROM2-FROM-CARD"])
print("\n%d case(s) failed" % failed)
sys.exit(failed)
