// NSA input remapper: a hook inside the official HID sysmodule (0004013000001D02).
//
// HID's sampling function (0x1037D0) calls pad_read(cur, pressed, released, circlepad) at 0x103908 with pointers into
// its own stack frame: a PadEntry {cur, pressed, released, s16 x, s16 y} and, 16 bytes after its start, the touch
// entry {u16 x, u16 y, u8 touch} already converted to pixels. Both are then written to the shared memory games read.
// That call is redirected here: the circle pad dead zone is applied first (so HID derives its direction bits from the
// new position), then the original runs, then buttons and touch are remapped and pressed/released recomputed.
//
// Which remapping: the global one is a table in HID's read-only data (CFG_ADDR), written by NSA into the same .ips.
// Every 2 s the hook asks Luma's pm:dbg which application runs; when that changes it reads the game's own table from the
// SD card (/nsa/remap/<title ID>.bin: the HID's table first), else the game uses the global one (hookcommon.h). With no
// valid global table HID behaves exactly as stock. ZL, ZR and the C-Stick are the IR module's (irhook.c).

#ifndef CFG_ADDR
#define CFG_ADDR   0x0010B300   // the unused end of HID's read-only data (it ends at 0x10B2E4)
#endif
#ifndef STATE_ADDR
#define STATE_ADDR 0x0010D800   // past HID's .bss end (0x10D708), still inside its last RW page (ends 0x10E000)
#endif

#ifndef HOOK_HOST
// Built as Thumb to fit (build.py), like the IR's: ARM where it must be, HID's ARM functions called through a register.
#define HOOK_ARM __attribute__((target("arm")))
#define HOOK_FAR __attribute__((long_call))

// HID's own signed division (the run-time's __aeabi_idiv, used 10 times by HID): no libgcc copy needed.
extern int hid_div(int numerator, int denominator) HOOK_FAR;   // 0x104060
#define HOOK_DIV(a, b) hid_div((a), (b))
#endif

#include "hookcommon.h"

#define STATE_MAGIC 0x34534D52  // "RMS4"
#define GAME_OFFSET 0           // the HID's table, first in a game's file

#define STICK_NONE    0
#define STICK_TO_DPAD 1   // the circle pad presses the D-pad (by HID's own direction bits); the game sees it centred
#define DPAD_TO_STICK 2   // the D-pad pushes the circle pad to full deflection; the game no longer sees the D-pad
#define STICK_SWAP    3   // both, from the physical input

#define DPAD_BITS 0x000000F0u   // right, left, up, down
#define CPAD_BITS 0xF0000000u   // the same four directions, 24 bits higher

typedef struct {
    u32 magic;
    u32 prev;           // keys reported in the previous sample, after remapping
    u32 hidKeys;        // this sample's keys before the rules (the Circle Pad mode and touch zones done): sent to IR
    u32 irKeys;         // the IR module's keys as pressed, as it last sent them
    u32 irTickLow;      // when (system tick)
    u32 irTickHigh;
    turbo_state turbo;
    title_state title;
} state;

typedef struct { u16 x, y; u8 touch; } touch_entry;

// Where HID keeps the address of its shared memory (the one games and NSA map): the diagnostics go into it.
#ifndef HID_SHARED_PTR
#define HID_SHARED_PTR (*(u8**) 0x0010C01C)
#endif

extern void pad_read(u32* cur, u32* pressed, u32* released, s16* circlepad) HOOK_FAR;   // HID's own, 0x107A24
extern u32 cpad_dirs(const s16* circlepad, u32 keys) HOOK_FAR;   // HID's own, 0x104958: `keys` with the position's direction bits

static void state_init(state* st) {
    if(st->magic != STATE_MAGIC) {
        u8* clear = (u8*) st;
        for(u32 i = 0; i < sizeof(state); i++) {
            clear[i] = 0;
        }

        st->magic = STATE_MAGIC;
    }
}

// The IR module's keys, if it sent them lately (a game that does not use ZL, ZR or the C-Stick stops its sampling).
static u32 ir_keys_now(state* st) {
    u32 low = 0;
    u32 high = 0;
    hook_ticks(&low, &high);
    unsigned long long now = ((unsigned long long) high << 32) | low;
    unsigned long long then = ((unsigned long long) st->irTickHigh << 32) | st->irTickLow;
    return then != 0 && now - then < HOOK_IR_FRESH_TICKS ? st->irKeys : 0;
}

static u32 apply_after(const config* c, state* st, u32 keys, s16* circlepad, touch_entry* touch) {
    // Circle pad <-> D-pad, both computed from the physical state before either is changed.
    u32 mode = c->stick_mode;
    if(mode >= STICK_TO_DPAD && mode <= STICK_SWAP) {
        u32 stick_dirs = (keys & CPAD_BITS) >> 24;   // as D-pad bits
        u32 dpad_dirs = keys & DPAD_BITS;
        s16 x = circlepad[0], y = circlepad[1];

        if(mode != DPAD_TO_STICK) {   // the stick becomes the D-pad
            keys = (keys & ~(CPAD_BITS | DPAD_BITS)) | (mode == STICK_SWAP ? 0 : dpad_dirs) | stick_dirs;
            x = y = 0;
        }

        if(mode != STICK_TO_DPAD) {   // the D-pad becomes the stick
            s16 dx = (dpad_dirs & 0x10) ? CPAD_MAX : (dpad_dirs & 0x20) ? -CPAD_MAX : 0;
            s16 dy = (dpad_dirs & 0x40) ? CPAD_MAX : (dpad_dirs & 0x80) ? -CPAD_MAX : 0;
            if(dx != 0 && dy != 0) {
                dx = dx > 0 ? CPAD_DIAG : -CPAD_DIAG;
                dy = dy > 0 ? CPAD_DIAG : -CPAD_DIAG;
            }
            if(mode == DPAD_TO_STICK) {
                keys &= ~(CPAD_BITS | DPAD_BITS);
                x = dx;
                y = dy;
                keys |= dpad_dirs << 24;
                if(dpad_dirs == 0) {   // D-pad released: the real stick is back
                    x = circlepad[0];
                    y = circlepad[1];
                    keys |= stick_dirs << 24;
                }
            } else {   // swap: the stick bits already moved to the D-pad above
                x = dx;
                y = dy;
                keys |= dpad_dirs << 24;
            }
        }

        circlepad[0] = x;
        circlepad[1] = y;
    }

    // Touch -> key: the first box that holds the touch wins, and the game no longer sees that touch.
    if(touch->touch) {
        u32 n = c->nt2k < MAX_T2K ? c->nt2k : MAX_T2K;
        for(u32 i = 0; i < n; i++) {
            const touch2key* b = &c->t2k[i];
            if(touch->x >= b->x && touch->x < b->x + b->w && touch->y >= b->y && touch->y < b->y + b->h) {
                keys |= b->key;
                touch->touch = 0;
                touch->x = touch->y = 0;
                break;
            }
        }
    }

    // The rules, and the buttons that touch the screen or hold the Circle Pad, see the IR module's keys too (ZL, ZR, the
    // C-Stick): the IR hook sends them only when one of those uses them, else they are stale and count as none. HID gives
    // its own keys only (the IR hook hides its keys they take).
    st->hidKeys = keys;
    u32 all = keys | ir_keys_now(st);
    u32 consumed = 0;
    u32 produced = apply_rules(c, &st->turbo, all, &consumed) & KEYS_HID;

    // Key -> touch: the first binding held (and not used by a rule) presses the screen there.
    u32 n = c->nk2t < MAX_K2T ? c->nk2t : MAX_K2T;
    for(u32 i = 0; i < n; i++) {
        u32 key = c->k2t[i].key;
        if(key != 0 && (all & key) == key && (consumed & key) == 0) {
            consumed |= key;
            touch->touch = 1;
            touch->x = c->k2t[i].x;
            touch->y = c->k2t[i].y;
            break;
        }
    }

    // Key -> Circle Pad: the first binding held (and not used yet) holds the stick there, with HID's own direction bits.
    n = c->nk2s < MAX_K2S ? c->nk2s : MAX_K2S;
    for(u32 i = 0; i < n; i++) {
        u32 key = c->k2s[i].key;
        if(key != 0 && (all & key) == key && (consumed & key) == 0) {
            consumed |= key;
            circlepad[0] = c->k2s[i].x;
            circlepad[1] = c->k2s[i].y;
            keys = cpad_dirs(circlepad, keys & ~CPAD_BITS);
            break;
        }
    }

    return (keys & ~consumed) | produced;
}

// In place of `bl 0x107A24` (an ARM `bl`: this one stays ARM).
HOOK_ARM __attribute__((section(".text.entry"), used))
void hook_pad_read(u32* cur, u32* pressed, u32* released, s16* circlepad) {
    const config* global = (const config*) (CFG_ADDR);
    state* st = (state*) (STATE_ADDR);
    touch_entry* touch = (touch_entry*) ((u8*) cur + 16);

    // No valid global table: HID as stock (the patch is NSA's, but nothing to do).
    state_init(st);
    u8* shared = HID_SHARED_PTR;
    u32* diag = shared != 0 ? (u32*) (shared + HID_DIAG_OFFSET) : 0;
    if(!config_valid(global)) {
        diag_write(diag, DIAG_MAGIC_HID, 0, &st->title);
        pad_read(cur, pressed, released, circlepad);
        return;
    }

    follow_title(&st->title, GAME_OFFSET);
    diag_write(diag, DIAG_MAGIC_HID, 1, &st->title);
    const config* c = st->title.haveGame ? &st->title.game : global;

    if(c->deadzone != 0 && c->deadzone < CPAD_MAX) {
        apply_deadzone(circlepad, c->deadzone);
    }

    pad_read(cur, pressed, released, circlepad);
    u32 keys = apply_after(c, st, *cur, circlepad, touch);

    *pressed = keys & ~st->prev;
    *released = st->prev & ~keys;
    *cur = keys;
    st->prev = keys;
}

// ---- HID's commands: HOOK_CMD_KEYS, from NSA's IR hook ----

// HID's command dispatcher (0x102FC8) answers a command it does not know at 0x103664 (header 0x40, 0xD900182F). That
// instruction branches here: HOOK_CMD_KEYS stores the IR module's keys and answers with HID's; anything else gets the
// stock answer. The dispatcher has pushed r4-r7 and lr and taken 60 bytes of stack; r4 points to the command buffer.
u32 hid_command(u32* cmd) {
    if((cmd[0] >> 16) != HOOK_CMD_KEYS) {
        return 0;
    }

    state* st = (state*) (STATE_ADDR);
    state_init(st);
    u32 low = 0;
    u32 high = 0;
    hook_ticks(&low, &high);
    st->irKeys = cmd[1] & KEYS_IR;
    st->irTickLow = low | 1;   // never 0 ("never sent")
    st->irTickHigh = high;

    // The IR's keys that a button that touches the screen or holds the Circle Pad takes now: the IR hook hides them.
    // (The IR hook asks only while its own global table is valid: NSA writes both patches together.)
    const config* c = st->title.haveGame ? &st->title.game : (const config*) (CFG_ADDR);
    u32 held = st->irKeys | st->hidKeys;
    u32 taken = bindings_held((const u32*) c->k2t, c->nk2t, held, KEYS_IR) | bindings_held((const u32*) c->k2s, c->nk2s, held, KEYS_IR);
    cmd[0] = (HOOK_CMD_KEYS << 16) | 0xC0;   // IPC_MakeHeader(HOOK_CMD_KEYS, 3, 0)
    cmd[1] = 0;
    cmd[2] = st->hidKeys;
    cmd[3] = taken & KEYS_IR;
    return 1;
}

#ifndef HOOK_HOST
__attribute__((naked, used, target("arm")))
void hid_command_entry(void) {
    __asm__ volatile(
            "mov r0, r4\n"
            "bl hid_command\n"
            "cmp r0, #0\n"
            "addne sp, sp, #60\n"
            "popne {r4-r7, pc}\n"
            "mov r0, #0x40\n"                       // the stock answer
            "str r0, [r4]\n"
            "ldr r0, =0xD900182F\n"
            "b hid_command_done\n"                  // 0x103658: stores the result, returns
            ".ltorg\n");
}
#endif
