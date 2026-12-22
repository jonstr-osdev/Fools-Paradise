import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from qh import Machine, band_hashes, band_is_blank, count_red, save_png, stable_bands

GOLDEN = os.path.join(HERE, "golden.json")
results = []


def check(name, ok, detail=""):
    results.append((name, ok, detail))
    print("%s  %s  %s" % ("PASS" if ok else "FAIL", name, detail), flush=True)


def symbols(elf):
    nm = shutil.which("llvm-nm") or "llvm-nm"
    out = subprocess.run([nm, elf], capture_output=True, text=True).stdout
    sym = {}
    for line in out.splitlines():
        p = line.split()
        if len(p) == 3:
            sym[p[2]] = int(p[0], 16)
    return sym


def distinct_ratio(img):
    hs = band_hashes(img)[1:]
    live = [h for i, h in enumerate(hs) if not band_is_blank(img, i + 1)]
    return (len(set(live)) / len(live)) if live else 1.0


def compare_golden(name, img, golden, record):
    cur = {str(k): v for k, v in stable_bands(img).items()}
    if record:
        golden[name] = cur
        check("golden:%s recorded" % name, True, "%d bands" % len(cur))
        return
    ref = golden.get(name)
    if ref is None:
        check("golden:%s" % name, False, "no golden recorded")
        return
    bad = [k for k in ref if k in cur and cur[k] != ref[k]]
    check("golden:%s" % name, not bad, "differing bands %s" % bad if bad else "%d bands identical" % len(ref))


def boot_and_print(args, workdir, golden):
    m = Machine("main", args.disk, 4701, workdir)
    try:
        t = m.wait_for("FOOL:REPL", 60)
        check("boot reaches FOOL:REPL", t is not None, "%.1fs" % (t or -1))
        time.sleep(1.5)
        img = m.shot("boot")
        save_png(img, os.path.join(workdir, "boot.png"))
        compare_golden("boot", img, golden, args.record)
        txt = m.dbgtext()
        check("no exception or panic at boot", "EXCEPTION" not in txt and "PANIC" not in txt)

        sym = symbols(args.elf)
        if "_comp_runs" in sym:
            r0 = m.read_u64(sym["_comp_runs"])
            t0 = time.time()
            time.sleep(4)
            r1 = m.read_u64(sym["_comp_runs"])
            rate = (r1 - r0) / (time.time() - t0)
            check("idle compositor runs/s < 20", rate < 20, "%.1f/s" % rate)

        cpus = m.vcpu_threads()
        if 1 in cpus:
            s0 = m.host_cpu_ms()
            time.sleep(4)
            s1 = m.host_cpu_ms()
            ms = s1.get(cpus[1], 0) - s0.get(cpus[1], 0)
            check("idle AP host cpu < 10%", ms < 400, "%d ms per 4 s" % ms)

        m.type_text("i64 i; for (i = 0; i < 150; i++) \"L%d\\n\", i;\n")
        time.sleep(5)
        img = m.shot("print150")
        save_png(img, os.path.join(workdir, "print150.png"))
        compare_golden("print150", img, golden, args.record)
        m.wheel(True, 6)
        time.sleep(2)
        img = m.shot("back1")
        save_png(img, os.path.join(workdir, "back1.png"))
        check("scrollback distinct lines (6 notches)", distinct_ratio(img) > 0.9, "ratio %.2f" % distinct_ratio(img))
        m.wheel(True, 20)
        time.sleep(2)
        img = m.shot("back2")
        save_png(img, os.path.join(workdir, "back2.png"))
        check("scrollback distinct lines (26 notches)", distinct_ratio(img) > 0.9, "ratio %.2f" % distinct_ratio(img))

        n0 = m.dbgtext().count("EXEC: done")
        m.type_text("for (i = 0; i < 1500; i++) \"M%d\\n\", i;\n")
        t0 = time.time()
        while m.dbgtext().count("EXEC: done") <= n0 and time.time() - t0 < 60:
            time.sleep(0.02)
        dt = time.time() - t0
        check("print 1500 lines >= 150 lines/s", dt < 10, "%.0f lines/s" % (1500 / dt))
    finally:
        m.close()


def abort_scenario(args, workdir):
    m = Machine("abort", args.disk, 4702, workdir)
    try:
        m.wait_for("FOOL:REPL", 60)
        time.sleep(1.0)
        m.type_text("i64 j; while (1) j++;\n")
        time.sleep(3)
        before = len(re.findall(r"EXEC: (fn|skip)", m.dbgtext()))
        m.key("ctrl-shift-c", 120)
        time.sleep(3)
        m.type_text("j = 7;\n")
        time.sleep(3)
        after = len(re.findall(r"EXEC: (fn|skip)", m.dbgtext()))
        check("Ctrl+Shift+C aborts a busy JIT loop", after > before, "%d -> %d EXEC events" % (before, after))
    finally:
        m.close()


def panic_scenario(args, workdir):
    m = Machine("panic", args.disk, 4703, workdir)
    try:
        m.wait_for("FOOL:REPL", 60)
        time.sleep(1.0)
        m.type_text("panic(\"PANICTEST\");\n")
        time.sleep(3)
        img = m.shot("panic")
        save_png(img, os.path.join(workdir, "panic.png"))
        red = count_red(img)
        check("panic text visible on screen", red > 500, "%d red pixels" % red)
    finally:
        m.close()


def busy_scenario(args, workdir):
    m = Machine("busy", args.disk, 4704, workdir)
    try:
        m.wait_for("FOOL:REPL", 60)
        time.sleep(1.0)
        sym = symbols(args.elf)
        m.type_text("i64 j; while (1) j++;\n")
        time.sleep(2)
        if "_comp_runs" in sym:
            r0 = m.read_u64(sym["_comp_runs"])
            t0 = time.time()
            m.jiggle(2.0)
            r1 = m.read_u64(sym["_comp_runs"])
            rate = (r1 - r0) / (time.time() - t0)
            check("compositor stays responsive in a busy JIT loop (>40 runs/s)", rate > 40, "%.0f runs/s" % rate)
    finally:
        m.close()


def misc_scenario(args, workdir, golden):
    m = Machine("misc", args.disk, 4705, workdir)
    try:
        m.wait_for("FOOL:REPL", 60)
        time.sleep(1.0)
        m.type_text("i64 i;\n")
        m.type_text("\"line1\\n\";\n")
        m.type_text("\"tab\\there\\n\";\n")
        m.type_text("\"back\\b\\bXY\\n\";\n")
        m.type_text("for (i = 0; i < 400; i++) \"x\";\n")
        m.type_text("\"\\n\";\n")
        time.sleep(2)
        img = m.shot("misc1")
        save_png(img, os.path.join(workdir, "misc1.png"))
        compare_golden("misc1", img, golden, args.record)
        m.type_text("con_clear();\n")
        m.type_text("\"after clear\\n\";\n")
        time.sleep(2)
        img = m.shot("misc2")
        save_png(img, os.path.join(workdir, "misc2.png"))
        compare_golden("misc2", img, golden, args.record)
    finally:
        m.close()


def _wait_count(m, marker, target, timeout=45):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if m.dbgtext().count(marker) >= target:
            return time.time() - t0
        time.sleep(0.05)
    return None


def _goto_bp(m, line_num):
    m.key("ctrl-g")
    time.sleep(0.1)
    m.send_line(str(line_num))
    time.sleep(0.1)
    m.key("f9")


def _no_crash(txt):
    return "EXCEPTION" not in txt and "PANIC" not in txt


def _wait_regex(m, pattern, timeout=30):
    rx = re.compile(pattern)
    t0 = time.time()
    while time.time() - t0 < timeout:
        if rx.search(m.dbgtext()):
            return time.time() - t0
        time.sleep(0.05)
    return None


def suite_a_debugger(args, workdir):
    m = Machine("suite_a", args.disk, 4706, workdir)
    try:
        t = m.wait_for("FOOL:REPL", 60)
        check("suite_a: boot reaches FOOL:REPL", t is not None, "%.1fs" % (t or -1))
        time.sleep(1.0)

        m.send_line('paradise("/dbg_stress.mosl");')
        t = m.wait_for("PARADISE:ALIVE", 30)
        check("suite_a: paradise launched dbg_stress.mosl", t is not None, "%.1fs" % (t or -1))
        time.sleep(1.0)

        _goto_bp(m, 194)
        check("suite_a: BP added on line 194", m.wait_for("DBG:BP_ADD line=194", 10) is not None)
        _goto_bp(m, 230)
        check("suite_a: BP added on line 230", m.wait_for("DBG:BP_ADD line=230", 10) is not None)

        m.key("f5")
        t = m.wait_for("gen=1", 45)
        check("suite_a: F5 stops at line 194 BP (gen=1)",
              t is not None and "DBG:#BP" in m.dbgtext() and "line=194" in m.dbgtext(),
              "%.1fs" % (t or -1))

        m.key("f8")
        t = m.wait_for("gen=2", 30)
        check("suite_a: F8 step-over succeeds (gen=2)",
              t is not None and "DBG:STEP_OVER" in m.dbgtext(), "%.1fs" % (t or -1))

        m.key("f5")
        t = m.wait_for("gen=3", 30)
        check("suite_a: F5 continues to line 230 BP (gen=3)",
              t is not None and "line=230" in m.dbgtext(), "%.1fs" % (t or -1))

        m.key("f7")
        t = m.wait_for("gen=4", 30)
        check("suite_a: F7 step-into kitchen_sink (gen=4)",
              t is not None and "DBG:STEP_INTO" in m.dbgtext(), "%.1fs" % (t or -1))

        m.key("f10")
        t = m.wait_for("gen=5", 30)
        check("suite_a: F10 step-out returns to run_all (gen=5)",
              t is not None and "DBG:STEP_OUT" in m.dbgtext(), "%.1fs" % (t or -1))

        m.key("f5")
        t = m.wait_for("CHILD:DONE", 45)
        check("suite_a: dbg_stress finishes cleanly", t is not None, "%.1fs" % (t or -1))

        m.mouse_click(100, 200)
        m.key("esc")
        check("suite_a: Paradise exits dbg_stress cleanly",
              _wait_count(m, "PARADISE:EXIT", 1, 20) is not None)
        time.sleep(0.5)

        m.send_line('paradise("/tests/regress/suite_a_gb.mosl");')
        check("suite_a: Paradise launched suite_a_gb.mosl",
              _wait_count(m, "PARADISE:ALIVE", 2, 30) is not None)
        time.sleep(1.0)

        _goto_bp(m, 6)
        check("suite_a: BP added on GB smoke line 6",
              m.wait_for("DBG:BP_ADD line=6", 10) is not None)

        bp_before = m.dbgtext().count("DBG:#BP")
        m.key("f5")
        t = _wait_count(m, "DBG:#BP", bp_before + 1, 60)
        check("suite_a: GB smoke F5 hits BP",
              t is not None and "line=6" in m.dbgtext(),
              "%.1fs" % (t or -1))

        step_before = m.dbgtext().count("DBG:STEP_OVER")
        gen2_before = m.dbgtext().count("gen=2")
        m.key("f8")
        check("suite_a: GB smoke F8 step-over",
              _wait_count(m, "DBG:STEP_OVER", step_before + 1, 10) is not None
              and _wait_count(m, "gen=2", gen2_before + 1, 30) is not None)

        m.key("f5")
        check("suite_a: GB smoke starts and renders (GBPERF)",
              m.wait_for("SUITE_A_GB:START", 30) is not None and m.wait_for("GBPERF:", 60) is not None)

        m.key("esc")
        check("suite_a: Esc closes GB window cleanly",
              m.wait_for("DBG:play:done", 30) is not None and m.wait_for("SUITE_A_GB:DONE", 30) is not None)

        bp2_before = m.dbgtext().count("DBG:#BP")
        m.mouse_click(100, 200)
        m.key("f5")
        check("suite_a: second F5 hits GB BP again",
              _wait_count(m, "DBG:#BP", bp2_before + 1, 60) is not None)
        m.key("f5")
        check("suite_a: second GB run starts cleanly",
              _wait_count(m, "SUITE_A_GB:START", 2, 30) is not None and _wait_count(m, "GBPERF:", 2, 60) is not None)

        m.mouse_click(100, 200)
        m.key("f6")
        check("suite_a: F6 stops second GB run", m.wait_for("TASK:KILL", 20) is not None)
        check("suite_a: zero PANIC or EXCEPTION", _no_crash(m.dbgtext()))
    finally:
        m.close()


def suite_b_hw_hotpatch(args, workdir):
    m = Machine("suite_b", args.disk, 4707, workdir)
    try:
        t = m.wait_for("FOOL:REPL", 60)
        check("suite_b: boot reaches FOOL:REPL", t is not None, "%.1fs" % (t or -1))
        time.sleep(1.0)

        m.send_line('paradise("/tests/regress/suite_b_hw_hotpatch.mosl");')
        check("suite_b: Paradise launched suite_b_hw_hotpatch.mosl",
              m.wait_for("PARADISE:ALIVE", 30) is not None)
        time.sleep(1.0)

        _goto_bp(m, 209)
        check("suite_b: BP added on EV_IRQ line 209",
              m.wait_for("DBG:BP_ADD line=209", 10) is not None)

        m.key("f5")
        t = m.wait_for("gen=1", 45)
        check("suite_b: EV_IRQ BP hit (gen=1)",
              t is not None and "DBG:#BP" in m.dbgtext() and "line=209" in m.dbgtext(),
              "%.1fs" % (t or -1))

        m.jiggle(0.5)
        img_pre = m.shot("suite_b_mmio_pre")
        m.key("ctrl-tab")
        time.sleep(0.15)
        m.key("ctrl-f")
        time.sleep(0.15)
        m.type_text("mmio_icr")
        m.key("esc")
        m.key("ret")
        time.sleep(0.3)
        img_post = m.shot("suite_b_mmio_post")
        save_png(img_post, os.path.join(workdir, "suite_b_mmio_post.png"))
        check("suite_b: Watch MMIO guard sampled via Enter while paused (xhci IRQ 11 alive)",
              band_hashes(img_pre)[-16:] != band_hashes(img_post)[-16:] and _no_crash(m.dbgtext()))
        m.key("esc")
        time.sleep(0.15)

        m.key("ctrl-g")
        time.sleep(0.1)
        m.send_line("7")
        time.sleep(0.1)
        m.key("end")
        m.type_text(" @@@")
        m.key("ctrl-ret")
        time.sleep(0.3)

        m.key("f5")
        check("suite_b: syntax-error hot-patch rejected (val=15, coalesced EV_IRQ)",
              m.wait_for("SUITE_B:EV_IRQ batch=1 count=1 val=15", 30) is not None
              and m.wait_for("gen=2", 30) is not None)

        m.key("ctrl-g")
        time.sleep(0.1)
        m.send_line("7")
        time.sleep(0.1)
        m.key("home")
        m.key("shift-end")
        m.key("backspace")
        m.type_text("    return x + 100;")
        m.key("ctrl-ret")
        time.sleep(0.3)

        m.key("f5")
        check("suite_b: valid live hot-patch applied (val=105)",
              m.wait_for("SUITE_B:EV_IRQ batch=1 count=1 val=105", 30) is not None
              and m.wait_for("gen=3", 30) is not None)

        m.key("f6")
        check("suite_b: F6 Stop quiesces NIC/DMA cleanly",
              m.wait_for("TASK:KILL", 20) is not None)
        m.jiggle(0.3)
        check("suite_b: zero PANIC or EXCEPTION", _no_crash(m.dbgtext()))
    finally:
        m.close()


def suite_c_living_docs(args, workdir):
    m = Machine("suite_c", args.disk, 4708, workdir)
    try:
        t = m.wait_for("FOOL:REPL", 60)
        check("suite_c: boot reaches FOOL:REPL", t is not None, "%.1fs" % (t or -1))
        time.sleep(1.0)

        m.send_line("rw();")
        m.send_line('if (!c::fpfs_is_read_only()) c::dbg_log("SUITE_C:RW_OK\\r\\n");')
        check("suite_c: rw(); enables FPFS writes",
              m.wait_for("SUITE_C:RW_OK", 15) is not None)

        m.send_line('paradise("/tests/regress/suite_c_doc.mosl");')
        check("suite_c: Paradise launched suite_c_doc.mosl",
              m.wait_for("PARADISE:ALIVE", 30) is not None)
        time.sleep(1.0)

        m.key("ctrl-r")
        time.sleep(0.2)
        m.key("ret")
        time.sleep(0.4)
        img_spr0 = m.shot("suite_c_spr_before")
        m.mouse_click(70, 149)
        m.mouse_move_to(800, 500)
        time.sleep(0.2)
        img_spr1 = m.shot("suite_c_spr_after")
        def _rect_changed(a, b, x0, y0, x1, y1):
            w, _, pa = a
            _, _, pb = b
            for yy in range(y0, y1):
                s = (yy * w + x0) * 3
                e = (yy * w + x1) * 3
                if pa[s:e] != pb[s:e]:
                    return True
            return False
        check("suite_c: Ctrl+R 2D Sprite inserted and painted via mouse click",
              _rect_changed(img_spr0, img_spr1, 40, 125, 190, 265))

        m.key("ctrl-r")
        time.sleep(0.2)
        m.key("down")
        time.sleep(0.1)
        m.key("ret")
        time.sleep(0.4)
        m.mouse_move_to(800, 500)
        time.sleep(0.1)
        img_mesh0 = m.shot("suite_c_mesh_before")
        m.mouse_drag(312, 355, 372, 385, steps=8)
        m.wheel(True, 2)
        m.mouse_move_to(800, 500)
        time.sleep(0.2)
        img_mesh1 = m.shot("suite_c_mesh_after")
        check("suite_c: Ctrl+R 3D Mesh inserted, orbited, and zoomed",
              _rect_changed(img_mesh0, img_mesh1, 160, 290, 440, 425))

        m.key("f4")
        check("suite_c: F4 runs doc with living assets",
              m.wait_for("SUITE_C_LOAD_OK", 30) is not None)
        time.sleep(0.3)

        m.mouse_click(100, 200)
        m.mouse_click(101, 465)
        time.sleep(0.2)
        m.key("f6")
        check("suite_c: [Msg] chip posted to child and F6 stopped cleanly",
              m.wait_for("TASK:KILL", 20) is not None)

        img_run0 = m.shot("suite_c_run_before")
        m.mouse_click(101, 452)
        time.sleep(1.0)
        img_run1 = m.shot("suite_c_run_after")
        save_png(img_run1, os.path.join(workdir, "suite_c_run_after.png"))
        # Exclude the last band (-1) so Paradise's status-bar Ln/Col change cannot false-pass
        check("suite_c: [Run] chip opened Output panel",
              band_hashes(img_run0)[-12:-1] != band_hashes(img_run1)[-12:-1])

        m.key("ctrl-s")
        check("suite_c: Ctrl+S saved document to FPFS",
              m.wait_for("PARADISE:SAVE: fpfs_write rc=0", 20) is not None)

        m.key("esc")
        time.sleep(0.3)
        m.key("esc")
        check("suite_c: Paradise exited cleanly",
              m.wait_for("PARADISE:EXIT", 20) is not None)
        time.sleep(0.5)

        m.send_line('load("/tests/regress/suite_c_doc.mosl");')
        check("suite_c: Fool load() compiled and ran saved living doc",
              m.wait_for("LOAD: compiling '/tests/regress/suite_c_doc.mosl'", 30) is not None
              and _wait_count(m, "SUITE_C_LOAD_OK", 2, 30) is not None)
        check("suite_c: zero PANIC or EXCEPTION", _no_crash(m.dbgtext()))
    finally:
        m.close()


def suite_d_multitask_wm(args, syms=None):
    workdir = syms if isinstance(syms, str) else args.workdir
    shot_dir = workdir
    os.makedirs(shot_dir, exist_ok=True)
    m = Machine("suite_d", args.disk, 4709, workdir, audio=True)
    try:
        t = m.wait_for("FOOL:REPL", 60)
        check("suite_d: boot reaches FOOL:REPL", t is not None, "%.1fs" % (t or -1))
        time.sleep(1.0)

        # Step 1: open tiger.bmp (win id=1)
        m.send_line('tools::img_ld("/img/tiger.bmp");')
        t_w1 = m.wait_for("WM:CREATE id=0x00000001", 30)
        t_img1 = m.wait_for("IMG_LD: render complete", 30)
        check("suite_d: tiger.bmp created id=0x00000001 and rendered",
              t_w1 is not None and t_img1 is not None,
              "w1=%.1fs img=%.1fs" % (t_w1 or -1, t_img1 or -1))
        time.sleep(0.4)

        # Step 2: load GameBoy module and launch (win id=2, size 640x576 at 192,70) alongside tiger.bmp
        m.send_line('load("/projects/gb_emu/gb.mosl"); c::dbg_log("SUITE_D:GB_LOADED\\r\\n");')
        t_gb_load = m.wait_for("SUITE_D:GB_LOADED", 60)
        check("suite_d: GameBoy module loaded cleanly", t_gb_load is not None, "%.1fs" % (t_gb_load or -1))
        img_ld_before = m.dbgtext().count("IMG_LD: render complete")
        m.send_line('gameboy::play("/roms/tetris.gb");')
        t_gb_task = _wait_regex(m, r"TASK:CREATE[^\r\n]*'GameBoy'", 30)
        t_w2 = m.wait_for("WM:CREATE id=0x00000002", 30)
        t_gb_perf = m.wait_for("GBPERF:", 60)
        check("suite_d: GameBoy task + id=0x00000002 created with tiger.bmp alive and GBPERF streaming",
              t_gb_task is not None and t_w2 is not None and t_gb_perf is not None
              and "WM:DESTROY id=0x00000001" not in m.dbgtext(),
              "task=%.1fs w2=%.1fs perf=%.1fs" % (t_gb_task or -1, t_w2 or -1, t_gb_perf or -1))
        save_png(m.shot("d_dual"), os.path.join(shot_dir, "suite_d_dual_windows.png"))

        # Step 3: wait briefly for GBPERF, Alt+Tab back to Fool, verify GBPERF advances, open terry-a-davis.bmp (id=3)
        gbperf_s3 = m.dbgtext().count("GBPERF:")
        _wait_count(m, "GBPERF:", gbperf_s3 + 1, 20)
        gbperf_after_tab = m.dbgtext().count("GBPERF:")
        m.key("alt-tab")
        time.sleep(0.3)
        t_gb_adv1 = _wait_count(m, "GBPERF:", gbperf_after_tab + 1, 30)
        check("suite_d: Alt+Tab returns focus to Fool while GBPERF advances",
              t_gb_adv1 is not None, "%.1fs" % (t_gb_adv1 or -1))

        dbg_off_terry = len(m.dbgtext())
        gbperf_before_terry = m.dbgtext().count("GBPERF:")
        m.send_line('tools::img_ld("/img/terry-a-davis.bmp");')
        t_w3 = m.wait_for("WM:CREATE id=0x00000003", 30)
        t_img3 = _wait_count(m, "IMG_LD: render complete", img_ld_before + 1, 30)
        t_gb_adv2 = _wait_count(m, "GBPERF:", gbperf_before_terry + 1, 30)
        check("suite_d: terry-a-davis.bmp created id=0x00000003 while GBPERF continues",
              t_w3 is not None and t_img3 is not None and t_gb_adv2 is not None,
              "w3=%.1fs img3=%.1fs gb=%.1fs" % (t_w3 or -1, t_img3 or -1, t_gb_adv2 or -1))
        save_png(m.shot("d_three"), os.path.join(shot_dir, "suite_d_three_windows.png"))

        # Step 4: popup() from Fool
        time.sleep(0.3)
        m.send_line(r'popup("c::dbg_log(\"SUITE_D:POPUP_OK\\r\\n\");");')
        t_pop_task = _wait_regex(m, r"TASK:CREATE[^\r\n]*'PopUp'", 30)
        t_pop_ok = m.wait_for("SUITE_D:POPUP_OK", 30)
        check("suite_d: popup() spawns PopUp task and runs dbg_log",
              t_pop_task is not None and t_pop_ok is not None,
              "task=%.1fs ok=%.1fs" % (t_pop_task or -1, t_pop_ok or -1))

        # Step 4.5: drag terry-a-davis.bmp across overlapping tiger.bmp + GameBoy while audio streams
        terry_slice = m.dbgtext()[dbg_off_terry:]
        dim_matches = re.findall(r"IMG_LD:\s*(\d+)x(\d+)\s+bpp=", terry_slice)
        img_w = int(dim_matches[-1][0]) if dim_matches else 0
        img_h = int(dim_matches[-1][1]) if dim_matches else 0
        win_w = max(img_w, 140)
        win_x = (1920 - img_w) // 2
        win_y = (1080 - img_h) // 2
        drag_x = win_x + 40
        drag_y = win_y + 8

        dbg_drag_off = len(m.dbgtext())
        gbperf_drag0 = m.dbgtext().count("GBPERF:")
        m.mouse_drag(drag_x, drag_y, drag_x - 220, drag_y - 120, steps=25)
        m.mouse_drag(drag_x - 220, drag_y - 120, drag_x + 180, drag_y + 100, steps=30)
        m.mouse_drag(drag_x + 180, drag_y + 100, drag_x - 150, drag_y + 80, steps=25)
        m.mouse_drag(drag_x - 150, drag_y + 80, drag_x, drag_y, steps=25)
        _wait_count(m, "GBPERF:", max(gbperf_drag0 + 2, m.dbgtext().count("GBPERF:") + 1), 30)

        drag_slice = m.dbgtext()[dbg_drag_off:]
        drag_samples = [
            (int(mx), int(qv), int(rg))
            for mx, qv, rg in re.findall(
                r"GBPERF:[^\r\n]*\bmax=(\d+)\b[^\r\n]*\bq=(-?\d+)\s+ring=(\d+)",
                drag_slice,
            )
        ]
        drag_ok = (
            "HDA STREAM: opened 48000Hz" in m.dbgtext()
            and len(drag_samples) >= 2
            and all(0 < qv < 4000 and rg == 0 and mx < 35000 for mx, qv, rg in drag_samples)
        )
        check("suite_d: 3-window drag keeps HDA streaming without q=4095 wrap or ring stall",
              drag_ok,
              "samples=%s" % drag_samples)

        # Step 5: click [X] on terry-a-davis.bmp (id=3) using exact WM chrome geometry
        # wm.h/wm.c (Tamzen 7x13, scale 1/1): TITLE_BAR_H=17, BTN_SIZE=13, BTN_PAD=2, WIN_MIN_W=140
        # img_ld.mosl: wm_move((1920 - img_w)/2, (1080 - img_h)/2)
        # _on_close_btn: btn_x = win_x + win_w - 15 (size 13 -> center win_x + win_w - 9),
        #                btn_y = win_y + 2           (size 13 -> center win_y + 8)
        close_x = win_x + win_w - 9
        close_y = win_y + 8
        gbperf_before_close = m.dbgtext().count("GBPERF:")
        m.mouse_click(close_x, close_y)
        t_d3 = m.wait_for("WM:DESTROY id=0x00000003", 30)
        t_gb_adv3 = _wait_count(m, "GBPERF:", gbperf_before_close + 1, 30)
        txt = m.dbgtext()
        check("suite_d: [X] closes terry-a-davis.bmp (id=3) at (%d,%d) while id=1,id=2 stay open and GBPERF advances"
              % (close_x, close_y),
              bool(dim_matches) and t_d3 is not None and t_gb_adv3 is not None
              and "WM:DESTROY id=0x00000001" not in txt
              and "WM:DESTROY id=0x00000002" not in txt,
              "img=%dx%d d3=%.1fs gb=%.1fs" % (img_w, img_h, t_d3 or -1, t_gb_adv3 or -1))

        # Step 6: click MOSL Game Boy (192,70, 640x576) at (320,200), press Esc, verify Fool prompt works
        m.mouse_click(320, 200)
        time.sleep(0.2)
        m.key("esc")
        t_d2 = m.wait_for("WM:DESTROY id=0x00000002", 30)
        t_gb_done = m.wait_for("DBG:play:done", 30)
        txt = m.dbgtext()
        check("suite_d: Esc closes GameBoy (id=2 destroyed, DBG:play:done, id=1 tiger.bmp still open)",
              t_d2 is not None and t_gb_done is not None
              and "WM:DESTROY id=0x00000001" not in txt,
              "d2=%.1fs done=%.1fs" % (t_d2 or -1, t_gb_done or -1))
        time.sleep(0.3)
        m.send_line(r'c::dbg_log("SUITE_D:REPL_OK\r\n");')
        t_repl = m.wait_for("SUITE_D:REPL_OK", 20)
        check("suite_d: Fool REPL works cleanly after GameBoy exits",
              t_repl is not None, "%.1fs" % (t_repl or -1))
        save_png(m.shot("d_after"), os.path.join(shot_dir, "suite_d_after_close.png"))

        # Step 7: zero PANIC / EXCEPTION
        check("suite_d: zero PANIC or EXCEPTION", _no_crash(m.dbgtext()))
    finally:
        m.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--disk", required=True)
    ap.add_argument("--elf", required=True)
    ap.add_argument("--record", action="store_true")
    ap.add_argument("--workdir", default=os.path.join(os.environ.get("TEMP", "."), "jonos_regress"))
    args = ap.parse_args()
    os.makedirs(args.workdir, exist_ok=True)
    golden = {}
    if os.path.exists(GOLDEN) and not args.record:
        with open(GOLDEN) as fh:
            golden = json.load(fh)
    boot_and_print(args, args.workdir, golden)
    misc_scenario(args, args.workdir, golden)
    abort_scenario(args, args.workdir)
    busy_scenario(args, args.workdir)
    panic_scenario(args, args.workdir)
    suite_a_debugger(args, args.workdir)
    suite_b_hw_hotpatch(args, args.workdir)
    suite_c_living_docs(args, args.workdir)
    suite_d_multitask_wm(args, args.workdir)
    if args.record:
        with open(GOLDEN, "w") as fh:
            json.dump(golden, fh, indent=1, sort_keys=True)
    failed = [r for r in results if not r[1]]
    print("%d checks, %d failed" % (len(results), len(failed)))
    sys.exit(1 if failed else 0)


main()
