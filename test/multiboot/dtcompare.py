#!/usr/bin/env python3
"""Compare two dtbs by (node path, property, value), ignoring what differs for
cosmetic reasons: __symbols__/__fixups__ nodes, phandle values and the labels
dtc prints.  Prints the differences, with values that look like identifiers
(serial numbers) replaced by their length.  usage: dtcompare.py a.dtb b.dtb"""
import re, subprocess, sys

SECRET = re.compile(r'serial|did|ap_serial|R58', re.I)

def load(path):
    t = subprocess.run(["dtc", "-I", "dtb", "-O", "dts", path],
                       capture_output=True, text=True).stdout
    props, stack, path_ = {}, [], ""
    lines = t.splitlines(); i = 0
    while i < len(lines):
        l = lines[i].strip(); i += 1
        if l.endswith("{"):
            name = re.sub(r'^[A-Za-z_][\w]*:\s*', '', l[:-1].strip())
            stack.append(name if name != "/" else "")
        elif l == "};":
            stack.pop()
        elif l and not l.startswith(("/dts-v1/", "//", "/*")):
            while not l.endswith(";"):
                l += " " + lines[i].strip(); i += 1
            p = "/".join(stack) or "/"
            if "__symbols__" in p or "__fixups__" in p or "__local_fixups__" in p:
                continue
            k, _, v = l[:-1].partition("=")
            k = k.strip(); v = v.strip()
            if k in ("phandle", "linux,phandle"):
                v = "<phandle>"
            props[(p, k)] = v
    return props

a, b = load(sys.argv[1]), load(sys.argv[2])
def show(v):
    return "<%d chars hidden>" % len(v) if v and SECRET.search(v) else (v[:110] if v else v)
diff = 0
for k in sorted(set(a) | set(b)):
    if a.get(k) != b.get(k):
        # a changed phandle reference is cosmetic only if both sides are numeric cell lists of same length
        va, vb = a.get(k), b.get(k)
        if va and vb and va.startswith("<") and vb.startswith("<") and len(va.split()) == len(vb.split()) \
           and k[1].startswith(("pinctrl-", "clocks", "interrupt-parent", "iommus", "power-domains", "regulator", "phy", "dmas")):
            continue
        diff += 1
        print("%s :: %s\n   A: %s\n   B: %s" % (k[0], k[1], show(va), show(vb)))
print("differences:", diff)
