# Fool and Paradise regression guide

Run PowerShell from `jon-os`. Close QEMU before building. Use a disposable copy for manual saves. The interactive launcher writes to the image. The automated desktop checks use snapshots and the USB test uses a temporary copy.

## Fool documents and shared resources

Use a fresh test image for this walkthrough. Resource saves create new files and return zero for a failed save or existing destination. Save the next version under a new filename, or open the file in Paradise for its normal overwrite checks.

### Writing on the screen

- Enter submits a command at the active prompt. F2 starts a note, including any text already at the prompt. Enter adds a line in a note. F2 keeps it without compiling it. Esc cancels an edit. Notes participate in Ctrl+Up and Ctrl+Down history.
- Navigate with the arrows. Type, Backspace or Delete directly on ordinary output. Enter moves down. Type an opening brace before the first line and a closing brace after the last. Enter just after the closing brace or Ctrl+Enter anywhere inside runs the visible block and restores the draft. Printed braces stay inert. F2 explicitly copies the row into a multiline note. Enter on a live Fool compiler diagnostic reopens the associated submission for correction. Esc returns to the draft. A restored diagnostic from a saved file has no live history target.
- Wrap a note in braces and press Enter after typing the closing brace. For part of a note, hold Shift and use arrows or Home/End to highlight the intended code, then Ctrl+Enter to run the selection. This submits only the selection. Ctrl+Up twice recalls the full draft as an inert note. Delete, Backspace and typing replace selected text across lines.
- Shift+Enter inserts a line even after a closing brace. Ctrl+Enter submits a complete code block from within it. Return on a previously executed closing line reruns that submission. Incomplete braces defer execution.

### Passing a resource between programs

1. At a clean Fool prompt run `paradise("/tests/regress/prod.mosl");`. Press F4, wait for the child to finish, then close the child and Paradise. This producer publishes a sprite, mesh, wave, caption and link in the named document `studio`. It clears parts of the original data before exiting.
2. Run `load("/tests/regress/consume.mosl");` from Fool. This independent program checks the original values and writes `/kite.spr`, `/sail.msh`, `/tone.wav` and `/book.mosl`. Navigate to the jump link and press Enter to see the sprite. Enter on a waveform requests playback. Enter on a mesh or sprite shows it again.
3. Try these commands one at a time. The consumer already included `/lib/doc.mosl`. On a clean boot use `load("/lib/doc.mosl");` first. In a program use `#include "/lib/doc.mosl"`.

```c
doc::use("studio");
doc::list();
doc::get_sprite("flag")->pixels[0] = 0xFF6248CE;
doc::inspect("flag");
doc::get_mesh("boat")->tris[0].color = 0xFF4285BA;
doc::show("boat");
doc::get_wave("beep")->samples[1] = 9201;
doc::show("beep");
gfx::save_sprite("flag", "/edited.spr");
gfx::save_mesh("boat", "/edited.msh");
audio::save_wav("beep", "/edited.wav");
doc::save("/edited.mosl");
```

4. Reboot the same writable test copy. Run `load("/tests/regress/verify.mosl");` to check the original files. The eight-sample wave exercises HDA and is too short for a listening test. Run `doc::use("review");`, `doc::open("/edited.mosl");`, then `doc::list();` and `doc::show("flag");`. Open `paradise("/edited.mosl");` to see the same data as editable drawers.
5. On another clean boot run `load("/tests/regress/prod.mosl");` directly in Fool. All three previews should appear inline. Change the active book with `doc::use("other");`. Loading `gfx::load_sprite("flag", "/edited.spr");` here leaves the first book's flag unchanged.

### Storage and lifetime

The [MOSL API](rootfs/lib/doc.mosl) exports put, get, inspect, show, list, play, load and save operations. A successful put returns a session ID. A typed getter returns zero on a missing name or type mismatch. Objects are copied into kernel-owned storage. Use borrowed pointers to edit the payload, then show it again. Reacquire pointers after replacing the object. Save by name across boots. Raw addresses and session IDs are temporary.

Selecting a named book enables capture of Fool source, notes, output and diagnostics. Use a MOSL identifier up to 47 characters for each name. There are eight named books and 32 object slots per boot across all books. The last 128 transcript records are shared across books. Long records split into 1,023-byte chunks. Fool history and console scrollback are separate. Child tasks inherit the book and can publish objects explicitly. An application with a private output sink keeps its own text output.

`doc::save` writes MOSL asset declarations, escaped transcript comments and metadata. `doc::open` imports recognized data into the selected book without executing source. Matching names of the same type are replaced. `load` compiles a trusted MOSL file. Saved transcript lines remain comments even then. Asset names should avoid keywords, generated suffixes and other globals in the program that includes them.

Standalone sprites use RGBA bytes with an SPR1 header for rectangles. Meshes use MSH1, two one-byte counts and the MOSL vertex and triangle arrays. WAV interchange uses a canonical 44-byte PCM header and signed mono 16-bit samples. The store allows 64×64 sprites, 64 vertices and triangles per mesh and 8,192 samples per wave.

## Try the new behavior first

To boot the delivered image with serial logging, run `pwsh -NoProfile -File .\scripts\build.ps1 run-log -UseExisting`. For a fresh build from source omit `-UseExisting`. If the build detects guest changes, preserve them before rebuilding. Use `-UseExisting` to resume them. Avoid `-Force` unless you intend to replace guest data.

1. **Execute from the screen.** In Fool, enter the following three lines, pressing Enter after each.

   ```c
   {
       "ONE\n";
   };
   ```

   Move Up to the marked closing line and press Enter. Expect ONE again, without a syntax error. Move to the string in the marked source, change ONE to TWO and press Ctrl+Enter. The whole block should run. Repeat after scrolling the source offscreen using Up to reach it. Wheel back through output and type a new command at the prompt. Its first character should survive. Leave a draft at the prompt, scroll up one notch and navigate down to a marked bottom row. Enter should run the marked source. On an unmarked bottom row Enter should reveal the draft without running it.
2. **History and drafts.** Type part of a command. Ctrl+Up browses older submissions and Ctrl+Down past the newest restores the draft. Repeat inside an unfinished block. Esc from recalled history returns to the draft. Shift+Enter inserts a newline even on a complete statement. Ctrl+Enter submits from inside the block.
3. **Compiler warning.** Enter `u8 *p = "T";`, then `"%c", p;` and `printf("%c", p);`. Both should warn about a character argument. Try an unknown conversion before it with `"%q %c", p;` and expect the same warning. `"%c", *p;` should print T without that warning.
4. **Save and close.** Start `paradise();`. Save two distinct scripts in different tabs using Ctrl+T and Ctrl+S. Switch back with Ctrl+PageUp, edit and save again. Reopen both or run each with `load("/one.mosl");` and `load("/two.mosl");`. Verify separate contents. Dirty both tabs and cancel each of X, Ctrl+W and Esc. Use Tab to focus No and press Enter in both a discard dialog and an overwrite dialog. Verify both edits and the existing file remain. An unchanged save should skip writing. Check `logs/serial.log` for `PARADISE:SAVE: unchanged` or `fpfs_write rc=0 read_only=1` after a real save from read-only mode.
5. **File identity.** Run `paradise("/t.m"); paradise("/tools/../sandbox.mosl");` and verify separate paths. On a disposable image open `/t.m` twice, edit and save one, then edit and save the older copy. Expect refusal with edits preserved. Repeat after switching to Fool and running `drive("select 0");` to remount. Opening `/kernel.bin` or `/img/terry-a-davis.bmp` for text editing should be refused.
6. **Stacking.** Run `tools::img_ld("/img/terry-a-davis.bmp");` then `paradise("/tests/game/raycast.mosl");`. Press F4 and Alt+Tab twice. Expect Paradise then the image viewer to cover the child. Minimize a maximized Paradise window and cycle back to it. Verify the maximized geometry returns. While raycast is running, open another tab, type a small program and press F4 and F5. Raycast should continue. Press F6 to stop it before running the new program.
7. **Other saves.** Load `load("/tools/sprite_editor.mosl");`, click the filename field, enter `/abc.spr`, choose File → Save and press Esc. The editor should close and the file should exist. Run `gameboy::play("/roms/pokemon-yellow-v.gb");` and press Esc after startup. Check for `SAVE: wrote` in the log. Both operations should leave a previously read-only volume read-only.

8. **Sprite dimensions and window ownership.** Open the image viewer first and start the sprite editor from Fool. Close the viewer. Verify the editor still works and refuses to replace /t.m. Create a 32×8 sprite, paint the bottom-right cell, save it as /rect.spr, then reopen it and verify the dimensions and pixel. Replacing a .spr file requires confirmation. Square sprites keep their raw RGBA format. Rectangles use the four bytes SPR1 followed by one byte each for width and height, then RGBA data.

## Full automated regression

The test command builds a temporary image. The t470 command rebuilds the two standard images and keeps other named images. Use a disposable checkout if either standard image contains guest work you need. If testing the supplied images directly, begin at the third command with their matching kernel ELF. Run sequentially and stop on any nonzero exit code. Use the standard 1920×1080 guest display for the desktop tests.

```powershell
pwsh -NoProfile -File .\scripts\build.ps1 test
pwsh -NoProfile -File .\scripts\build.ps1 t470
pwsh -NoProfile -File .\scripts\regress.ps1
python -B scripts/regress/integrity.py build/disk.img
python -B scripts/regress/documents.py build/disk.img
python -B scripts/regress/fool_recovery.py build/disk.img
python -B scripts/regress/window_save.py build/disk.img
python -B scripts/regress/usb_removal.py build/disk-t470.img
```

| Check | Expected result at this revision |
| --- | --- |
| Host storage, image round trip and guest tests | Both host checks pass and the guest reports 2,214 of 2,214 |
| Desktop | 67 checks, zero failures including scrollback, abort, debugger, hot patch, living documents and audio during drag |
| Integrity | 24 PASS lines covering the workflows above |
| Documents | 53 passes including two startup checks repeated on the writable USB copy. Covers keyboard editing, asset editing, child lifetime, disk and reboot |
| Fool recovery | 21 PASS lines including intentional compile errors followed by successful recovery |
| Window saves | 9 PASS lines ending in the image viewer stacking check |
| USB removal | 8 PASS lines ending in ordered disk readback |

The desktop suite deliberately triggers a panic to check its display. Do not update golden screenshots to clear failures. Keep the failing output and repeat timing failures with other VMs stopped. USB emulation does not validate physical T470 hardware.
