"""Build /luma/sysmodules/0004013000001D02.ips: the remap hook plus its configuration table.

usage: python make_ips.py hook.bin config.json out.ips [hid.bin [table.bin]]

config.json (every field optional):
  {
    "deadzone": 40,                                   # circle pad, 0..155
    "stick": "swap",                                  # none | stick_to_dpad | dpad_to_stick | swap
    "keys":         [{"press": "X+Y", "get": "R"}],   # physical keys held -> keys the game sees ("" = none)
    "touch_to_key": [{"box": [x, y, w, h], "key": "START"}],
    "key_to_touch": [{"key": "SELECT", "at": [160, 120]}],
    "key_to_stick": [{"key": "L", "at": [-78, 0]}]   # the Circle Pad held there, -156..156
  }
A rule may have "turbo": presses per second (1..30): its output is given, then not, while it is held.
With hid.bin (the decompressed stock code) the bytes being replaced are checked first.
"""
import json
import os
import re
import struct
import sys

TEXT_BASE = 0x100000
CALL_SITE = 0x103908          # bl pad_read in HID's sampling function
STOCK_CALL = 0xEB001045       # bl 0x107A24
COMMAND_SITE = 0x103664       # mov r0, #0x40: HID's answer to a command it does not know
STOCK_COMMAND = 0xE3A00040
HOOK_ADDR = 0x1094C0
HOOK_END = 0x10A000           # end of the text pages
CFG_ADDR = 0x10B300           # unused end of the read-only data (it ends at 0x10B2E4)
CFG_END = 0x10C000

MAX_RULES, MAX_T2K, MAX_K2T, MAX_K2S = 16, 8, 8, 8
TICKS = 268111856             # system ticks per second
CPAD_MAX = 156

KEYS = {
    "ZL": 1 << 14, "ZR": 1 << 15, "CSRIGHT": 1 << 24, "CSLEFT": 1 << 25, "CSUP": 1 << 26, "CSDOWN": 1 << 27,
    "A": 1 << 0, "B": 1 << 1, "SELECT": 1 << 2, "START": 1 << 3,
    "RIGHT": 1 << 4, "LEFT": 1 << 5, "UP": 1 << 6, "DOWN": 1 << 7,
    "R": 1 << 8, "L": 1 << 9, "X": 1 << 10, "Y": 1 << 11,
    "CRIGHT": 1 << 28, "CLEFT": 1 << 29, "CUP": 1 << 30, "CDOWN": 1 << 31,
}


class ConfigError(Exception):
    pass


def keymask(text, where, allow_empty=False):
    if not isinstance(text, str):
        raise ConfigError(f"{where}: expected a string like \"A+B\"")
    text = text.strip()
    if text == "":
        if allow_empty:
            return 0
        raise ConfigError(f"{where}: no key given")
    mask = 0
    for part in text.split("+"):
        name = part.strip().upper()
        if name not in KEYS:
            raise ConfigError(f"{where}: unknown key {part.strip()!r} (known: {', '.join(KEYS)})")
        mask |= KEYS[name]
    return mask


def coords(value, n, where):
    if not isinstance(value, list) or len(value) != n or not all(isinstance(v, int) for v in value):
        raise ConfigError(f"{where}: expected {n} integers")
    return value


def build_config(cfg):
    if not isinstance(cfg, dict):
        raise ConfigError("top level must be an object")
    unknown = set(cfg) - {"deadzone", "stick", "keys", "touch_to_key", "key_to_touch", "key_to_stick"}
    if unknown:
        raise ConfigError(f"unknown fields: {', '.join(sorted(unknown))}")

    dz = cfg.get("deadzone", 0)
    if not isinstance(dz, int) or not 0 <= dz < CPAD_MAX:
        raise ConfigError(f"deadzone: 0..{CPAD_MAX - 1}")

    modes = {"none": 0, "stick_to_dpad": 1, "dpad_to_stick": 2, "swap": 3}
    stick = cfg.get("stick", "none")
    if stick not in modes:
        raise ConfigError(f"stick: one of {', '.join(modes)}")

    rules = []
    for i, r in enumerate(cfg.get("keys", [])):
        where = f"keys[{i}]"
        if not isinstance(r, dict) or not {"press", "get"} <= set(r) <= {"press", "get", "turbo"}:
            raise ConfigError(f"{where}: needs \"press\" and \"get\" (and maybe \"turbo\")")
        rate = r.get("turbo", 0)
        if not isinstance(rate, int) or not 0 <= rate <= 30:
            raise ConfigError(f"{where}.turbo: 0..30 presses per second")
        half = TICKS // (2 * rate) if rate else 0
        rules.append((keymask(r["press"], where + ".press"), keymask(r["get"], where + ".get", allow_empty=True), half))
    if len(rules) > MAX_RULES:
        raise ConfigError(f"keys: at most {MAX_RULES}")
    # Combos before single keys, so X+Y -> R wins over X -> A when both are held.
    rules.sort(key=lambda r: -bin(r[0]).count("1"))

    t2k = []
    for i, t in enumerate(cfg.get("touch_to_key", [])):
        where = f"touch_to_key[{i}]"
        if not isinstance(t, dict) or set(t) != {"box", "key"}:
            raise ConfigError(f"{where}: needs exactly \"box\" and \"key\"")
        x, y, w, h = coords(t["box"], 4, where + ".box")
        if x < 0 or y < 0 or w <= 0 or h <= 0 or x + w > 320 or y + h > 240:
            raise ConfigError(f"{where}.box: must fit in 320x240")
        t2k.append((x, y, w, h, keymask(t["key"], where + ".key")))
    if len(t2k) > MAX_T2K:
        raise ConfigError(f"touch_to_key: at most {MAX_T2K}")

    k2t = []
    for i, k in enumerate(cfg.get("key_to_touch", [])):
        where = f"key_to_touch[{i}]"
        if not isinstance(k, dict) or set(k) != {"key", "at"}:
            raise ConfigError(f"{where}: needs exactly \"key\" and \"at\"")
        x, y = coords(k["at"], 2, where + ".at")
        if not (0 <= x < 320 and 0 <= y < 240):
            raise ConfigError(f"{where}.at: must be inside 320x240")
        k2t.append((keymask(k["key"], where + ".key"), x, y))
    if len(k2t) > MAX_K2T:
        raise ConfigError(f"key_to_touch: at most {MAX_K2T}")

    k2s = []
    for i, k in enumerate(cfg.get("key_to_stick", [])):
        where = f"key_to_stick[{i}]"
        if not isinstance(k, dict) or set(k) != {"key", "at"}:
            raise ConfigError(f"{where}: needs exactly \"key\" and \"at\"")
        x, y = coords(k["at"], 2, where + ".at")
        if not (-CPAD_MAX <= x <= CPAD_MAX and -CPAD_MAX <= y <= CPAD_MAX):
            raise ConfigError(f"{where}.at: -{CPAD_MAX}..{CPAD_MAX}")
        k2s.append((keymask(k["key"], where + ".key"), x, y))
    if len(k2s) > MAX_K2S:
        raise ConfigError(f"key_to_stick: at most {MAX_K2S}")

    out = bytearray(struct.pack("<IHHBBBB", 0x31504D52, 2, dz, len(rules), len(t2k), len(k2t), modes[stick]))
    for i in range(MAX_RULES):
        out += struct.pack("<II", *(rules[i][:2] if i < len(rules) else (0, 0)))
    for i in range(MAX_T2K):
        out += struct.pack("<HHHHI", *(t2k[i] if i < len(t2k) else (0, 0, 0, 0, 0)))
    for i in range(MAX_K2T):
        out += struct.pack("<IHH", *(k2t[i] if i < len(k2t) else (0, 0, 0)))
    for i in range(MAX_RULES):
        out += struct.pack("<I", rules[i][2] if i < len(rules) else 0)
    out += struct.pack("<B3x", len(k2s))
    for i in range(MAX_K2S):
        out += struct.pack("<Ihh", *(k2s[i] if i < len(k2s) else (0, 0, 0)))
    assert len(out) == 432
    return bytes(out)


def branch(src, dst, link=True):
    off = (dst - (src + 8)) >> 2
    assert -(1 << 23) <= off < (1 << 23)
    return struct.pack("<I", (0xEB000000 if link else 0xEA000000) | (off & 0xFFFFFF))


def bl(src, dst):
    off = (dst - (src + 8)) >> 2
    assert -(1 << 23) <= off < (1 << 23)
    return struct.pack("<I", 0xEB000000 | (off & 0xFFFFFF))


def ips(records):
    out = bytearray(b"PATCH")
    for addr, data in records:
        off = addr - TEXT_BASE
        assert off != 0x454F46 and len(data) <= 0xFFFF
        out += struct.pack(">I", off)[1:] + struct.pack(">H", len(data)) + data
    return bytes(out + b"EOF")


def main():
    hook = open(sys.argv[1], "rb").read()
    if len(hook) > HOOK_END - HOOK_ADDR:
        sys.exit(f"hook is {len(hook)} bytes, room for {HOOK_END - HOOK_ADDR}")
    try:
        cfg = build_config(json.load(open(sys.argv[2], encoding="utf-8")))
    except ConfigError as e:
        sys.exit(f"config: {e}")
    assert len(cfg) <= CFG_END - CFG_ADDR

    if len(sys.argv) > 4:
        stock = open(sys.argv[4], "rb").read()
        if struct.unpack_from("<I", stock, COMMAND_SITE - TEXT_BASE)[0] != STOCK_COMMAND:
            sys.exit("hid.bin: the command site is not the expected stock instruction")
        if struct.unpack_from("<I", stock, CALL_SITE - TEXT_BASE)[0] != STOCK_CALL:
            sys.exit("hid.bin: the call site is not the expected stock instruction")
        if any(stock[HOOK_ADDR - TEXT_BASE:HOOK_END - TEXT_BASE]) or any(stock[CFG_ADDR - TEXT_BASE:CFG_END - TEXT_BASE]):
            sys.exit("hid.bin: the hook area is not free")

    header = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "source", "fbi", "remaphook.h")).read()
    command = int(re.search(r"REMAP_HID_COMMAND_ENTRY 0x([0-9A-F]+)u", header).group(1), 16)
    patch = ips([(CALL_SITE, bl(CALL_SITE, HOOK_ADDR)), (COMMAND_SITE, branch(COMMAND_SITE, command, link=False)), (HOOK_ADDR, hook), (CFG_ADDR, cfg)])
    if len(sys.argv) > 5:   # the table alone too: a game's own file
        open(sys.argv[5], "wb").write(cfg)
    open(sys.argv[3], "wb").write(patch)
    print(f"{sys.argv[3]}: {len(patch)} bytes (hook {len(hook)}, config {len(cfg)})")


if __name__ == "__main__":
    main()
