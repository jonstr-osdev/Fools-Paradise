"""Exercise Fool and Paradise on private QEMU snapshots. No guest writes persist."""
import argparse
from pathlib import Path
import tempfile
import time

from qh import Machine


class Check:
    def __init__(self, m):
        self.m = m
        self.wait("FOOL:REPL")
        time.sleep(.6)

    def wait(self, marker, count=1):
        end = time.monotonic() + 18
        while time.monotonic() < end:
            if self.m.dbgtext().count(marker) >= count:
                return
            time.sleep(.1)
        raise AssertionError(f"Missing {marker!r} x{count}\n{self.m.dbgtext()[-1200:]}")

    def key(self, *keys):
        for k in keys:
            self.m.key(k)
            time.sleep(.28)

    def line(self, s):
        self.m.send_line(s)
        time.sleep(.45)

    def check(self, ok, label):
        if not ok:
            raise AssertionError(f"{label}\n{self.m.dbgtext()[-1200:]}")
        print("PASS", label, flush=True)

    def fool(self):
        self.line('c::dbg_log("prior");')
        self.m.type_text('c::dbg_log("draft");')
        self.key('ctrl-up', 'ctrl-down', 'ret')
        self.wait('draft')
        self.m.type_text('{\nc::dbg_log("unfinished");\n')
        self.key('ctrl-up', 'ctrl-down')
        self.check("unfinished" not in self.m.dbgtext(), "history preserves unfinished block")
        self.line('};')
        self.wait("unfinished")
        self.check(self.m.dbgtext().count('prior') == 1, "history restores draft")
        self.line('{\nc::dbg_log("whole");\n};')
        self.wait('whole')
        self.key('up', 'ret')
        self.wait('whole', 2)
        self.key('up', 'up', 'end', 'left', 'left', 'left')
        self.m.type_text('_edit')
        self.key('ctrl-ret')
        self.wait('whole_edit')
        self.check("unexpected token" not in self.m.dbgtext(), "whole block rerun and edit")
        self.m.type_text('c::dbg_log("split1");')
        self.key('shift-ret')
        self.m.type_text('c::dbg_log("split2");')
        self.check("split1" not in self.m.dbgtext(), "Shift+Enter defers execution")
        self.key('ctrl-ret')
        self.wait('split2')
        self.wait('split1')
        self.line('u8 *ptrtest = "T";')
        self.line('"%c", ptrtest;')
        self.wait('expects a character')
        self.line('printf("%c", ptrtest);')
        self.wait('expects a character', 2)
        self.line('"%% %c", *ptrtest;')
        self.line('if (*ptrtest == 84) c::dbg_log("byte_ok");')
        self.wait("byte_ok")
        self.check(self.m.dbgtext().count('expects a character') == 2, "pointer warnings and valid dereference")

    def scroll(self):
        self.line('{\nc::dbg_log("history_scroll");\nfor (i64 i=0; i<90; i++) { "\\n"; }\n}')
        self.wait("history_scroll")
        for _ in range(91):
            self.m.key("up")
        time.sleep(.5)
        frame = self.m.shot("selected")
        self.check(frame[2].count(bytes([0, 96, 64])) > 20, "source gutter in scrollback")
        self.key("ret")
        self.wait("history_scroll", 2)
        self.check("unexpected token" not in self.m.dbgtext(), "scrollback Enter replays block")
        self.m.type_text('c::dbg_log("keepdraft");')
        self.key("ctrl-up", "esc", "ret")
        self.wait("keepdraft")
        self.check(True, "Esc leaves multiline history with draft intact")

    def sprite(self):
        self.line('load("/tools/sprite_editor.mosl");')
        self.wait("WM:CREATE id=")
        time.sleep(1)
        self.m.mouse_click(743, 310)
        time.sleep(.5)
        self.m.type_text("/abc.spr")
        time.sleep(.5)
        self.m.mouse_click(208, 94)
        time.sleep(.5)
        self.m.mouse_click(214, 146)
        time.sleep(.8)
        self.key("esc")
        self.wait("WM:DESTROY id=")
        self.line('{u8 ent[256]; if (c::fpfs_resolve_path("/abc.spr",0,0,ent)==0 && c::fpfs_is_read_only()) c::dbg_log("saved_ro");}')
        self.wait("saved_ro")
        self.check(True, "sprite filename click, Save, Esc and read-only restore")

    def game(self):
        self.line('gameboy::play("/roms/pokemon-yellow-v.gb");')
        self.wait("GBPERF:")
        self.key("esc")
        self.wait("DBG:play:done")
        self.wait("SAVE: wrote")
        self.line('if (c::fpfs_is_read_only()) log::info("protected");')
        self.wait("[INF] protected")
        self.check(True, "Game Boy battery save restores read-only mode")

    def focus(self):
        self.line('paradise("/dbg_stress.mosl");')
        self.wait("PARADISE:ALIVE")
        time.sleep(.6)
        def body(tag):
            w,h,pixels = self.m.shot(tag)
            return pixels[(h//3)*w*3:(2*h//3)*w*3]
        before = body("maximized")
        self.m.mouse_click(1883, 21)
        time.sleep(.7)
        minimized = body("minimized")
        self.key("alt-tab")
        time.sleep(.5)
        restored = body("restored")
        diff = lambda a,b: sum(x != y for x,y in zip(a,b))
        gap = diff(before, minimized)
        self.check(gap > 5000 and diff(before, restored) < gap//5, "Alt+Tab restores maximized geometry")
        self.key("esc")
        self.wait("PARADISE:EXIT")

    def files(self):
        for i, name in enumerate(("/kernel.bin", "/img/terry-a-davis.bmp", "/dbg_stress.mosl")):
            self.line(f'paradise("{name}");')
            self.wait("PARADISE:ALIVE", i+1)
            time.sleep(.5)
            if i < 2:
                self.wait("refused binary", i+1)
            else:
                self.key("ctrl-s")
                self.wait("PARADISE:SAVE: unchanged")
            self.key("esc")
            self.wait("PARADISE:EXIT", i+1)
        self.check("fpfs_write rc=" not in self.m.dbgtext(), "binary refusal and byte-preserving no-op")
        self.line("paradise();")
        self.wait("PARADISE:ALIVE", 4)
        self.m.type_text("dirty")
        self.key("ctrl-t")
        self.m.type_text("other")
        self.m.mouse_click(1911, 21)
        self.wait("WM:CREATE_MODAL")
        self.key("esc")
        self.key("ctrl-w")
        self.wait("WM:CREATE_MODAL", 2)
        self.key("esc")
        self.key("esc")
        self.wait("WM:CREATE_MODAL", 3)
        self.check(self.m.dbgtext().count("PARADISE:EXIT") == 3, "X, Ctrl+W and Esc protect unsaved tabs")
        self.key("ret")
        self.wait("PARADISE:EXIT", 4)

    def identity(self):
        self.line('paradise("/t.m"); paradise("/tools/../sandbox.mosl");')
        self.wait('PARADISE:ALIVE', 2)
        time.sleep(1)
        self.key('ctrl-s','alt-tab','ctrl-s')
        self.wait('PARADISE:SAVE: unchanged', 2)
        self.wait("filename='/t.m'")
        self.wait("filename='/sandbox.mosl'")
        self.check(True, "independent launch paths and normalization")

    def conflict(self):
        self.line('paradise("/t.m"); paradise("/t.m");')
        self.wait('PARADISE:ALIVE', 2)
        time.sleep(1)
        self.m.type_text("first")
        self.key("ctrl-s")
        self.wait('fpfs_write rc=0 read_only=1')
        self.key("alt-tab")
        self.m.type_text("second")
        self.key("ctrl-s")
        self.wait('WM:CREATE_MODAL')
        self.key("esc", "esc")
        self.wait('WM:CREATE_MODAL', 2)
        self.check(self.m.dbgtext().count("fpfs_write rc=0") == 1, "stale tab save blocked and edits kept")

    def remount(self):
        self.line('paradise("/t.m");')
        self.wait("PARADISE:ALIVE")
        self.m.type_text("dirty")
        self.key("alt-tab")
        self.line('drive("select 0");')
        self.wait('FPFS: mounted', 2)
        self.key("alt-tab","ctrl-s")
        self.wait('WM:CREATE_MODAL')
        self.check("fpfs_write rc=" not in self.m.dbgtext(), "remounted disk protected")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("disk", type=Path)
    parser.add_argument("--port", type=int, default=46870)
    parser.add_argument("cases", nargs="*", default=["fool", "files", "identity", "conflict", "remount", "scroll", "focus", "sprite", "game"])
    args = parser.parse_args()
    for i, case in enumerate(args.cases):
        with tempfile.TemporaryDirectory() as work:
            m = Machine(case, args.disk.resolve(), args.port+i, work, mem="1G", audio=case == "game")
            try:
                getattr(Check(m), case)()
                if "PANIC" in m.dbgtext() or "EXCEPTION" in m.dbgtext():
                    raise AssertionError(m.dbgtext()[-1200:])
            finally:
                m.close()
