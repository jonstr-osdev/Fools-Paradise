"""Edit the full ASV in Paradise on disposable USB disks and check FPFS directly."""
import argparse
import hashlib
from pathlib import Path
import struct
import tempfile
import time

from integrity import Check, Machine


NAME = "bible/american-standard-version.txt"


def read_bible(disk):
    base = 33 * 512
    with disk.open("rb") as fp:
        fp.seek(base + 32)
        lba, sectors = struct.unpack("<II", fp.read(8))
        size = sectors * 512
        for part in NAME.split("/"):
            fp.seek(base + lba * 512)
            entries = fp.read(size)
            for pos in range(0, size, 128):
                if entries[pos] & 0x81 != 1:
                    continue
                name = entries[pos+36:pos+96].split(b"\0")[0]
                if name == part.encode():
                    lba, size = struct.unpack_from("<II", entries, pos+20)
                    break
            else:
                raise AssertionError(f"Missing FPFS entry {part}")
        fp.seek(base + lba * 512)
        return fp.read(size)


def verify(disk, expected):
    actual = read_bible(disk)
    if actual != expected:
        raise AssertionError(f"Expected {len(expected)} bytes, got {len(actual)} "
                             f"beginning {actual[:30]!r}, ending {actual[-30:]!r}")
    print("PASS FPFS byte comparison", len(actual), hashlib.sha256(actual).hexdigest(), flush=True)


def edit(disk, work, port, before, restore):
    m = Machine("bible", disk, port, work, mem="1G", disposable_usb=True)
    try:
        c = Check(m)
        c.line(f'paradise("/{NAME}");')
        rows = before.count(b"\n") + 1
        c.wait(f"PARADISE:OPEN rows={rows} bytes={len(before)} /{NAME}")
        time.sleep(.8)
        c.key("ctrl-home", "delete" if restore else "x",
              "ctrl-end", "backspace" if restore else "z", "ctrl-s")
        c.wait("fpfs_write rc=0 read_only=1")
        time.sleep(1)
        c.key("ctrl-s")
        c.wait("PARADISE:SAVE: unchanged")
        time.sleep(.6)
        c.key("esc")
        if m.wait_for("PARADISE:EXIT", 60) is None:
            raise AssertionError(m.dbgtext()[-1200:])
        c.check(not any(t in m.dbgtext() for t in ("EXCEPTION", "PANIC", "TASK:CRASH", "HEAP CORRUPTION")),
                f"Paradise opened {rows} rows, edited both ends, saved and restored read-only mode")
    finally:
        m.close()
    return Path(work) / "usb-test.img"


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("disk", type=Path)
    parser.add_argument("--port", type=int, default=47180)
    args = parser.parse_args()
    original = (Path(__file__).resolve().parents[2] / "rootfs" / NAME).read_bytes()
    changed = b"x" + original + b"z"
    verify(args.disk, original)
    with tempfile.TemporaryDirectory() as first, tempfile.TemporaryDirectory() as second:
        edited = edit(args.disk.resolve(), first, args.port, original, False)
        verify(edited, changed)
        restored = edit(edited, second, args.port+1, changed, True)
        verify(restored, original)
