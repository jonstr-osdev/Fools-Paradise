# Fool and Paradise regression guide

Run PowerShell from `jon-os`. Close QEMU before building. Use a disposable copy for manual saves. The interactive launcher writes to the image. The automated desktop checks use snapshots and the USB test uses a temporary copy.

## Try the new behavior first

To boot the delivered image with serial logging, run `pwsh -NoProfile -File .\scripts\build.ps1 run-log -UseExisting`. For a fresh build from source omit `-UseExisting`. If the build detects guest changes, preserve them before rebuilding. Use `-UseExisting` to resume them. Avoid `-Force` unless you intend to replace guest data.

1. **Execute from the screen.** In Fool, enter the following three lines, pressing Enter after each.

   ```c
   {
       "ONE\n";
   };
   ```

   Move Up to the marked closing line and press Enter. Expect ONE again, without a syntax error. Move to the string in the marked source, change ONE to TWO and press Ctrl+Enter. The whole block should run. Repeat after scrolling the source offscreen using Up to reach it. Wheel back through output and type a new command at the prompt. Its first character should survive.
2. **History and drafts.** Type part of a command. Ctrl+Up browses older submissions and Ctrl+Down past the newest restores the draft. Repeat inside an unfinished block. Esc from recalled history returns to the draft. Shift+Enter inserts a newline even on a complete statement. Ctrl+Enter submits from inside the block.
3. **Compiler warning.** Enter `u8 *p = "T";`, then `"%c", p;` and `printf("%c", p);`. Both should warn about a character argument. `"%c", *p;` should print T without that warning.
4. **Save and close.** Start `paradise();`. Save two distinct scripts in different tabs using Ctrl+T and Ctrl+S. Switch back with Ctrl+PageUp, edit and save again. Reopen both or run each with `load("/one.mosl");` and `load("/two.mosl");`. Verify separate contents. Dirty both tabs and cancel each of X, Ctrl+W and Esc. Verify both edits remain. An unchanged save should skip writing. Check `logs/serial.log` for `PARADISE:SAVE: unchanged` or `fpfs_write rc=0 read_only=1` after a real save from read-only mode.
5. **File identity.** Run `paradise("/t.m"); paradise("/tools/../sandbox.mosl");` and verify separate paths. On a disposable image open `/t.m` twice, edit and save one, then edit and save the older copy. Expect refusal with edits preserved. Repeat after switching to Fool and running `drive("select 0");` to remount. Opening `/kernel.bin` or `/img/terry-a-davis.bmp` for text editing should be refused.
6. **Stacking.** Run `tools::img_ld("/img/terry-a-davis.bmp");` then `paradise("/tests/game/raycast.mosl");`. Press F4 and Alt+Tab twice. Expect Paradise then the image viewer to cover the child. Minimize a maximized Paradise window and cycle back to it. Verify the maximized geometry returns.
7. **Other saves.** Load `load("/tools/sprite_editor.mosl");`, click the filename field, enter `/abc.spr`, choose File → Save and press Esc. The editor should close and the file should exist. Run `gameboy::play("/roms/pokemon-yellow-v.gb");` and press Esc after startup. Check for `SAVE: wrote` in the log. Both operations should leave a previously read-only volume read-only.

## Full automated regression

Use a clean disposable checkout for the first two commands. They rebuild artifacts. If testing the supplied images directly, begin at the third command with their matching kernel ELF. Run sequentially and stop on any nonzero exit code. Use the standard 1920×1080 guest display for the desktop tests.

```powershell
pwsh -NoProfile -File .\scripts\build.ps1 test
pwsh -NoProfile -File .\scripts\build.ps1 t470
pwsh -NoProfile -File .\scripts\regress.ps1
python -B scripts/regress/integrity.py build/disk.img
python -B scripts/regress/fool_recovery.py build/disk.img
python -B scripts/regress/window_save.py build/disk.img
python -B scripts/regress/usb_removal.py build/disk-t470.img
```

| Check | Expected result at this revision |
| --- | --- |
| Host storage, image round trip and guest tests | Both host checks pass and the guest reports 2,214 of 2,214 |
| Desktop | 67 checks, zero failures including scrollback, abort, debugger, hot patch, living documents and audio during drag |
| Integrity | 16 PASS lines covering the workflows above |
| Fool recovery | 21 PASS lines including intentional compile errors followed by successful recovery |
| Window saves | 9 PASS lines ending in the image viewer stacking check |
| USB removal | 8 PASS lines ending in ordered disk readback |

The desktop suite deliberately triggers a panic to check its display. Do not update golden screenshots to clear failures. Keep the failing output and repeat timing failures with other VMs stopped. USB emulation does not validate physical T470 hardware.
