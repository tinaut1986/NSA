// NSA's patch of the console's HID module (remapips.c): building it, reading it back, and refusing what is not NSA's.
// data/remap_2ds_test.ips is the first patch, tried on the owner's 2DS on 2026-11-27 (every check passed; the table was
// at 0x109C00 then): it must still read, flagged to be written again, and today's patch must hold the same table.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../source/fbi/remapips.h"
#include "../source/fbi/remaphook.h"

static int failures = 0;

#define CHECK(cond) do { if(!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while(0)

static uint8_t* read_all(const char* path, size_t* size) {
    FILE* f = fopen(path, "rb");
    if(f == NULL) {
        return NULL;
    }

    uint8_t* data = malloc(65536);
    *size = fread(data, 1, 65536, f);
    fclose(f);
    return data;
}

// The configuration of the console test: A <-> B, X + Y -> R, dead zone 40, the top left corner presses START, SELECT
// touches the centre, Circle Pad and D-Pad swapped. Rules in another order than the file's, to check the sorting.
static void console_config(remap_config* c) {
    remap_config_init(c);
    c->keys[c->keyCount++] = (remap_key) {REMAP_KEY_A, REMAP_KEY_B, 0};
    c->keys[c->keyCount++] = (remap_key) {REMAP_KEY_B, REMAP_KEY_A, 0};
    c->keys[c->keyCount++] = (remap_key) {REMAP_KEY_X | REMAP_KEY_Y, REMAP_KEY_R, 0};
    c->boxes[c->boxCount++] = (remap_box) {REMAP_KEY_START, 0, 0, 50, 50};
    c->touch[c->touchCount++] = (remap_touch) {REMAP_KEY_SELECT, 160, 120};
    c->deadzone = 40;
    c->stick = REMAP_STICK_SWAP;
}

static bool same_config(const remap_config* a, const remap_config* b) {
    if(a->keyCount != b->keyCount || a->stickCount != b->stickCount) {
        return false;
    }

    for(uint32_t i = 0; i < a->keyCount; i++) {   // field by field: remap_key has padding
        if(a->keys[i].press != b->keys[i].press || a->keys[i].get != b->keys[i].get || a->keys[i].turbo != b->keys[i].turbo) {
            return false;
        }
    }

    for(uint32_t i = 0; i < a->stickCount; i++) {
        if(a->sticks[i].press != b->sticks[i].press || a->sticks[i].x != b->sticks[i].x || a->sticks[i].y != b->sticks[i].y) {
            return false;
        }
    }

    return a->touchCount == b->touchCount && a->boxCount == b->boxCount && a->deadzone == b->deadzone && a->stick == b->stick
           && memcmp(a->touch, b->touch, sizeof(a->touch[0]) * a->touchCount) == 0
           && memcmp(a->boxes, b->boxes, sizeof(a->boxes[0]) * a->boxCount) == 0;
}

static void test_console_patch(void) {
    size_t firstSize = 0;
    uint8_t* first = read_all("data/remap_2ds_test.ips", &firstSize);
    CHECK(first != NULL);
    if(first == NULL) {
        return;
    }

    // The first patch: still NSA's, its hook to be replaced.
    remap_config old;
    bool current = true;
    CHECK(remap_ips_parse(first, firstSize, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &old, &current));
    CHECK(!current);
    CHECK(old.keyCount == 3 && old.keys[0].press == (REMAP_KEY_X | REMAP_KEY_Y) && old.keys[0].get == REMAP_KEY_R);
    CHECK(old.boxCount == 1 && old.touchCount == 1 && old.deadzone == 40 && old.stick == REMAP_STICK_SWAP);

    // Today's patch of the same configuration: the call, the hook, the table at 0x10B300 (the same 300 bytes).
    remap_config c;
    console_config(&c);
    uint8_t out[REMAP_IPS_MAX];
    size_t size = remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, out, sizeof(out));
    CHECK(size == 5 + 2 * (5 + 4) + (5 + REMAP_HOOK_SIZE) + (5 + REMAP_CFG_SIZE) + 3);
    CHECK(memcmp(out, first, 5 + 5 + 4) == 0);   // "PATCH" and the redirected call
    // Then the unknown commands' branch: b from 0x103664 to the hook's command entry.
    CHECK(out[14] == 0x00 && out[15] == 0x36 && out[16] == 0x64 && out[17] == 0x00 && out[18] == 0x04);
    uint32_t branch = out[19] | out[20] << 8 | out[21] << 16 | (uint32_t) out[22] << 24;
    CHECK(branch == (0xEA000000u | (((REMAP_HID_COMMAND_ENTRY - (REMAP_COMMAND_SITE + 8)) >> 2) & 0xFFFFFF)));
    const uint8_t* table = out + 5 + 9 + 9 + 5 + REMAP_HOOK_SIZE;
    CHECK(table[0] == 0x00 && table[1] == 0xB3 && table[2] == 0x00 && table[3] == 0x01 && table[4] == 0xB0);   // 0x00B300, 432 bytes
    // Version 2: the first 300 bytes are the first patch's table (but for the version), then nothing used.
    const uint8_t* firstTable = first + firstSize - 3 - REMAP_CFG_V1_SIZE;
    CHECK(table[5 + 4] == 2 && firstTable[4] == 1);
    CHECK(memcmp(table + 5, firstTable, 4) == 0 && memcmp(table + 5 + 6, firstTable + 6, REMAP_CFG_V1_SIZE - 6) == 0);
    for(uint32_t i = REMAP_CFG_V1_SIZE; i < REMAP_CFG_SIZE; i++) {
        CHECK(table[5 + i] == 0);
    }

    remap_config back;
    CHECK(remap_ips_parse(out, size, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &back, &current));
    CHECK(current);
    CHECK(same_config(&back, &old));

    // A game's own file: the table alone, read back the same.
    uint8_t file[REMAP_CFG_SIZE];
    CHECK(remap_table_build(&c, file));
    CHECK(memcmp(file, table + 5, REMAP_CFG_SIZE) == 0);
    remap_config game;
    CHECK(remap_table_parse(file, sizeof(file), &game));
    CHECK(same_config(&game, &old));
    CHECK(!remap_table_parse(file, sizeof(file) - 1, &game));
    file[0] ^= 1;
    CHECK(!remap_table_parse(file, sizeof(file), &game));

    // An older hook: still NSA's patch, flagged to be written again.
    uint8_t older[REMAP_HOOK_SIZE];
    memcpy(older, remap_hook_code, sizeof(older));
    older[100] ^= 1;
    CHECK(remap_ips_parse(out, size, older, sizeof(older), REMAP_HID_COMMAND_ENTRY, &back, &current));
    CHECK(!current);
    // A command entry elsewhere (another hook): the same.
    CHECK(remap_ips_parse(out, size, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY + 4, &back, &current));
    CHECK(!current);
    // A command entry outside the hook: no patch.
    CHECK(remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HOOK_ADDR + REMAP_HOOK_SIZE, out, sizeof(out)) == 0);
    free(first);
}

static void test_limits(void) {
    remap_config c;
    uint8_t out[REMAP_IPS_MAX];
    const char* why = NULL;

    remap_config_init(&c);
    CHECK(remap_config_empty(&c));
    CHECK(remap_config_valid(&c, &why) && why == NULL);
    CHECK(remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, out, sizeof(out)) > 0);

    c.keyCount = REMAP_KEYS_MAX + 1;
    CHECK(!remap_config_valid(&c, &why) && why != NULL);
    CHECK(remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, out, sizeof(out)) == 0);

    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {0x4000, REMAP_KEY_A, 0};   // ZL -> A: across the two modules, allowed
    CHECK(remap_config_valid(&c, NULL));
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {0x10000, REMAP_KEY_A, 0};  // a bit no button has
    CHECK(!remap_config_valid(&c, NULL));
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {0, REMAP_KEY_A, 0};        // nothing pressed
    CHECK(!remap_config_valid(&c, NULL));
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_A, 0, 0};        // a button that gives nothing: allowed
    CHECK(remap_config_valid(&c, NULL));

    remap_config_init(&c);
    c.boxes[c.boxCount++] = (remap_box) {REMAP_KEY_A, 300, 0, 21, 10};   // past the right edge
    CHECK(!remap_config_valid(&c, NULL));
    remap_config_init(&c);
    c.touch[c.touchCount++] = (remap_touch) {REMAP_KEY_A, 320, 0};
    CHECK(!remap_config_valid(&c, NULL));
    remap_config_init(&c);
    c.deadzone = REMAP_DEADZONE_MAX + 1;
    CHECK(!remap_config_valid(&c, NULL));
    remap_config_init(&c);
    c.stick = 4;
    CHECK(!remap_config_valid(&c, NULL));

    // Room and hook size.
    remap_config_init(&c);
    CHECK(remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, out, REMAP_IPS_MAX - 1) == 0);
    CHECK(remap_ips_build(&c, remap_hook_code, REMAP_HOOK_ROOM + 1, REMAP_HID_COMMAND_ENTRY, out, sizeof(out)) == 0);
    CHECK(REMAP_HOOK_SIZE <= REMAP_HOOK_ROOM);
}

static void test_not_ours(void) {
    remap_config c;
    bool current = true;
    uint8_t out[REMAP_IPS_MAX];

    CHECK(!remap_ips_parse((const uint8_t*) "PATCHEOF", 8, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &c, &current));
    CHECK(!current);
    CHECK(!remap_ips_parse((const uint8_t*) "garbage!", 8, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &c, NULL));

    // Someone else's patch of HID: a record NSA never writes.
    const uint8_t other[] = {'P', 'A', 'T', 'C', 'H', 0x00, 0x10, 0x00, 0x00, 0x02, 0xAA, 0xBB, 'E', 'O', 'F'};
    CHECK(!remap_ips_parse(other, sizeof(other), remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &c, NULL));

    // NSA's patch cut short, or with a damaged table.
    remap_config_init(&c);
    size_t size = remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, out, sizeof(out));
    CHECK(size > 0);
    CHECK(!remap_ips_parse(out, size - 10, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &c, NULL));
    out[size - 3 - REMAP_CFG_SIZE] ^= 0xFF;   // the table's magic
    CHECK(!remap_ips_parse(out, size, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &c, NULL));
}

// ZL, ZR and the C-Stick: the IR module's rules, its own patch and table, and the two tables of a game's file.
static void test_ir(void) {
    remap_config c;
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_A, REMAP_KEY_B, 0};                  // HID's
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_ZL, REMAP_KEY_ZR, 0};                // IR's
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_CSTICK_UP, REMAP_KEY_ZL, 0};         // IR's
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_ZL | REMAP_KEY_ZR, REMAP_KEY_CSTICK_LEFT, 0};   // IR's combo
    c.deadzone = 20;
    c.cdeadzone = 30;
    const char* why = NULL;
    CHECK(remap_config_valid(&c, &why));
    CHECK(remap_config_uses_ir(&c));

    // Both tables hold every rule, combos first; the dead zones are each module's.
    uint8_t hid[REMAP_CFG_SIZE];
    uint8_t ir[REMAP_CFG_SIZE];
    CHECK(remap_table_build(&c, hid));
    CHECK(remap_ir_table_build(&c, ir));
    CHECK(hid[8] == 4 && hid[6] == 20);
    CHECK(ir[8] == 4 && ir[6] == 30 && ir[9] == 0 && ir[10] == 0 && ir[11] == 0);
    CHECK(memcmp(hid + 12, ir + 12, 4 * 8) == 0);
    CHECK(hid[12] == 0x00 && hid[13] == 0xC0);
    CHECK(ir[12] == 0x00 && ir[13] == 0xC0);   // the combo ZL+ZR (0xC000) first: bytes 00 C0

    // The patches, read back into one configuration.
    uint8_t hidPatch[REMAP_IPS_MAX];
    uint8_t irPatch[REMAP_IR_IPS_MAX];
    size_t hidSize = remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, hidPatch, sizeof(hidPatch));
    size_t irSize = remap_ir_ips_build(&c, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, irPatch, sizeof(irPatch));
    CHECK(hidSize > 0 && irSize == 5 + 7 * 9 + 5 + REMAP_IR_CPP_IDLE_SIZE + 5 + REMAP_IR_CPP_READ_SIZE + 5 + REMAP_IR_HOOK_SIZE + 5 + REMAP_CFG_SIZE + 3);
    // The two calls: bl from 0x1048EC to the keys entry, from 0x104A88 to the C-Stick's.
    uint32_t keysCall = irPatch[5 + 5] | irPatch[5 + 6] << 8 | irPatch[5 + 7] << 16 | (uint32_t) irPatch[5 + 8] << 24;
    CHECK(keysCall == (0xEB000000u | (((REMAP_IR_KEYS_ENTRY - (REMAP_IR_KEYS_SITE + 8)) >> 2) & 0xFFFFFF)));
    CHECK(irPatch[5] == 0x00 && irPatch[6] == 0x48 && irPatch[7] == 0xEC);

    remap_config back;
    bool current = false;
    CHECK(remap_ips_parse(hidPatch, hidSize, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &back, &current) && current);
    CHECK(back.keyCount == 4 && back.deadzone == 20);
    CHECK(remap_ir_ips_parse(irPatch, irSize, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, &back, &current));
    CHECK(current);
    CHECK(back.keyCount == 4 && back.cdeadzone == 30);   // the IR's rules are HID's again: read once
    CHECK(back.keys[0].press == (REMAP_KEY_ZL | REMAP_KEY_ZR) && back.keys[0].get == REMAP_KEY_CSTICK_LEFT);

    // Another version of the IR hook (entries elsewhere): still NSA's, to be written again.
    CHECK(remap_ir_ips_parse(irPatch, irSize, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY + 4, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, &back, &current));
    CHECK(!current);

    // The Circle Pad Pro's idle period (0x105604) and its packet's choice (0x1056CC) after the calls; without them (NSA 1.1.5
    // before them), or with the first idle period (12 bytes: the C-Stick centred): NSA's, to be written again.
    const uint8_t* idle = irPatch + 5 + 7 * 9;
    CHECK(idle[0] == 0x00 && idle[1] == 0x56 && idle[2] == 0x04 && idle[3] == 0 && idle[4] == REMAP_IR_CPP_IDLE_SIZE);
    CHECK(idle[5] == 0x02 && idle[8] == 0xE3 && idle[16] == 0xEA && idle[5 + REMAP_IR_CPP_IDLE_SIZE - 1] == 0xEA);
    const uint8_t* readRec = idle + 5 + REMAP_IR_CPP_IDLE_SIZE;
    CHECK(readRec[0] == 0x00 && readRec[1] == 0x56 && readRec[2] == 0xCC && readRec[3] == 0 && readRec[4] == REMAP_IR_CPP_READ_SIZE);
    CHECK(readRec[5] == 0x00 && readRec[8] == 0xE5 && readRec[5 + REMAP_IR_CPP_READ_SIZE - 1] == 0xEB);
    size_t both = 5 + REMAP_IR_CPP_IDLE_SIZE + 5 + REMAP_IR_CPP_READ_SIZE;
    uint8_t noIdle[REMAP_IR_IPS_MAX];
    memcpy(noIdle, irPatch, 5 + 7 * 9);
    memcpy(noIdle + 5 + 7 * 9, idle + both, irSize - (5 + 7 * 9 + both));
    CHECK(remap_ir_ips_parse(noIdle, irSize - both, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, &back, &current));
    CHECK(!current);
    static const uint8_t firstIdle[5 + 12] = {0x00, 0x56, 0x04, 0x00, 12, 0x01, 0x00, 0xA0, 0xE3, 0x00, 0x00, 0xC7, 0xE5, 0x1D, 0x00, 0x00, 0xEA};
    memcpy(noIdle + 5 + 7 * 9, firstIdle, sizeof(firstIdle));
    memcpy(noIdle + 5 + 7 * 9 + sizeof(firstIdle), idle + both, irSize - (5 + 7 * 9 + both));
    CHECK(remap_ir_ips_parse(noIdle, irSize - both + sizeof(firstIdle), remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, &back, &current));
    CHECK(!current);

    // NSA 1.1.3's (the two calls only): still NSA's, to be written again.
    uint8_t old[REMAP_IR_IPS_MAX + 9];
    memcpy(old, irPatch, 5 + 2 * 9);
    memcpy(old + 5 + 2 * 9, irPatch + 5 + 7 * 9, irSize - (5 + 7 * 9));
    CHECK(remap_ir_ips_parse(old, irSize - 5 * 9, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, &back, &current));
    CHECK(!current);
    // With NSA 1.1.4's start (0x10061C; it kept the hardware on and the Circle Pad Pro's emulation failed): the same.
    const uint8_t start[9] = {0x00, 0x06, 0x1C, 0x00, 0x04, 0x47, 0x42, 0x00, 0xEB};
    memcpy(old, irPatch, 5 + 2 * 9);
    memcpy(old + 5 + 2 * 9, start, 9);
    memcpy(old + 5 + 3 * 9, irPatch + 5 + 2 * 9, irSize - (5 + 2 * 9));
    CHECK(remap_ir_ips_parse(old, irSize + 9, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, &back, &current));
    CHECK(!current);
    // The other calls (bl): Initialize's 0x104208, Shutdown's 0x103FA0, the exit's 0x10097C, the Circle Pad Pro's connection
    // 0x105A24 and packet 0x105724 (file offsets: the address less 0x100000).
    static const uint8_t at[5][3] = {{0x00, 0x42, 0x08}, {0x00, 0x3F, 0xA0}, {0x00, 0x09, 0x7C}, {0x00, 0x5A, 0x24}, {0x00, 0x57, 0x24}};
    for(int k = 0; k < 5; k++) {
        const uint8_t* r = irPatch + 5 + (2 + k) * 9;
        CHECK(memcmp(r, at[k], 3) == 0 && r[3] == 0 && r[4] == 4 && r[8] == 0xEB);
    }

    // Someone else's patch of the IR module (Rehid writes one): records NSA never writes.
    const uint8_t other[] = {'P', 'A', 'T', 'C', 'H', 0x00, 0x23, 0x40, 0x00, 0x04, 0x01, 0x02, 0x03, 0x04, 'E', 'O', 'F'};
    remap_config_init(&back);
    CHECK(!remap_ir_ips_parse(other, sizeof(other), remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE, REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, &back, NULL));
    CHECK(back.keyCount == 0);

    // A game's file: both tables; one of 300 bytes (before ZL and ZR) still reads.
    uint8_t file[REMAP_GAME_FILE_SIZE];
    CHECK(remap_game_file_build(&c, file));
    CHECK(memcmp(file, hid, REMAP_CFG_SIZE) == 0 && memcmp(file + REMAP_CFG_SIZE, ir, REMAP_CFG_SIZE) == 0);
    CHECK(remap_game_file_parse(file, sizeof(file), &back) && back.keyCount == 4 && back.cdeadzone == 30 && back.deadzone == 20);
    // Version 1 files: 300 bytes (HID's table) and 600 (both).
    uint8_t v1[2 * REMAP_CFG_V1_SIZE];
    memcpy(v1, file, REMAP_CFG_V1_SIZE);
    memcpy(v1 + REMAP_CFG_V1_SIZE, file + REMAP_CFG_SIZE, REMAP_CFG_V1_SIZE);
    v1[4] = v1[REMAP_CFG_V1_SIZE + 4] = 1;
    CHECK(remap_game_file_parse(v1, REMAP_CFG_V1_SIZE, &back) && back.keyCount == 4 && back.cdeadzone == 0);
    CHECK(remap_game_file_parse(v1, sizeof(v1), &back) && back.keyCount == 4 && back.cdeadzone == 30);
    CHECK(!remap_game_file_parse(file, REMAP_CFG_SIZE, &back));

    // The first IR patches' tables (the IR's rules only) with the HID's of the time (HID's only): the same union.
    uint8_t oldHid[REMAP_CFG_SIZE];
    uint8_t oldIr[REMAP_CFG_SIZE];
    memcpy(oldHid, hid, sizeof(oldHid));
    memcpy(oldIr, ir, sizeof(oldIr));
    oldHid[8] = 1;
    memcpy(oldHid + 12, hid + 12 + 8, 8);   // A -> B (the rules are combos first: it is the second)
    memmove(oldIr + 12 + 8, oldIr + 12 + 16, 16);
    oldIr[8] = 3;
    remap_config_init(&back);
    CHECK(remap_table_parse(oldHid, sizeof(oldHid), &back) && back.keyCount == 1 && back.keys[0].press == REMAP_KEY_A);
    CHECK(remap_ir_table_parse(oldIr, sizeof(oldIr), &back) && back.keyCount == 4);
    CHECK(!remap_game_file_parse(file, 450, &back));

    // Rules across the two modules: valid, they need the IR's patch; ZL touching the screen is not possible yet.
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_ZL, REMAP_KEY_A, 0};
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_X, REMAP_KEY_ZR, 0};
    CHECK(remap_config_valid(&c, &why) && why == NULL);
    CHECK(remap_config_uses_ir(&c));
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_X, REMAP_KEY_Y, 0};
    CHECK(!remap_config_uses_ir(&c));
    remap_config_init(&c);
    c.touch[c.touchCount++] = (remap_touch) {REMAP_KEY_ZR, 10, 10};   // ZR touches the screen: the IR module hides it
    CHECK(remap_config_valid(&c, NULL) && remap_config_uses_ir(&c));
    remap_config_init(&c);
    c.cdeadzone = REMAP_DEADZONE_MAX + 1;
    CHECK(!remap_config_valid(&c, NULL));
}

// Version 2: turbos (rules of both modules) and buttons that hold the Circle Pad somewhere.
static void test_turbo_sticks(void) {
    remap_config c;
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_A, REMAP_KEY_B, 0};
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_L, REMAP_KEY_A, 10};
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_X | REMAP_KEY_Y, REMAP_KEY_ZR, 30};   // a combo: first in the tables
    c.sticks[c.stickCount++] = (remap_stickpos) {REMAP_KEY_R, -78, 156};
    CHECK(remap_config_valid(&c, NULL));
    CHECK(!remap_config_empty(&c));

    uint8_t hid[REMAP_CFG_SIZE];
    uint8_t ir[REMAP_CFG_SIZE];
    CHECK(remap_table_build(&c, hid) && remap_ir_table_build(&c, ir));
    // Turbos follow the rules' order (the combo first): 268111856 / 60 and / 20.
    uint32_t t0 = hid[300] | hid[301] << 8 | hid[302] << 16 | (uint32_t) hid[303] << 24;
    uint32_t t2 = hid[308] | hid[309] << 8 | hid[310] << 16 | (uint32_t) hid[311] << 24;
    CHECK(t0 == 268111856u / 60 && hid[304] == 0 && t2 == 268111856u / 20);
    CHECK(memcmp(hid + 300, ir + 300, 64) == 0);
    CHECK(hid[364] == 1 && hid[368] == 0x00 && hid[369] == 0x01 && hid[372] == 0xB2 && hid[373] == 0xFF && hid[374] == 156);
    CHECK(memcmp(hid + 364, ir + 364, 12) == 0);   // the IR's table has the sticks too (it hides its keys they take)

    uint8_t file[REMAP_GAME_FILE_SIZE];
    remap_config back;
    CHECK(remap_game_file_build(&c, file) && remap_game_file_parse(file, sizeof(file), &back));
    CHECK(back.keyCount == 3 && back.stickCount == 1);
    CHECK(back.keys[0].turbo == 30 && back.keys[1].turbo == 0 && back.keys[2].turbo == 10);
    CHECK(back.sticks[0].press == REMAP_KEY_R && back.sticks[0].x == -78 && back.sticks[0].y == 156);

    // Every rate reads back as itself.
    for(uint8_t rate = 1; rate <= REMAP_TURBO_MAX; rate++) {
        remap_config one;
        remap_config_init(&one);
        one.keys[one.keyCount++] = (remap_key) {REMAP_KEY_A, REMAP_KEY_A, rate};
        CHECK(remap_table_build(&one, hid) && remap_table_parse(hid, sizeof(hid), &back) && back.keys[0].turbo == rate);
    }

    // Limits.
    c.keys[1].turbo = REMAP_TURBO_MAX + 1;
    CHECK(!remap_config_valid(&c, NULL));
    c.keys[1].turbo = 10;
    c.sticks[0].x = 157;
    CHECK(!remap_config_valid(&c, NULL));
    c.sticks[0].x = 0;
    c.sticks[0].press = REMAP_KEY_ZL;   // ZL may hold the Circle Pad
    CHECK(remap_config_valid(&c, NULL) && remap_config_uses_ir(&c));
    c.sticks[0].press = 0;
    CHECK(!remap_config_valid(&c, NULL));
    c.sticks[0].press = REMAP_KEY_R;
    c.stickCount = REMAP_STICKS_MAX + 1;
    CHECK(!remap_config_valid(&c, NULL));

    // A patch with a version 1 table: read, flagged to be written again.
    remap_config_init(&c);
    c.keys[c.keyCount++] = (remap_key) {REMAP_KEY_A, REMAP_KEY_B, 0};
    uint8_t patch[REMAP_IPS_MAX];
    size_t size = remap_ips_build(&c, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, patch, sizeof(patch));
    CHECK(size > 0);
    size_t at = size - 3 - REMAP_CFG_SIZE;   // the table's body; its record's length just before
    patch[at - 2] = REMAP_CFG_V1_SIZE >> 8;
    patch[at - 1] = REMAP_CFG_V1_SIZE & 0xFF;
    patch[at + 4] = 1;
    memcpy(patch + at + REMAP_CFG_V1_SIZE, "EOF", 3);
    bool current = true;
    CHECK(remap_ips_parse(patch, at + REMAP_CFG_V1_SIZE + 3, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, &back, &current));
    CHECK(!current && back.keyCount == 1 && back.keys[0].get == REMAP_KEY_B);
}

// A stick's full reach (outer): its byte in the tables, the checks, and NSA's copy of the hooks' arithmetic (the same
// cases as tools/hidhook/test_host.c).
static void test_zones(void) {
    remap_config c;
    remap_config_init(&c);
    c.deadzone = 20;
    c.outer = 120;
    c.cdeadzone = 10;
    c.couter = 100;
    CHECK(remap_config_valid(&c, NULL) && !remap_config_empty(&c));
    uint8_t hid[REMAP_CFG_SIZE];
    uint8_t ir[REMAP_CFG_SIZE];
    CHECK(remap_table_build(&c, hid) && remap_ir_table_build(&c, ir));
    CHECK(hid[6] == 20 && hid[7] == 36 && ir[6] == 10 && ir[7] == 56);
    remap_config back;
    remap_config_init(&back);
    CHECK(remap_table_parse(hid, sizeof(hid), &back) && remap_ir_table_parse(ir, sizeof(ir), &back));
    CHECK(back.deadzone == 20 && back.outer == 120 && back.cdeadzone == 10 && back.couter == 100);
    CHECK(remap_config_uses_ir(&back));

    // A full reach inside the dead zone, or at the edge, is refused; read from a table, it is dropped.
    c.outer = 20;
    CHECK(!remap_config_valid(&c, NULL));
    c.outer = REMAP_STICK_RANGE;
    CHECK(!remap_config_valid(&c, NULL));
    c.outer = 0;
    CHECK(remap_config_valid(&c, NULL));
    hid[7] = REMAP_STICK_RANGE - 20;   // outer 20 = the dead zone
    CHECK(remap_table_parse(hid, sizeof(hid), &back) && back.deadzone == 20 && back.outer == 0);

    // Only the full reach of the C-Stick still needs the IR module.
    remap_config_init(&c);
    c.couter = 120;
    CHECK(remap_config_uses_ir(&c) && !remap_config_empty(&c));

    static const struct { uint8_t inner, outer; int16_t x, y, ex, ey; } cases[] = {
        {0, 0, 100, 0, 100, 0}, {20, 0, 10, 0, 0, 0}, {20, 0, 88, 0, 78, 0}, {0, 120, 120, 0, 156, 0}, {0, 120, 140, 0, 156, 0},
        {0, 120, 60, 0, 78, 0}, {20, 120, 70, 0, 78, 0}, {0, 120, 100, 100, 110, 110},
    };
    for(size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int16_t x = cases[i].x;
        int16_t y = cases[i].y;
        remap_stick_apply(&x, &y, cases[i].inner, cases[i].outer);
        CHECK(x == cases[i].ex && y == cases[i].ey);
    }
}

int main(void) {
    test_console_patch();
    test_limits();
    test_not_ours();
    test_ir();
    test_turbo_sticks();
    test_zones();
    if(failures == 0) {
        printf("remapips_test: all passed\n");
    }

    return failures == 0 ? 0 : 1;
}
