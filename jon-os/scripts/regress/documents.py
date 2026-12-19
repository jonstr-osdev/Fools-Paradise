"""Real keyboard, scrollback, child lifetime and persistent document tests."""
from pathlib import Path
import argparse
import tempfile
import time
from integrity import Check
from qh import Machine


def startup_edit(c):
    m = c.m
    # Compare the actual guest pixels. A label or a copied output line
    # would overwrite the prompt, even if the guest log stayed clean.
    m.type_text("draft")
    c.key("up","home")
    def screen(tag):
        time.sleep(.35)
        w,h,pixels=m.shot(tag)
        return [pixels[y*w*3:(y*w+420)*3] for y in range(13,h)]
    before=screen("before")
    m.type_text("XYZ")
    edited=screen("inserted")
    c.key("backspace","home","delete","delete")
    restored=screen("restored")
    last=max(i for i,row in enumerate(before) if any(row))
    prompt=slice(last-9,last+1)
    c.check(before[prompt]==edited[prompt]==restored[prompt], "Up and type preserves the prompt and draft")
    body=slice(last-26,last-10)
    def content(rows):
        return [row[7*3:] for row in rows[body]]
    c.check(content(before)!=content(edited) and content(before)==content(restored),
            "insert, Backspace and Delete edit startup output in place")
    c.key("down","end",*(["backspace"]*5))


def keyboard(c):
    m = c.m
    startup_edit(c)
    c.line(r'"c::dbg_log(\"evil\");\n";')
    c.key("up", "ret", "up", "f2", "f2")
    c.wait("FOOL:NOTE")
    c.check("evil" not in m.dbgtext(), "command-shaped output stays inert")
    c.key("up", "ret", "ctrl-home", "shift-end", "ctrl-ret")
    c.wait("evil")
    c.check(m.dbgtext().count("evil")==1, "only explicit selection runs the printed code")
    c.line(r'"x\nc::dbg_log(\"screen_run\");\ny\n";')
    m.type_text('c::dbg_log("draft_ok");')
    c.key("up","up","up","home","delete")
    m.type_text("{")
    c.key("ret","ctrl-ret")
    c.check("screen_run" not in m.dbgtext(), "incomplete screen wrapper stays inert")
    c.key("down","home","delete")
    m.type_text("}")
    c.key("ctrl-ret")
    c.wait("screen_run")
    c.key("up","up","ctrl-ret")
    c.wait("screen_run",2)
    c.key("ret")
    c.wait("draft_ok")
    c.check(m.dbgtext().count("FOOL:SCREEN_BLOCK lines=3")==2,
            "typed screen braces run with Ctrl+Return and preserve draft")
    c.line('badstuff;')
    c.wait("undefined symbol 'badstuff'")
    c.key("up", "ret")
    c.wait("FOOL:DIAGNOSTIC line=1")
    c.key("esc")
    c.check(m.dbgtext().count("undefined symbol 'badstuff'") == 1, "diagnostic opens source without rerunning")
    c.key("f2")
    c.line('c::dbg_log("wrapped");')
    c.key("f2")
    c.wait("FOOL:NOTE", 2)
    c.check("wrapped" not in m.dbgtext(), "free multiline note without braces")
    c.key("up", "ret", "ctrl-home")
    m.type_text("{")
    c.key("ctrl-end")
    c.line("}")
    c.wait("wrapped")
    c.check(m.dbgtext().count("wrapped")==1, "explicit wrapper executes once")
    m.type_text('junkc::dbg_log("picked");')
    c.key("home", "right", "right", "right", "right", "shift-end", "ctrl-ret")
    c.wait("picked")
    c.check("junkc" not in m.dbgtext(), "Ctrl+Enter executes selected prompt text")
    c.line("{")
    c.key("ctrl-home","ret")
    c.check(m.dbgtext().count("error:")==1, "Return above opener only splits")
    c.key("ctrl-end","ret")
    c.line('c::dbg_log("nested");')
    c.check("nested" not in m.dbgtext(), "incomplete block defers")
    c.line("};")
    c.wait("nested")
    c.check(True, "closing brace submits completed block")
    c.key("f2")
    c.line("notes only")
    c.line('c::dbg_log("selectA");')
    m.type_text('c::dbg_log("selectB");')
    c.key("shift-up","shift-home","ctrl-ret")
    c.wait("selectA")
    c.wait("selectB")
    c.check(m.dbgtext().count("error:")==1, "only selected lines in a note run")

    m.type_text("{")
    c.key("ctrl-ret")
    c.line('c::dbg_log("after");')
    m.type_text("}")
    c.key("shift-ret")
    c.check("after" not in m.dbgtext(), "Shift+Enter after a closing brace and Ctrl+Enter on opener defer")
    c.key("ctrl-ret")
    c.wait("after")
    c.key("f2")
    m.type_text("ordinary prose in Fool")
    c.key("ctrl-ret","f2")
    c.wait("FOOL:NOTE",3)
    c.check(m.dbgtext().count("error:")==1, "unselected notes remain inert even on Ctrl+Enter")


def functions(c):
    m = c.m

    def submit(rows):
        # Replace output in place so this goes through the roaming Ctrl+Enter path.
        c.line('"' + r'x\n' * len(rows) + '";')
        c.key(*(["up"] * len(rows)))
        for i, row in enumerate(rows):
            if i:
                c.key("down")
            c.key("home", "delete")
            m.type_text(row)
        c.key("ctrl-ret")

    submit(["{", "    u8 function(u8 param)", "    {", "        return (u8) 10;", "    }", "}"])
    c.wait("FOOL:SCREEN_BLOCK lines=6")
    c.line('if(function(3)==10)c::dbg_log("TEN_OK");')
    c.wait("TEN_OK")
    c.check("error:" not in m.dbgtext(), "wrapped free-text function remains callable and returns 10")

    submit(["{", "u8 *passptr(u8 *p) {", "while(*p<3){(*p)++;} // }", "return p;", "}", "}"])
    c.line('{u8 x=1; if(*passptr(&x)==3)c::dbg_log("PTR_OK");}')
    c.wait("PTR_OK")
    c.check("error:" not in m.dbgtext(), "pointer return, nested loop and commented brace")

    submit(["{", "u8 scoped_probe=7;", 'if(scoped_probe==7){c::dbg_log("LOCAL_OK");}', "}"])
    c.wait("LOCAL_OK")
    c.line("scoped_probe;")
    c.wait("undefined symbol 'scoped_probe'")
    c.line('if(function(0)==10)c::dbg_log("RECOVERED_FN");')
    c.wait("RECOVERED_FN")
    c.check(m.dbgtext().count("error:")==1, "ordinary wrapper keeps locals private and recovers after error")

    # Prompt Shift+Enter -> { ... } function definition (exact Fool free-text path).
    c.key("shift-ret")
    m.type_text("{\n\nu8 new_isspace(u8 c)\n{\n    return (u8) std::isspace(c);\n}\n\n}\n")
    c.line('if(new_isspace(\' \')==1 && new_isspace(\'a\')==0)c::dbg_log("ISSPACE_OK");')
    c.wait("ISSPACE_OK")
    c.check(m.dbgtext().count("error:")==1, "Shift+Enter prompt wrapper defines callable function")

    # Prompt { ... } with comment + multiple functions + in-place roaming edit & Ctrl+Enter redef.
    m.type_text("{\n// multi-fn block\ni64 _pfn_a(){return 4;}\ni64 _pfn_b(){return _pfn_a()+1;}\n}\n")
    c.line('if(_pfn_b()==5)c::dbg_log("MULTI_OK");')
    c.wait("MULTI_OK")
    c.key("up", "up", "up", "up", "end", "left", "left", "backspace")
    m.type_text("9")
    c.key("ctrl-ret")
    c.line('if(_pfn_b()==10)c::dbg_log("REDEF_OK");')
    c.wait("REDEF_OK")
    c.check(m.dbgtext().count("error:")==1, "prompt multi-function block and in-place roaming redef work")


def editing(c):
    m = c.m
    # Start with printed text. Replace the four placeholder characters by hand.
    c.line(r'"x\nc::dbg_log(\"outer\");\nx\nc::dbg_log(\"inner\");\nx\nx\n";')
    c.key(*(["up"]*6))
    for i, brace in enumerate("{{}}"):
        if i:
            c.key("down")
            if i < 3:
                c.key("down")
        c.key("home","delete")
        m.type_text(brace)
    c.key("up","up","ctrl-ret")
    c.wait("inner")
    c.check(m.dbgtext().count("outer")==1 and "FOOL:SCREEN_BLOCK lines=6" in m.dbgtext(),
            "Ctrl+Enter inside nested screen code runs the complete wrapper")
    for key, marker in [("delete","delspan"),("backspace","backspan"),("x","typespan")]:
        c.key("f2")
        c.line('c::dbg_log("'+marker+'BAD')
        m.type_text('BAD");')
        c.key("home","right","right","right","shift-up","shift-end",
              "shift-left","shift-left","shift-left")
        if key=="x":
            m.type_text("x")
        else:
            c.key(key)
        c.key("ctrl-home","ctrl-shift-end","ctrl-ret")
        c.wait(marker)
        c.check(marker+("x" if key=="x" else "")+"EXEC: done" in m.dbgtext(),
                key+" replaces exactly the selected multiline range")
    c.line(r'"{c::dbg_log(\"never\");}\n";')
    c.key("up","end","ctrl-ret","ret")
    c.check("never" not in m.dbgtext(), "braces printed by a program carry no execution authority")
    c.key("f2")
    c.line("this is prose")
    m.type_text('c::dbg_log("selected");')
    c.key("shift-home","ctrl-ret")
    c.wait("selected")
    c.key("ctrl-up","ctrl-up","ctrl-end","shift-home","ctrl-ret")
    c.wait("selected",2)
    c.check("error:" not in m.dbgtext(),"selection execution keeps the full note in history")


def boundaries(c):
    m = c.m
    c.line('c::dbg_log("seed");')
    c.key("f2")
    m.type_text('{c::dbg_log("wrapdraft");}')
    c.key("ctrl-up","ctrl-down","ret")
    c.wait("wrapdraft")
    c.check(m.dbgtext().count("wrapdraft")==1,"wrapped note survives history browsing")
    for key in ["tab","ret","shift-ret"]:
        c.key("f2")
        c.line('c::dbg_log(BAD')
        m.type_text('BAD"'+key+'ok");')
        c.key("home","right","right","right","shift-up","shift-end","shift-left","shift-left","shift-left",key)
        c.key("ctrl-home","ctrl-shift-end","ctrl-ret")
        c.wait(key+"ok")
        c.check("error:" not in m.dbgtext(),key+" replaces a selection with whitespace")
    cmd='c::dbg_log("fullprompt");'
    m.type_text(cmd.ljust(254)+"x")
    c.key("shift-left","spc","ret")
    c.wait("fullprompt")
    c.check("error:" not in m.dbgtext(),"replacement at prompt capacity")


def edit_assets(c):
    c.line('load("/tests/regress/prod.mosl");')
    c.wait("PRODUCED")
    time.sleep(.6)
    _, _, pixels = c.m.shot("produced")
    c.check(all(pixels.count(bytes.fromhex(rgb))>8 for rgb in ("bb3355","cc4499","66ffaa")),
            "Fool runs the same producer and renders all three inline")
    for k, name, field, value, path in [
        ("sprite","flag","pixels[0]","0xFF6248CE","/edited.spr"),
        ("mesh","boat","tris[0].color","0xFF4285BA","/edited.msh"),
        ("wave","beep","samples[1]","9201","/edited.wav")]:
        c.line(f'doc::get_{k}("{name}")->{field} = {value};')
        c.line(f'doc::inspect("{name}");')
        c.wait("DOC:SHOW "+name, 2)
        if k!="wave":
            time.sleep(.3)
            _, _, pixels = c.m.shot(k)
            c.check(pixels.count(bytes.fromhex(value[4:]))>8, k+" edit repaints in Fool")
        c.line(f'doc::save_{k}("{name}","{path}");')
        c.wait("DOC:EXPORT "+path)
        c.line(f'doc::load_{k}("fresh_{k}","{path}");')
        c.wait("DOC:PUT fresh_"+k)
        c.line(f'if(doc::get_{k}("fresh_{k}")->{field} == {value}) c::dbg_log("EDIT_{k}");')
        c.wait("EDIT_"+k)
        c.check("error:" not in c.m.dbgtext(), k+" edited from Fool and read back from FPFS")


def paint(c):
    # Fixed coordinates for the standard 1920x1080, 7x13 desktop.
    c.line('load("/tests/regress/prod.mosl");')
    c.wait("PRODUCED")
    c.line('load("/tests/regress/consume.mosl");')
    c.wait("BOOK_SAVED")
    c.line('paradise("/book.mosl");')
    c.wait("PARADISE:ALIVE")
    time.sleep(.8)
    c.m.mouse_click(100,648)
    c.wait("PARADISE:ASSET flag")
    c.check(True, "Paradise follows the saved asset link")
    c.m.mouse_click(149,189)
    time.sleep(.4)
    c.m.mouse_click(55,188)
    time.sleep(.4)
    c.key("ctrl-s")
    c.wait("fpfs_write rc=0 read_only=1",2)
    c.key("esc")
    c.wait("PARADISE:EXIT")
    c.line('doc::use("readback");')
    c.line('doc::open("/book.mosl");')
    c.wait("DOC:RESTORE records=")
    c.line('if(doc::get_sprite("flag")->pixels[0] == 0xFFFFFFFF) c::dbg_log("painted");')
    c.wait("painted")
    c.check(True, "painted white stays opaque across Paradise save and Fool open")


def produce(c):
    m = c.m
    startup_edit(c)
    c.line('paradise("/tests/regress/prod.mosl");')
    c.wait("PARADISE:ALIVE")
    time.sleep(.8)
    c.key("f4")
    c.wait("PRODUCED")
    c.wait("CHILD:DONE")
    c.key("esc")
    c.wait("WM:DESTROY id=0x00000002")
    if "PARADISE:EXIT" not in m.dbgtext():
        c.key("esc")
    c.wait("PARADISE:EXIT")
    c.check("kind=1 owner=1" not in m.dbgtext(), "Paradise child publishes typed copies then exits")
    c.line('load("/tests/regress/consume.mosl");')
    c.wait("CONSUMED")
    c.check(True, "independent consumer verifies values, deep copies and wrong-type refusal")
    c.wait("BOOK_SAVED")
    c.check("fpfs_write rc=0 read_only=1" in m.dbgtext(), "save restores read-only and refuses overwrite")
    c.wait("DOC:SHOW jump")
    time.sleep(.8)
    _, _, pixels = m.shot("previews")
    for rgb, kind in [("bb3355","sprite"), ("cc4499","mesh"), ("66ffaa","wave")]:
        c.check(pixels.count(bytes.fromhex(rgb)) > 8, kind + " preview is visible in Fool")
    c.key("up","up","up","ret")  # load status and expression result follow the link
    c.wait("DOC:SHOW flag", 3)
    c.check(True, "Enter follows typed link")
    c.line('load("/book.mosl");')
    c.line('if(flag.w == 3 && beep_s[1] == 12000) c::dbg_log("ASSET_CODE");')
    c.wait("ASSET_CODE")
    c.check("error:" not in m.dbgtext(), "saved MOSL compiles and exposes asset declarations")
    c.line('doc::use("journal");')
    c.key("f2")
    m.type_text('c::dbg_log("NEVER_RUN");')
    c.key("f2")
    c.wait("FOOL:NOTE")
    c.line(r'"printed\n";')
    c.line('missing_name;')
    c.wait("undefined symbol 'missing_name'")
    c.line('if(doc::save("/journal.m")) c::dbg_log("JOURNAL_OK");')
    c.wait("JOURNAL_OK")
    c.check("NEVER_RUN" not in m.dbgtext(), "transcript saves notes without execution")


def reboot(c):
    c.line('load("/tests/regress/verify.mosl");')
    c.wait("RESTORED")
    c.wait("ISOLATED")
    c.check(True, "same-named sprites, meshes and waves remain independent")
    c.check(True, "cold boot reopens book, standalone files and rejects malformed inputs")
    for index, payload in enumerate(['"0000FFFFAA");', '"0000FFFF"', '"0000FFFFZ");']):
        data = '// @para:sprite bad 1 1\nu32 *bad_px = (u32 *)__blob(' + payload
        literal = data.replace('\n',r'\n').replace('"',r'\"')
        path = f'/bad{index}.m'
        c.line(f'if(c::fpfs_save_path_if("{path}","{literal}",{len(data)},c::fpfs_mount_generation(),0)==0 && !doc::open("{path}") && !doc::id("bad")) c::dbg_log("reject{index}");')
        c.wait(f"reject{index}")
    c.check(True, "oversized, unfinished and nonhex blobs rejected without publication")
    c.wait("PLAYING")
    c.check(True, "QEMU HDA accepts restored samples")
    c.line('doc::use("journal");')
    c.line('if(doc::open("/journal.m") && doc::list() >= 5) c::dbg_log("READ_JOURNAL");')
    c.wait("DOC:RESTORE records=")
    c.wait("READ_JOURNAL")
    c.line('load("/journal.m");')
    c.check("NEVER_RUN" not in c.m.dbgtext() and "error:" not in c.m.dbgtext(),
            "reopened source, note, output and diagnostic stay inert")
    c.line('paradise("/book.mosl");')
    c.wait("PARADISE:ALIVE")
    time.sleep(.9)
    c.key("ctrl-s")
    c.wait("PARADISE:SAVE: unchanged")
    c.check(True, "Paradise reopens saved book without rewriting bytes")


def run(disk, port, case, work):
    m = Machine(case.__name__, disk, port, work, mem="1G", audio=True, disposable_usb=case is produce)
    try:
        case(Check(m))
        if any(x in m.dbgtext() for x in ("EXCEPTION", "PANIC", "TASK:CRASH", "HEAP CORRUPTION")):
            raise AssertionError(m.dbgtext()[-2000:])
    finally:
        m.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("disk", type=Path)
    parser.add_argument("--port", type=int, default=46900)
    parser.add_argument("--case", choices=["keyboard", "assets", "edit", "paint", "editing", "boundaries", "functions"])
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        if args.case in (None, "functions"):
            run(args.disk.resolve(), args.port+7, functions, tmp)
        if args.case in (None, "keyboard"):
            run(args.disk.resolve(), args.port, keyboard, tmp)
        if args.case in (None, "editing"):
            run(args.disk.resolve(), args.port+5, editing, tmp)
        if args.case in (None, "boundaries"):
            run(args.disk.resolve(), args.port+6, boundaries, tmp)
        if args.case in (None, "edit"):
            run(args.disk.resolve(), args.port+3, edit_assets, tmp)
        if args.case in (None, "paint"):
            run(args.disk.resolve(), args.port+4, paint, tmp)
        if args.case in (None, "assets"):
            run(args.disk.resolve(), args.port+1, produce, tmp)
            data = (Path(tmp)/"usb-test.img").read_bytes()
            for token in [b'// @doc - 4 ', b'// @doc - 6 ', b'// @doc - 7 ', b'// @doc - 8 ', b'NEVER%5FRUN']:
                if token not in data:
                    raise AssertionError("missing typed transcript record " + repr(token))
            print("PASS independent disk readback of all four record types", flush=True)
            run(Path(tmp)/"usb-test.img", args.port+2, reboot, tmp)
