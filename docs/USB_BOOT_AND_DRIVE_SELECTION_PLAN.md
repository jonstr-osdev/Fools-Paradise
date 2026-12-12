# USB Boot and Drive Selection Plan

**Status:** Phase 1 complete. Phase 2 implementation is in progress; USB mass-storage boot reaches Fool in QEMU. Persistence and ATA/AHCI regression checks remain.

## Goal

Boot Jon-OS from the removable USB drive on the ThinkPad T470 and use that drive as Jon-OS's durable FPFS storage. The boot drive is selected by default. From Fool, the user can inspect supported drives and explicitly choose the active FPFS drive; kernel C uses the same selection API.

## Phase 1 baseline findings

- `jon-os/build/disk.img` is 114,259,456 bytes (223,163 512-byte sectors). Read-only inspection found MBR signature `0xAA55`, active MBR partition type `0x7F`, and the partition starting at LBA 33 for 223,130 sectors, matching the builder's MBR + 32-sector stage 2 + FPFS layout.
- BIOS-mode QEMU boot using an IDE disk and a temporary image copy reached `FPFS: mounted "FOOLS_PARADISE"` and `FOOL:REPL`. The original image SHA-256 was unchanged after the run. This proves the current image boots through the existing BIOS/MBR and ATA path; it does not prove USB mass-storage boot or persistence.
- QEMU reported no AHCI controller and selected ATA PIO. USB keyboard and mouse enumerated through xHCI, but no USB storage device was attached. This confirms the current HID path only.
- The BIOS boot drive is captured in the MBR and saved by stage 2 as `_boot_drive`, then used for BIOS reads. **Implemented and verified:** the BIOS path now places `DL` and a valid flag in existing boot-info padding at offsets `0x101D` and `0x101E`; the Multiboot path marks the value invalid. The packed C struct keeps the drive-parameter block at `0x2000`. NASM assembled both modified boot paths, Clang checked the struct offsets, and a temporary image with the updated stage 2 still mounted FPFS and reached `FOOL:REPL` in QEMU.
- **USB update:** USB MSC BOT now enumerates in QEMU and supplies FPFS reads. BIOS geometry uniquely matched backend 1 (USB MSC); FPFS mounted and Fool reached its REPL. This result and remaining work are recorded in [USB boot handoff](USB_BOOT_HANDOFF.md).
- `kmain()` receives the address `0x70000` from `boot64.asm`, matching `BOOT_INFO_BASE` in `boot/inc/constants.asm` and the current `kernel/boot_info.h` comments. The `0x80000` reference in the untracked `workspace-docs/markdown/spec/BOOT_CHAIN.md` is stale; source constants and the packed C struct are authoritative.
- `kmain()` ignores `fpfs_init()`'s return value and starts the kernel task and Fool anyway. `fool_entry()` attempts to load the startup MOSL file, ignores that failure, and continues to `FOOL:REPL`. The C shell command table is available independently, so a built-in drive-selection command can provide recovery without a mounted FPFS volume.
- `input_detect_and_init()` calls `usb_init()` before `ahci_init()` and `fpfs_init()`. USB configuration parsing already records interface and bulk endpoint descriptors; storage can be probed in that existing enumeration path, then selected after ATA/AHCI discovery and before FPFS mount.
- `storage_ops_t` currently has one active pointer; AHCI replaces the ATA PIO pointer. FPFS has one global state and bitmap. Task switches occur at explicit yield/JIT polling points, while APs currently idle; a built-in C command and synchronous FPFS calls run to completion. Verify new selection code does not yield mid-switch. Store replacement FPFS bitmap memory in the kernel heap, matching the lifetime of the global FPFS state, and reset task working directories to the new FPFS root after a successful global drive switch.

## Architecture guardrails

- Keep `storage_ops_t` and `storage_read_sectors` / `storage_write_sectors` as the existing sector I/O path. Add the USB backend through that path; preserve ATA PIO and AHCI as working backends.
- Do not introduce a second filesystem, a parallel block-I/O stack, a general mount manager, or a new policy layer. FPFS remains the filesystem, and its sector requests continue through the existing storage wrapper and write fence.
- Keep the existing `storage_ops_t` callback contract. Add a small fixed list inside the existing storage wrapper to choose among its current ATA PIO, AHCI, and one startup-discovered USB mass-storage backend. The USB backend owns its single device state, following the current drivers' singleton pattern. Do not build a dynamic registry framework, hot-plug service, or media taxonomy for future devices; support for several USB storage devices can be added if the use case calls for it.
- Keep one active FPFS volume. A drive switch is a global system-filesystem switch and must be explicit to the user. Do not silently direct writes to a different disk.
- Reuse current `ro` / `rw` behavior. FPFS already starts read-only; do not add a test-only boot flag, test mode, or second write-control path.
- Target the existing BIOS/MBR boot path and the T470's Legacy/CSM mode. UEFI, CD, and floppy boot are future roadmap ideas, not requirements for this change.

## Minimal selection interface

Provide a compact kernel C API, with final names and signatures following the existing style:

- `drive_count()` — number of currently discovered supported block devices.
- `get_drive_info(index, out)` — report only useful facts: runtime index, bus/backend, capacity, sector size, whether it is the boot device, and whether it is currently selected.
- `get_active_drive()` — currently selected device, if any.
- `set_drive(index)` — explicitly select and mount that device as the single active FPFS volume.

Expose the operations through a built-in Fool command using the existing shell command path, backed by the same kernel C API. That keeps drive selection usable when FPFS did not mount and avoids making recovery depend on a MOSL program stored on the unavailable filesystem. Add MOSL wrappers only if they fit an existing hardware-control export pattern and are needed for a real use case. Indices are runtime choices for the current boot, not persistent device identities. On the next boot the boot device is selected again by default. The listing and selection UI must not maintain a second selection state.

Because FPFS currently has one global mounted state and cached metadata, `set_drive()` cannot just replace `active_ops`. Inspect current FPFS callers and task synchronization. Reuse an existing safe serialization mechanism if one exists. If none exists, keep the switch synchronous and non-yielding, and use the smallest FPFS-specific mechanism needed to protect the mount transaction. The candidate may be selected temporarily for validation, but expose it as active only if the FPFS mount succeeds; on failure restore the previous backend, mount state, read-only state, and write fence. Do not create a generic quiescence or reference-count framework for this feature.

The command must make the global effect clear. Unsaved in-memory work remains the responsibility of the running application; the plan does not add a cross-application dirty-buffer manager.

## Boot drive and backend behavior

The BIOS boot loader reads sectors through INT 13h and loads the kernel. Kernel-time FPFS reads and writes must then use the USB backend for the same USB drive. BIOS drive number `DL` is a boot-source hint, not an xHCI slot number. Determine and verify the smallest reliable way to associate the BIOS boot medium with an enumerated USB mass-storage device; never assume the numeric identifiers match.

When a USB boot source is identified, select that USB device by default. If it cannot be identified or its FPFS volume cannot be validated, report the failure and leave FPFS unmounted rather than silently mounting another disk. Preserve current ATA/AHCI selection for boots from those backends. Fool's drive command must remain available in the no-filesystem case so the user can inspect/select a valid device; verify this during baseline work and make the smallest startup adjustment if needed.

Implement USB mass storage as an xHCI USB device-class backend, using the existing enumeration and transfer code. Initial protocol scope: Bulk-Only Transport and SCSI INQUIRY, TEST UNIT READY, READ CAPACITY, READ(10), and WRITE(10). Register its sector operations with the existing storage path. All FPFS reads/writes still pass through the existing storage wrapper. Keep the current 512-byte sector and MBR/FPFS layout requirements; reject unsupported geometry with a useful diagnostic.

## Write behavior and controlled testing

Preserve the existing FPFS read-only default and explicit `rw` control. Preserve the existing write fence, but ensure its allowed LBA window applies to the selected device. A failed mount leaves writes disabled. Do not add temporary safety behavior to shipped code solely for the test.

Use an emulator with the Jon-OS raw image attached as its only disk. Boot read-only, confirm the active device and FPFS contents, then use existing `rw` to write a small test file, reboot, and verify persistence. This isolates the write test without new test flags. Test the existing ATA/AHCI path separately to catch regressions. Proceed to real-hardware writes only after these checks pass.

## Work sequence

### 1. Baseline

- Verify the generated `.img` is the current raw BIOS/MBR image: MBR at LBA 0, stage 2 at LBAs 1–32, FPFS beginning at LBA 33.
- **Done:** BIOS-mode QEMU boot reached Fool's REPL and mounted FPFS from the generated image. The image was attached as IDE, not USB; the original image was not modified.
- **Done:** Fool reaches its REPL after a failed startup-file load, so the existing C shell command path can host recovery without FS files.
- **Done:** Source shows boot-info base `0x70000`; boot-drive metadata uses existing padding, preserving later field offsets. Correct the stale `BOOT_CHAIN.md` address when that ignored workspace spec is next intentionally maintained.
- Match the BIOS drive metadata against enumerated storage using the BIOS drive parameters. Require an unambiguous match; otherwise leave FPFS unmounted for explicit Fool selection.
- Check the current `storage_ops_t` selection, AHCI replacement behavior, write fence, FPFS singleton state, and task synchronization before choosing implementation details.

### 2. Add the USB path in place

- Extend the existing sector backend selection just enough for ATA PIO, AHCI, and detected USB mass-storage devices. Keep existing ATA/AHCI code and call sites working.
- Carry boot-source information through the existing boot-info path and prove the USB-to-BIOS boot-source association in emulation.
- **Done:** Carry BIOS `DL` and its validity through the existing boot-info block. NASM assembled both modified boot paths, Clang checked the packed C header offsets, and the updated stage 2 booted the temporary QEMU image through Fool's REPL.
- Add USB mass-storage commands to the existing xHCI/USB device path and connect sector operations to `storage_ops_t`.
- Implement the small drive inspection/selection API and the Fool entry point. Ensure selection and FPFS mount state change together using the smallest safe mechanism identified in step 1.
- Keep this first version limited to devices discovered during startup; hot-plug support is not required.

### Implementation progress (2026-12-11)

- **Done:** boot-info carries BIOS `DL` plus an AH=48h-valid flag and geometry. Kernel matching requires a unique 512-byte-sector capacity match; a BIOS boot source that cannot be matched uniquely leaves the backend unset rather than falling back to a different disk. Multiboot retains the existing default.
- **Done:** the existing storage wrapper now holds a fixed startup inventory and active/boot indices while retaining `storage_ops_t` and ATA/AHCI behavior. No generic device-manager layer was added.
- **Done:** USB enumeration routes xHCI transfer events to both existing HID handlers and the new USB MSC BOT driver. The first driver supports one startup-discovered SCSI/BOT mass-storage device with 512-byte blocks and the FPFS sector interface.
- **Done:** Fool's built-in `drive` command lists detected drives and selects by runtime index. Selection remounts the one FPFS instance read-only, rolls back backend/mount/write-fence state on a failed mount, and resets task working directories after success.
- **Compile/link checked:** all changed C sources compiled and the kernel linked with the existing unchanged objects. Modified BIOS and Multiboot assembly paths assembled.
- **Done in QEMU:** a disposable copy of the raw disk image booted as xHCI USB storage. USB MSC enumerated, reported 223,163 512-byte sectors, was uniquely matched to BIOS boot geometry as backend 1, FPFS mounted from it, and Fool reached its REPL. Source `disk.img` SHA-256 remained unchanged. The disposable image was attached with QEMU snapshot mode; no physical USB was accessed.
- **Not done:** Fool `drive` command interaction; controlled USB write/persistence check; ATA/AHCI regression runs; T470 verification. No physical drive has been read or written by these changes. Physical use stays gated on displaying the selected device identity and capacity to the user and getting confirmation.

### 3. Emulator verification

- Boot with the USB image as the only disk; confirm that the boot USB becomes the selected FPFS device.
- Boot from USB with a distinct ATA/AHCI disk also attached; confirm that the USB remains selected and a controlled write changes only the USB image.
- Verify Fool can list/select a drive, including when automatic selection or mounting fails.
- Verify candidate validation, invalid selection, and failed switch leave the prior selection and write fence intact.
- Run existing ATA PIO and AHCI boot/storage paths in their prior configurations.
- Run the isolated read-only then controlled-write persistence test and confirm the file survives reboot.

### 4. T470 verification

- Write the verified raw image to the whole removable USB device only after confirming its physical disk identity and capacity. This replaces that USB's current partition table and data.
- Set the T470 to Legacy/CSM USB boot, disable Secure Boot for that path, and select the USB with F12.
- First verify boot, Fool input, drive listing, selected-drive identity, and filesystem contents while FPFS remains read-only.
- Then use the existing `rw` control for a small persistence test and verify it after reboot.

## Acceptance criteria

- Jon-OS boots through the current BIOS/MBR path on the T470 from the USB.
- Kernel-time FPFS operations use the same USB device that supplied the boot image; an unrelated internal disk is never silently selected for a USB boot.
- The boot drive is the default selection. Fool and kernel C inspect and select drives through one shared mechanism.
- Switching drives changes the single global FPFS volume safely; a failed switch leaves the current volume and write boundary intact.
- ATA PIO and AHCI remain available through the same existing storage path and keep working in their existing configurations.
- FPFS remains read-only by default; explicit `rw` writes are fenced to the selected drive's validated FPFS extent and persist across reboot.
- No second filesystem, generic device-manager layer, CD/floppy/UEFI support, or test-only permanent mode is added.

## Existing code and documentation anchors

- `jon-os/kernel/drivers/ata.h` and `ata.c` — current `storage_ops_t`, backend selection, sector wrapper, and write controls.
- `jon-os/kernel/drivers/ahci.c` — AHCI backend selection.
- `jon-os/kernel/fs/fpfs.c` and `fpfs.h` — single FPFS mount, MBR extent checks, cached state, and write-window setup.
- `jon-os/kernel/kmain.c` — current device initialization and FPFS mount order.
- `jon-os/kernel/proc/fool.c` and `jon-os/kernel/shell/commands.c` — Fool-facing entry points and command conventions.
- `jon-os/boot/mbr.asm`, `boot16.asm`, and `workspace-docs/markdown/spec/BOOT_CHAIN.md` — BIOS `DL` capture, INT 13h reads, and existing boot-information path.
- `workspace-docs/markdown/spec/USB_XHCI.md` — current xHCI, USB enumeration, and transfer foundations.
- `docs/ROADMAP.md` section 4.1 — current USB mass-storage, device selection, and hardware bring-up gaps.
