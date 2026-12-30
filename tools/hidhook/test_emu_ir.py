"""Run NSA's IR hook inside the real IR module's code (0004013000003302, patched as Luma would) in Unicorn, with the
system's services faked.

usage: python test_emu_ir.py ir.bin irhook.bin remaphook.h
The global IR table: ZL <-> ZR, C-Stick up -> ZL, dead zone 40. A game (0004000000055D00) has its own: ZL -> C-Stick
right (in the second half of its 600-byte file).
"""
import re
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_PROT_ALL, UC_HOOK_INTR, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R12,
                               UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_CPSR, UC_ARM_REG_C13_C0_3)

BASE = 0x100000
KEYS_SITE = 0x1048EC
CSTICK_SITE = 0x104A88
PLACES = 0x114568             # ir:rst's two places {session, state}
START_SESSION = 0x1FF80030    # NSA's "session": APPMEMTYPE's address, in no place
CPP_CONNECT_SITE = 0x105A24    # ldr r4, =0x1132D8 in the emulated Circle Pad Pro's connection
CPP_KEYS_SITE = 0x105724       # ldrb r0, [sp, #0x61] after a Circle Pad Pro packet is read
HARDWARE_MODE = 0x114140      # what uses the hardware: bit 0 the emulated Circle Pad Pro, bit 1 ir:rst
INIT_SITE = 0x104208          # cmp r0, #2 in Initialize (places sampling)
SHUTDOWN_SITE = 0x103FA0      # cmp r0, #1 in Shutdown
SHUTDOWN = 0x103F5C           # ir:rst's Shutdown (session)
EXIT_SITE = 0x10097C          # bl 0x100D38 (frees the shared memory) after the main loop
FREE = 0x100D38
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
init_gate = int(re.search(r"REMAP_IR_INIT_GATE 0x([0-9A-F]+)u", header).group(1), 16)
shutdown_gate = int(re.search(r"REMAP_IR_SHUTDOWN_GATE 0x([0-9A-F]+)u", header).group(1), 16)
exit_entry = int(re.search(r"REMAP_IR_EXIT_ENTRY 0x([0-9A-F]+)u", header).group(1), 16)
cpp_connect = int(re.search(r"REMAP_IR_CPP_CONNECT 0x([0-9A-F]+)u", header).group(1), 16)
cpp_entry = int(re.search(r"REMAP_IR_CPP_ENTRY 0x([0-9A-F]+)u", header).group(1), 16)

code = bytearray(open(sys.argv[1], "rb").read())
hook = open(sys.argv[2], "rb").read()
assert struct.unpack_from("<I", code, KEYS_SITE - BASE)[0] == 0xE59F01E4, "stock ldr r0, [pc, #484]"
assert struct.unpack_from("<I", code, CSTICK_SITE - BASE)[0] == 0xEB0029DE, "stock bl 0x10F208"
assert not any(code[HOOK - BASE:0x111000 - BASE]) and not any(code[CFG - BASE:0x113000 - BASE])
code[KEYS_SITE - BASE:KEYS_SITE - BASE + 4] = bl(KEYS_SITE, keys_entry)
off = cstick_entry - (CSTICK_SITE + 8)   # blx to the Thumb entry, as remapips.c writes it
code[CSTICK_SITE - BASE:CSTICK_SITE - BASE + 4] = struct.pack("<I", 0xFA000000 | ((off & 2) << 23) | ((off >> 2) & 0xFFFFFF))
assert struct.unpack_from("<I", code, INIT_SITE - BASE)[0] == 0xE3500002, "stock cmp r0, #2"
code[INIT_SITE - BASE:INIT_SITE - BASE + 4] = bl(INIT_SITE, init_gate)
assert struct.unpack_from("<I", code, SHUTDOWN_SITE - BASE)[0] == 0xE3500001, "stock cmp r0, #1"
code[SHUTDOWN_SITE - BASE:SHUTDOWN_SITE - BASE + 4] = bl(SHUTDOWN_SITE, shutdown_gate)
assert bytes(code[EXIT_SITE - BASE:EXIT_SITE - BASE + 4]) == bl(EXIT_SITE, FREE), "stock bl 0x100D38"
code[EXIT_SITE - BASE:EXIT_SITE - BASE + 4] = bl(EXIT_SITE, exit_entry)
assert struct.unpack_from("<I", code, CPP_CONNECT_SITE - BASE)[0] == 0xE59F41CC, "stock ldr r4, =0x1132D8"
code[CPP_CONNECT_SITE - BASE:CPP_CONNECT_SITE - BASE + 4] = bl(CPP_CONNECT_SITE, cpp_connect)
assert struct.unpack_from("<I", code, CPP_KEYS_SITE - BASE)[0] == 0xE5DD0061, "stock ldrb r0, [sp, #0x61]"
code[CPP_KEYS_SITE - BASE:CPP_KEYS_SITE - BASE + 4] = bl(CPP_KEYS_SITE, cpp_entry)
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
    regs = {UC_ARM_REG_R4: 0x44444444}   # r1-r3 and r12: written again by the loop before it reads them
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

# The Circle Pad Pro's packet (ir:USER, old games): at the caller's sp + 0x60, buttons in byte 1 (ZR bit 1, ZL bit 2);
# the same rules as ir:rst's keys (HOME Menu's table here: ZL -> ZR, ZR -> ZL). r0 is the replaced load's.
world["title"] = None
world["tick"] += 3 * 268111856


# The hook keeps the raw C-Stick in bytes 6-7 (the ring slot's spare ones), for a period with no new packet (0x105610).
def cpp_packet(buttons, stick=(0x80, 0x80)):
    sp = STACK + 0x8000
    mu.mem_write(sp + 0x60, bytes([0x81, buttons, stick[0], stick[1], 0xFF, 0x55, 0x66, 0x77]))
    regs = {UC_ARM_REG_R4: 0x44444444}
    for r, v in regs.items():
        mu.reg_write(r, v)
    mu.reg_write(UC_ARM_REG_SP, sp)
    mu.emu_start(CPP_KEYS_SITE, CPP_KEYS_SITE + 4, count=200000)
    packet = bytes(mu.mem_read(sp + 0x60, 8))
    kept = mu.reg_read(UC_ARM_REG_R4) == 0x44444444 and mu.reg_read(UC_ARM_REG_SP) == sp
    return packet, mu.reg_read(UC_ARM_REG_R0), kept


for given, expected in ((0x04, 0x02), (0x02, 0x04), (0x06, 0x06), (0x00, 0x00), (0x05, 0x03), (0x81, 0x81)):
    packet, r0, kept = cpp_packet(given)
    check(f"Circle Pad Pro: buttons {given:02X} -> {expected:02X} (r0: as read), the rest kept", packet == bytes([0x81, expected, 0x80, 0x80, 0xFF, 0x55, 0x80, 0x80]) and r0 == given and kept,
          (packet.hex(), r0, kept))
# The C-Stick's zones on the Circle Pad Pro's C-Stick, when no rule moves it (HOME Menu's table: dead zone 40): the raw
# axes turned into Circle Pad units ((a - b) * 55 / 64, (a + b) * 55 / 64), the zones, and back.
packet, r0, kept = cpp_packet(0x00, (0x94, 0x6C))   # a = +20, b = -20: x = 34, inside the dead zone
check("Circle Pad Pro: C-Stick inside the dead zone, centred (the raw one kept)", packet == bytes([0x81, 0x00, 0x80, 0x80, 0xFF, 0x55, 0x94, 0x6C]) and kept, (packet.hex(), kept))
packet, r0, kept = cpp_packet(0x00, (0xDA, 0x26))   # a = +90, b = -90: x = 154, (154-40)*156/116 -> 153
check("Circle Pad Pro: C-Stick past the dead zone, scaled", packet == bytes([0x81, 0x00, 0xD8, 0x27, 0xFF, 0x55, 0xDA, 0x26]) and kept, (packet.hex(), kept))
packet, r0, kept = cpp_packet(0x00, (0xB0, 0xB0))
check("Circle Pad Pro: C-Stick up -> ZL, the C-Stick hidden (#68)", packet == bytes([0x81, 0x04, 0x80, 0x80, 0xFF, 0x55, 0xB0, 0xB0]) and r0 == 0 and kept, (packet.hex(), r0, kept))
packet, r0, kept = cpp_packet(0x00, (0x80, 0x80))
check("Circle Pad Pro: C-Stick let go, nothing pressed", packet == bytes([0x81, 0x00, 0x80, 0x80, 0xFF, 0x55, 0x80, 0x80]) and kept, (packet.hex(), kept))
mu.mem_write(CFG, table([(ZL, ZR), (ZR, ZL)], deadzone=40))   # no C-Stick rule: the zones alone
packet, r0, kept = cpp_packet(0x00, (0xB0, 0xB0))   # a = b = +48: x = 0, y = 82 -> (82-40)*156/116 = 56
check("Circle Pad Pro: C-Stick up, scaled", packet == bytes([0x81, 0x00, 0xA0, 0xA0, 0xFF, 0x55, 0xB0, 0xB0]) and kept, (packet.hex(), kept))
mu.mem_write(CFG, table([(ZL, ZR), (ZR, ZL)], deadzone=40 | (56 << 8)))   # full reach at 100
packet, r0, kept = cpp_packet(0x00, (0xB0, 0xB0))   # y = 82 -> (82-40)*156/60 = 109, raw 63
check("Circle Pad Pro: C-Stick with a full reach at 100, scaled", packet == bytes([0x81, 0x00, 0xBF, 0xBF, 0xFF, 0x55, 0xB0, 0xB0]) and kept, (packet.hex(), kept))
packet, r0, kept = cpp_packet(0x00, (0xC8, 0xC8))   # a = b = +72: y = 123, past the full reach: 156, pushed all the way
check("Circle Pad Pro: C-Stick past its full reach, pushed all the way", packet == bytes([0x81, 0x00, 0xDA, 0xDA, 0xFF, 0x55, 0xC8, 0xC8]) and kept, (packet.hex(), kept))
mu.mem_write(CFG, table([(ZL, ZR), (ZR, ZL), (CUP, ZL)], deadzone=40))
# A game with ZL -> C-Stick right: ZL hidden, the C-Stick pushed right. The raw axes are turned 45 degrees (0x10A030:
# x = (a - b) / sqrt(2), y = (a + b) / sqrt(2)): a = +90, b = -91 give x = 128, y = 0.
world["title"] = GAME
world["tick"] += 3 * 268111856
packet, r0, kept = cpp_packet(0x04, (0x91, 0x72))
check("Circle Pad Pro, game: ZL -> C-Stick right (the raw one kept)", packet == bytes([0x81, 0x00, 0xDA, 0x25, 0xFF, 0x55, 0x91, 0x72]) and r0 == 4 and kept, (packet.hex(), r0, kept))
packet, r0, kept = cpp_packet(0x02, (0x91, 0x72))
check("Circle Pad Pro, game: ZR untouched, C-Stick untouched", packet == bytes([0x81, 0x02, 0x91, 0x72, 0xFF, 0x55, 0x91, 0x72]) and r0 == 2 and kept, (packet.hex(), r0, kept))
world["title"] = None
world["tick"] += 3 * 268111856
mu.mem_map(0x1FF80000, 0x1000, UC_PROT_ALL)
from unicorn.arm_const import UC_ARM_REG_R5

# The gates, in ir:rst's own Initialize and Shutdown: from the replaced compare to where the code goes next.
INIT_EXITS = {0x104220: "get in", 0x104268: "start sampling", 0x104278: "refused"}
SHUTDOWN_EXITS = {0x103FAC: "keep sampling", 0x103FE4: "stop sampling"}


def run_to(site, exits, memtype, count, session=0x12345678, mode=2):
    mu.mem_write(0x1FF80030, bytes([memtype]))
    mu.mem_write(HARDWARE_MODE, bytes([mode]))
    mu.reg_write(UC_ARM_REG_R4, PLACES)   # as both functions have it there
    mu.reg_write(UC_ARM_REG_R0, count)
    mu.reg_write(UC_ARM_REG_R5, session)
    mu.reg_write(UC_ARM_REG_SP, STACK + 0x8000)
    where = []

    def on_code(uc, address, size, data):
        if address == SHUTDOWN and site == INIT_SITE:
            where.append("Shutdown(%X)" % uc.reg_read(UC_ARM_REG_R0))   # called by the gate: returns at once
            uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))
        elif address in exits:
            where.append(exits[address])
            uc.emu_stop()

    h = mu.hook_add(UC_HOOK_CODE, on_code)
    mu.emu_start(site, 0x111000, count=100)
    mu.hook_del(h)
    return ", ".join(where) if where else None


for memtype, kind in ((7, "New 3DS"), (2, "Old 3DS")):
    new = memtype >= 6
    for count, expected in ((0, "Shutdown(1FF80030), start sampling"), (1, "get in"), (2, "refused")):
        got = run_to(INIT_SITE, INIT_EXITS, memtype, count)
        check(f"Initialize, {kind}, {count} sampling: {expected}", got == expected, got)
    for count, expected in ((0, "keep sampling" if new else "stop sampling"), (1, "keep sampling" if new else "stop sampling"), (2, "keep sampling")):
        got = run_to(SHUTDOWN_SITE, SHUTDOWN_EXITS, memtype, count)
        check(f"Shutdown, {kind}, {count} sampling: {expected}", got == expected, got)
for memtype, kind in ((7, "New 3DS"), (2, "Old 3DS")):
    for count in (0, 1, 2):
        got = run_to(SHUTDOWN_SITE, SHUTDOWN_EXITS, memtype, count, session=START_SESSION)
        check(f"Shutdown, {kind}, the start's session, {count} sampling: stop sampling", got == "stop sampling", got)

# A game connected to the emulated Circle Pad Pro, back from HOME Menu (which used ir:rst meanwhile): as stock, or the
# module never gives the hardware back to the game's Circle Pad Pro (#68).
for memtype, kind in ((7, "New 3DS"), (2, "Old 3DS")):
    for count, expected in ((0, "stop sampling"), (1, "stop sampling"), (2, "keep sampling")):
        got = run_to(SHUTDOWN_SITE, SHUTDOWN_EXITS, memtype, count, mode=3)
        check(f"Shutdown, {kind}, with a Circle Pad Pro game, {count} sampling: {expected}", got == expected, got)

# Leaving the main loop (the console turns off): Shutdown with the start's session, then the module's own free, with the
# registers the stock call would have (r4-r11 and sp as they were).
seen = []


def on_exit_code(uc, address, size, data):
    if address == SHUTDOWN:
        seen.append(("shutdown", uc.reg_read(UC_ARM_REG_R0)))
        uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))   # returns at once
    elif address == FREE:
        seen.append(("free", uc.reg_read(UC_ARM_REG_LR), uc.reg_read(UC_ARM_REG_SP), uc.reg_read(UC_ARM_REG_R4)))
        uc.emu_stop()


mu.reg_write(UC_ARM_REG_SP, STACK + 0x8000)
mu.reg_write(UC_ARM_REG_R4, 0x44444444)
h = mu.hook_add(UC_HOOK_CODE, on_exit_code)
mu.emu_start(EXIT_SITE, 0x111000, count=100)
mu.hook_del(h)
check("exit: Shutdown(the start's session), then the free, returning after the call", seen == [("shutdown", START_SESSION), ("free", EXIT_SITE + 4, STACK + 0x8000, 0x44444444)], seen)

# A game connects to the emulated Circle Pad Pro: Shutdown with NSA's session first, then r4 as the replaced load
# leaves it; r0-r3, r12, sp and the return kept.
seen = []


def on_connect_code(uc, address, size, data):
    if address == SHUTDOWN:
        seen.append(("shutdown", uc.reg_read(UC_ARM_REG_R0)))
        for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12):
            uc.reg_write(r, 0xBAD)
        uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))


regs = {UC_ARM_REG_R0: 0x10, UC_ARM_REG_R1: 0x11, UC_ARM_REG_R2: 0x12, UC_ARM_REG_R3: 0x13}   # r12: written there before read
for r, v in regs.items():
    mu.reg_write(r, v)
mu.reg_write(UC_ARM_REG_SP, STACK + 0x8000)
h = mu.hook_add(UC_HOOK_CODE, on_connect_code)
mu.emu_start(CPP_CONNECT_SITE, CPP_CONNECT_SITE + 4, count=100)
mu.hook_del(h)
kept = all(mu.reg_read(r) == v for r, v in regs.items()) and mu.reg_read(UC_ARM_REG_SP) == STACK + 0x8000
check("Circle Pad Pro connection: NSA's sampling stopped, r4 = 0x1132D8, the rest kept",
      seen == [("shutdown", START_SESSION)] and mu.reg_read(UC_ARM_REG_R4) == 0x1132D8 and kept, (seen, hex(mu.reg_read(UC_ARM_REG_R4)), kept))

check("files asked for", opened == ["/nsa/remap/%016X.bin" % t for t in (GAME, CROSS, GAME, TURBOG, GAME)], opened)
check("handles balanced (the hid:QTM session is kept)", handles["open"] == 1, handles["open"])
print("all OK" if not fails else f"{fails} FAILED")
sys.exit(1 if fails else 0)
