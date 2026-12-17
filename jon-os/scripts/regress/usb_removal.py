"""Check USB boot, ordered log writes and removal on a disposable image."""
import argparse
from pathlib import Path
import tempfile
import time

from qh import Machine


def exercise(disk, port, work):
    m = Machine("detach", disk, port, work, disposable_usb=True)

    def expect(marker):
        if m.wait_for(marker, 35) is None:
            raise AssertionError(f"Missing {marker!r}\\n{m.dbgtext()[-900:]}")
        print("PASS", marker, flush=True)

    try:
        expect("FOOL:REPL")
        expect("USB MSC: ready")
        time.sleep(0.6)
        m.send_line("rw;")
        for tag in ("first", "second"):
            m.send_line(f'log::info("disk_marker_{tag}");')
            m.send_line(f'if (log::flush() > 0) log::info("flush_{tag}_ok");')
            expect(f"flush_{tag}_ok")
        m.hmp("device_del stick")
        expect("USB: disconnecting port")
        m.send_line('if (c::fpfs_is_read_only()) log::info("detached_ro");')
        expect("detached_ro")
        m.send_line('if (c::fpfs_set_read_only(0) < 0) log::info("rw_refused");')
        expect("rw_refused")
    finally:
        m.close()

    data = (Path(work) / "usb-test.img").read_bytes()
    gap = data.index(b"disk_marker_second") - data.index(b"disk_marker_first")
    if not 0 < gap < 65536:
        raise AssertionError("Log entries missing or out of order")
    print("PASS ordered disk readback")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("disk", type=Path)
    parser.add_argument("--port", type=int, default=46830)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        exercise(args.disk.resolve(), args.port, work)
