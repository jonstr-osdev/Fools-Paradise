import json
import os
import re
import shutil
import socket
import subprocess
import time
import zlib
import struct
import hashlib

QEMU = (
    os.environ.get("QEMU")
    or os.environ.get("QEMU_EXE")
    or shutil.which("qemu-system-x86_64")
    or r"C:\Program Files\qemu\qemu-system-x86_64.exe"
)

KEYS = {
    ' ': 'spc', ';': 'semicolon', '=': 'equal', ',': 'comma', '.': 'dot', '\\': 'backslash',
    '-': 'minus', '/': 'slash', "'": 'apostrophe', '[': 'bracket_left', ']': 'bracket_right',
    '\n': 'ret', '\t': 'tab', '\b': 'backspace', '`': 'grave_accent',
}
SHIFT = {
    '<': 'comma', '>': 'dot', '+': 'equal', '(': '9', ')': '0', '"': 'apostrophe', '%': '5',
    '{': 'bracket_left', '}': 'bracket_right', '!': '1', '*': '8', '_': 'minus', ':': 'semicolon',
    '?': 'slash', '@': '2', '#': '3', '$': '4', '^': '6', '&': '7', '|': 'backslash',
    '~': 'grave_accent',
}


class Machine:
    def __init__(self, tag, disk, port, workdir, mem="4G", vga="std", audio=False, *, disposable_usb=False):
        self.tag = tag
        self.workdir = workdir
        self.dbg = os.path.join(workdir, "dbg_%s.log" % tag)
        if os.path.exists(self.dbg):
            os.remove(self.dbg)
        drive = "format=raw,file=%s,index=0,if=ide,snapshot=on" % disk
        usb = []
        if disposable_usb:
            # Keep the source immutable even when testing persistent writes.
            import shutil
            clone = os.path.join(workdir, "usb-test.img")
            with open(disk, "rb") as source, open(clone, "xb") as target:
                shutil.copyfileobj(source, target)
            drive = "format=raw,file=%s,if=none,id=teststick" % clone
            usb = ["-device", "usb-storage,id=stick,drive=teststick,bus=xhci.0,bootindex=1"]
        args = [QEMU, "-drive", drive,
                "-display", "none", "-vga", vga, "-m", mem, "-accel", "tcg,thread=multi",
                "-cpu", "max", "-smp", "2", "-no-reboot", "-debugcon", "file:%s" % self.dbg,
                "-qmp", "tcp:127.0.0.1:%d,server,nowait" % port,
                "-device", "qemu-xhci,id=xhci", *usb, "-device", "usb-mouse,bus=xhci.0",
                "-device", "usb-kbd,bus=xhci.0"]
        if audio:
            args += ["-audiodev", "none,id=snd0", "-device", "intel-hda", "-device", "hda-output,audiodev=snd0"]
        self.p = subprocess.Popen(args, creationflags=0x08000000 if os.name == "nt" else 0)
        self.sock = None
        self.f = None
        deadline = time.monotonic() + 15
        try:
            while self.sock is None:
                if self.p.poll() is not None:
                    raise RuntimeError(f"QEMU exited before QMP startup ({self.p.returncode})")
                try:
                    self.sock = socket.create_connection(("127.0.0.1", port), timeout=0.5)
                except OSError as error:
                    if time.monotonic() >= deadline:
                        raise TimeoutError(f"QMP unavailable on port {port}") from error
                    time.sleep(0.1)
            self.sock.settimeout(5)
            self.f = self.sock.makefile("rw")
            if "QMP" not in json.loads(self.f.readline()) or "return" not in (self.cmd("qmp_capabilities") or {}):
                raise RuntimeError("QMP handshake failed")
            # Screen captures may take longer than startup under host load.
            self.sock.settimeout(20)
        except BaseException:
            self._cleanup()
            raise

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

    def send_line(self, s):
        if s.endswith("\n"):
            s = s[:-1]
        self.type_text(s)
        self.key("ret")

    def _mouse_rel_step(self, dx, dy):
        events = []
        if dx != 0:
            events.append({"type": "rel", "data": {"axis": "x", "value": int(dx)}})
        if dy != 0:
            events.append({"type": "rel", "data": {"axis": "y", "value": int(dy)}})
        if events:
            self.cmd("input-send-event", events=events)

    def mouse_zero(self):
        for _ in range(3):
            self._mouse_rel_step(-800, -800)
            time.sleep(0.08)

    def _mouse_move_delta(self, dx, dy, delay=0.02):
        # Compensate for kernel input.c accel_delta():
        # |d| <= 2 -> d (1x), |d| <= 6 -> (d*3)/2, 7 <= |d| <= 14 -> d*2,
        # |d| > 14 -> d*3 (on >=1600px) / d*2. Cap rel step to 14 so eff = 2x
        # identically at every screen width.
        rem_x = int(dx)
        rem_y = int(dy)
        while rem_x != 0 or rem_y != 0:
            if abs(rem_x) >= 14:
                sx = max(-14, min(14, int(rem_x / 2)))
                eff_x = sx * 2
            else:
                sx = max(-2, min(2, rem_x))
                eff_x = sx
            if abs(rem_y) >= 14:
                sy = max(-14, min(14, int(rem_y / 2)))
                eff_y = sy * 2
            else:
                sy = max(-2, min(2, rem_y))
                eff_y = sy
            self._mouse_rel_step(sx, sy)
            rem_x -= eff_x
            rem_y -= eff_y
            time.sleep(delay)

    def mouse_move_to(self, x, y):
        self.mouse_zero()
        self._mouse_move_delta(x, y, delay=0.02)
        time.sleep(0.04)

    def mouse_click(self, x=None, y=None, btn="left"):
        if x is not None and y is not None:
            self.mouse_move_to(x, y)
        self.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": btn}}])
        time.sleep(0.05)
        self.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": btn}}])
        time.sleep(0.05)

    def mouse_drag(self, x0, y0, x1, y1, steps=8, btn="left"):
        self.mouse_move_to(x0, y0)
        self.cmd("input-send-event", events=[{"type": "btn", "data": {"down": True, "button": btn}}])
        time.sleep(0.05)
        steps = max(1, int(steps))
        cur_x = int(x0)
        cur_y = int(y0)
        for i in range(1, steps + 1):
            nxt_x = int(round(x0 + (x1 - x0) * (i / float(steps))))
            nxt_y = int(round(y0 + (y1 - y0) * (i / float(steps))))
            self._mouse_move_delta(nxt_x - cur_x, nxt_y - cur_y, delay=0.02)
            cur_x = nxt_x
            cur_y = nxt_y
            time.sleep(0.02)
        self.cmd("input-send-event", events=[{"type": "btn", "data": {"down": False, "button": btn}}])
        time.sleep(0.05)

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

    def _cleanup(self):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait()
        if self.f:
            self.f.close()
        if self.sock:
            self.sock.close()

    def close(self):
        try:
            if self.p.poll() is None:
                self.cmd("quit")
                self.p.wait(timeout=5)
        except (OSError, ValueError, subprocess.TimeoutExpired):
            pass
        finally:
            self._cleanup()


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
