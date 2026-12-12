#include <string.h>

#include "remapips.h"

// NSA's patches of HID and IR (remapips.h). A table's layout is tools/hidhook/hookcommon.h's `config`, little endian:
//   u32 magic "RMP1", u16 version 1, u16 dead zone, u8 rules, u8 touch zones, u8 touches, u8 stick mode,
//   16 x {u32 press, u32 get}, 8 x {u16 x, y, w, h, u32 key}, 8 x {u32 key, u16 x, y}          = 300 bytes (version 1)
//   16 x u32 turbo (half a period in system ticks, per rule), u8 sticks, 3 x u8 0, 8 x {u32 key, s16 x, y} = 432 (2).
// The IR module's table uses the rules, their turbos and the dead zone (the C-Stick's) only.

#define CFG_MAGIC 0x31504D52u
#define CFG_VERSION 2
#define CFG_TURBO 300   // where version 2's part starts
#define CFG_STICKS 368
#define TICKS_PER_SECOND 268111856u

static void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t) v;
    p[1] = (uint8_t) (v >> 8);
}

static void put32(uint8_t* p, uint32_t v) {
    put16(p, (uint16_t) v);
    put16(p + 2, (uint16_t) (v >> 16));
}

static uint16_t get16(const uint8_t* p) {
    return (uint16_t) (p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t* p) {
    return get16(p) | ((uint32_t) get16(p + 2) << 16);
}

static uint32_t bit_count(uint32_t v) {
    uint32_t n = 0;
    for(; v != 0; v &= v - 1) {
        n++;
    }

    return n;
}

void remap_config_init(remap_config* config) {
    memset(config, 0, sizeof(*config));
}

bool remap_config_empty(const remap_config* config) {
    return config->keyCount == 0 && config->touchCount == 0 && config->boxCount == 0 && config->stickCount == 0 && config->deadzone == 0
           && config->stick == REMAP_STICK_NONE && config->cdeadzone == 0 && config->outer == 0 && config->couter == 0;
}

static uint32_t stick_isqrt(uint32_t n) {
    uint32_t res = 0, bit = 1u << 30;
    while(bit > n) bit >>= 2;
    while(bit) {
        if(n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

void remap_stick_apply(int16_t* px, int16_t* py, uint8_t inner, uint8_t outer) {
    uint32_t out = outer == 0 ? REMAP_STICK_RANGE : outer;
    if(inner == 0 && outer == 0) {
        return;
    }

    int32_t x = *px, y = *py;
    uint32_t r = stick_isqrt((uint32_t) (x * x + y * y));
    if(r <= inner) {
        *px = *py = 0;
        return;
    }

    int32_t num = (int32_t) ((r < out ? r : out) - inner) * REMAP_STICK_RANGE;
    int32_t den = (int32_t) r * (int32_t) (out - inner);
    *px = (int16_t) (x * num / den);
    *py = (int16_t) (y * num / den);
}

bool remap_config_uses_ir(const remap_config* config) {
    if(config->cdeadzone != 0 || config->couter != 0) {
        return true;
    }

    for(uint32_t i = 0; i < config->keyCount; i++) {
        if(((config->keys[i].press | config->keys[i].get) & REMAP_KEYS_IR) != 0) {
            return true;
        }
    }

    for(uint32_t i = 0; i < config->touchCount; i++) {
        if((config->touch[i].press & REMAP_KEYS_IR) != 0) {
            return true;
        }
    }

    for(uint32_t i = 0; i < config->stickCount; i++) {
        if((config->sticks[i].press & REMAP_KEYS_IR) != 0) {
            return true;
        }
    }

    return false;
}

static bool same_rule(const remap_key* a, const remap_key* b) {
    return a->press == b->press && a->get == b->get && a->turbo == b->turbo;
}

// A turbo's half period in system ticks, and back (rounded to the nearest rate).
static uint32_t turbo_ticks(uint8_t rate) {
    return rate == 0 ? 0 : TICKS_PER_SECOND / (2u * rate);
}

static uint8_t turbo_rate(uint32_t ticks) {
    if(ticks == 0) {
        return 0;
    }

    uint32_t rate = (TICKS_PER_SECOND / 2u + ticks / 2u) / ticks;
    return (uint8_t) (rate < 1 ? 1 : rate > REMAP_TURBO_MAX ? REMAP_TURBO_MAX : rate);
}

bool remap_config_valid(const remap_config* c, const char** why) {
    const char* reason = NULL;
    if(c->keyCount > REMAP_KEYS_MAX || c->touchCount > REMAP_TOUCH_MAX || c->boxCount > REMAP_BOXES_MAX || c->stickCount > REMAP_STICKS_MAX) {
        reason = "Too many entries.";
    } else if(c->deadzone > REMAP_DEADZONE_MAX || c->cdeadzone > REMAP_DEADZONE_MAX) {
        reason = "The dead zone is too large.";
    } else if((c->outer != 0 && (c->outer <= c->deadzone || c->outer >= REMAP_STICK_RANGE))
              || (c->couter != 0 && (c->couter <= c->cdeadzone || c->couter >= REMAP_STICK_RANGE))) {
        reason = "A stick's full reach must be past its dead zone.";
    } else if(c->stick > REMAP_STICK_SWAP) {
        reason = "Unknown Circle Pad mode.";
    }

    for(uint32_t i = 0; reason == NULL && i < c->keyCount; i++) {
        if(c->keys[i].press == 0 || ((c->keys[i].press | c->keys[i].get) & ~REMAP_KEYS_ALL) != 0) {
            reason = "A button rule has buttons the console does not have.";
        } else if(c->keys[i].turbo > REMAP_TURBO_MAX) {
            reason = "A turbo is too fast.";
        }
    }

    for(uint32_t i = 0; reason == NULL && i < c->stickCount; i++) {
        const remap_stickpos* s = &c->sticks[i];
        if(s->press == 0 || (s->press & ~REMAP_KEYS_ALL) != 0 || s->x < -REMAP_STICK_RANGE || s->x > REMAP_STICK_RANGE
           || s->y < -REMAP_STICK_RANGE || s->y > REMAP_STICK_RANGE) {
            reason = "A button that moves the Circle Pad is not valid.";
        }
    }

    for(uint32_t i = 0; reason == NULL && i < c->touchCount; i++) {
        if(c->touch[i].press == 0 || (c->touch[i].press & ~REMAP_KEYS_ALL) != 0 || c->touch[i].x >= 320 || c->touch[i].y >= 240) {
            reason = "A button that touches the screen is not valid.";
        }
    }

    for(uint32_t i = 0; reason == NULL && i < c->boxCount; i++) {
        const remap_box* b = &c->boxes[i];
        if(b->get == 0 || (b->get & ~REMAP_KEYS_HID) != 0 || b->w == 0 || b->h == 0 || b->x + b->w > 320 || b->y + b->h > 240) {
            reason = "A touch zone is not valid (it cannot press ZL, ZR or the C-Stick yet).";
        }
    }

    if(why != NULL) {
        *why = reason;
    }

    return reason == NULL;
}

// One module's table: every rule (combos first: X + Y -> R is taken before X -> A when both are held; same size keeps
// the order), with HID's touch entries and stick mode when `module` is HID's. Both modules get every rule: each sees
// the other's keys when a rule mixes them (the hooks exchange them) and keeps only what is its own.
static bool table_build(const remap_config* c, uint32_t module, uint8_t* table) {
    if(!remap_config_valid(c, NULL)) {
        return false;
    }

    bool hid = module == REMAP_KEYS_HID;
    memset(table, 0, REMAP_CFG_SIZE);
    put32(table, CFG_MAGIC);
    put16(table + 4, CFG_VERSION);
    // The zones' halfword: the dead zone in the low byte, in the high one how far in from the edge the full reach is
    // (0: at the edge, what older tables have). Older hooks took the halfword whole, but they never meet a table of
    // this NSA: both are written together.
    uint8_t inner = hid ? c->deadzone : c->cdeadzone;
    uint8_t outer = hid ? c->outer : c->couter;
    put16(table + 6, (uint16_t) (inner | ((outer != 0 ? REMAP_STICK_RANGE - outer : 0) << 8)));
    table[9] = hid ? (uint8_t) c->boxCount : 0;
    table[10] = (uint8_t) c->touchCount;
    table[11] = hid ? c->stick : 0;

    uint8_t* p = table + 12;
    uint32_t rules = 0;
    for(uint32_t bits = 32; bits > 0; bits--) {
        for(uint32_t i = 0; i < c->keyCount; i++) {
            if(bit_count(c->keys[i].press) == bits) {
                put32(p, c->keys[i].press);
                put32(p + 4, c->keys[i].get);
                put32(table + CFG_TURBO + 4 * rules, turbo_ticks(c->keys[i].turbo));
                p += 8;
                rules++;
            }
        }
    }

    table[8] = (uint8_t) rules;

    // Boxes only in HID's; the buttons that touch the screen or hold the Circle Pad in both (the IR module hides its keys
    // they take: ZL, ZR, the C-Stick).
    p = table + 12 + REMAP_KEYS_MAX * 8;
    for(uint32_t i = 0; hid && i < c->boxCount; i++, p += 12) {
        put16(p, c->boxes[i].x);
        put16(p + 2, c->boxes[i].y);
        put16(p + 4, c->boxes[i].w);
        put16(p + 6, c->boxes[i].h);
        put32(p + 8, c->boxes[i].get);
    }

    p = table + 12 + REMAP_KEYS_MAX * 8 + REMAP_BOXES_MAX * 12;
    for(uint32_t i = 0; i < c->touchCount; i++, p += 8) {
        put32(p, c->touch[i].press);
        put16(p + 4, c->touch[i].x);
        put16(p + 6, c->touch[i].y);
    }

    table[CFG_STICKS - 4] = (uint8_t) c->stickCount;
    p = table + CFG_STICKS;
    for(uint32_t i = 0; i < c->stickCount; i++, p += 8) {
        put32(p, c->sticks[i].press);
        put16(p + 4, (uint16_t) c->sticks[i].x);
        put16(p + 6, (uint16_t) c->sticks[i].y);
    }

    return true;
}

bool remap_table_build(const remap_config* c, uint8_t* table) {
    return table_build(c, REMAP_KEYS_HID, table);
}

bool remap_ir_table_build(const remap_config* c, uint8_t* table) {
    return table_build(c, REMAP_KEYS_IR, table);
}

// Reads a table's rules into `out`, after the ones it has (a rule both tables hold is read once). A table of the first
// IR patches has the IR's rules only, and the HID's of the same time HID's only: the union is the same.
static bool table_parse(const uint8_t* table, size_t size, uint32_t module, remap_config* out) {
    uint16_t version = size >= REMAP_CFG_V1_SIZE ? get16(table + 4) : 0;
    if(size < REMAP_CFG_V1_SIZE || get32(table) != CFG_MAGIC || (version != 1 && version != CFG_VERSION)
       || (version == CFG_VERSION && size < REMAP_CFG_SIZE)) {
        return false;
    }

    bool v2 = version == CFG_VERSION;

    bool hid = module == REMAP_KEYS_HID;
    uint8_t deadzone = table[6] > REMAP_DEADZONE_MAX ? 0 : table[6];
    uint8_t outer = table[7] == 0 || table[7] >= REMAP_STICK_RANGE - deadzone ? 0 : (uint8_t) (REMAP_STICK_RANGE - table[7]);
    if(hid) {
        out->deadzone = deadzone;
        out->outer = outer;
        out->stick = table[11] > REMAP_STICK_SWAP ? REMAP_STICK_NONE : table[11];
    } else {
        out->cdeadzone = deadzone;
        out->couter = outer;
    }

    uint32_t rules = table[8] > REMAP_KEYS_MAX ? REMAP_KEYS_MAX : table[8];
    const uint8_t* p = table + 12;
    for(uint32_t i = 0; i < rules && out->keyCount < REMAP_KEYS_MAX; i++, p += 8) {
        remap_key k = {get32(p), get32(p + 4), v2 ? turbo_rate(get32(table + CFG_TURBO + 4 * i)) : 0};
        bool known = false;
        for(uint32_t j = 0; j < out->keyCount && !known; j++) {
            known = same_rule(&out->keys[j], &k);
        }

        if(!known) {
            out->keys[out->keyCount++] = k;
        }
    }

    if(!hid) {
        return true;
    }

    out->boxCount = table[9] > REMAP_BOXES_MAX ? REMAP_BOXES_MAX : table[9];
    out->touchCount = table[10] > REMAP_TOUCH_MAX ? REMAP_TOUCH_MAX : table[10];
    p = table + 12 + REMAP_KEYS_MAX * 8;
    for(uint32_t i = 0; i < out->boxCount; i++, p += 12) {
        out->boxes[i].x = get16(p);
        out->boxes[i].y = get16(p + 2);
        out->boxes[i].w = get16(p + 4);
        out->boxes[i].h = get16(p + 6);
        out->boxes[i].get = get32(p + 8);
    }

    p = table + 12 + REMAP_KEYS_MAX * 8 + REMAP_BOXES_MAX * 12;
    for(uint32_t i = 0; i < out->touchCount; i++, p += 8) {
        out->touch[i].press = get32(p);
        out->touch[i].x = get16(p + 4);
        out->touch[i].y = get16(p + 6);
    }

    out->stickCount = 0;
    if(v2) {
        out->stickCount = table[CFG_STICKS - 4] > REMAP_STICKS_MAX ? REMAP_STICKS_MAX : table[CFG_STICKS - 4];
        p = table + CFG_STICKS;
        for(uint32_t i = 0; i < out->stickCount; i++, p += 8) {
            out->sticks[i].press = get32(p);
            out->sticks[i].x = (int16_t) get16(p + 4);
            out->sticks[i].y = (int16_t) get16(p + 6);
        }
    }

    return true;
}

bool remap_table_parse(const uint8_t* table, size_t size, remap_config* out) {
    remap_config_init(out);
    if(!table_parse(table, size, REMAP_KEYS_HID, out)) {
        remap_config_init(out);
        return false;
    }

    return true;
}

bool remap_ir_table_parse(const uint8_t* table, size_t size, remap_config* out) {
    return table_parse(table, size, REMAP_KEYS_IR, out);
}

bool remap_game_file_build(const remap_config* c, uint8_t* out) {
    return remap_table_build(c, out) && remap_ir_table_build(c, out + REMAP_CFG_SIZE);
}

bool remap_game_file_parse(const uint8_t* data, size_t size, remap_config* out) {
    // Version 1: 300 bytes (HID's table) or 600 (both); version 2: 864.
    size_t table = size == REMAP_GAME_FILE_SIZE ? REMAP_CFG_SIZE : REMAP_CFG_V1_SIZE;
    if(size != REMAP_CFG_V1_SIZE && size != 2 * REMAP_CFG_V1_SIZE && size != REMAP_GAME_FILE_SIZE) {
        remap_config_init(out);
        return false;
    }

    if(!remap_table_parse(data, table, out)) {
        return false;
    }

    if(size >= 2 * table && !remap_ir_table_parse(data + table, table, out)) {
        remap_config_init(out);
        return false;
    }

    return true;
}

// ---- the patches ----

static uint8_t* ips_record(uint8_t* p, uint32_t addr, const uint8_t* data, uint16_t size) {
    uint32_t offset = addr - REMAP_TEXT_BASE;
    p[0] = (uint8_t) (offset >> 16);
    p[1] = (uint8_t) (offset >> 8);
    p[2] = (uint8_t) offset;
    p[3] = (uint8_t) (size >> 8);
    p[4] = (uint8_t) size;
    memcpy(p + 5, data, size);
    return p + 5 + size;
}

// The ARM "bl" at `from` to `to`.
static uint32_t remap_bl(uint32_t from, uint32_t to) {
    return 0xEB000000u | (((to - (from + 8)) >> 2) & 0x00FFFFFFu);
}

// A call from ARM code to a Thumb function (the IR hook's C-Stick entry).
static uint32_t remap_blx(uint32_t from, uint32_t to) {
    uint32_t offset = to - (from + 8);
    return 0xFA000000u | ((offset & 2) << 23) | ((offset >> 2) & 0x00FFFFFFu);
}

static uint32_t remap_b(uint32_t from, uint32_t to) {
    return 0xEA000000u | (((to - (from + 8)) >> 2) & 0x00FFFFFFu);
}

size_t remap_ips_build(const remap_config* c, const uint8_t* hook, size_t hookSize, uint32_t commandEntry, uint8_t* out, size_t max) {
    uint8_t table[REMAP_CFG_SIZE];
    if(hookSize == 0 || hookSize > REMAP_HOOK_ROOM || max < REMAP_IPS_MAX || !remap_table_build(c, table)
       || commandEntry < REMAP_HOOK_ADDR || commandEntry >= REMAP_HOOK_ADDR + hookSize) {
        return 0;
    }

    uint8_t call[4];
    uint8_t command[4];
    put32(call, remap_bl(REMAP_CALL_SITE, REMAP_HOOK_ADDR));
    put32(command, remap_b(REMAP_COMMAND_SITE, commandEntry));

    uint8_t* o = out;
    memcpy(o, "PATCH", 5);
    o += 5;
    o = ips_record(o, REMAP_CALL_SITE, call, sizeof(call));
    o = ips_record(o, REMAP_COMMAND_SITE, command, sizeof(command));
    o = ips_record(o, REMAP_HOOK_ADDR, hook, (uint16_t) hookSize);
    o = ips_record(o, REMAP_CFG_ADDR, table, sizeof(table));
    memcpy(o, "EOF", 3);
    o += 3;
    return (size_t) (o - out);
}

// The emulated Circle Pad Pro's period with no new packet from the hardware (Receive with r1 = 2, 0x105604; the hardware
// sends nothing while ZL, ZR and the C-Stick stay as they are) sent the last packet again without the rules: a rule from
// one of HID's buttons only acted while ZL, ZR or the C-Stick were in use. That period now goes the way of a new packet,
// through the hook (0x105724), with the last packet again: its buttons as read (kept at 0x1140AB) and its C-Stick as read
// (the hook keeps it in the ring slot's spare bytes 6-7, 0x1140B2), not as the rules left them.
// - At 0x105604 (68 bytes): `mov r0, #2; strb r0, [r7]` (r7 = 0x113330, the module's "neutral packet" flag, 2: the
//   period's again), `b 0x105688`; then, from the flag's test, the last packet (slot 0, 0x1140AC) if it is one (0x81 ...
//   0xFF), else the neutral packet: `ldrb r2, [r4, #4]; tst r2, #0x80; beq 0x1056E0; ldrb r2, [r4, #8]; cmp r2, #0xFF;
//   bne 0x1056E0; ldr r0, [r4, #4]; str r0, [sp, #0x60]; strb r2, [sp, #0x64]; ldrb r0, [r4, #3]; strb r0, [sp, #0x61];
//   ldrh r0, [r4, #0xA]; strh r0, [sp, #0x62]; b 0x105724`.
// - At 0x1056CC (88 bytes), the flag's test: `ldrb r0, [r7]; cmp r0, #1; blo 0x105704 (the hardware); strb r9, [r7] (0);
//   bhi 0x105610 (the period's again)`, the module's neutral packet as it was (0x81, the buttons, 0x80, 0x80, 0xFF;
//   `b 0x105724`), then its hardware read moved up a word (a `nop` dropped): `ldr r0, =0x114134; add r1, sp, #0x60;
//   bl 0x1086E4; lsrs r0, r0, #31; beq 0x105724`, the same read again (`bl 0x1086E4` ends at 0x105720).
static const uint8_t remap_ir_cpp_idle[REMAP_IR_CPP_IDLE_SIZE] = {
    0x02, 0x00, 0xA0, 0xE3, 0x00, 0x00, 0xC7, 0xE5, 0x1D, 0x00, 0x00, 0xEA,
    0x04, 0x20, 0xD4, 0xE5, 0x80, 0x00, 0x12, 0xE3, 0x30, 0x00, 0x00, 0x0A,
    0x08, 0x20, 0xD4, 0xE5, 0xFF, 0x00, 0x52, 0xE3, 0x2D, 0x00, 0x00, 0x1A,
    0x04, 0x00, 0x94, 0xE5, 0x60, 0x00, 0x8D, 0xE5, 0x64, 0x20, 0xCD, 0xE5,
    0x03, 0x00, 0xD4, 0xE5, 0x61, 0x00, 0xCD, 0xE5, 0xBA, 0x00, 0xD4, 0xE1,
    0xB2, 0x06, 0xCD, 0xE1, 0x36, 0x00, 0x00, 0xEA,
};
static const uint8_t remap_ir_cpp_read[REMAP_IR_CPP_READ_SIZE] = {
    0x00, 0x00, 0xD7, 0xE5, 0x01, 0x00, 0x50, 0xE3, 0x0A, 0x00, 0x00, 0x3A,
    0x00, 0x90, 0xC7, 0xE5, 0xCB, 0xFF, 0xFF, 0x8A, 0x81, 0x00, 0xA0, 0xE3,
    0x60, 0x00, 0xCD, 0xE5, 0x03, 0x10, 0xD4, 0xE5, 0xFF, 0x00, 0xA0, 0xE3,
    0x64, 0x00, 0xCD, 0xE5, 0x61, 0x10, 0xCD, 0xE5, 0x62, 0xB0, 0xCD, 0xE5,
    0x63, 0xB0, 0xCD, 0xE5, 0x07, 0x00, 0x00, 0xEA, 0xE0, 0x01, 0x9F, 0xE5,
    0x60, 0x10, 0x8D, 0xE2, 0xF4, 0x0B, 0x00, 0xEB, 0xA0, 0x0F, 0xB0, 0xE1,
    0x02, 0x00, 0x00, 0x0A, 0xCC, 0x01, 0x9F, 0xE5, 0x60, 0x10, 0x8D, 0xE2,
    0xEF, 0x0B, 0x00, 0xEB,
};

static bool remap_in_hook(uint32_t entry, size_t hookSize) {
    return entry >= REMAP_IR_HOOK_ADDR && entry < REMAP_IR_HOOK_ADDR + hookSize;
}

size_t remap_ir_ips_build(const remap_config* c, const uint8_t* hook, size_t hookSize, uint32_t keysEntry, uint32_t cstickEntry,
                          uint32_t initGate, uint32_t shutdownGate, uint32_t exitEntry, uint32_t cppConnect, uint32_t cppEntry, uint8_t* out,
                          size_t max) {
    uint8_t table[REMAP_CFG_SIZE];
    if(hookSize == 0 || hookSize > REMAP_IR_HOOK_ROOM || max < REMAP_IR_IPS_MAX || !remap_ir_table_build(c, table)
       || !remap_in_hook(keysEntry, hookSize) || !remap_in_hook(cstickEntry, hookSize) || !remap_in_hook(initGate, hookSize)
       || !remap_in_hook(shutdownGate, hookSize) || !remap_in_hook(exitEntry, hookSize) || !remap_in_hook(cppConnect, hookSize)
       || !remap_in_hook(cppEntry, hookSize)) {
        return 0;
    }

    static const uint32_t sites[7] = {REMAP_IR_KEYS_SITE, REMAP_IR_CSTICK_SITE, REMAP_IR_INIT_SITE, REMAP_IR_SHUTDOWN_SITE,
                                      REMAP_IR_EXIT_SITE, REMAP_IR_CPP_CONNECT_SITE, REMAP_IR_CPP_KEYS_SITE};
    const uint32_t targets[7] = {keysEntry, cstickEntry, initGate, shutdownGate, exitEntry, cppConnect, cppEntry};

    uint8_t* o = out;
    memcpy(o, "PATCH", 5);
    o += 5;
    for(int i = 0; i < 7; i++) {
        uint8_t call[4];
        put32(call, sites[i] == REMAP_IR_CSTICK_SITE ? remap_blx(sites[i], targets[i]) : remap_bl(sites[i], targets[i]));
        o = ips_record(o, sites[i], call, sizeof(call));
    }

    o = ips_record(o, REMAP_IR_CPP_IDLE_SITE, remap_ir_cpp_idle, sizeof(remap_ir_cpp_idle));
    o = ips_record(o, REMAP_IR_CPP_READ_SITE, remap_ir_cpp_read, sizeof(remap_ir_cpp_read));
    o = ips_record(o, REMAP_IR_HOOK_ADDR, hook, (uint16_t) hookSize);
    o = ips_record(o, REMAP_IR_CFG_ADDR, table, sizeof(table));
    memcpy(o, "EOF", 3);
    o += 3;
    return (size_t) (o - out);
}

// The records of a patch, up to `max`; -1 when it is not an IPS patch (or a damaged one).
typedef struct {
    uint32_t addr;
    uint16_t length;
    const uint8_t* body;
} ips_rec;

static int ips_records(const uint8_t* data, size_t size, ips_rec* out, int max) {
    if(size < 8 || memcmp(data, "PATCH", 5) != 0) {
        return -1;
    }

    int count = 0;
    size_t pos = 5;
    for(;;) {
        if(pos + 3 <= size && memcmp(data + pos, "EOF", 3) == 0) {
            return count;
        }

        if(pos + 5 > size || count >= max) {
            return -1;
        }

        uint32_t addr = REMAP_TEXT_BASE + ((uint32_t) data[pos] << 16 | (uint32_t) data[pos + 1] << 8 | data[pos + 2]);
        uint16_t length = (uint16_t) (data[pos + 3] << 8 | data[pos + 4]);
        if(length == 0 || pos + 5 + length > size) {
            return -1;   // RLE records (length 0) are never NSA's.
        }

        out[count++] = (ips_rec) {addr, length, data + pos + 5};
        pos += 5 + length;
    }
}

bool remap_ips_parse(const uint8_t* data, size_t size, const uint8_t* hook, size_t hookSize, uint32_t commandEntry, remap_config* out,
                     bool* hookCurrent) {
    remap_config_init(out);
    if(hookCurrent != NULL) {
        *hookCurrent = false;
    }

    ips_rec recs[8];
    int count = ips_records(data, size, recs, 8);
    if(count < 0) {
        return false;
    }

    bool call = false;
    bool current = false;
    bool command = false;   // the patches before 2026-11-28 have no command (then written again)
    bool v1 = false;
    const uint8_t* table = NULL;
    size_t tableSize = 0;
    for(int i = 0; i < count; i++) {
        const ips_rec* r = &recs[i];
        if(r->addr == REMAP_CALL_SITE && r->length == 4) {
            call = get32(r->body) == remap_bl(REMAP_CALL_SITE, REMAP_HOOK_ADDR);
        } else if(r->addr == REMAP_COMMAND_SITE && r->length == 4) {
            command = get32(r->body) == remap_b(REMAP_COMMAND_SITE, commandEntry);
        } else if(r->addr == REMAP_HOOK_ADDR) {
            current = hook != NULL && r->length == hookSize && memcmp(r->body, hook, hookSize) == 0;
        } else if((r->addr == REMAP_CFG_ADDR || r->addr == REMAP_CFG_ADDR_V1) && (r->length == REMAP_CFG_SIZE || r->length == REMAP_CFG_V1_SIZE)) {
            table = r->body;
            tableSize = r->length;
            v1 = r->addr == REMAP_CFG_ADDR_V1 || r->length != REMAP_CFG_SIZE;   // an older patch: written again today's way
        } else {
            return false;   // Something NSA does not write: not its patch.
        }
    }

    if(!call || table == NULL || !remap_table_parse(table, tableSize, out)) {
        remap_config_init(out);
        return false;
    }

    if(hookCurrent != NULL) {
        *hookCurrent = current && command && !v1;
    }

    return true;
}

bool remap_ir_ips_parse(const uint8_t* data, size_t size, const uint8_t* hook, size_t hookSize, uint32_t keysEntry, uint32_t cstickEntry,
                        uint32_t initGate, uint32_t shutdownGate, uint32_t exitEntry, uint32_t cppConnect, uint32_t cppEntry, remap_config* out,
                        bool* hookCurrent) {
    if(hookCurrent != NULL) {
        *hookCurrent = false;
    }

    ips_rec recs[13];
    int count = ips_records(data, size, recs, 13);
    if(count < 0) {
        return false;
    }

    bool keysCall = false;
    bool cstickCall = false;
    bool oldStart = false;
    bool gates = true;
    int gateCount = 0;
    bool current = false;
    bool currentCalls = true;
    bool idle = false;
    bool read = false;
    const uint8_t* table = NULL;
    size_t tableSize = 0;
    for(int i = 0; i < count; i++) {
        const ips_rec* r = &recs[i];
        if(r->addr == REMAP_IR_KEYS_SITE && r->length == 4) {
            // A call into NSA's hook area: NSA's, even from another version of the hook (then written again).
            uint32_t word = get32(r->body);
            keysCall = (word & 0xFF000000u) == 0xEB000000u;
            currentCalls = currentCalls && word == remap_bl(REMAP_IR_KEYS_SITE, keysEntry);
        } else if(r->addr == REMAP_IR_CSTICK_SITE && r->length == 4) {
            uint32_t word = get32(r->body);
            cstickCall = (word & 0xFF000000u) == 0xEB000000u || (word & 0xFE000000u) == 0xFA000000u;   // bl (older), blx
            currentCalls = currentCalls && word == remap_blx(REMAP_IR_CSTICK_SITE, cstickEntry);
        } else if(r->addr == REMAP_IR_START_SITE && r->length == 4) {
            oldStart = true;   // NSA 1.1.4's start (it kept the hardware on: the Circle Pad Pro's emulation failed)
        } else if(r->addr == REMAP_IR_INIT_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_INIT_SITE, initGate);
            gateCount++;
        } else if(r->addr == REMAP_IR_SHUTDOWN_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_SHUTDOWN_SITE, shutdownGate);
            gateCount++;
        } else if(r->addr == REMAP_IR_EXIT_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_EXIT_SITE, exitEntry);
            gateCount++;
        } else if(r->addr == REMAP_IR_CPP_CONNECT_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_CPP_CONNECT_SITE, cppConnect);
            gateCount++;
        } else if(r->addr == REMAP_IR_CPP_KEYS_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_CPP_KEYS_SITE, cppEntry);
            gateCount++;
        } else if(r->addr == REMAP_IR_CPP_IDLE_SITE) {
            // NSA's, of this version or an older one (12 bytes: the neutral packet, the C-Stick centred while held still).
            idle = r->length == REMAP_IR_CPP_IDLE_SIZE && memcmp(r->body, remap_ir_cpp_idle, REMAP_IR_CPP_IDLE_SIZE) == 0;
        } else if(r->addr == REMAP_IR_CPP_READ_SITE) {
            read = r->length == REMAP_IR_CPP_READ_SIZE && memcmp(r->body, remap_ir_cpp_read, REMAP_IR_CPP_READ_SIZE) == 0;
        } else if(r->addr == REMAP_IR_HOOK_ADDR) {
            current = hook != NULL && r->length == hookSize && memcmp(r->body, hook, hookSize) == 0;
        } else if(r->addr == REMAP_IR_CFG_ADDR && (r->length == REMAP_CFG_SIZE || r->length == REMAP_CFG_V1_SIZE)) {
            table = r->body;
            tableSize = r->length;
        } else {
            return false;   // Something NSA does not write (Rehid's IR patch, for one): not NSA's.
        }
    }

    if(!keysCall || !cstickCall || table == NULL) {
        return false;
    }

    remap_config before = *out;
    if(!remap_ir_table_parse(table, tableSize, out)) {
        *out = before;
        return false;
    }

    if(hookCurrent != NULL) {
        *hookCurrent = current && currentCalls && !oldStart && gates && gateCount == 5 && idle && read && tableSize == REMAP_CFG_SIZE;
    }

    return true;
}
