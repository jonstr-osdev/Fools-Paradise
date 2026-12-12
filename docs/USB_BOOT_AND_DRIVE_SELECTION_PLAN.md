# USB Boot and Drive Selection Plan

**Status:** Proposed plan; no implementation changes made.

## Goal

Boot Jon-OS from the removable USB drive on the ThinkPad T470 and use that same drive as Jon-OS's durable FPFS storage. Keep the existing ATA/AHCI storage paths and current filesystem behavior working. Add USB storage as another device that fits the architecture already in the kernel.

The boot drive is the default selected drive at startup. Jon-OS also provides a deliberate way to inspect available drives and select which supported drive backs the active FPFS filesystem, callable from kernel C and from Fool/MOSL.

## Scope and design constraints

- Extend the existing storage path centered on `storage_ops_t`; preserve ATA PIO and AHCI backends and their current callers.
- Add USB mass storage through the existing xHCI and USB device-enumeration layers. Initial USB storage scope is USB bulk-only transport with the SCSI commands needed for block access.
- Keep one active FPFS filesystem. Device selection chooses the backing block device for that filesystem; it does not create a second filesystem implementation or an unrelated mount system.
- Associate the mounted filesystem, write window, and write permissions with the selected device. Never let a drive switch redirect an in-flight FPFS operation to another disk.
- Optical discs and floppy drives are out of scope for this implementation. Keep the device interface general enough that those can be considered later without adding their protocols now.
- Do not add a test-only permanent read-only mode or a second write-control mechanism. Jon-OS already mounts FPFS read-only by default and has explicit `ro`/`rw` controls. Use those existing controls for a controlled write test, and keep the test-only setup in the emulator/test procedure rather than shipping special-case test behavior.
- Do not add UEFI boot as part of this work. The current boot chain is BIOS/MBR; test the T470 in Legacy/CSM mode.

## Proposed architecture

### Device discovery and selection

1. Retain the existing sector backend contract and write choke point. Extend its implementation so more than one backend/device can be registered and addressed without replacing ATA or AHCI.
2. Give each discovered block device a stable runtime ID and read-only information such as device type, capacity, sector size, removable status, and readiness. The exact public struct and ID format should be settled during implementation review.
3. Carry the BIOS boot-drive value from the existing boot chain into kernel boot information. Treat it as a boot-source hint, not as a USB device index: xHCI enumeration must establish which registered device corresponds to the BIOS-booted medium.
4. Select the boot device as the initial active FPFS drive whenever it is present and supported. If a USB boot source cannot be matched or mounted, report the reason and leave FPFS unmounted rather than silently mounting another disk. Preserve the existing ATA/AHCI selection path for boots that identify an ATA/AHCI boot source.
5. Provide a small kernel-facing API with the semantics of `get_drive_info(...)`, `get_active_drive(...)`, and `set_drive(...)`. Fool exposes a simple list/info/select command that calls the same API. These are two entry points to one selection mechanism.
6. A selection change is a coordinated FPFS operation: quiesce filesystem activity, validate the candidate FPFS volume, then atomically switch the active device and its write fence. If validation or quiescing fails, retain the previous selection and mount. The implementation must define how open files/editor buffers and running tasks are handled before permitting a switch.

### USB mass-storage backend

Build a USB block backend over the current xHCI/USB layers. Initial protocol support covers Bulk-Only Transport plus SCSI INQUIRY, TEST UNIT READY, READ CAPACITY, READ(10), and WRITE(10). Report discovery, readiness, capacity, and I/O failures through the existing diagnostics conventions. Reads and writes go through the same storage wrapper and fence used by current disks.

The BIOS boot loader already reads the boot medium through INT 13h and loads the kernel. Kernel-time filesystem access is separate: it must use the newly registered USB backend for the same physical medium after xHCI takes over. Booting the kernel alone does not count as a successful USB boot if FPFS is then read from the internal disk.

### Persistence and write safety

Keep the current FPFS read-only default and explicit `rw` opt-in. On a selected drive, validate the FPFS metadata before arming a write window, and bind that window to that specific device. A failed mount or device switch fails closed. No USB I/O path may bypass the existing write wrapper.

The controlled persistence test uses an emulator configured with the Jon-OS image as its only block device: boot read-only, inspect the selected device and filesystem, opt into writes using the existing `rw` command, create a small test file, reboot, and verify it. This isolates the test from other disks without adding a shipped test flag. Follow with read-only boot and Fool/input tests on the T470. Enable writes on real hardware only after the USB-only emulator sequence succeeds.

## Work sequence

### Phase 1: Baseline and image contract

- Confirm the generated `.img` is the existing raw BIOS/MBR image: MBR at LBA 0, stage 2 at LBAs 1–32, and FPFS beginning at LBA 33.
- Verify BIOS-mode boot in an emulator with the image attached as the only disk. Record whether the kernel reaches Fool and where current storage initialization assumes ATA/AHCI.
- Keep the current E: layout untouched during this phase. It is replaced only when the raw image is deliberately written to the whole USB device.

### Phase 2: Additive device path

- Audit all `storage_get_ops`/`storage_set_ops` and FPFS call sites so existing ATA/AHCI behavior is preserved through the selected-device layer.
- Add device registration and inspection, propagate boot-source metadata, and implement deterministic boot-device matching.
- Add the USB mass-storage backend through xHCI and connect it to the same storage wrapper.
- Make active-device selection update the FPFS device, mounted metadata, and per-device write fence as one safe operation.
- Add Fool/MOSL inspection and selection commands using the kernel API.

### Phase 3: Emulator checks

- Boot from the USB image with no other disk available; confirm the boot device is also the active FPFS device.
- Confirm no unrelated ATA/AHCI disk is selected when USB is the boot medium.
- Check device listing, capacity, read errors, invalid IDs, failed mount, and selection rollback.
- Run existing ATA/AHCI paths with their prior configurations to detect regressions.
- Run the isolated persistence sequence described above, then reboot and verify the file survives.

### Phase 4: Prepare and test the T470

- Write the verified raw image to the whole removable USB device; verify the target by physical disk identity and capacity immediately before writing. This replaces the current partitions and all data on that USB.
- Set the T470 firmware to Legacy/CSM USB boot, disable Secure Boot for that boot path, and use F12 to select the USB.
- First boot with FPFS read-only. Confirm visible boot progress, Fool input, drive listing, selected-drive identity, and filesystem contents.
- Only after the read-only check, use the existing `rw` control for a small persistence check and verify it survives a reboot.

## Acceptance criteria

- Existing ATA PIO and AHCI users still work without changing their normal configuration or call sites.
- When booted from USB, kernel-time FPFS reads come from that same USB device; the internal disk is not accidentally treated as the boot filesystem.
- The boot device is the default active drive. Fool and kernel C can inspect available drives and select a supported drive through the same mechanism.
- A failed or unsafe switch leaves the current filesystem and active device intact.
- FPFS writes remain read-only by default, become possible only through the existing explicit control, and remain fenced to the mounted filesystem on the selected device.
- The emulator persistence test passes with the Jon-OS image as the only disk, followed by a successful read-only and controlled-write check on the T470.
- No CD, floppy, UEFI, second filesystem implementation, or test-only permanent read-only mode is introduced.

## Open design decisions before implementation

1. What exact device identity is available to correlate BIOS `DL` with xHCI's USB device after firmware handoff? Do not equate BIOS drive numbers with USB slot numbers.
2. What is the safe runtime selection boundary with the current singleton FPFS state? Define treatment of open file descriptors, editor buffers, and concurrent tasks before implementing `set_drive()`.
3. Should `set_drive()` select and mount in one operation, or should Fool expose separate `select` and `mount` actions? Prefer one atomic user-facing operation unless current kernel patterns strongly favor a separate explicit mount step.
4. Confirm storage geometry assumptions: the current FPFS code uses 512-byte sectors and an MBR partition extent. USB devices that do not meet the supported geometry should be rejected with a clear diagnostic.

## Existing code and documentation anchors

- `jon-os/kernel/drivers/ata.h` — current `storage_ops_t` contract and write-safety API.
- `jon-os/kernel/drivers/ata.c` — storage wrapper, read-only default, and ATA PIO backend.
- `jon-os/kernel/fs/fpfs.c` — singleton FPFS mount, MBR extent checks, and write-window setup.
- `jon-os/kernel/kmain.c` — current device initialization and FPFS mount order.
- `jon-os/boot/mbr.asm` and `jon-os/boot/boot16.asm` — BIOS `DL` capture and INT 13h boot reads.
- `workspace-docs/markdown/spec/BOOT_CHAIN.md` — current BIOS/MBR boot flow and boot information layout.
- `workspace-docs/markdown/spec/USB_XHCI.md` — current xHCI and USB enumeration foundation; presently HID-focused.
- `docs/ROADMAP.md` section 4.1 — current USB mass-storage, multi-device, boot-drive handoff, and real-hardware prerequisites.
