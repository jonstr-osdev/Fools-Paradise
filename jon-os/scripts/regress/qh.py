import json
import os
import re
import socket
import subprocess
import time
import zlib
import struct
import hashlib

QEMU = os.environ.get("QEMU_EXE", r"C:\Program Files\qemu\qemu-system-x86_64.exe")

KEYS = {
    ' ': 'spc', ';': 'semicolon', '=': 'equal', ',': 'comma', '.': 'dot', '\\': 'backslash',
    '-': 'minus', '/': 'slash', "'": 'apostrophe', '[': 'bracket_left', ']': 'bracket_right',
    '\n': 'ret',
}
SHIFT = {
    '<': 'comma', '>': 'dot', '+': 'equal', '(': '9', ')': '0', '"': 'apostrophe', '%': '5',
    '{': 'bracket_left', '}': 'bracket_right', '!': '1', '*': '8', '_': 'minus', ':': 'semicolon',
}


class Machine:
    def __init__(self, tag, disk, port, workdir, mem="4G", vga="std"):
        self.tag = tag
        self.workdir = workdir
        self.dbg = os.path.join(workdir, "dbg_%s.log" % tag)
        if os.path.exists(self.dbg):
            os.remove(self.dbg)
        args = [QEMU, "-drive", "format=raw,file=%s,index=0,if=ide,snapshot=on" % disk,
                "-display", "none", "-vga", vga, "-m", mem, "-accel", "tcg,thread=multi",
                "-cpu", "max", "-smp", "2", "-no-reboot", "-debugcon", "file:%s" % self.dbg,
                "-qmp", "tcp:127.0.0.1:%d,server,nowait" % port,
                "-device", "qemu-xhci,id=xhci", "-device", "usb-mouse,bus=xhci.0",
                "-device", "usb-kbd,bus=xhci.0"]
        self.p = subprocess.Popen(args, creationflags=0x08000000 if os.name == "nt" else 0)
        self.sock = None
        for _ in range(150):
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
                break
            except OSError:
                time.sleep(0.1)
        self.f = self.sock.makefile("rw")
        self.f.readline()
        self.cmd("qmp_capabilities")

    def cmd(self, name, **args):
        self.f.write(json.dumps({"execute": name, "arguments": args}) + "\n")
        self.f.flush()
        while True:
            line = self.f.readline()
            if not line:
                return None
            d = json.loads(line)
            if "return" in d or "error" in d:
                return d

    def hmp(self, c):
        r = self.cmd("human-monitor-command", **{"command-line": c})
        return r.get("return", "") if r else ""

    def dbgtext(self):
        try:
            with open(self.dbg, "rb") as fh:
                return fh.read().decode("latin-1")
        except OSError:
            return ""

    def wait_for(self, marker, timeout=60):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if marker in self.dbgtext():
                return time.time() - t0
            time.sleep(0.05)
        return None

    def read_u64(self, addr):
        m = re.search(r":\s+0x([0-9a-f]+)", self.hmp("xp /1gx 0x%x" % addr))
        return int(m.group(1), 16) if m else 0

    def key(self, k, hold=40):
        self.hmp("sendkey %s %d" % (k, hold))
        time.sleep(hold / 1000.0 + 0.06)

    def type_text(self, s):
        for ch in s:
            if ch in KEYS:
                self.key(KEYS[ch])
            elif ch in SHIFT:
                self.key("shift-" + SHIFT[ch])
            elif ch.isupper():
                self.key("shift-" + ch.lower())
            else:
                self.key(ch)

    def wheel(self, up=True, n=1):
        b = "wheel-up" if up else "wheel-down"
        for _ in range(n):
            self.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": b}}])
            self.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": b}}])
            time.sleep(0.15)

    def jiggle(self, seconds):
        t0 = time.time()
        sign = 1
        while time.time() - t0 < seconds:
            self.cmd("input-send-event", events=[{"type": "rel", "data": {"axis": "x", "value": 6 * sign}},
                                                 {"type": "rel", "data": {"axis": "y", "value": 3 * sign}}])
            sign = -sign
            time.sleep(0.01)

    def shot(self, name):
        path = os.path.join(self.workdir, name + ".ppm")
        if os.path.exists(path):
            os.remove(path)
        self.hmp("screendump %s" % path)
        for _ in range(80):
            if os.path.exists(path) and os.path.getsize(path) > 100:
                time.sleep(0.2)
                break
            time.sleep(0.1)
        return read_ppm(path)

    def host_cpu_ms(self):
        out = subprocess.run(["powershell", "-NoProfile", "-Command",
                              "(Get-Process -Id %d).Threads | ForEach-Object { '{0} {1}' -f $_.Id, $_.TotalProcessorTime.TotalMilliseconds }" % self.p.pid],
                             capture_output=True, text=True).stdout
        d = {}
        for line in out.split("\n"):
            p = line.split()
            if len(p) == 2:
                d[int(p[0])] = float(p[1])
        return d

    def vcpu_threads(self):
        r = self.hmp("info cpus")
        return {int(m.group(1)): int(m.group(2)) for m in re.finditer(r"CPU #(\d+): thread_id=(\d+)", r)}

    def close(self):
        try:
            self.cmd("quit")
        except Exception:
            pass
        try:
            self.p.kill()
        except Exception:
            pass


def read_ppm(path):
    with open(path, "rb") as fh:
        data = fh.read()
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]


def band_hashes(img, band=16):
    w, h, px = img
    return [hashlib.md5(px[y * w * 3:(y + band) * w * 3]).hexdigest() for y in range(0, h, band)]


def band_is_blank(img, idx, band=16):
    w, h, px = img
    chunk = px[idx * band * w * 3:(idx + 1) * band * w * 3]
    return not any(chunk)


def stable_bands(img):
    hs = band_hashes(img)
    live = [i for i in range(len(hs)) if not band_is_blank(img, i)]
    skip = set(live[-2:])
    return {i: hs[i] for i in range(1, len(hs)) if i not in skip}


def count_red(img):
    w, h, px = img
    n = 0
    for i in range(0, len(px) - 2, 3):
        if px[i] > 100 and px[i + 1] < 60 and px[i + 2] < 60:
            n += 1
    return n


def save_png(img, path):
    w, h, px = img
    raw = b"".join(b"\x00" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    with open(path, "wb") as fh:
        fh.write(png)
