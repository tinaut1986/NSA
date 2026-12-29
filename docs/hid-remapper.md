# HID and IR modules: research for the button remapping

How the stock input modules work, found while writing NSA's remapper (`tools/hidhook/`): Luma IPS patches on the
**official** HID (`0004013000001D02`) and IR (`0004013000003302`) sysmodules. The hook's own sources say how it works now.

The emulator tests (`tools/hidhook/test_emu.py`, `test_emu_ir.py`; they need `unicorn`) take the decompressed stock
code. It is Nintendo's: never commit or publish it. To get it, dump each module's ExeFS from a console with a DEBUG
build (`SITE EXEFS <title id> 0` over FTP) and decompress its `.code` with `tools/hidhook/blz.py`.

## Layout of the stock HID (same on New 3DS XL and 2DS)
- text 0x100000-0x1094B4 (page ends 0x10A000), rodata 0x10A000, data 0x10C000, bss 0x10CB18-0x10D708 (page ends 0x10E000).
- Sampling function 0x1037D0: `0x1073DC` touch raw->pixels, `0x1076C8` circle pad raw->calibrated,
  `0x107A24 pad_read(cur, pressed, released, cpad)` (pad register 0x1EC46000 + GPIO 0x4001, then `0x104958` adds the
  circle pad direction bits), `0x106D4C`/`0x106AA8` write touch/pad to the shared memory.
- At the call `bl 0x107A24` (0x103908) the caller's frame holds the PadEntry (r0) and, at r0+16, the touch entry
  `{u16 x, u16 y, u8 touch}`.
- ZL/ZR/C-stick are not in HID's pad state: they come from the ir module (`ir:rst`, 0004013000003302).

Luma applies `/luma/sysmodules/<TID>.ips` with only "load external FIRMs and modules" on, to whatever code is loaded for
that TID: remove Rehid's `0004013000001D02.cxi` first. Rosalina's InputRedirection patches other spots (the two
`0x1EC46000, 0x4001` literals and an IPC function): compatible.

## ir module (0004013000003302): ZL/ZR/C-stick (New 3DS, Circle Pad Pro)
- text 0x100000-0x1108FC (1796 bytes free to 0x111000), rodata 0x111000, data 0x113000, bss 0x113560-0x115948
  (page ends 0x116000). Uses fs:USER (hid does not).
- ir:rst sampling thread 0x104764: reads 8 bytes over I2C (0x1086E4) into sp+32. Mode byte at 0x113350:
  - 1 (calibrated, 0x104A1C): 0x10A030 calibrates the C-stick into sp+8/sp+10 (s16 x, y), 0x10F30C, then
    `bl 0x10F208` at 0x104A88 gives the direction bits -> `(r0 >> 4) & 0x0F000000` = keys (sp+12).
  - otherwise: raw bytes sp+34/sp+35 as x/y, keys 0.
  - then (0x1048C0) byte sp+33 bit 1 -> ZR 0x8000, bit 2 -> ZL 0x4000; at 0x1048EC pressed/released against the
    previous keys (0x113340+4) and the entry is written to the ring ([0x113340]: index +16, entries +24, 16 bytes:
    cur, pressed, released, s16 x, s16 y).
- Hook candidates: `bl 0x10F208` at 0x104A88 (C-stick dead zone before the direction bits) and the instruction at
  0x1048EC (keys and C-stick final, before pressed/released).
- Cross-module rules (ZL -> A, A -> ZL, C-stick <-> circle pad) need hid and ir to see each other's state: they are
  separate processes. Games that never open ir:rst (most Old 3DS games) only see HID, so "ZL/ZR in old games" means
  HID reading ir's state (map ir:rst's shared memory from the hid hook).

## Per-game profiles: research (2026-11-27)
- Which game runs: Luma's pm has `pm:dbg` (2 sessions max) with custom command 0x100 GetCurrentAppInfo
  (FS_ProgramInfo at cmdbuf[2..5], pid, launch flags). Open, ask, close; ask srv with flags=1 so a full service
  returns an error (0xD0401834) instead of blocking HID. Luma's sm has no service access checks.
  Listing processes is not an option: svcGetProcessList/OpenProcess go through the stock kernel's per-process SVC
  ACL (Luma's handler only skips it for the SVCs it replaces, e.g. GetProcessInfo 0x2B).
- HID's own srv client: GetServiceHandle wrapper at 0x1025DC (r0 Handle* out, r1 name, r2 name length, r3 flags),
  srv session handle at [0x10C140].
- Reading the SD from HID: Luma patches Process9's access check to always allow (patchP9AccessChecks, NATIVE_FIRM,
  every boot, no option), so fs:USER + ARCHIVE_SDMC may work without an exheader override. To confirm on a console
  (the ARM11 fs module might check something too).
- Room: code can take all of 0x1094C0-0x10A000 (2.8 KB) if the config tables move to rodata's free tail
  (0x10B2E4-0x10C000, 3.3 KB, inside the .code buffer the IPS patches); Thumb if needed.
- Console experiment planned: a test hook that asks pm:dbg and opens an SD file once, and writes the results in
  HID's shared memory past 0x2B0 (NSA maps it read-only) for a DEBUG SITE command to read.
- RESULT on the 2DS (2026-11-28, probe/probe.ips, 14 rounds): pm:dbg 0x100 from inside HID gave NSA's title
  000400000FB1A000 (pid 0x26); fs:USER Initialize + OpenFileDirectly(SDMC, "/nsa/remap/probe.txt") + Read all 0,
  16 bytes read. So HID with only NSA's .ips can tell the running app and read the SD: per-game profiles can be
  files on the SD, unlimited, with only "external FIRMs and modules" (no exheader, no game patching).
