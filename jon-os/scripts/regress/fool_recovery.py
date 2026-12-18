"""Exercise actual key dispatch and compiled results on a snapshot of a JonOS image."""
import argparse
from pathlib import Path
import tempfile
import time

from qh import Machine


def exercise(m):
    def expect(marker):
        if m.wait_for(marker, 6) is None:
            raise AssertionError(f"Missing {marker!r}\n{m.dbgtext()[-1200:]}")
        print("PASS", marker, flush=True)

    if m.wait_for("FOOL:REPL", 60) is None:
        raise AssertionError("Fool did not boot")
    time.sleep(0.6)
    m.type_text('c::dbg_log("prior_cmd");\n')
    expect("prior_cmd")
    # A skipped Up would insert 'c' on the blank line, leaving invalid code.
    m.type_text('{\n::dbg_log("arrow_ok");\n')
    m.key("up")
    m.type_text("c")
    m.key("down")
    m.type_text("}\n")
    expect("arrow_ok")

    # Reopen the completed block and edit the earlier line in place.
    m.key("ctrl-up")
    m.key("up")
    m.key("end")
    for _ in range(3):
        m.key("left")
    m.type_text("_again")
    m.key("ctrl-end")
    m.key("ret")
    expect("arrow_ok_again")

    # Cross two blocks to reach the preceding single-line command.
    for key in ("ctrl-up", "ctrl-up", "ctrl-up", "ret"):
        m.key(key)
    time.sleep(0.5)
    if m.dbgtext().count("prior_cmd") != 2:
        raise AssertionError("History stopped at a multiline entry")
    print("PASS mixed history", flush=True)

    # Keep the intended column when moving through an empty line.
    m.type_text('{\nc::dbg_log("goal_ok");\n\n            ')
    m.key("up")
    m.key("up")
    m.type_text("sticky_")
    m.key("ctrl-end")
    m.type_text("\n}\n")
    expect("sticky_goal_ok")

    m.type_text("using log;\nmissing_symbol;\n")
    expect("undefined symbol 'missing_symbol'")
    m.type_text('info("namespace_ok");\n')
    expect("namespace_ok")
    m.type_text("{\n")
    m.key("ctrl-c")
    m.type_text('info("cancel_ok");\n')
    expect("cancel_ok")
    m.type_text("void repair(i64 x);\nvoid repair(i64 x) { bad_body; }\n")
    expect("undefined symbol 'bad_body'")
    m.type_text('void repair(i64 x) { c::dbg_log("repair_ok"); }\nrepair(7);\n')
    expect("repair_ok")
    m.type_text('u8 tiny[2] = "way_too_long";\n')
    expect("string literal too long")
    m.type_text('info("after_error_ok");\n')
    expect("after_error_ok")

    m.type_text("i64 rejected = 3 garbage;\nrejected;\n")
    expect("undefined symbol 'rejected'")
    m.type_text('i64 gone = 1, badlist = missing_value;\ngone;\n')
    expect("undefined symbol 'gone'")
    m.type_text('i64 firstval = 4, secondval = firstval + 1;\n')
    m.type_text('if (secondval == 5) info("list_ok");\n')
    expect("list_ok")

    # Compile both call styles and the address expression before the body.
    m.type_text("i64 later();\ni64 early() { return later + later(); }\n")
    m.type_text("i64 addrtest() { return (i64)&later; }\n")
    m.type_text("i64 later() { return 21; }\n")
    m.type_text('if (early() == 42) info("forward_ok");\n')
    expect("forward_ok")
    m.type_text('if (addrtest() == (i64)&later && addrtest()) info("address_ok");\n')
    expect("address_ok")

    # Existing callers must retain their bindings after forgetting a name.
    m.type_text('i64 archived = 7;\ni64 oldread() { return archived; }\n')
    m.type_text('forget("archived");\ni64 archived = 9;\n')
    m.type_text('if (oldread() == 7 && archived == 9) info("binding_ok");\n')
    expect("binding_ok")
    m.type_text('forget("later");\ni64 later() { return 5; }\n')
    m.type_text('if (early() == 42 && later() == 5) info("function_binding_ok");\n')
    expect("function_binding_ok")

    # C64 in-place roaming edit of a past command: must not clone onto the prompt,
    # plain Enter moves down without executing, and Ctrl+Enter executes the edited line.
    m.send_line('c::dbg_log("inplace_a");')
    expect("inplace_a")
    m.type_text("keepdraft")
    m.key("up")
    time.sleep(0.35)
    w, h, p_before = m.shot("inplace_before")
    prompt_rows = [p_before[y * w * 3:(y * w + 420) * 3] for y in range(13, h)]
    last_row = max(i for i, r in enumerate(prompt_rows) if any(r))
    p_slice = slice(max(0, last_row - 9), last_row + 1)
    for k in ("end", "left", "left", "left", "backspace"):
        m.key(k)
    m.type_text("b")
    time.sleep(0.35)
    _, _, p_after = m.shot("inplace_after")
    after_rows = [p_after[y * w * 3:(y * w + 420) * 3] for y in range(13, h)]
    if prompt_rows[p_slice] != after_rows[p_slice]:
        raise AssertionError("In-place edit of past command cloned/clobbered the prompt line")
    m.key("ret")
    time.sleep(0.35)
    if "inplace_b" in m.dbgtext():
        raise AssertionError("Plain Enter while roaming executed past command")
    m.key("up")
    m.key("ctrl-ret")
    expect("inplace_b")
    for k in ("home", "shift-end", "backspace"):
        m.key(k)
    print("PASS in-place command edit + Ctrl+Enter execution", flush=True)

    # Interactive Duff's device with typo -> diagnostic Enter jumps cursor UP in place
    # (no clone), fix in place, plain Enter moves down, Ctrl+Enter runs fixed block.
    duff = (
        '{\n'
        'u8 *from = "DUFF_INPLACE_OK";\n'
        'u8 dst[32];\n'
        'u8 *to = dst;\n'
        'i64 cnt = c::strlen(from) + 1;\n'
        'i64 n = (cnt + 7) / 8;\n'
        'switch (cnt % 8) {\n'
        'case 0: do { *to++ = *from++;\n'
        'case 7: *to++ = *from++;\n'
        'case 6: *to++ = *from++;\n'
        'case 5: *to++ = *from++;\n'
        'case 4: *to++ = *from++;\n'
        'case 3: *to++ = *from++;\n'
        'case 2: *to++ = *from++;\n'
        'case 1: *to++ = *frome++;\n'
        '} while (--n > 0);\n'
        '}\n'
        'c::dbg_log(dst);\n'
        '}\n'
    )
    m.type_text(duff)
    expect("undefined symbol 'frome'")
    m.key("up")
    m.key("ret")
    expect("FOOL:DIAGNOSTIC line=15")
    for k in ("end", "left", "left", "left", "backspace", "ret"):
        m.key(k)
    time.sleep(0.3)
    if "DUFF_INPLACE_OK" in m.dbgtext():
        raise AssertionError("Plain Enter on middle line of block executed it")
    m.key("ctrl-ret")
    expect("DUFF_INPLACE_OK")
    print("PASS Duff's device diagnostic jump-in-place + Ctrl+Enter", flush=True)

    # Stepping from a multiline history entry back onto a 1-line command returns
    # to fool_pmt so Tab completion still works.
    m.key("ctrl-up")
    m.key("ctrl-up")
    m.key("ctrl-up")
    for k in ("home", "shift-end", "backspace"):
        m.key(k)
    m.type_text("c::dbg_l")
    m.key("tab")
    m.type_text('("hist_tab_ok");\n')
    expect("hist_tab_ok")
    print("PASS multiline->1-line history returns to prompt with Tab", flush=True)

    # Navigate away from a real file, then verify its text comes back.
    # Ignore the chrome, caret, status bar and blinking clock.
    def body(name):
        time.sleep(0.6)
        w, h, data = m.shot(name)
        return data[(h // 3) * w * 3:(2 * h // 3) * w * 3]

    m.send_line('paradise("/dbg_stress.mosl");')
    expect("PARADISE:ALIVE")
    original = body("original")
    m.key("ctrl-t")
    blank = body("blank")
    m.key("ctrl-pgup")
    restored = body("restored")
    m.key("ctrl-pgdn")
    next_tab = body("next")
    # Try to create a new document from the last root file (t.m) using
    # the other tab's name. It must return to the editor without a prompt.
    m.key("ctrl-shift-n")
    time.sleep(0.6)
    m.key("end")
    m.key("ret")
    time.sleep(0.6)
    m.type_text("dbg_stress.mosl\n")
    rejected = body("conflict")
    m.key("ctrl-w")
    closed = body("closed")

    def difference(a, b):
        return sum(x != y for x, y in zip(a, b))

    gap = difference(original, blank)
    if gap < 5000 or max(difference(original, restored), difference(blank, next_tab),
                         difference(original, closed), difference(blank, rejected)) > gap // 5:
        raise AssertionError("Paradise new/switch/close did not restore document contents")
    print("PASS Paradise tabs and conflicting template destination", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("disk", type=Path)
    parser.add_argument("--port", type=int, default=46821)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        machine = Machine("recovery", args.disk.resolve(), args.port, work)
        try:
            exercise(machine)
        finally:
            machine.close()
            machine.p.wait(timeout=10)
