"""Run the patched HID's call site in an ARM emulator (Unicorn): the real compiled hook, the real IPS, the system's
services (srv:, pm:dbg, fs:USER) faked.

usage: python test_emu.py hid.bin global.ips game.bin cross.bin
global.ips: test_config.json's (A<->B, X+Y->R, L->A turbo 10/s, dead zone 40, box (0,0,50,50)->START, SELECT->(160,120),
            R->Circle Pad (-78, 0), stick swap);
game.bin:   game_config.json's table (A->X only), served as /nsa/remap/0004000000055D00.bin.
HID's pad_read (0x107A24) is a stub that "holds" chosen keys and records the circle pad it was given.
"""
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_PROT_ALL, UC_HOOK_INTR
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_SP, UC_ARM_REG_LR,
                               UC_ARM_REG_PC, UC_ARM_REG_CPSR, UC_ARM_REG_C13_C0_3)

BASE = 0x100000
PAD_READ = 0x107A24
CALL_SITE = 0x103908
FRAME = 0x200000
TLS = 0x380000
SRV, PM, FS, FILE = 0x100, 0x200, 0x300, 0x400
GAME = 0x0004000000055D00
OTHER = 0x0004000000030700
CROSS = 0x0004000000077700   # its table: ZL -> A
DISPATCH = 0x102FC8          # HID's command dispatcher
RETURN = 0x2F0000


def apply_ips(code, patch):
    assert patch[:5] == b"PATCH"
    pos = 5
    while patch[pos:pos + 3] != b"EOF":
        off = int.from_bytes(patch[pos:pos + 3], "big")
        size = int.from_bytes(patch[pos + 3:pos + 5], "big")
        code[off:off + size] = patch[pos + 5:pos + 5 + size]
        pos += 5 + size
    return code


STUB = [0xE59FC018, 0xE580C000, 0xE581C000, 0xE593C000, 0xE58FC010, 0xE3A0C000, 0xE582C000, 0xE12FFF1E, 0, 0, 0]

# What the fake system answers.
world = {"title": None, "pm": "ok", "files": {}, "tick": 10 * 268111856, "offset": 0}
opened = []
handles = {"open": 0}


SHARED = 0x400000
DIAG_LOADED = 0x40000000


def main():
    code = apply_ips(bytearray(open(sys.argv[1], "rb").read()), open(sys.argv[2], "rb").read())
    world["files"]["/nsa/remap/%016X.bin" % GAME] = open(sys.argv[3], "rb").read()
    world["files"]["/nsa/remap/%016X.bin" % CROSS] = open(sys.argv[4], "rb").read()

    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    mu.mem_map(BASE, 0xE000, UC_PROT_ALL)
    mu.mem_write(BASE, bytes(code))
    mu.mem_write(PAD_READ, b"".join(struct.pack("<I", w) for w in STUB))
    for addr, size in [(FRAME, 0x1000), (TLS, 0x1000), (0x300000, 0x10000), (RETURN, 0x1000)]:
        mu.mem_map(addr, size, UC_PROT_ALL)
    mu.mem_write(0x10C140, struct.pack("<I", SRV))
    # HID's shared memory (its address at 0x10C01C): the hook leaves its diagnostics at 0x300 of it.
    mu.mem_map(SHARED, 0x1000, UC_PROT_ALL)
    mu.mem_write(0x10C01C, struct.pack("<I", SHARED))
    mu.reg_write(UC_ARM_REG_C13_C0_3, TLS)

    def on_svc(uc, intno, data):
        pc = uc.reg_read(UC_ARM_REG_PC)
        if uc.reg_read(UC_ARM_REG_CPSR) & 0x20:   # Thumb (the hook is built as Thumb): svc #imm8, 2 bytes
            svc = uc.mem_read(pc - 2, 1)[0]
        else:
            svc = struct.unpack("<I", uc.mem_read(pc - 4, 4))[0] & 0xFFFFFF
        h = uc.reg_read(UC_ARM_REG_R0)
        cmd = TLS + 0x80
        if svc == 0x28:   # svcGetSystemTick
            uc.reg_write(UC_ARM_REG_R0, world["tick"] & 0xFFFFFFFF)
            uc.reg_write(UC_ARM_REG_R1, world["tick"] >> 32)
            return
        if svc == 0x23:
            handles["open"] -= 1
            uc.reg_write(UC_ARM_REG_R0, 0)
            return
        assert svc == 0x32, hex(svc)
        c = list(struct.unpack("<16I", uc.mem_read(cmd, 64)))
        reply = None
        if h == SRV and c[0] == 0x00050100:
            name = uc.mem_read(cmd + 4, 8).split(b"\0")[0].decode()
            assert c[4] == 1, "srv must not block"
            if name == "pm:dbg":
                if world["pm"] == "busy":
                    reply = {1: 0xD0401834}
                else:
                    reply = {1: 0, 3: PM}
                    handles["open"] += 1
            else:
                assert name == "fs:USER", name
                reply = {1: 0, 3: FS}
                handles["open"] += 1
        elif h == PM and c[0] == 0x01000000:
            t = world["title"]
            reply = {1: 0xC8A12100} if t is None else {1: 0, 2: t & 0xFFFFFFFF, 3: t >> 32, 4: 1, 6: 0x2A}
        elif h == FS and c[0] == 0x08010002:
            assert c[1] == 0x20
            reply = {1: 0}
        elif h == FS and c[0] == 0x08030204:
            assert c[2] == 9 and c[3] == 1 and c[5] == 3 and c[7] == 1
            assert c[9] == (c[4] << 14) | (2 << 10) | 2 and c[11] == (c[6] << 14) | 2
            path = bytes(uc.mem_read(c[12], c[6])).rstrip(b"\0").decode()
            opened.append(path)
            if path in world["files"]:
                reply = {1: 0, 3: FILE}
                handles["open"] += 1
                world["reading"] = world["files"][path]
            else:
                reply = {1: 0xC8804478}
        elif h == FILE and c[0] == 0x080200C2:
            assert c[4] == (c[3] << 4) | 0xC and c[2] == 0
            assert c[1] == world["offset"], ("read offset", c[1])
            data = world["reading"][c[1]:c[1] + c[3]]
            uc.mem_write(c[5], data)
            reply = {1: 0, 2: len(data)}
        elif h == FILE and c[0] == 0x08080000:
            reply = {1: 0}
        else:
            raise AssertionError("unexpected request %x on %x" % (c[0], h))
        for i, v in reply.items():
            uc.mem_write(cmd + 4 * i, struct.pack("<I", v))
        uc.reg_write(UC_ARM_REG_R0, 0)

    mu.hook_add(UC_HOOK_INTR, on_svc)
    fails = 0

    def sample(keys, x=0, y=0, touch=0, tx=0, ty=0):
        world["tick"] += 1072447   # 4 ms
        mu.mem_write(PAD_READ + 32, struct.pack("<I", keys))
        mu.mem_write(FRAME, struct.pack("<IIIhhHHB3x", 0, 0, 0, x, y, tx, ty, touch))
        mu.reg_write(UC_ARM_REG_R0, FRAME)
        mu.reg_write(UC_ARM_REG_R1, FRAME + 4)
        mu.reg_write(UC_ARM_REG_R2, FRAME + 8)
        mu.reg_write(UC_ARM_REG_R3, FRAME + 12)
        mu.reg_write(UC_ARM_REG_SP, 0x30F000)
        mu.reg_write(UC_ARM_REG_LR, 0)
        mu.emu_start(CALL_SITE, CALL_SITE + 4, count=200000)
        cur, pressed, released, cx, cy, tx2, ty2, t2 = struct.unpack("<IIIhhHHB", mu.mem_read(FRAME, 21))
        sx, sy = struct.unpack("<hh", mu.mem_read(PAD_READ + 40, 4))
        return dict(cur=cur, pressed=pressed, released=released, x=cx, y=cy, tx=tx2, ty=ty2, touch=t2, sx=sx, sy=sy)

    def check(name, got, **want):
        nonlocal fails
        bad = {k: (got[k], v) for k, v in want.items() if got[k] != v}
        print(("ok   " if not bad else "FAIL ") + name + ("" if not bad else f"  {bad}"))
        fails += bool(bad)

    def command(header, word):
        """HID's dispatcher, as a session's request would run it: returns the reply's first three words (the fourth in
        command.taken)."""
        cmd = TLS + 0x80
        mu.mem_write(cmd, struct.pack("<III", header, word, 0))
        mu.reg_write(UC_ARM_REG_R0, 0x300100)   # the session's data (unused by these paths)
        mu.reg_write(UC_ARM_REG_SP, 0x30F000)
        mu.reg_write(UC_ARM_REG_LR, RETURN)
        mu.emu_start(DISPATCH, RETURN, count=200000)
        words = struct.unpack("<IIII", mu.mem_read(cmd, 16))
        command.taken = words[3]
        return words[:3]

    def wait():   # past the next "which application runs" (every 500 samples)
        for _ in range(500):
            sample(0)

    A, B, SELECT, START, R, L, X, Y = 1, 2, 4, 8, 0x100, 0x200, 0x400, 0x800
    DRIGHT, DUP, CRIGHT, CLEFT, CUP = 0x10, 0x40, 0x10000000, 0x20000000, 0x40000000

    # HOME Menu (no application): the global remapping.
    wait()
    check("A -> B", sample(A), cur=B, pressed=B, released=0)
    check("A+B -> A+B", sample(A | B), cur=A | B, pressed=A, released=0)
    check("release", sample(0), cur=0, released=A | B)
    check("X+Y -> R", sample(X | Y), cur=R, pressed=R)
    check("X alone", sample(X), cur=X, pressed=X, released=R)
    check("dead zone inside", sample(0, 30, 20), sx=0, sy=0, x=0, y=0)
    check("dead zone full", sample(0, 156, 0), sx=156, sy=0)
    check("dead zone scaled", sample(0, 0, -98), sx=0, sy=-78)
    check("touch box -> START", sample(0, touch=1, tx=10, ty=10), cur=START, touch=0, tx=0, ty=0)
    check("touch outside", sample(0, touch=1, tx=100, ty=100), cur=0, touch=1, tx=100)
    check("SELECT -> touch", sample(SELECT), cur=0, touch=1, tx=160, ty=120)
    check("swap: stick -> D-pad", sample(CRIGHT, 120, 0), cur=DRIGHT, x=0, y=0)
    check("swap: D-pad -> stick", sample(DUP), cur=CUP, x=0, y=156)
    check("swap: diagonal", sample(DUP | DRIGHT), cur=CUP | CRIGHT, x=110, y=110)

    # Key -> Circle Pad: R holds it at (-78, 0), with HID's own direction bits (left); R is hidden.
    got = sample(R)
    check("R -> Circle Pad (-78, 0)", got, x=-78, y=0)
    check("R hidden, Circle Pad left", got, cur=CLEFT)

    # Turbo: L gives A at once, for 50 ms (13 samples of 4 ms), then not for 50 ms, then again.
    sample(0)
    seen = [sample(L)["cur"] for _ in range(27)]
    check("turbo: on, off, on", dict(cur=seen), cur=[A] * 13 + [0] * 13 + [A])
    check("turbo: let go", sample(0), cur=0)
    check("turbo: pressed again, at once", sample(L), cur=A, pressed=A)
    sample(0)
    sample(0)

    # A game with a remapping of its own: only that one (A -> X, no dead zone, no swap).
    world["title"] = GAME
    wait()
    check("game: A -> X", sample(A), cur=X, pressed=X)
    check("game: B is B", sample(B), cur=B)
    check("game: no swap", sample(CRIGHT, 120, 0), cur=CRIGHT, x=120, sx=120)
    check("game: no dead zone", sample(0, 30, 20), sx=30, sy=20)
    sample(0)

    # pm:dbg busy: the game's remapping stays.
    world["pm"] = "busy"
    wait()
    check("busy: still the game's", sample(A), cur=X)
    world["pm"] = "ok"

    # Another game, without a file: the global one.
    world["title"] = OTHER
    wait()
    check("other game: global", sample(A), cur=B)

    # HOME Menu, then the first game again: its file is read again.
    world["title"] = None
    wait()
    check("HOME: global", sample(A), cur=B)
    world["title"] = GAME
    wait()
    check("game again: A -> X", sample(A), cur=X)

    # The diagnostics NSA reads: the hook runs, the game's table is in use, the last tables looked for.
    d = struct.unpack("<22I", mu.mem_read(SHARED + 0x300, 88))
    check("diag: mark, version, global valid", dict(cur=d[0:2] + d[3:4]), cur=(0x31444D52, 1, 1))
    check("diag: samples counted", dict(cur=d[2] > 100), cur=True)
    check("diag: the game, its table used", dict(cur=(d[4] | d[5] << 32, d[6])), cur=(GAME, 1))
    check("diag: pm:dbg asked, busy once at least", dict(cur=(d[7] > 3, d[8] >= 1)), cur=(True, True))
    hist = [(d[10 + i * 3] | d[11 + i * 3] << 32, d[12 + i * 3]) for i in range(d[9] if d[9] < 4 else 4)]
    check("diag: tables looked for", dict(cur=[(t, r < 0x80000000 and r & DIAG_LOADED != 0, r >= 0x80000000) for t, r in hist]),
          cur=[(GAME, True, False), (OTHER, False, True), (GAME, True, False)])

    # HID's commands: one it does not know gets the stock answer; NSA's stores the IR's keys and answers with HID's.
    h, r, _ = command(0x00300000, 0)
    check("unknown command: stock answer", dict(cur=(h, r)), cur=(0x40, 0xD900182F))
    sample(B)
    h, r, keys = command(0x007E0040, 0x4000)
    check("keys command: HID's keys back", dict(cur=(h, r, keys)), cur=(0x007E00C0, 0, B))

    # A game with a rule across the modules: ZL (sent by the IR module) gives A here.
    world["title"] = CROSS
    wait()
    command(0x007E0040, 0x4000)
    check("cross: the IR's ZL gives A", sample(0), cur=A, pressed=A)
    command(0x007E0040, 0)
    check("cross: ZL let go", sample(0), cur=0, released=A)
    command(0x007E0040, 0x4000)
    for _ in range(30):   # 120 ms without news from the IR module: its keys no longer count
        sample(0)
    check("cross: stale IR keys ignored", sample(0), cur=0)

    # The IR's ZR touches the screen there (cross_config.json): HID tells the IR hook it takes ZR, and touches.
    command(0x007E0040, 0x8000)
    check("cross: ZR taken (the IR hook hides it)", dict(cur=command.taken), cur=0x8000)
    check("cross: the IR's ZR touches (200, 100)", sample(0), cur=0, touch=1, tx=200, ty=100)
    command(0x007E0040, 0)
    check("cross: ZR let go, nothing taken", dict(cur=command.taken), cur=0)
    check("cross: no touch", sample(0), touch=0)

    expected = ["/nsa/remap/%016X.bin" % GAME, "/nsa/remap/%016X.bin" % OTHER, "/nsa/remap/%016X.bin" % GAME, "/nsa/remap/%016X.bin" % CROSS]
    print("files asked for:", opened)
    if opened != expected:
        print("FAIL files", expected)
        fails += 1
    if handles["open"] != 0:
        print("FAIL handles left open:", handles["open"])
        fails += 1
    print("all OK" if not fails else f"{fails} FAILED")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
