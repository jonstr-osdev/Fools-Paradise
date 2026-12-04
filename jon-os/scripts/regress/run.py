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
    if args.record:
        with open(GOLDEN, "w") as fh:
            json.dump(golden, fh, indent=1, sort_keys=True)
    failed = [r for r in results if not r[1]]
    print("%d checks, %d failed" % (len(results), len(failed)))
    sys.exit(1 if failed else 0)


main()
