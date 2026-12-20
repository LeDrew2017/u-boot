#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0+
"""Build and check the /u-boot folder of the card that the boot script reads.

usage:
  mb-card.py add <card-root> <name> --title T --image boot.img
             [--base base.dtb --overlay overlay.dtbo --dtbo-idx N] [--cmdline "..."]
  mb-card.py default <card-root> <name>
  mb-card.py remove <card-root> <name>
  mb-card.py check <card-root>

<card-root> is the mounted card (or any folder); everything goes under
<card-root>/u-boot/<name>/ plus entries/<name>.conf and boot.txt. The entry
records the sha256 of the image, which the loader checks before it starts it.
With --base the entry builds the tree from files (e_dt=build), otherwise the
loader uses the first loader's tree as it is. Nothing outside <card-root>/u-boot
is touched; existing files of the same name are replaced.
"""
import argparse, hashlib, os, re, shutil, sys

def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()

def paths(root):
    d = os.path.join(root, "u-boot")
    return d, os.path.join(d, "boot.txt"), os.path.join(d, "entries")

def read_boot(path):
    kv = {"mb_entries": "", "mb_default": ""}
    if os.path.exists(path):
        for l in open(path):
            if "=" in l:
                k, v = l.rstrip("\n").split("=", 1); kv[k] = v
    return kv

def write_boot(path, kv):
    open(path, "w").write("mb_entries=%s\nmb_default=%s\n" % (kv["mb_entries"], kv["mb_default"]))

def valid_name(n):
    if not re.fullmatch(r"[a-z0-9][a-z0-9_-]{0,30}", n):
        sys.exit("name must be lowercase letters, digits, - and _ (max 31)")

def add(a):
    valid_name(a.name)
    if "=" in a.title or "\n" in a.title:
        sys.exit("the menu title cannot contain '=' or a newline")
    d, boot, ents = paths(a.root)
    os.makedirs(ents, exist_ok=True)
    open(os.path.join(d, ".nomedia"), "a").close()
    odir = os.path.join(d, a.name); os.makedirs(odir, exist_ok=True)
    def put(src, dst):
        shutil.copyfile(src, os.path.join(odir, dst)); return "%s/%s" % (a.name, dst)
    img = put(a.image, "boot.img")
    lines = ["e_title=%s" % a.title, "e_image=%s" % img, "e_sha256=%s" % sha(a.image)]
    if a.base:
        lines += ["e_dt=build", "e_base=%s" % put(a.base, "base.dtb")]
        if a.overlay:
            lines.append("e_overlay=%s" % put(a.overlay, "overlay.dtbo"))
        if a.dtbo_idx is not None:
            lines.append("e_dtbo_idx=%d" % a.dtbo_idx)
    if a.cmdline:
        lines.append("e_cmdline=%s" % a.cmdline)
    open(os.path.join(ents, a.name + ".conf"), "w").write("\n".join(lines) + "\n")
    kv = read_boot(boot)
    names = kv["mb_entries"].split()
    if a.name not in names:
        names.append(a.name)
    kv["mb_entries"] = " ".join(names)
    kv["mb_default"] = kv["mb_default"] or a.name
    write_boot(boot, kv)
    print("added %s (default: %s)" % (a.name, kv["mb_default"]))

def default(a):
    d, boot, ents = paths(a.root); kv = read_boot(boot)
    if a.name not in kv["mb_entries"].split():
        sys.exit("no entry %s" % a.name)
    kv["mb_default"] = a.name; write_boot(boot, kv); print("default is now", a.name)

def remove(a):
    d, boot, ents = paths(a.root); kv = read_boot(boot)
    names = [n for n in kv["mb_entries"].split() if n != a.name]
    kv["mb_entries"] = " ".join(names)
    if kv["mb_default"] == a.name:
        kv["mb_default"] = names[0] if names else ""
    write_boot(boot, kv)
    for p in (os.path.join(ents, a.name + ".conf"),):
        if os.path.exists(p): os.unlink(p)
    shutil.rmtree(os.path.join(d, a.name), ignore_errors=True)
    print("removed", a.name)

def check(a):
    d, boot, ents = paths(a.root); kv = read_boot(boot); bad = 0
    names = kv["mb_entries"].split()
    if not names: print("no entries"); return 1
    if kv["mb_default"] not in names:
        print("default %r is not an entry" % kv["mb_default"]); bad += 1
    for n in names:
        conf = os.path.join(ents, n + ".conf")
        if not os.path.exists(conf): print("%s: no entry file" % n); bad += 1; continue
        e = dict(l.rstrip("\n").split("=", 1) for l in open(conf) if "=" in l)
        for key in ("e_title", "e_image", "e_sha256"):
            if key not in e: print("%s: %s missing" % (n, key)); bad += 1
        img = os.path.join(d, e.get("e_image", ""))
        if not os.path.isfile(img): print("%s: image missing" % n); bad += 1
        elif sha(img) != e.get("e_sha256"): print("%s: IMAGE DOES NOT MATCH ITS HASH" % n); bad += 1
        else: print("%s: ok (%s)" % (n, e["e_title"]))
        if e.get("e_dt") == "build":
            for key in ("e_base", "e_overlay"):
                if key in e and not os.path.isfile(os.path.join(d, e[key])):
                    print("%s: %s missing" % (n, key)); bad += 1
    return 1 if bad else 0

def main():
    ap = argparse.ArgumentParser(); sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("add"); p.add_argument("root"); p.add_argument("name"); p.add_argument("--title", required=True)
    p.add_argument("--image", required=True); p.add_argument("--base"); p.add_argument("--overlay")
    p.add_argument("--dtbo-idx", type=int); p.add_argument("--cmdline")
    for c in ("default", "remove"):
        q = sub.add_parser(c); q.add_argument("root"); q.add_argument("name")
    q = sub.add_parser("check"); q.add_argument("root")
    a = ap.parse_args()
    sys.exit({"add": add, "default": default, "remove": remove, "check": check}[a.cmd](a) or 0)

if __name__ == "__main__":
    main()
