# jon-os Roadmap: games, sound, input, docs, USB boot

Status: in progress. S1-S6 and the first input library slice are implemented in the current working tree; the MOSL test suite passed 2166 checks on 2026-12-11, with host storage and disk-image tooling checks passing. This is not a real-hardware sign-off.

**Revision 4 (2026-12-10):** added accepted action items in 3.7 (X1-X5, L1-L5, E1, R1-R3, PF1, Q1-Q2, U1-U4, Z1-Z4). They are accepted; nothing was removed.

**Revision 5 (2026-12-11):** clarified Paradise's New From Template flow, shared file-browser folder creation, and the read-only in-app Help screen (H1-H3, U1, U5).

**Revision 3 (2026-12-10):** added chip enhancements C1-C8 (3.4a), notes on what takes longest and rots fastest in the help work (3.6), and reordered P1 so symbol-based links come before the guide. Nothing removed.

**Revision 2 (2026-12-10):** added how comment chips work (3.4), a multi-tab Paradise design (3.5, action IDs M1-M12), and cross-references to existing specs. **No action item from revision 1 was removed:** S1-S6, G1-G5, T1-T5, A1-A6, I1-I7, D1-D10 are all still here (D1, D2, D4 and D8 now point at the tab helper).

Related existing docs in this workspace (read these before implementing):
- `workspace-docs/markdown/spec/PARADISE_V2_SPEC.md`: editor, F5 child stack and window model.
- `workspace-docs/markdown/spec/TEMPLEOS_GAP_ANALYSIS.md`: DolDoc-style links, `doc_entry_t` idea, "track source file + line in symbol entries" (already done, see 3.1).
- `workspace-docs/markdown/spec/USB_XHCI.md`: the xHCI driver spec (HID only; no mass-storage section).
- `workspace-docs/markdown/spec/BOOT_CHAIN.md`: stage2 boot flow (saves boot drive from DL, INT 13h ext reads, VBE enumeration).
- `workspace-docs/markdown/spec/STYLE_GUIDE.md`: C and NASM style. All new C follows it.
- `pending-goals.md` and `ideas.md` at the repo root: the existing goal convention (append only).

Facts are labelled:
- **[verified]** I read it in this repo.
- **[unverified]** I did not check it, or it is general knowledge.

## 0. Ground rules (decided with Jon)

1. **Self-hosting comes first.** The long-term goal is to bootstrap the whole thing and have it compile itself in MOSL (the TempleOS idea).
   - New libraries are written in **MOSL**, not C.
   - Kernel C is only for hardware: drivers, boot and the JIT itself.
   - The earlier idea of adding C blit/raster helpers for speed is **withdrawn**.
   - Speed comes later from improving the MOSL optimizer (`lang_opt.c`), not from escaping to C.
2. **User-developer level.** Everything is easy to remember and mostly "on rails": one include, sane defaults, no setup ceremony.
3. **Not hidden.** This file lives in `docs/`.
4. **Deferred for now:** the real-hardware bring-up steps themselves (section 4). The checklist is kept so we don't lose it.
5. **Minimal, in-pattern diffs.** The only `AGENTS.md` in this workspace is the Sea Engine copy at `.agent-workspace/old-code/sea_code/AGENTS.md`. Its rules are applied here: reuse existing patterns first, no free-radical abstractions, edit only what is in scope, smallest complete diff, ask when uncertain. If you meant a different rules file, point me at it.

---

## 1. Touch points for the write fence, and would Terry have done it?

### 1.1 Would Terry A. Davis have done this?

**[unverified, general knowledge of TempleOS]** Probably not.
- TempleOS is ring-0 everything, with one address space and no protection. Any program could write any block (`BlkWrite`-style calls).
- It had no USB mass storage, no networking, and no fences. The user was trusted completely.
- It was normally run in a VM, or booted from CD or an installed partition.

jon-os is in that tradition, and a write fence is not "un-Terry".
- A fence **doesn't take any power away**: raw I/O stays available behind one explicit switch.
- It protects you from a typo in a MOSL program on real hardware, where a bad LBA can destroy a drive you care about.

Recommendation: keep raw access, but make it opt-in (`unsafe_raw_io(true)`), and default to a fence around the FPFS image.

### 1.2 Where the fence goes [verified]

| Layer | File and location | Change |
|---|---|---|
| Single choke point | `kernel/drivers/ata.h:17-21` (`storage_ops_t`), `ata.c:24-31` (`storage_get_ops` / `storage_set_ops`) | Wrap `write_sectors` so every write checks an allowed LBA window and a `writable` flag. All FPFS writes go through here. |
| ATA write | `kernel/drivers/ata.c:133` `ata_write_sectors` | Reject `lba + count` outside the window. Also reject `lba >= 2^28` (LBA28 limit). |
| AHCI write | `kernel/drivers/ahci.c:247` `ahci_write_sectors` | Same check. |
| Window setup | `kernel/fs/fpfs.c:131` `fpfs_init`, `abs_lba` at line 35 | After the superblock validates, compute [first FS sector, last FS sector] from `super` and install it as the fence. |
| FS-level guard | `kernel/fs/fpfs.c:1017` `fpfs_write(dir_lba, dir_secs, ...)` | `dir_lba` comes from the caller. Validate that it is a real directory inside the data region. |
| Boot order | `kernel/kmain.c:119` (`ahci_init`), `:131` (`fpfs_init`) | Record which device the FS mounted from, so the fence is tied to one device. |
| MOSL exposure | `kernel/export_table.c`: `pci_write16/32` (:236-237), `task_dma_alloc_pages` (:279-280), `fpfs_write` (:436) | Gate or remove raw PCI and DMA from default MOSL. Keep them for `unsafe_raw_io(true)`. |
| MOSL externs | `rootfs/lib/c/*.mosl` | Mirror whatever is gated. |

What the audit found:
- No raw `ata_write` or `ahci_write` is exported to MOSL.
- FPFS validates magic and version at mount, so a foreign disk is not mounted.
- Anything that reaches `fpfs_write`, `pci_write32` or the DMA exports bypasses that safety.

### 1.3 Actions

| ID | Action | Size |
|---|---|---|
| S1 | `storage_fence_t {lo, hi, writable}` inside the `storage_ops` wrapper; install it from `fpfs_init`. **DONE 2026-12-11:** `storage_set_write_window` / `storage_write_sectors` in `ata.c` are armed from the MBR partition extent after the superblock layout validates; zero-count 256-sector requests are split before reaching a backend, and ATA LBA28 bounds are checked. | S |
| S2 | Validate `dir_lba` in `fpfs_write` and the other callers that take raw LBAs. **DONE 2026-12-11:** `dir_region_ok()` requires the exact root extent or an allocated child directory reachable from root; rejects file-data regions and validates freed extents before bitmap updates. | S |
| S3 | `unsafe_raw_io(bool)` kernel flag, off by default. Gate `pci_write*` and `task_dma_alloc_pages` behind it. **DONE 2026-12-11 (scope adjusted):** gates `pci_write16/32` and `io_out8/16/32`. `task_dma_alloc_pages` is deliberately NOT gated: it only allocates memory, and the existing MOSL hardware tests (suite_b, test_hw_substrate) use it. Raw MMIO through plain pointers cannot be fenced without memory protection. | S |
| S4 | Read-only boot mode (kernel flag; shell/`Fool` command `ro` / `rw`). **DONE 2026-12-11:** storage and FPFS mount read-only; `ro`/`rw` toggle the mounted filesystem, and the full MOSL runner explicitly enables writes for its tests then returns to read-only. | S |
| S5 | Log every fence rejection to serial and on screen. **DONE 2026-12-11:** the storage write choke point reports the rejected LBA/count and whether read-only mode or the write window blocked it. | S |
| S6 | Tests: MOSL unit test that tries to write outside the window and expects a failure. **DONE 2026-12-11:** `test_fs_fence.mosl` exercises invalid ranges and directory/file-data cases; `tests/host/fpfs_storage_test.c` tests zero-count splitting, partition capacity, read errors, uncertain writes, and move recovery with a fake backend. `tests/host/fs_image_script_test.ps1` checks image parsing/export/import and the replacement guard. | S |

---

## 2. Game libraries (all MOSL)

### 2.1 2D: a complete 2D library ("it needs its own treatment")

Current state [verified]:
- The Paradise sprite drawer paints from a fixed 16-color palette (`_para_palette[16]`).
- `assets.mosl` has `sprite_blit` (alpha test, integer scale only). `draw.mosl` has shapes. `canvas_blit_scaled` is a plain copy.
- There are no flips, rotation, tint, atlases, tilemaps, animation, collision, text scaling or camera.

Proposed layout (all `rootfs/lib/g2d/`):

| Module | Content |
|---|---|
| `color.g2d` | `rgb()`, `rgba()`, `hex("#ff8800")`, `hsv()`, named colors, a default palette, user palettes, lerp, premultiplied alpha blend. |
| `image` | Image type, loaders (BMP now), crop and copy, the Paradise sprite as a first-class image. |
| `sprite` | Draw with flip, rotate (90° steps first, arbitrary later), scale, tint, alpha, origin/pivot. |
| `atlas` | Sprite sheets by grid or named rects. |
| `anim` | Frame lists, timing, loop/ping-pong, state machine. |
| `tilemap` | Layered tile grids, scrolling, culling, tile collision flags. |
| `text` | Bitmap font, scale, wrap, align, simple formatting. |
| `camera2d` | Position, zoom, shake, follow. |
| `collide` | AABB, circle, point, swept AABB. |
| `particles` | Emitter with a pooled array. |
| `game` | `game::run(&G)` with `init/update/draw` callbacks, fixed timestep and frame pacing (a clean wrapper over `glib::frame_*`). |

Paradise tooling [verified starting point: `paradise.c` drawers, `_sprite_edit_modal`]:

| ID | Action |
|---|---|
| G1 | Full-color sprite painting: RGBA hex entry, HSV picker, palette presets, user palettes. Replace the fixed 16 swatches. |
| G2 | `@para:palette`: a named palette asset, usable by sprites and tilemaps. |
| G3 | Sprite sheet and animation drawers (`@para:anim`). |
| G4 | `@para:tilemap` drawer (paint tiles from an atlas). |
| G5 | Paste, undo and redo that handle assets properly (see section 3.2). |

### 2.2 3D (same shape as 2D)

Existing [verified]: `vec`, `mat2/3/4`, `quat`, `camera.mosl` (3D FPS camera), `pipeline.mosl` (software rasterizer with z-buffer), `geo`, `intersect`, `raster`, and the `raycast.mosl` demo.

| ID | Action |
|---|---|
| T1 | `rc::` module: promote `raycast.mosl` (map, textured walls, floor/ceiling, billboard sprites, depth buffer). |
| T2 | Mesh: `.obj` loader, `@para:mesh3d` edit (done) plus textured meshes. |
| T3 | Rasterizer: perspective-correct texturing, simple lighting, backface and clipping through `pipeline.mosl`. |
| T4 | `scene3d`: transforms, camera, simple scene graph, picking. |
| T5 | Optimizer work in `lang_opt.c` (inlining, loop-invariant code motion) when profiling shows MOSL is the bottleneck. |

### 2.3 Sound API ("easy as fuck, but better than Terry's")

Terry's approach **[unverified, general knowledge]**: `Snd(freq)` for a single tone, and a music string like `Play("4qEGEGE")` (octave, duration, notes). It's memorable, but it's one voice and notation-heavy.

Design goals: one include, zero setup, nothing to initialize (the mixer starts on first call), names you can type from memory.

```
snd::beep();                       // tiny default blip
snd::tone(440, 200);               // freq Hz, ms
snd::sfx("coin");                  // built-in preset: coin jump hit explode laser power
snd::music("C4 E4 G4 C5", 120);    // note string + bpm (Terry-style, friendlier)
snd::play(my_wave);                // a @para:wave / loaded WAV asset
snd::loop(my_wave);                // looped; returns a handle
snd::stop(handle);  snd::stop_all();
snd::volume(0.8);                  // master
```

| ID | Action |
|---|---|
| A1 | Software mixer in MOSL feeding the HDA ring (N voices, volume, pan, priority). The `gb_synth.mosl` and HDA streaming code already exist; reuse them. |
| A2 | Built-in SFX presets (sfxr-style generators) so `snd::sfx("coin")` works without any asset. |
| A3 | Note-string player (`snd::music`), with rests, durations and octaves. |
| A4 | WAV loader (there is an existing `Hallelujah.wav` sample and `/tools/audio.mosl`). |
| A5 | `@para:sound` drawer: pick a preset, tweak, audition (builds on the existing `@para:wave`). |
| A6 | Docs with `//#` comments on every function (see section 3). |

### 2.4 Input ("beef it up")

Today [verified]: the event queue gives key press and release, mouse button/scroll/move, and messages. `game_skel` has no held-key state, so every game rebuilds it.

```
input::down(KEY_W)        // held this frame
input::pressed(KEY_SPACE) // went down this frame
input::released(KEY_SPACE)
input::mouse_x() / mouse_y() / mouse_dx() / mouse_dy() / wheel()
input::mouse_down(MB_LEFT)
input::bind("jump", KEY_SPACE);  input::action("jump")
input::text()             // typed characters this frame
```

| ID | Action |
|---|---|
| I1 | `input::` library in MOSL: per-frame snapshot (`input::poll()` called by `game::run`). **PARTLY DONE 2026-12-11:** `/lib/input.mosl` (`poll`, `begin_frame`, `handle`, held/edge state, modifiers, mouse position/delta/buttons, wheel, `reset`) uses selective `event_poll_mask` so `EV_MSG` / `EV_IRQ` stay available to `msg_get()` / `ev_poll()`; focus loss now clears the library state; used by `raycast.mosl`. `game::run` integration still remains. | S |
| I2 | Use `keycodes.mosl`. It may clash with locally defined `SC_*` macros (as in `game_skel`); decide on a single source of truth. |
| I3 | Relative mouse (capture) for mouse-look: a small kernel hook so the cursor doesn't leave the window. |
| I4 | Action bindings (`bind` / `action`). |
| I5 | Key repeat and text input. |
| I6 | Gamepad: `usb_hid.c` exists for HID devices; extend to gamepad reports. |
| I7 | Clear all held keys on focus loss (`keyboard_flush_state` already runs on focus; check the library-side state too). |

---

## 3. Paradise documentation and "hack it on the fly"

### 3.1 What exists today [verified]

1. **`//#` doc comments.**
   - `lang_lex.c:244` collects consecutive `//#` lines and attaches them to the next declaration (`doc` field in `lang.h:501,521,538`; set in `lang_prs.c` around line 3148).
   - `/lib/c/*.mosl` has 315 of them. The other libraries (`/lib/*.mosl`, `/lib/gfx/*.mosl`) have **none**, so your game libs show no docs yet.
2. **Ctrl+H, Symbol Info** (`paradise.c:3787`). It shows the rendered signature (`sig_render`), `[C import]`, the address, and the `//#` doc text for functions, structs and globals under the cursor. It handles `ns::name`.
3. **F12, Go to definition** (`paradise.c:3148`). It uses the compiler hash entry's `src_line`, with a text-scan fallback.
4. **Comment chips** (`paradise.c:7980-8370`), clickable inside `//` or `/* */` comments:
   - `[Open: /path/file.mosl:123]` opens the file at that line (asks before discarding unsaved changes).
   - `[Run: command]` runs a command into the output panel.
   - `[Msg: code,arg]` posts a message to the running F5 child.

   This is the "link a doc to the original source" feature you were remembering.
5. **Ctrl+Enter, hot-patch current function** (`_hotpatch_current_item`). Live-recompiles one function into the running child; the regression suite checks a successful hot-patch.
6. Every function, struct and global in the compiler tables records `src_file` and `src_line` (`lang.h:480`).

### 3.2 Gaps

- **F12 is same-file only [verified].** It ignores `src_file`. For a symbol defined in another file it jumps to that *line number in the current buffer*, which is wrong. C imports have `src_file == NULL`.
- Chips use fixed line numbers, which go stale as files change.
- The Help menu only has "Keyboard Shortcuts". The help list says `Ctrl+R: Toggle inline view`, but Ctrl+R now inserts a living asset (stale text).
- There is no doc browser, no F1-on-word help, and no way to jump from a doc popup to the source and back.
- Hot-patch covers one function in the running child. Editing a library compiled at boot (`/lib/*`) and having all dependents pick it up is **unverified**; needs investigation (are calls direct addresses or through the hash entry?).

### 3.3 Terry-like system: actions

For reference, TempleOS's DolDoc links (`$LK` with file or symbol targets) pointed docs straight at source, so you could read, jump and edit in place **[unverified, general knowledge]**.

| ID | Action |
|---|---|
| D1 | **Fix F12 across files.** If `src_file != buf->filename`, open that file and go to `src_line`. Use the shared `_tab_open(path, line)` helper from M3 once it exists; until then reuse the chip open path. |
| D2 | **Symbol-based chips:** `[Src: name]` resolves through the hash table at click time, so there are no stale line numbers. `[Doc: name]` opens the Symbol Info popup. |
| D3 | **Auto-signature:** `[Sig: name]` renders the function signature inline from the compiler tables, so docs never drift from the code. |
| D4 | **Symbol Info popup gets buttons:** `[Edit source]` (opens `src_file:src_line`) and `[Run]`. |
| D5 | **F1 on a word** shows its docs (merge Ctrl+H, F12 and help). |
| D6 | **Doc browser:** a `docs()` command and window listing all documented symbols by namespace, with search, generated from the hash tables. |
| D7 | **Doc comment conventions:** first `//#` line is the summary; optional `//# @param`, `//# @see name`, `//# @example`. Write `//#` docs for every function in the new libraries (g2d, g3d, snd, input). |
| D8 | **Hack-on-the-fly loop:** edit a function in any open file, press Ctrl+Enter to hot-patch the running program; for library files, add `reload("/lib/x.mosl")` and relink dependents (investigate first, see 3.2). |
| D9 | **Fix stale help text** (Ctrl+R) and add the new shortcuts to the F1 list. |
| D10 | **Paradise paste and cursor fixes** (these affect editing docs and assets): paste of an asset into a non-empty line merges the last asset line into the existing code (`_edit_paste`), the cursor jumps up after an asset paste, the paste split is not undoable, no cursor blink. |

### 3.4 How comment chips work, and what they do not do [verified]

Chips are plain text inside a comment. There is no new document model.

1. **Scan** (`_scan_line_chips`, `paradise.c:7997`): find the first `//` or `/*` on the line (strings are skipped), then look after it for `[Open:`, `[Run:` or `[Msg:`. The payload runs to the matching `]` (quotes protect a `]`), whitespace trimmed. Up to 8 chips per line.
2. **Draw** (`_editor_render`, ~`paradise.c:8551-8640`): chip characters are drawn black-on-color (green-teal for Open, green for Run, amber for Msg).
3. **Click** (mouse handler, ~`paradise.c:12689`): a left click inside a chip's column range calls `_chip_execute` and swallows the click.
4. **Execute** (`_chip_execute`, `paradise.c:8263`):
   - `[Open: /path/file.mosl:123]`: splits at the **last** colon for the line number. If the path differs from the current file it asks "Discard unsaved changes?" (when modified), kills the F5 child, resets the debug session (`bp_count = 0`), and **loads the file into the same buffer** (`doc_load_fpfs(buf, path)`). Then it jumps to the line.
   - `[Run: command]`: runs the command in a `RunChip` task and captures its output into Paradise's output panel (one RunChip at a time; a new one kills the old).
   - `[Msg: code,arg]`: posts `msg_post(F5-child, code, arg)` to the running child.

**So no, `[Open:]` is not multi-tab today.** It navigates in place, like a link in a single-page browser: the current file is replaced, and its breakpoints and the running child are thrown away. There is exactly one document per Paradise window (`doc_buffer_create()` is called once, `paradise.c:11560`).

### 3.4a Chip enhancements (new in revision 3)

Tabs (M1-M14) and the symbol-based chips (D2 `[Src:]`/`[Doc:]`, D3 `[Sig:]`, D4 `[Edit source]`) were already recorded. These are the remaining chip-specific items:

| ID | Action | Size |
|---|---|---|
| C1 | Chips open through `_tab_open` (M3). Plain click reuses a tab for the same file; Ctrl+click always opens a new tab. | S |
| C2 | Anchor-based `[Open:]`: `[Open: /path/file.mosl#symbol]` resolves through the hash table (or a text anchor) at click time, so links survive line edits. Keep `path:line` working. (Extends D2.) | S |
| C3 | Chip health: draw a chip in red when its file or symbol cannot be found; show the resolved target (file, line, or command) in the status bar when the mouse is over it. | S |
| C4 | **Edit > Insert Chip** modal: pick Open, Run, Msg, Src, Doc or Sig, fill the fields (with a file picker for paths), and it inserts a correct chip at the cursor. No hand-typing of the syntax. | M |
| C5 | Chips inside `//#` doc text and in the Symbol Info popup (Ctrl+H) are clickable, not just chips in ordinary comments. | S |
| C6 | Clickable compile errors: lines shaped `file:line: error: ...` (the compiler's format, seen in the serial log) open the file at that line in a tab when clicked in the output panel. Where F4/F5 compile errors are shown in Paradise today is unverified; check first. | M |
| C7 | `[Run:]` chip improvements: show the command being run on hover, optional `[Run: cmd]` label text, and kill with Esc. | S |
| C8 | Chip syntax reference lives in the guide (H1) and is covered by the F1 list (H3). | S |

### 3.5 Multi-tab Paradise: how hard, and how to do it with minimal change

**Verdict: medium effort, low risk, mostly additive.** Roughly 300-450 new lines in `paradise.c`, no changes to the document operations, the renderer functions, the compiler, or the debugger core.

Why it is cheap [verified]:
- `doc_buffer_t` is already a self-contained document: lines, cursor, selection, scroll, filename, modified flag, **and its own undo stack**. Nearly every editing helper already takes `buf` as a parameter.
- The clipboard already lives on the root kernel heap, so copy and paste **between tabs works with no change**.
- Menu callbacks and most helpers already read `state->active_buf` (set once at `paradise.c:11583`), so a tab switch only has to repoint it.
- Chips, `_open_dialog` (`:3409`) and the new F12 cross-file jump (D1) already funnel into "load a file into a buffer", so they can share one helper.

What is document-specific but lives in the window-wide `paradise_state_t` today (this is the real work):

| State | Where | What to do |
|---|---|---|
| Breakpoints | inside `state->debug_session`, **by line number only**, adjusted by `_bp_adjust_lines*` as you edit | Save and restore the list per tab on switch (done in Paradise, no debugger change). |
| `asset_region_raw_open` | `paradise_state_t` | Move to the tab record (or keep global for the first cut). |
| Mesh orbit state (`mesh_*`) | keyed by `asset_id`, which restarts at 1 per buffer | Move to the tab record, or reset on switch. |
| `debug_stopped_line`, stop marker, debug panel | `paradise_state_t` | Only show while the active tab is the tab the child was started from. |
| `find_match_row/col`, `ac_*`, `drawer_drag_*` | transient | Clear on switch. |
| `child_filename`, `child_snapshot` | F4/F5 | Already built from the buffer passed to `_f4_spawn(buf)` / `_f5_spawn(buf)`; record which tab started the child. |

Layout (the part that could have rippled): the text area start row is derived from `menu_bar.menu_count` in 9 places (`text_start_row =`) and `menu_count` appears 13 times. **Do not add a tab-bar row.** Draw the tab strip in the existing menu-bar row (row 0), to the right of `File Edit Debug Help` (which end near column 25 of ~240). Menu clicks are tested first; tab clicks are tested for the remaining columns of row 0. No layout code changes.

Minimal design (reuses `doc_buffer_t`, adds one small record and one helper):

```
typedef struct { doc_buffer_t *buf; /* saved bps, raw_open, ... */ } para_tab_t;
// in paradise_state_t: para_tab_t tabs[PARA_MAX_TABS]; u32 tab_count, tab_cur;

_tab_open(s, path, line)   // switch if already open, else create+load+switch; then goto line
_tab_switch(s, idx)        // save bps/flags, repoint s->active_buf, clear transient state
_tab_close(s, idx)         // win_confirm if modified; last tab becomes a fresh empty doc
```

The main loop holds a local `buf`; re-read it from `state->active_buf` at the top of each iteration (a one-line change) and after any switch.

Keys: Ctrl+Tab is already "toggle Watch panel focus", so use Ctrl+PageUp / Ctrl+PageDown to cycle, Ctrl+W to close, File menu entries for New Tab and Close Tab, and click on the tab strip. Alt+digit is a candidate for "go to tab N" (unverified that the WM leaves it alone; Alt+Tab is consumed by the WM).

Behavior changes:
- `[Open: path:line]`, `_open_dialog`, F12 cross-file and `[Src:]` / `[Edit source]` all call `_tab_open`. **No discard prompt, no child kill, no debug reset** (the old in-place replace goes away, which removes the surprising data loss).
- Debugging rule (keeps it simple): F5 and F4 act on the active tab. The stop marker and debug panel show only while the active tab is the debugged tab. Ctrl+Enter hot-patch is allowed only when the active tab started the running child; otherwise show a status message.
- Closing the window prompts once if **any** tab is modified.

Options considered:

| Option | Idea | Effort | Verdict |
|---|---|---|---|
| A | Chips and F12 spawn another Paradise window per file (each instance is already independent, clipboard already shared) | S (~30 lines) | Stepping stone only. The log showed two live Paradise instances and a leaked modal owned by the background one, so clutter has a cost. |
| B | Tabs inside one Paradise (above) | M | **Recommended.** |
| C | Split panes (two buffers side by side) | M-L | Later. Builds on B, but needs a layout change. |

Actions:

| ID | Action | Size |
|---|---|---|
| M1 | `para_tab_t` array and `tab_cur` in `paradise_state_t`; tab 0 wraps the existing buffer. | S |
| M2 | `_tab_switch` / `_tab_close`: save and restore breakpoints and per-doc flags, clear transient state, re-read `buf` in the main loop. | M |
| M3 | `_tab_open(path, line)` shared helper; route `[Open:]`, `_open_dialog`, F12 cross-file (D1), `[Src:]` (D2) and `[Edit source]` (D4) through it. | S |
| M4 | Tab strip drawn in the menu row with click handling and modified `*` markers. | S |
| M5 | Keys: Ctrl+PageUp/PageDown, Ctrl+W, File menu New Tab / Close Tab; update the F1 shortcut list (see D9). | S |
| M6 | Per-tab `asset_region_raw_open` and mesh orbit state. | S |
| M7 | Debug rules: stop marker and panel only on the debugged tab; hot-patch only on the origin tab; per-tab breakpoints. | M |
| M8 | Close-window and close-tab unsaved-changes prompts. | S |
| M9 | Remember open tabs per session (optional: write a small session file). | S |
| M10 | Regression suite `suite_e_tabs`: open two files via a chip, edit each, switch, F4 each, close with a modified prompt; plus rerun the existing 66 checks. | S |
| M11 | Paste, undo and cursor fixes from D10 (tabs make cross-file paste of assets common). | M |
| M12 | Later: split panes (option C). | M-L |
| M13 | **File > Open in Tab** menu entry (opens the file picker, then `_tab_open`). Today the File menu has only Open, Save and Save As; **Open** replaces the current document in place. See question 8 for whether plain Open should also become "open in tab" once tabs exist. | S |
| M14 | File > New Tab and File > Close Tab entries; keep New Tab's future shortcut distinct from Ctrl+N, which creates a blank document in the current editor. | S |

### 3.6 Help and documentation inside Paradise

Help is a simple, read-only screen opened by **Help > Paradise Help** or **F1**. It uses the existing `ui_panel` and scrollable `ui_textarea` widgets, so it follows the same modal style as the file browser. It is not a MOSL document, does not need a read-only buffer flag, and does not add a renderer or document model.

The screen groups current File, Edit, Find, Code, Living Asset, Run/Debug, and file-browser behavior. Shortcut descriptions must match the editor's key dispatch, including New and New From Template, Ctrl+R inserting/editing an asset, and the distinction between F4 and F5. The text area scrolls with Up/Down, Home/End, and the mouse wheel.

The screen also explains the existing comment chips (`[Open: path:line]`, `[Run: cmd]`, `[Msg: code,arg]`), `//#` declaration docs, Ctrl+H, F12, autocomplete, asset drawers, debugger stepping and value expansion, and shared file-browser folder creation. Detailed library reference pages remain separate future work.

| ID | Action | Size |
|---|---|---|
| H1 | Read-only Paradise Help screen using the shared UI panel and textarea; explain editor workflows, chips, assets, symbols, run/debug, and the file browser. **IMPLEMENTED 2026-12-11 in the working tree; build/test verification pending.** | S |
| H2 | Help > Paradise Help and F1 open the same screen. **IMPLEMENTED 2026-12-11 in the working tree; build/test verification pending.** | S |
| H3 | Keep shortcut text aligned with the key dispatcher, including Ctrl+R and New/New From Template. **UPDATED 2026-12-11; build/test verification pending.** | S |
| H4 | A read-only document-buffer flag is not needed: Help is a modal UI textarea, not an editable document. **DROPPED by design.** | — |
| H5 | Add a `Help > About` entry listing build date and kernel version. | S |
| H6 | Document Fool commands (`paradise`, `browse`, `sym`, `ls`, `tags`, `echo`) in a separate reference and in the `//#` comments of their declarations. | S |
| H7 | Add per-library reference pages (g2d, g3d, snd, input) with source chips; link them from Paradise Help. | M |
| H8 | Optional: a first-run hint ("press F1") in a new empty document. | S |

**What rots fastest in this section:** shortcut descriptions can drift from key dispatch. Keep the Help text beside the Paradise implementation and review it when key bindings change. Library reference pages and declaration `//#` comments remain ongoing documentation work.

### 3.7 Additional action items (revision 4, accepted by Jon)

Found by reading the roadmap against the source and against what went wrong in this session. Facts marked [verified] come from the code or logs; the rest are design proposals still to be refined.

**Data safety and persistence**

| ID | Action | Why | Size |
|---|---|---|---|
| X1 | Host export and import: `build.ps1 fs-export <folder>` and `fs-import <folder>` copy files between `disk.img` and a host folder. **DONE 2026-12-11:** export validates FPFS bounds and names, rejects orphaned allocated sectors, and omits image-managed `kernel.bin`; import merges new/replaced paths while retaining other files, then repacks through the existing builder. | Your saved files live only inside `disk.img`. I had to scan the raw image to recover your `game_skel.mosl`. [verified] | S |
| X2 | Make `update-disk` and `rebuild` safe: refuse (or ask) if the image holds files that differ from `rootfs\`; always write a timestamped backup of `disk.img` first. | A rebuild or repack replaces the whole filesystem and silently destroys saves. [verified: `rebuild` runs `[CLEAN]`, and `update-disk` repacks FPFS] **DONE 2026-12-11:** fresh-image actions compare files/directories and detect orphaned allocations; `update-disk` preserves matching-path tag/timestamp metadata and blocks data differences by default. `-Force` requires explicit acknowledgement and makes a timestamped backup. The test action snapshots and restores the original image, init file, and any existing serial log. | S |
| X3 | Save keeps the previous version as `file.mosl~` (one level), and Paradise offers recovery after an unclean exit. | Cheap insurance against a bad save or crash. | S |
| X4 | FPFS crash consistency: ordered writes (data, then bitmap, then directory), a boot-time consistency check (`fpfs_check`), and read-only fallback when the check fails. | No journal, checksum or fsck exists [verified: none found in `fpfs.c`]. Real hardware means power loss. **PARTLY DONE 2026-12-11:** cross-directory moves use a checksummed redo record and recover before writes are re-enabled; malformed/incomplete move records keep the volume read-only. Create/delete/tag operations still have no general transaction journal or mount-time consistency scan. | M |
| X5 | `sync`, `shutdown` and `reboot` commands (ACPI or keyboard-controller reset), with a flush before power-off. | None found in the source [verified], and needed to end a hardware test cleanly. | M |

**Language and compiler**

| ID | Action | Why | Size |
|---|---|---|---|
| L1 | Reject `void` as a parameter or variable type. | Your `draw_text(void  canvas, ...)` compiled without an error. [verified] **DONE 2026-12-11 for parameters and struct members** (`lang_prs.c`); plain `void x;` variables not yet rejected (the declaration parser shares a path with function declarations, so it needs a separate careful change). | S |
| L2 | Warnings: unused variable, use before assignment, narrowing assignment, unreachable code. Print them with the file and line. | The sprite bug was an uninitialized struct member that failed silently. | M |
| L3 | Option to zero-initialize locals (default on in a debug mode). | Removes a whole class of garbage-pointer crashes. | S |
| L4 | `rand::` (seeded RNG) and a `time::` helper in the standard library. | **CORRECTION:** a kernel generator already exists (`c::rand` / `c::srand`, xorshift32, `stdlib.c`); my earlier "no RNG" finding was wrong. **DONE 2026-12-11** as helpers layered on it, not a second generator: `std::srand_time`, `std::rand_range`, `std::rand_unit`, `std::rand_chance` in `std.mosl`. (A namespace named `rand` cannot be used: it collides with the kernel function `rand`.) The `time::` helper is not done. | S |
| L5 | Entry-point convention for files (a `main` or `game` marker) instead of ending the file with a bare `game;` call. | Needed for F4, tabs and libraries to agree on what to run. | S |

**Surfacing errors and runtime safety**

| ID | Action | Why | Size |
|---|---|---|---|
| E1 | Show compile errors **inside Paradise**: output panel and a gutter marker on the failing line. | When game_skel failed to compile, the run window stayed black and the error appeared only in the serial log (`EXEC: skip (errors=1)`). [verified in the logs] Pairs with C6. | M |
| R1 | Confirm the null page is unmapped so a null pointer faults instead of reading garbage. | Cheap check for a common bug class. | S |
| R2 | Keep the current behavior that a faulting **child** task is killed and the OS survives (`idt.c`: child tasks are crashed, not the kernel) [verified], and add a visible "task crashed at line N" message in Paradise. | The crash is already contained; the user just does not see why. | S |
| R3 | Debug-mode array bounds checks (compile flag). | Catches wild writes before they reach kernel memory (there is no memory protection between tasks). | M |

**Performance and tests**

| ID | Action | Why | Size |
|---|---|---|---|
| PF1 | Sampling profiler (timer interrupt records the running function; `prof()` prints a histogram) and a frame-time overlay. | T5 says optimize "when profiling shows", but nothing can profile yet. | M |
| Q1 | Unit tests for every new library (extend `full_test.mosl`, currently 2097 tests). | Keeps the self-hosting goal honest. | ongoing |
| Q2 | Golden-image tests for 2D, 3D and the ray caster (the regression suite already compares frames, e.g. `golden:boot`). | Catches render regressions. [verified: golden checks exist] | S |

**Paradise and workflow**

| ID | Action | Why | Size |
|---|---|---|---|
| U1 | File > New creates a blank document; New From Template lets you choose a source document, then a new filename and destination folder. **IMPLEMENTED 2026-12-11 in the working tree; build/test verification pending.** | You already use `game_skel` and `raycast` as starting points by hand. | S |
| U2 | Find in files, Ctrl+P quick-open by name, and an outline of symbols in the current file. | Needed as soon as tabs and libraries grow. | M |
| U3 | Right-click context menu in the editor (cut, copy, paste, go to definition, open chip target). | Earlier you reported right-click did not work. | S |
| U4 | Persistent settings file (tab width, font scale, last files, palette) read at start. | Today settings are variables in `00_sys_init.mosl`. | S |
| U5 | Add folder creation to the shared file browser used by Paradise and Fool `browse`. **IMPLEMENTED 2026-12-11 in the working tree; build/test verification pending.** | Make destination folders without leaving the editor or browser. | S |

**Games and sharing**

| ID | Action | Why | Size |
|---|---|---|---|
| Z1 | `save::` API for game save data (`save::write("slot1", &data)` / `save::read`). | Fits the "easy API" rule; every game needs it. | S |
| Z2 | Asset import and export: BMP and WAV in and out, sprite to BMP. | Gets art and sound in and out of Paradise. | M |
| Z3 | `pack`: bundle a game and its assets into one file (or bootable image) so it can be shared. | The "rebirth of the user developer" needs sharing. | M-L |
| Z4 | Process: turn each phase into append-only goal blocks in `pending-goals.md`, each with an acceptance test, as that file's convention requires. | Keeps the roadmap executable. | S |

---

## 4. Real-hardware readiness checklist

Legend: `[x]` present and verified in code, `[ ]` missing or unverified.

### 4.1 Software prerequisites

Storage and boot
- [x] Storage fence and mounted-directory checks (S1-S3), verified by the MOSL suite and host fake-backend test.
- [x] Read-only mode (S4) before real-hardware writes; default state is read-only, with shell `rw` as an explicit override.
- [x] On-screen and serial write-rejection diagnostics (S5).
- [x] Exercise the storage wrapper boundary with a backend test double (S6).
- [ ] **USB mass-storage driver** on xHCI (bulk endpoints, BOT, SCSI INQUIRY / TEST UNIT READY / READ CAPACITY / READ(10) / WRITE(10)) **[verified missing]**. Without it a USB-boot system reads the *internal* disk (`ata.c` / `ahci.c`).
- [ ] Storage multiplexer: more than one device (`storage_ops` per device, one chosen as FS).
- [ ] Pass the BIOS boot drive number (DL) from `stage2` to the kernel, so the kernel knows which device it booted from. (`BOOT_CHAIN.md` says stage2 saves DL in `BOOT_DRIVE`; whether the kernel receives it is unverified.)
- [ ] MBR partition offset (`abs_lba` exists in `fpfs.c`; confirm it matches the written image).
- [ ] LBA48 for ATA (currently LBA28, 128 GiB).
- [ ] Image writer script (`scripts/make-usb.ps1`): lists disks, refuses the system disk and any disk it didn't just verify as removable, makes you type the disk number, shows the size, writes raw, then verifies by reading back.
- [ ] UEFI boot path (BIOS/CSM only today). Optional, later.
- [x] BIOS MBR boot, A20, E820 memory map, VBE framebuffer (`stage2`).

Display and input
- [ ] Framebuffer mode: the log shows 1920x1080 (`FB: 0xFD000000 ... 0x780x0x438`). Real firmware may not offer it. `BOOT_CHAIN.md` says stage2 already enumerates VBE modes; check how it picks one and add a scaling fallback for firmware that lacks 1920x1080.
- [x] USB HID keyboard and mouse through xHCI (`usb_hid.c`, `xhci.c`).
- [ ] BIOS "USB legacy support" and xHCI ownership handoff on real controllers.
- [ ] PS/2 (i8042) fallback for laptops.

CPU, timing, devices
- [ ] Timer calibration: PIT/APIC has only been exercised in QEMU/WHPX (the repo history mentions WHPX calibration fixes); check against HPET or TSC on real silicon.
- [ ] SMP: AP startup on real CPUs. Add a `nosmp` boot flag and keep BSP-only as a fallback.
- [ ] Memory above 4 GB, with a larger E820 map.
- [ ] MTRR / write-combining framebuffer (`mtrr.c` exists).
- [ ] HDA audio: real codecs differ (pin config, muted by default). Test on at least two machines.
- [ ] AHCI must be set to AHCI mode in BIOS (not RAID or Intel RST). NVMe is not supported (only matters for internal drives).
- [ ] e1000 NIC driver exists; real NICs differ. Not needed for first boot.

Diagnostics
- [ ] No serial port on most real machines. Add an on-screen log and a persistent log written to the FS, plus a visible panic screen (panic already prints RIP, RSP and RBP to serial; put it on screen).
- [ ] Double-fault and exception handlers that always reach the screen.
- [ ] A `ro` boot flag so the first real boots cannot write anything.

### 4.2 Test ladder (run in order)

1. QEMU with `-device usb-storage` as the only disk.
2. QEMU `-machine q35`, SMP on and off, different `-cpu` models.
3. A second hypervisor with BIOS mode (VirtualBox, VMware) or Hyper-V generation 1.
4. Real hardware, stage 1: spare machine, all internal drives disconnected or disabled, CSM on, Secure Boot off. Boot to Fool, check screen and keyboard.
5. Stage 2: FS read-only from the USB stick.
6. Stage 3: read-write on the stick only.
7. Stage 4: audio. Stage 5: SMP.

Before step 4: back up anything on the machine, and use a machine you can afford to lose.

---

## 5. Suggested order and effort

| Phase | Work | Why now |
|---|---|---|
| P0 | S4-S6 write-safety completion **DONE 2026-12-11** | Keep real hardware deferred until the remaining device bring-up checks and broader FPFS consistency work are complete. |
| P1 | M1-M5, M8, M13 (tabs core and Open in Tab), D1, D9, D10, then **D2, D3, C1, C2** (symbol-based links before the guide), then H1-H3 (read-only Help screen, menu entry, shortcut sync), then D4-D7; M6, M7, M9-M12, M14, C3-C8 and H5-H8 follow | Small to medium, and it makes the rest of the work faster because docs and source links work and opening files no longer destroys your place. Do tabs before D2-D7 so the links open into tabs. |
| P2 | I1-I7 `input::` | Smallest user-facing win; every game needs it. |
| P3 | A1-A6 `snd::` | Medium. Mixer first, then presets and the note-string player. |
| P4 | 2D library and Paradise tools (G1-G5) | Largest. Start with color, image, sprite and game loop. |
| P5 | USB mass storage and the 4.1 list | Large driver work; start when P0 is in place. |
| P6 | 3D library (T1-T5) | After 2D shares the same image and game-loop foundations. |

## 6. Open questions

1. Is the `snd::music("C4 E4 G4", bpm)` note-string style what you want, or closer to Terry's `Play("4qEGEGE")`?
2. Should the `g2d` and `snd` libraries live in `/lib` and get compiled at boot (adds boot time), or load on first include?
3. Want a hard "no raw I/O" mode for real hardware, or just the fence plus an opt-in switch?
4. For library edits (D8): is a dependency-tracking `reload()` enough, or do you want in-place patching of every caller?
5. Tabs (3.5): max tabs (8?), and should `[Open:]` reuse an existing tab for the same file (proposed) or always open a new one?
6. Tabs: confirm the debugging rule (stop marker and hot-patch only on the debugged tab) is acceptable, and the keys (Ctrl+PgUp/PgDn, Ctrl+W)?
7. Is the Sea Engine `AGENTS.md` the rules file you meant, or is there a jon-os one I should read?
8. Once tabs exist, should plain **File > Open** (Ctrl+O) also open in a tab, with **Open in Tab** kept as an explicit alias, or should Open stay "replace this document" and only Open in Tab add a tab? (Proposed: Open always opens in a tab, and "replace" goes away.)
9. Help format (3.6) **RESOLVED:** use a simple read-only Paradise modal styled with the existing UI widgets; include accurate workflows and shortcuts.
