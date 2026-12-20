#!/usr/bin/env python3
"""Run the QEMU build of U-Boot, preload files, send commands, dump memory.

usage: qemu_uboot.py spec.json
spec: {"uboot": path, "load": [[file, addr], ...], "disk": path-or-null,
       "cmds": [str, ...], "dump": [[addr, size, outfile], ...],
       "timeout": seconds, "stop_on": "text ending the run" (optional)}
Prints the console output after the first command.  Nothing but QEMU is run.
"""
import json, os, re, select, socket, subprocess, sys, tempfile, time

def main():
    spec = json.load(open(sys.argv[1]))
    sock = tempfile.mktemp(prefix="qmon", dir="/tmp/claude-1000/s/243538650042/scratchpad")
    cmd = ["qemu-system-aarch64", "-M", "virt,secure=off", "-cpu", "cortex-a57",
           "-m", "3G", "-nographic", "-smp", "1", "-bios", spec["uboot"],
           "-qmp", "unix:%s,server,nowait" % sock]
    for f, a in spec.get("load", []):
        cmd += ["-device", "loader,file=%s,addr=%s,force-raw=on" % (f, a)]
    if spec.get("disk"):
        cmd += ["-drive", "file=%s,if=none,format=raw,id=d0" % spec["disk"],
                "-device", "virtio-blk-device,drive=d0"]
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, bufsize=0)
    out = b""; sent = 0; seen = 0
    cmds = spec["cmds"]; t0 = time.time(); to = spec.get("timeout", 120)
    stop = spec.get("stop_on"); idle = time.time()
    while time.time() - t0 < to:
        r, _, _ = select.select([p.stdout], [], [], 0.3)
        if r:
            d = os.read(p.stdout.fileno(), 1 << 16)
            if not d: break
            out += d; idle = time.time()
        # a prompt after everything sent so far -> send the next command
        if sent <= len(cmds) and out.endswith(b"=> ") and len(out) != seen and time.time() - idle > 0.2:
            seen = len(out)
            if sent < len(cmds):
                p.stdin.write(cmds[sent].encode() + b"\n"); sent += 1
            else:
                break
        if stop and stop.encode() in out and time.time() - idle > 3:
            break
    areas = dict((n, v) for n, v in re.findall(r"mbarena: (\w+)\s+0x([0-9a-f]+)", out.decode(errors="replace")))
    for a, n, f in spec.get("dump", []):
        if a.startswith("@"):
            a = "0x" + areas[a[1:]]
        m = socket.socket(socket.AF_UNIX); m.settimeout(10); m.connect(sock)
        m.recv(4096)
        for req in ({"execute": "qmp_capabilities"},
                    {"execute": "pmemsave", "arguments": {"val": int(a, 0), "size": int(n, 0), "filename": f}}):
            m.send((json.dumps(req) + "\n").encode()); time.sleep(0.8)
            reply = m.recv(4096).decode(errors="replace")
            if "error" in reply: print("qmp:", reply.strip(), file=sys.stderr)
        m.close()
    p.kill()
    txt = out.decode(errors="replace")
    i = txt.find("=> ")
    print(txt[i:] if i >= 0 else txt)
    try: os.unlink(sock)
    except OSError: pass

main()
