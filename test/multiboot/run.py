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
nocard = fx + "/nocard.img"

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
out = run(["run mb_auto"], disk=nocard)
check("no card: fallback in boot", out, ["no /u-boot/boot.txt", "KERNEL-RUNNING ROM1-FALLBACK-IN-BOOT"])
out = run(['setenv mb_cfg "setenv mb_entries bad; setenv mb_default bad"', "run mb_auto"])
check("failing default: fallback in boot", out, ["HASH MISMATCH", "KERNEL-RUNNING ROM1-FALLBACK-IN-BOOT"])
out = run(["setenv mb_default nonexistent", "run mb_auto", "echo STEP-DONE"], disk=fx + "/nocard-badfb.img", stop="STEP-DONE")
check("damaged fallback is refused", out, ["fallback image is damaged"], ["KERNEL-RUNNING"])
out = run(["run mb_menu", "printenv bootmenu_0 bootmenu_1 bootmenu_2 bootmenu_3 bootmenu_9 bootmenu_10 bootmenu_11 bootmenu_12",
           "printenv bootmenu_hdr_2 bootmenu_ftr_0", "echo STEP-DONE"], stop="STEP-DONE")
check("menu: OSes, card, then the rest", out, ["bootmenu_0=ROM 1=run mb_fallback", "bootmenu_1=ROM 2=", "bootmenu_2=ROM 2 Recovery=",
      "bootmenu_3=SD card: ROM 1 Infinity=", "bootmenu_9=Tools=", "bootmenu_10=Reboot=", "bootmenu_11=Power off=",
      "bootmenu_hdr_2=  Boot menu", "bootmenu_ftr_0=  ---"], ["bootmenu_12="])
out = run(["run mb_menu_tools", "printenv bootmenu_0 bootmenu_1 bootmenu_6 bootmenu_7 bootmenu_hdr_2", "echo STEP-DONE"], stop="STEP-DONE")
check("tools menu", out, ["bootmenu_0=Back=", "bootmenu_1=Fastboot mode=", "bootmenu_6=Driver tree=", "bootmenu_hdr_2=  Tools"],
      ["bootmenu_7="])
out = run(["setenv mb_slots 3", "run mb_menu", "printenv bootmenu_1", "echo STEP-DONE"], stop="STEP-DONE")
check("no slot partitions: no slot items", out, ["bootmenu_1=SD card: "], ["ROM 3"])

# OS slot 2 on the phone's storage: boot2 / recovery2 with the tree from dtb2 + dtbo2
out = run(["setenv mb_slot 2", "setenv mb_kind boot", "run mb_slot_boot"], dump=[["@mb_a_fdt", "0x200000", fx + "/slot2.dtb"]])
check("slot 2 boots from boot2", out, ["mbdtsel: revision 26: entry 0 of 1", "mbdtsel: revision 26: entry 2 of 3", "KERNEL-RUNNING ROM2-SLOT"])
cmp_ = subprocess.run([sys.executable, here + "/dtcompare.py", fx + "/slot2.dtb", tree], capture_output=True, text=True).stdout
paths = set(re.findall(r"^(/\S*|/) :: (\S+)$", cmp_, re.M))
unexpected = [p for p in paths if p not in allowed and not p[0].startswith("/memory@")]
check("slot 2 tree = first loader's tree", cmp_, problems=["differs at %s" % sorted(unexpected)] if unexpected else [])
args = subprocess.run(["fdtget", fx + "/slot2.dtb", "/chosen", "bootargs"], capture_output=True, text=True).stdout.split()
check("slot 2 command line", "", problems=[] if (args.count("androidboot.super_partition=super2") == 1 and
      "androidboot.dtbo_idx=2" in args and "androidboot.dtbo_idx=9" not in args) else ["command line wrong"])
out = run(["setenv mb_slot 2", "setenv mb_kind recovery", "run mb_slot_boot"])
check("slot 2 recovery from recovery2", out, ["KERNEL-RUNNING ROM2-RECOVERY"])
out = run(["setenv mb_name rom2test", "run mb_init", "run mb_card", "run mb_boot"])
check("card test kernel with slot 2 tree", out, ["mb: hash ok", "mbdtsel: revision 26: entry 2 of 3", "KERNEL-RUNNING ROM2-TEST-FROM-CARD"])
out = run(["setenv mb_slot 3", "setenv mb_kind boot", "run mb_slot_boot", "echo STEP-DONE"], stop="STEP-DONE")
check("missing slot is refused", out, ["no boot image in boot3", "ROM 3 did not start"], ["KERNEL-RUNNING"])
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
out = run(["setenv mb_use_card 0", "run mb_menu", "printenv bootmenu_3", "echo STEP-DONE"], stop="STEP-DONE")
check("card off: menu offers the card", out, ["bootmenu_3=Scan SD card="])

# the fallback is read from the boot partition, descriptor included: the ramdisk handed over is not used
check("fallback read from the boot partition", run(["run mb_auto"], disk=nocard, fb="tree.dtb"),
      [r"mbread: 0x[0-9a-f]+ bytes from virtio 0#boot at 0x100000", "KERNEL-RUNNING ROM1-FALLBACK-IN-BOOT"])
out = run(["run mb_auto", "echo STEP-DONE"], disk=fx + "/nocard-noimg.img", stop="STEP-DONE")
check("no boot image: nothing started", out, ["no boot image in virtio 0#boot"], ["KERNEL-RUNNING"])
print("\n%d case(s) failed" % failed)
sys.exit(failed)
