// Host test of hook.c's logic: pad_read is faked, the configuration and state live in ordinary memory.
#include <stdio.h>
#include <string.h>

static unsigned char cfg_mem[512];
static unsigned char state_mem[1024];
#define CFG_ADDR   ((unsigned long) cfg_mem)
#define STATE_ADDR ((unsigned long) state_mem)
static unsigned char shared_mem[4096];
#define HID_SHARED_PTR ((u8*) shared_mem)   // HID's shared memory: the diagnostics go there
#define HOOK_HOST
#define section(x) unused
#include "hook.c"
#undef section

// The system, faked: no application runs (HOME Menu), no file on the SD card. Per-game remappings are tried in
// test_emu.py, with the real ARM code.
s32 hook_current_title(u32* low, u32* high) {
    (void) low;
    (void) high;
    return 0;
}

s32 hook_read_file(title_state* t, void* out, u32 size, u32 offset, u32* read) {
    (void) t;
    (void) out;
    (void) size;
    (void) offset;
    *read = 0;
    return -1;
}

static unsigned long long fake_tick = 1;

void hook_ticks(u32* low, u32* high) {
    fake_tick += 1072447;
    *low = (u32) fake_tick;
    *high = (u32) (fake_tick >> 32);
}

// The fake HID: what the hardware "holds" this sample.
static u32 fake_keys;
static s16 seen_x, seen_y;   // circle pad as pad_read received it (after the dead zone)
static u32 fake_prev;

void pad_read(u32* cur, u32* pressed, u32* released, s16* cp) {
    seen_x = cp[0];
    seen_y = cp[1];
    *cur = fake_keys;
    *pressed = fake_keys & ~fake_prev;
    *released = fake_prev & ~fake_keys;
    fake_prev = fake_keys;
}

// HID's direction bits, faked: right/left/up/down past 40.
u32 cpad_dirs(const s16* cp, u32 keys) {
    keys &= ~0xF0000000u;
    keys |= cp[0] > 40 ? 0x10000000u : cp[0] < -40 ? 0x20000000u : 0;
    keys |= cp[1] > 40 ? 0x40000000u : cp[1] < -40 ? 0x80000000u : 0;
    return keys;
}

// The caller's frame: PadEntry at +0 (cur, pressed, released, x, y), touch entry at +16.
typedef struct {
    u32 cur, pressed, released;
    s16 x, y;
    u16 tx, ty;
    u8 touch;
} frame;

static int fails;
#define CHECK(cond) do { if(!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while(0)

static frame sample(u32 keys, s16 x, s16 y, int touch, u16 tx, u16 ty) {
    frame f;
    memset(&f, 0, sizeof(f));
    f.x = x;
    f.y = y;
    f.touch = (u8) touch;
    f.tx = tx;
    f.ty = ty;
    fake_keys = keys;
    hook_pad_read(&f.cur, &f.pressed, &f.released, &f.x);
    return f;
}

#define KA 0x1
#define KB 0x2
#define KSELECT 0x4
#define KSTART 0x8
#define KR 0x100
#define KL 0x200
#define KX 0x400
#define KY 0x800

int main(void) {
    config* c = (config*) cfg_mem;

    // No table: stock behaviour.
    frame f = sample(KA, 50, 0, 0, 0, 0);
    CHECK(f.cur == KA && f.pressed == KA && f.x == 50 && seen_x == 50);

    memset(cfg_mem, 0, sizeof(cfg_mem));
    c->magic = CFG_MAGIC;
    c->version = CFG_VERSION;
    c->deadzone = 40;
    c->nrules = 3;
    c->rules[0] = (rule) {KX | KY, KR};   // combo first
    c->rules[1] = (rule) {KA, KB};        // swap A/B
    c->rules[2] = (rule) {KB, KA};
    c->nt2k = 1;
    c->t2k[0] = (touch2key) {0, 0, 50, 50, KSTART};
    c->nk2t = 1;
    c->k2t[0] = (key2touch) {KSELECT, 160, 120};
    fake_prev = 0;
    memset(state_mem, 0, sizeof(state_mem));

    // Swap: A -> B, then A+B together -> both (no XOR cancelling).
    f = sample(KA, 0, 0, 0, 0, 0);
    CHECK(f.cur == KB && f.pressed == KB && f.released == 0);
    f = sample(KA | KB, 0, 0, 0, 0, 0);
    CHECK(f.cur == (KA | KB) && f.pressed == KA && f.released == 0);
    f = sample(0, 0, 0, 0, 0, 0);
    CHECK(f.cur == 0 && f.released == (KA | KB));

    // Combo X+Y -> R; X alone untouched.
    f = sample(KX | KY, 0, 0, 0, 0, 0);
    CHECK(f.cur == KR);
    f = sample(KX, 0, 0, 0, 0, 0);
    CHECK(f.cur == KX && f.pressed == KX && f.released == KR);

    // Dead zone: inside -> 0 (before HID derives direction bits); edge and full range rescaled.
    f = sample(0, 30, 20, 0, 0, 0);
    CHECK(seen_x == 0 && seen_y == 0 && f.x == 0 && f.y == 0);
    f = sample(0, 156, 0, 0, 0, 0);
    CHECK(seen_x == 156 && seen_y == 0);
    f = sample(0, 0, -98, 0, 0, 0);    // radius 98: (98-40)*156/116 = 78
    CHECK(seen_x == 0 && seen_y == -78);

    // Touch inside the box -> START, touch hidden; outside -> touch passes.
    f = sample(0, 0, 0, 1, 10, 10);
    CHECK(f.cur == KSTART && f.touch == 0 && f.tx == 0 && f.ty == 0);
    f = sample(0, 0, 0, 1, 100, 100);
    CHECK(f.cur == 0 && f.touch == 1 && f.tx == 100);

    // SELECT -> touch at (160, 120), SELECT hidden.
    f = sample(KSELECT, 0, 0, 0, 0, 0);
    CHECK(f.cur == 0 && f.touch == 1 && f.tx == 160 && f.ty == 120);

    // Bad counts are clamped, not trusted.
    c->nrules = 200;
    f = sample(KA, 0, 0, 0, 0, 0);
    CHECK(f.cur == KB);

    // Circle pad <-> D-pad (dead zone off so the stick values are exact).
    c->nrules = 0; c->nt2k = 0; c->nk2t = 0; c->deadzone = 0;
#define DRIGHT 0x10
#define DLEFT 0x20
#define DUP 0x40
#define DDOWN 0x80
#define CRIGHT 0x10000000u
#define CUP 0x40000000u
    c->stick_mode = STICK_TO_DPAD;
    f = sample(CRIGHT, 120, 0, 0, 0, 0);
    CHECK(f.cur == DRIGHT && f.x == 0 && f.y == 0);
    f = sample(DUP, 0, 0, 0, 0, 0);
    CHECK(f.cur == DUP);
    c->stick_mode = DPAD_TO_STICK;
    f = sample(DUP, 0, 0, 0, 0, 0);
    CHECK(f.cur == CUP && f.x == 0 && f.y == 156);
    f = sample(DUP | DRIGHT, 0, 0, 0, 0, 0);
    CHECK(f.cur == (CUP | CRIGHT) && f.x == 110 && f.y == 110);
    f = sample(CRIGHT, 80, 5, 0, 0, 0);    // D-pad released: the real stick passes
    CHECK(f.cur == CRIGHT && f.x == 80 && f.y == 5);
    c->stick_mode = STICK_SWAP;
    f = sample(CRIGHT | DDOWN | DLEFT, 120, 0, 0, 0, 0);
    CHECK(f.cur == (DRIGHT | 0x80000000u | 0x20000000u) && f.x == -110 && f.y == -110);
    f = sample(0, 3, 2, 0, 0, 0);
    CHECK(f.cur == 0 && f.x == 0 && f.y == 0);
    c->stick_mode = 7;    // unknown mode: ignored
    f = sample(DUP, 30, 0, 0, 0, 0);
    CHECK(f.cur == DUP && f.x == 30);
    c->stick_mode = 0;

    // Key -> Circle Pad: L holds it at (-78, 100), L hidden, the direction bits from that position.
    c->nk2s = 1;
    c->k2s[0] = (key2stick) {KL, -78, 100};
    f = sample(KL | KA, 5, 5, 0, 0, 0);
    CHECK(f.cur == (KA | 0x20000000u | CUP) && f.x == -78 && f.y == 100);
    f = sample(KA, 5, 5, 0, 0, 0);
    CHECK(f.cur == KA && f.x == 5);
    c->nk2s = 0;

    // Turbo: A -> B, half a period of 50 ms (the fake tick moves 4 ms at each look: 8 ms a sample): given at once, then changes.
    c->nrules = 1;
    c->rules[0] = (rule) {KA, KB};
    c->turbo[0] = 13405592;
    f = sample(KA, 0, 0, 0, 0, 0);
    CHECK(f.cur == KB);
    int changes = 0;
    u32 last = f.cur;
    for(int i = 0; i < 60; i++) {
        f = sample(KA, 0, 0, 0, 0, 0);
        CHECK((f.cur & KA) == 0);   // A stays hidden
        changes += f.cur != last;
        last = f.cur;
    }
    CHECK(changes >= 9 && changes <= 18);   // 60 samples, three looks at the tick each (the IR keys' age too): 720 ms, about 14 changes
    f = sample(0, 0, 0, 0, 0, 0);
    CHECK(f.cur == 0);
    f = sample(KA, 0, 0, 0, 0, 0);
    CHECK(f.cur == KB);   // pressed again: given at once

    // Turbo of a button on itself: B -> B, B comes and goes while held (the real B hidden when off).
    c->rules[0] = (rule) {KB, KB};
    f = sample(0, 0, 0, 0, 0, 0);
    f = sample(KB, 0, 0, 0, 0, 0);
    CHECK(f.cur == KB);
    int offs = 0, ons = 0;
    for(int i = 0; i < 60; i++) {
        f = sample(KB, 0, 0, 0, 0, 0);
        offs += f.cur == 0;
        ons += f.cur == KB;
    }
    CHECK(offs >= 10 && ons >= 10 && offs + ons == 60);

    // The stick's zones, the halfword NSA writes: the dead zone low, high how far in the full reach is (remapips_test.c
    // checks NSA's own copy of the arithmetic against the same cases).
    static const struct { u16 zones; s16 x, y, ex, ey; } zones[] = {
        {0, 100, 0, 100, 0},                     // none: the same position
        {20, 10, 0, 0, 0},                       // inside the dead zone
        {20, 88, 0, 78, 0},                      // past it, rescaled
        {36 << 8, 120, 0, 156, 0},               // full reach at 120: the edge there
        {36 << 8, 140, 0, 156, 0},               // and past it
        {36 << 8, 60, 0, 78, 0},                 // half way
        {20 | 36 << 8, 70, 0, 78, 0},            // both
        {36 << 8, 100, 100, 110, 110},           // a diagonal
        {100 | 80 << 8, 120, 0, 120, 0},         // damaged (full reach inside the dead zone): left alone
    };
    for(unsigned i = 0; i < sizeof(zones) / sizeof(zones[0]); i++) {
        s16 p[2] = {zones[i].x, zones[i].y};
        apply_deadzone(p, zones[i].zones);
        CHECK(p[0] == zones[i].ex && p[1] == zones[i].ey);
        if(p[0] != zones[i].ex || p[1] != zones[i].ey) printf("  zones case %u: %d, %d\n", i, p[0], p[1]);
    }

    printf(fails ? "%d FAILED\n" : "all OK\n", fails);
    return fails != 0;
}
