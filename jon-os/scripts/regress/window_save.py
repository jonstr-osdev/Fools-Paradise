"""QEMU snapshot regression for Paradise saves and focus at 1920x1080."""
import argparse
from pathlib import Path
import tempfile
import time

from qh import Machine


def exercise(m):
    def expect(marker):
        if m.wait_for(marker, 20) is None:
            raise AssertionError(f"Missing {marker!r}\\n{m.dbgtext()[-1000:]}")
        time.sleep(0.5)
        print("PASS", marker, flush=True)

    def key(k):
        m.key(k)
        time.sleep(0.6)

    expect("FOOL:REPL")
    m.send_line("paradise();")
    expect("PARADISE:ALIVE")
    for i, name in enumerate(("one", "two")):
        if i:
            key("ctrl-t")
        m.type_text(f'log::info("tab_{name}");')
        key("ctrl-s")
        m.send_line(name + ".mosl")
        expect(f"basename='{name}.mosl'")
    key("ctrl-pgup")
    key("end")
    m.type_text('log::info("added");')
    key("ctrl-s")
    if m.dbgtext().count("fpfs_write rc=0 read_only=1") != 3:
        raise AssertionError(m.dbgtext()[-900:])
    key("esc")
    expect("PARADISE:EXIT")
    m.send_line('load("/one.mosl");')
    expect("[INF] tab_one")
    expect("[INF] added")
    m.send_line('load("/two.mosl");')
    expect("[INF] tab_two")


def overlap(m):
    def expect(marker):
        if m.wait_for(marker, 20) is None:
            raise AssertionError(m.dbgtext()[-900:])
        time.sleep(0.6)

    def colors(tag):
        width, height, data = m.shot(tag)
        if (width, height) != (1920, 1080):
            raise AssertionError("This test requires the standard 1920x1080 mode")
        return len({data[i:i+3] for y in range(400, 560) for x in range(980, 1180)
                    for i in [(y * width + x) * 3]})

    expect("FOOL:REPL")
    m.send_line('tools::img_ld("/img/terry-a-davis.bmp");')
    expect("IMG_LD: render complete")
    m.send_line('paradise("/tests/game/raycast.mosl");')
    expect("PARADISE:ALIVE")
    m.key("f4")
    expect("CHILD:PRE-EXEC")
    time.sleep(1)
    ray = colors("ray")
    m.key("alt-tab")
    expect("WM:FOCUS id=2 previous=3 band=0")
    editor = colors("editor")
    m.key("alt-tab")
    expect("WM:FOCUS id=1 previous=2 band=0")
    viewer = colors("viewer")
    if not (editor < ray < 1000 < viewer):
        raise AssertionError(f"Unexpected overlap colors {ray}, {editor}, {viewer}")
    print("PASS raycast, Paradise and image viewer stacking", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("disk", type=Path)
    parser.add_argument("--port", type=int, default=46863)
    args = parser.parse_args()
    for check in (exercise, overlap):
        with tempfile.TemporaryDirectory() as work:
            machine = Machine(check.__name__, args.disk.resolve(), args.port, work, mem="1G")
            try:
                check(machine)
            finally:
                machine.close()
