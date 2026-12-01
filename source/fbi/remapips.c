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
           && config->stick == REMAP_STICK_NONE && config->cdeadzone == 0;
}

bool remap_config_uses_ir(const remap_config* config) {
    if(config->cdeadzone != 0) {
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
    put16(table + 6, hid ? c->deadzone : c->cdeadzone);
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
    uint16_t deadzone = get16(table + 6) > REMAP_DEADZONE_MAX ? 0 : get16(table + 6);
    if(hid) {
        out->deadzone = (uint8_t) deadzone;
        out->stick = table[11] > REMAP_STICK_SWAP ? REMAP_STICK_NONE : table[11];
    } else {
        out->cdeadzone = (uint8_t) deadzone;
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

size_t remap_ir_ips_build(const remap_config* c, const uint8_t* hook, size_t hookSize, uint32_t keysEntry, uint32_t cstickEntry,
                          uint32_t startEntry, uint32_t initGate, uint32_t shutdownGate, uint32_t exitEntry, uint8_t* out, size_t max) {
    uint8_t table[REMAP_CFG_SIZE];
    if(hookSize == 0 || hookSize > REMAP_IR_HOOK_ROOM || max < REMAP_IR_IPS_MAX || !remap_ir_table_build(c, table)
       || keysEntry < REMAP_IR_HOOK_ADDR || keysEntry >= REMAP_IR_HOOK_ADDR + hookSize || cstickEntry < REMAP_IR_HOOK_ADDR
       || cstickEntry >= REMAP_IR_HOOK_ADDR + hookSize || startEntry < REMAP_IR_HOOK_ADDR || startEntry >= REMAP_IR_HOOK_ADDR + hookSize
       || initGate < REMAP_IR_HOOK_ADDR || initGate >= REMAP_IR_HOOK_ADDR + hookSize || shutdownGate < REMAP_IR_HOOK_ADDR
       || shutdownGate >= REMAP_IR_HOOK_ADDR + hookSize || exitEntry < REMAP_IR_HOOK_ADDR || exitEntry >= REMAP_IR_HOOK_ADDR + hookSize) {
        return 0;
    }

    uint8_t keysCall[4];
    uint8_t cstickCall[4];
    uint8_t startCall[4];
    uint8_t initJump[4];
    uint8_t shutdownJump[4];
    uint8_t exitCall[4];
    put32(keysCall, remap_bl(REMAP_IR_KEYS_SITE, keysEntry));
    put32(cstickCall, remap_bl(REMAP_IR_CSTICK_SITE, cstickEntry));
    put32(startCall, remap_bl(REMAP_IR_START_SITE, startEntry));
    put32(initJump, remap_bl(REMAP_IR_INIT_SITE, initGate));
    put32(shutdownJump, remap_bl(REMAP_IR_SHUTDOWN_SITE, shutdownGate));
    put32(exitCall, remap_bl(REMAP_IR_EXIT_SITE, exitEntry));

    uint8_t* o = out;
    memcpy(o, "PATCH", 5);
    o += 5;
    o = ips_record(o, REMAP_IR_KEYS_SITE, keysCall, sizeof(keysCall));
    o = ips_record(o, REMAP_IR_CSTICK_SITE, cstickCall, sizeof(cstickCall));
    o = ips_record(o, REMAP_IR_START_SITE, startCall, sizeof(startCall));
    o = ips_record(o, REMAP_IR_INIT_SITE, initJump, sizeof(initJump));
    o = ips_record(o, REMAP_IR_SHUTDOWN_SITE, shutdownJump, sizeof(shutdownJump));
    o = ips_record(o, REMAP_IR_EXIT_SITE, exitCall, sizeof(exitCall));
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
                        uint32_t startEntry, uint32_t initGate, uint32_t shutdownGate, uint32_t exitEntry, remap_config* out,
                        bool* hookCurrent) {
    if(hookCurrent != NULL) {
        *hookCurrent = false;
    }

    ips_rec recs[9];
    int count = ips_records(data, size, recs, 9);
    if(count < 0) {
        return false;
    }

    bool keysCall = false;
    bool cstickCall = false;
    bool startCall = false;
    bool gates = true;
    int gateCount = 0;
    bool current = false;
    bool currentCalls = true;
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
            cstickCall = (word & 0xFF000000u) == 0xEB000000u;
            currentCalls = currentCalls && word == remap_bl(REMAP_IR_CSTICK_SITE, cstickEntry);
        } else if(r->addr == REMAP_IR_START_SITE && r->length == 4) {
            startCall = get32(r->body) == remap_bl(REMAP_IR_START_SITE, startEntry);
        } else if(r->addr == REMAP_IR_INIT_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_INIT_SITE, initGate);
            gateCount++;
        } else if(r->addr == REMAP_IR_SHUTDOWN_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_SHUTDOWN_SITE, shutdownGate);
            gateCount++;
        } else if(r->addr == REMAP_IR_EXIT_SITE && r->length == 4) {
            gates = gates && get32(r->body) == remap_bl(REMAP_IR_EXIT_SITE, exitEntry);
            gateCount++;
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
        *hookCurrent = current && currentCalls && startCall && gates && gateCount == 3 && tableSize == REMAP_CFG_SIZE;
    }

    return true;
}
