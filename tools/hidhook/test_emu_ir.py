"""Run NSA's IR hook inside the real IR module's code (0004013000003302, patched as Luma would) in Unicorn, with the
system's services faked.

usage: python test_emu_ir.py ir.bin irhook.bin remaphook.h
The global IR table: ZL <-> ZR, C-Stick up -> ZL, dead zone 40. A game (0004000000055D00) has its own: ZL -> C-Stick
right (in the second half of its 600-byte file).
"""
import re
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_PROT_ALL, UC_HOOK_INTR
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R12,
                               UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR, UC_ARM_REG_C13_C0_3)

BASE = 0x100000
KEYS_SITE = 0x1048EC
CSTICK_SITE = 0x104A88
START_SITE = 0x10061C         # ldr r5, =0x11351C, before the module's main loop
INITIALIZE = 0x1041A8         # ir:rst's Initialize (session, period, raw): a stub here records its arguments
PLACES = 0x114568             # ir:rst's two places {session, state}
START_SESSION = 0x115A00 + 0x5F0
HOOK = 0x110900
CFG = 0x112600
TLS = 0x380000
STACK = 0x400000
SRV, PM, FS, FILE, HIDQ = 0x100, 0x200, 0x300, 0x400, 0x500
GAME = 0x0004000000055D00
CROSS = 0x0004000000077700   # a game whose IR table has rules with HID's buttons
TURBOG = 0x0004000000088800  # one with a turbo
KEY_A = 0x1
ZL, ZR = 0x4000, 0x8000
CRIGHT, CLEFT, CUP, CDOWN = 0x01000000, 0x02000000, 0x04000000, 0x08000000


SIZE = 432                    # a table (version 2)
TURBO = 300                   # its turbos (u32 half periods, one per rule)


def table(rules, deadzone=0, turbo=None):
    t = bytearray(SIZE)
    struct.pack_into("<IHHBBBB", t, 0, 0x31504D52, 2, deadzone, len(rules), 0, 0, 0)
    for i, (press, get) in enumerate(rules):
        struct.pack_into("<II", t, 12 + 8 * i, press, get)
    for i, half in (turbo or {}).items():
        struct.pack_into("<I", t, TURBO + 4 * i, half)
    return bytes(t)


def bl(src, dst):
    return struct.pack("<I", 0xEB000000 | (((dst - (src + 8)) >> 2) & 0xFFFFFF))


header = open(sys.argv[3]).read()
keys_entry = int(re.search(r"REMAP_IR_KEYS_ENTRY 0x([0-9A-F]+)u", header).group(1), 16)
cstick_entry = int(re.search(r"REMAP_IR_CSTICK_ENTRY 0x([0-9A-F]+)u", header).group(1), 16)
start_entry = int(re.search(r"REMAP_IR_START_ENTRY 0x([0-9A-F]+)u", header).group(1), 16)

code = bytearray(open(sys.argv[1], "rb").read())
hook = open(sys.argv[2], "rb").read()
assert struct.unpack_from("<I", code, KEYS_SITE - BASE)[0] == 0xE59F01E4, "stock ldr r0, [pc, #484]"
assert struct.unpack_from("<I", code, CSTICK_SITE - BASE)[0] == 0xEB0029DE, "stock bl 0x10F208"
assert not any(code[HOOK - BASE:0x111000 - BASE]) and not any(code[CFG - BASE:0x113000 - BASE])
code[KEYS_SITE - BASE:KEYS_SITE - BASE + 4] = bl(KEYS_SITE, keys_entry)
code[CSTICK_SITE - BASE:CSTICK_SITE - BASE + 4] = bl(CSTICK_SITE, cstick_entry)
assert struct.unpack_from("<I", code, START_SITE - BASE)[0] == 0xE59F5418, "stock ldr r5, [pc, #1048]"
code[START_SITE - BASE:START_SITE - BASE + 4] = bl(START_SITE, start_entry)
code[HOOK - BASE:HOOK - BASE + len(hook)] = hook
code[CFG - BASE:CFG - BASE + SIZE] = table([(ZL, ZR), (ZR, ZL), (CUP, ZL)], deadzone=40)

world = {"title": None, "tick": 10 * 268111856, "hidKeys": 0, "sent": [],
         "files": {GAME: table([]) + table([(ZL, CRIGHT)]), CROSS: table([]) + table([(ZL, KEY_A), (KEY_A, ZR)]),
                   TURBOG: table([]) + table([(ZL, ZR)], turbo={0: 13405000})}}   # ZL -> ZR, about 10 a second (5 samples on, 5 off)
handles = {"open": 0}
opened = []

mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
mu.mem_map(BASE, 0x16000, UC_PROT_ALL)
mu.mem_write(BASE, bytes(code))
mu.mem_map(TLS, 0x1000, UC_PROT_ALL)
mu.mem_map(STACK, 0x10000, UC_PROT_ALL)
mu.mem_write(0x1133EC, struct.pack("<I", SRV))
SHARED = 0x500000
mu.mem_map(SHARED, 0x1000, UC_PROT_ALL)
mu.mem_write(0x113340, struct.pack("<I", SHARED))   # the module's state: its first word points to ir:rst's shared memory
mu.reg_write(UC_ARM_REG_C13_C0_3, TLS)


def on_svc(uc, intno, data):
    pc = uc.reg_read(UC_ARM_REG_PC)
    if uc.reg_read(UC_ARM_REG_CPSR) & 0x20:   # Thumb: svc #imm8, 2 bytes
        svc = uc.mem_read(pc - 2, 1)[0]
    else:
        svc = struct.unpack("<I", uc.mem_read(pc - 4, 4))[0] & 0xFFFFFF
    h = uc.reg_read(UC_ARM_REG_R0)
    cmd = TLS + 0x80
    if svc == 0x28:
        uc.reg_write(UC_ARM_REG_R0, world["tick"] & 0xFFFFFFFF)
        uc.reg_write(UC_ARM_REG_R1, world["tick"] >> 32)
        return
    if svc == 0x23:
        handles["open"] -= 1
        uc.reg_write(UC_ARM_REG_R0, 0)
        return
    assert svc == 0x32, hex(svc)
    c = list(struct.unpack("<16I", uc.mem_read(cmd, 64)))
    if h == SRV:
        name = uc.mem_read(cmd + 4, 8).split(b"\0")[0].decode()
        assert c[0] == 0x00050100 and c[4] == 1
        reply = {1: 0, 3: {"pm:dbg": PM, "fs:USER": FS, "hid:QTM": HIDQ}[name]}
        handles["open"] += 1
    elif h == HIDQ:
        assert c[0] == 0x007E0040, hex(c[0])
        world["sent"].append(c[1])
        reply = {0: 0x007E00C0, 1: 0, 2: world["hidKeys"], 3: world.get("taken", 0)}
    elif h == PM:
        t = world["title"]
        reply = {1: 0xC8A12100} if t is None else {1: 0, 2: t & 0xFFFFFFFF, 3: t >> 32}
    elif h == FS and c[0] == 0x08010002:
        reply = {1: 0}
    elif h == FS and c[0] == 0x08030204:
        path = bytes(uc.mem_read(c[12], c[6])).rstrip(b"\0").decode()
        opened.append(path)
        title = int(path[len("/nsa/remap/"):-4], 16)
        if title in world["files"]:
            world["reading"] = world["files"][title]
            reply = {1: 0, 3: FILE}
            handles["open"] += 1
        else:
            reply = {1: 0xC8804478}
    elif h == FILE and c[0] == 0x080200C2:
        assert c[1] == SIZE, ("the IR's table is the second", c[1])
        data = world["reading"][c[1]:c[1] + c[3]]
        uc.mem_write(c[5], data)
        reply = {1: 0, 2: len(data)}
    elif h == FILE and c[0] == 0x08080000:
        reply = {1: 0}
    else:
        raise AssertionError("unexpected %x on %x" % (c[0], h))
    for i, v in reply.items():
        uc.mem_write(cmd + 4 * i, struct.pack("<I", v))
    uc.reg_write(UC_ARM_REG_R0, 0)


mu.hook_add(UC_HOOK_INTR, on_svc)
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else "  " + str(detail)))
    fails += not ok


def keys_sample(keys, x=0, y=0):
    """The loop's frame at sp: C-Stick at sp+8, keys at sp+12. Runs the replaced instruction only."""
    world["tick"] += 2681118   # 10 ms
    sp = STACK + 0x8000
    mu.mem_write(sp, struct.pack("<IIhhI", 0, 0, x, y, keys))
    regs = {UC_ARM_REG_R1: 0x11111111, UC_ARM_REG_R2: 0x22222222, UC_ARM_REG_R3: 0x33333333, UC_ARM_REG_R4: 0x44444444,
            UC_ARM_REG_R12: 0xCCCCCCCC}
    for r, v in regs.items():
        mu.reg_write(r, v)
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.emu_start(KEYS_SITE, KEYS_SITE + 4, count=200000)
    _, _, ox, oy, okeys = struct.unpack("<IIhhI", mu.mem_read(sp, 16))
    kept = all(mu.reg_read(r) == v for r, v in regs.items()) and mu.reg_read(UC_ARM_REG_SP) == sp
    return okeys, ox, oy, mu.reg_read(UC_ARM_REG_R0), kept


def cstick_sample(x, y):
    """The call at 0x104A88: r0 = the position (sp+8), r1 = 0; returns the direction bits and the position after."""
    sp = STACK + 0x8000
    mu.mem_write(sp + 8, struct.pack("<hh", x, y))
    mu.reg_write(UC_ARM_REG_R0, sp + 8)
    mu.reg_write(UC_ARM_REG_R1, 0)
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.emu_start(CSTICK_SITE, CSTICK_SITE + 4, count=200000)
    bits = mu.reg_read(UC_ARM_REG_R0)
    nx, ny = struct.unpack("<hh", mu.mem_read(sp + 8, 4))
    return (bits >> 4) & 0x0F000000, nx, ny


# HOME Menu: the global table.
k, x, y, r0, kept = keys_sample(ZL)
check("ZL -> ZR", k == ZR, hex(k))
phys, mark = struct.unpack("<II", mu.mem_read(SHARED + 0x100, 8))
check("physical keys left for NSA", phys == ZL and mark == 0x53594850, (hex(phys), hex(mark)))
check("r0 is the state, as the replaced load", r0 == 0x113340, hex(r0))
check("registers kept", kept)
check("ZR -> ZL", keys_sample(ZR)[0] == ZL)
check("ZL+ZR -> ZL+ZR", keys_sample(ZL | ZR)[0] == ZL | ZR)
k, x, y, _, _ = keys_sample(CUP, 0, 120)
check("C-Stick up -> ZL, stick centred", k == ZL and x == 0 and y == 0, (hex(k), x, y))
k, x, y, _, _ = keys_sample(CRIGHT, 120, 0)
check("C-Stick right untouched", k == CRIGHT and x == 120, (hex(k), x, y))

# Dead zone, through the module's own direction code and division.
bits, nx, ny = cstick_sample(30, 20)
check("dead zone inside: centred, no direction", nx == 0 and ny == 0 and bits == 0, (hex(bits), nx, ny))
bits, nx, ny = cstick_sample(0, -98)
check("dead zone scaled: (98-40)*156/116 = 78, down", nx == 0 and ny == -78 and bits == CDOWN, (hex(bits), nx, ny))
bits, nx, ny = cstick_sample(156, 0)
check("full right stays full", nx == 156 and bits == CRIGHT, (hex(bits), nx, ny))

# A game with its own IR table (second half of its file): ZL -> C-Stick right, no dead zone.
world["title"] = GAME
world["tick"] += 3 * 268111856
k, x, y, _, _ = keys_sample(ZL)
check("game: ZL -> C-Stick right, pushed", k == CRIGHT and x == 156 and y == 0, (hex(k), x, y))
check("game: ZR is ZR", keys_sample(ZR)[0] == ZR)
bits, nx, ny = cstick_sample(30, 20)
check("game: no dead zone", nx == 30 and ny == 20, (hex(bits), nx, ny))

# Back to HOME Menu: the global one again.
world["title"] = None
world["tick"] += 3 * 268111856
check("HOME: ZL -> ZR again", keys_sample(ZL)[0] == ZR)

# A game with rules across the modules: ZL -> A (IR hides ZL, HID gives A), A -> ZR (HID's A gives ZR here).
world["title"] = CROSS
world["tick"] += 3 * 268111856
k, x, y, _, _ = keys_sample(ZL)
check("cross: ZL hidden (HID gives A)", k == 0, hex(k))
check("cross: ZL sent to HID", world["sent"][-1:] == [ZL], world["sent"])
world["hidKeys"] = KEY_A
k, x, y, _, _ = keys_sample(0)
check("cross: HID's A gives ZR", k == ZR, hex(k))
world["hidKeys"] = 0
check("cross: nothing held, nothing given", keys_sample(0)[0] == 0)
check("cross: ZR untouched", keys_sample(ZR)[0] == ZR)

# Back to a game without cross rules: HID is still asked (its buttons that touch the screen or hold the Circle Pad may
# take ZL, ZR or the C-Stick); what it says it takes, the game does not see.
world["title"] = GAME
world["tick"] += 3 * 268111856
sent = len(world["sent"])
keys_sample(ZL)
check("no cross rules: HID asked anyway", len(world["sent"]) == sent + 1, world["sent"])
world["taken"] = ZL
check("ZL taken by HID's binding: hidden", keys_sample(ZL | ZR)[0] == ZR, None)
world["taken"] = 0

# A turbo: ZL gives ZR for 50 ms, then not for 50 ms... (a sample every 10 ms here).
world["title"] = TURBOG
world["tick"] += 3 * 268111856
raw = [keys_sample(ZL)[0] for _ in range(20)]
seen = [v == ZR for v in raw]
check("turbo: given at once, then every other 50 ms", seen == [True] * 5 + [False] * 5 + [True] * 5 + [False] * 5, seen)
check("turbo: ZL let go", keys_sample(0)[0] == 0)
check("turbo: pressed again, given at once", keys_sample(ZL)[0] == ZR)

# Before the main loop, once: on a New 3DS the hook takes ir:rst's second place and asks for sampling every 10 ms; on an
# Old 3DS nothing (there ir:rst would use the infrared port). The replaced instruction's r5 either way.
SCRATCH = SHARED + 0x800
mu.mem_write(INITIALIZE, struct.pack("<6I", 0xE59F300C, 0xE8830007, 0xE3A00000, 0xE12FFF1E, 0, SCRATCH))
mu.mem_map(0x1FF80000, 0x1000, UC_PROT_ALL)


def start(memtype):
    mu.mem_write(0x1FF80030, bytes([memtype]))
    mu.mem_write(PLACES, bytes(16))
    mu.mem_write(SCRATCH, bytes(12))
    mu.reg_write(UC_ARM_REG_SP, STACK + 0x8000)
    mu.reg_write(UC_ARM_REG_R4, 0x44444444)
    mu.emu_start(START_SITE, START_SITE + 4, count=10000)
    return (mu.reg_read(UC_ARM_REG_R4), struct.unpack("<IIII", mu.mem_read(PLACES, 16)), struct.unpack("<III", mu.mem_read(SCRATCH, 12)),
            mu.reg_read(UC_ARM_REG_SP) == STACK + 0x8000)


r4, places, args, sp = start(7)
from unicorn.arm_const import UC_ARM_REG_R5
check("start, New 3DS: r5 as the stock code leaves it", mu.reg_read(UC_ARM_REG_R5) == 0x11351C and r4 == 0x44444444 and sp)
check("start, New 3DS: second place taken, Initialize(it, 10 ms, calibrated)", places == (0, 0, START_SESSION, 1) and args == (START_SESSION, 10, 0),
      (places, args))
r4, places, args, sp = start(2)
check("start, Old 3DS: nothing", places == (0, 0, 0, 0) and args == (0, 0, 0) and mu.reg_read(UC_ARM_REG_R5) == 0x11351C, (places, args))

check("files asked for", opened == ["/nsa/remap/%016X.bin" % t for t in (GAME, CROSS, GAME, TURBOG)], opened)
check("handles balanced (the hid:QTM session is kept)", handles["open"] == 1, handles["open"])
print("all OK" if not fails else f"{fails} FAILED")
sys.exit(1 if fails else 0)
