// NSA input remapper, the IR module's part (0004013000003302): ZL, ZR and the C-Stick of the New 3DS (and the Circle Pad
// Pro), which games read through ir:rst, not HID.
//
// ir:rst's sampling thread (0x104764) reads them over I2C, works out the C-Stick's direction bits (`bl 0x10F208` at
// 0x104A88, from the calibrated position at sp+8: s16 x, y), adds ZL (0x4000) and ZR (0x8000) to the keys at sp+12, then
// at 0x1048EC loads its state (0x113340), works out pressed/released against the previous keys and writes the entry to
// the shared memory games read. Two hooks:
// - ir_cstick: in place of that call; the C-Stick's dead zone first, then the call.
// - ir_keys_entry: in place of the instruction at 0x1048EC (it does that load itself); the rules, on the keys and the
//   C-Stick in the caller's frame, before ir:rst uses them (pressed/released then follow from the remapped keys).
//
// Rules may take or give HID's buttons too (ZL -> A, A -> ZL): when the remapping has one, the hook sends its keys as
// pressed to HID (HOOK_CMD_KEYS, on a hid:QTM session it keeps) and gets HID's back, then gives the game its own only.
// ir:rst's two sessions are the games': the hooks never take one.
//
// The module samples ZL, ZR and the C-Stick only while a program has asked ir:rst to (Initialize): most Old 3DS games
// never do, so they would never reach the remapping. On a New 3DS (where ir:rst reads them over I2C, not the infrared
// port) a third hook, ir_start_entry, runs once before the module's main loop: it asks for sampling every 10 ms, as a
// program would, with a "session" that takes none of ir:rst's two places (HOME Menu holds one, the game the other). On
// a New 3DS two gates in ir:rst's commands then count that sampling as a client's:
// - ir_init_gate, called in place of `cmp r0, #2` at 0x104208 in Initialize (r0: how many places sample): when none
//   does, it stops the start's sampling (Shutdown with its session) and the program starts sampling as in the stock
//   module, at its own period. Joining the start's sampling instead (the first build of the gates, 2026-12-01) left
//   Majora's Mask 3D without ZL and ZR, though HOME Menu had them; a second program gets in, as stock.
// - ir_shutdown_gate, called in place of `cmp r0, #1` at 0x103FA0 in Shutdown (a program's own, or its session
//   closing): 2, so sampling is never stopped; the program's place is only marked as no longer sampling.
// - ir_exit_entry, in place of `bl 0x100D38` at 0x10097C, where the module leaves its main loop (the console turns off
//   or restarts) and frees the shared memory: Shutdown with the start's session first, which the gate lets stop
//   sampling (on any console). Else the sampling thread wrote to the freed memory: ir crashed at 0x104920.
// (NSA 1.1.4 took a place instead: with HOME Menu in the other, games got none and lost ZL, ZR and the C-Stick.)
//
// The global table is in the module's unused read-only data (CFG_ADDR); a game's own is the second table of its file
// (/nsa/remap/<title ID>.bin, at 432). See hookcommon.h. With no valid global table the module behaves as stock.

#ifndef CFG_ADDR
#define CFG_ADDR   0x00112600   // the unused end of the IR module's read-only data (it ends at 0x112508)
#endif
#ifndef STATE_ADDR
#define STATE_ADDR 0x00115A00   // past its .bss end (0x115948), in its last RW page (ends 0x116000)
#endif

#ifndef HOOK_HOST
// Built as Thumb to fit (build.py): ARM where it must be, the module's ARM functions called through a register.
#define HOOK_ARM __attribute__((target("arm")))
#define HOOK_FAR __attribute__((long_call))

// The module's own signed division (ARM's run-time __aeabi_idiv, used 8 times by the module): no libgcc copy needed.
extern int ir_div(int numerator, int denominator) HOOK_FAR;   // 0x107CF4
#define HOOK_DIV(a, b) ir_div((a), (b))
#endif

#include "hookcommon.h"

#define STATE_MAGIC 0x33534952  // "RIS3"
#define GAME_OFFSET 432         // the IR's table, second in a game's file (sizeof(config))
#define IR_STATE    0x00113340  // what the replaced instruction loads; its first word points to ir:rst's shared memory

// The keys as pressed (before the rules), for NSA's own screens: in ir:rst's shared memory past its ring (0x98 bytes of a
// 4 KB block), with a mark that says they are there (libctru maps the block as irrstSharedMem).
#define PHYSICAL_OFFSET 0x100
#define PHYSICAL_MAGIC  0x53594850  // "PHYS"

#define CSTICK_RIGHT 0x01000000u
#define CSTICK_LEFT  0x02000000u
#define CSTICK_UP    0x04000000u
#define CSTICK_DOWN  0x08000000u
#define CSTICK_BITS  0x0F000000u

typedef struct {
    u32 magic;
    u32 hid;            // a hid:QTM session, for HOOK_CMD_KEYS (0: none yet)
    turbo_state turbo;
    title_state title;
} state;

extern u32 cstick_dirs(s16* position, u32 flags) HOOK_FAR;   // the module's own, 0x10F208

#define APPMEMTYPE 0x1FF80030   // the kernel's configuration page: 6 and up on a New 3DS
#define STR(x) #x
#define XSTR(x) STR(x)

#ifdef HOOK_HOST
// The host tests provide it: sends `keys`, gives HID's back; negative when HID could not be asked.
s32 hook_exchange_keys(state* st, u32 keys, u32* hidKeys, u32* taken);
#else
static const char hid_name[8] __attribute__((aligned(4))) = "hid:QTM";

// HOOK_CMD_KEYS: this module's keys to HID, HID's back, and this module's keys that HID's buttons that touch the screen
// or hold the Circle Pad take. The session is opened once (without waiting: HID's services have six each) and dropped
// when a request fails, to be opened again next time.
static s32 hook_exchange_keys(state* st, u32 keys, u32* hidKeys, u32* taken) {
    if(st->hid == 0 && srv_get_handle(&st->hid, hid_name, 7, 1) < 0) {
        st->hid = 0;
        return -1;
    }

    u32* cmd = cmdbuf();
    cmd[0] = (HOOK_CMD_KEYS << 16) | 0x40;   // IPC_MakeHeader(HOOK_CMD_KEYS, 1, 0)
    cmd[1] = keys;
    if(svc_send(st->hid) < 0 || cmd[0] != ((HOOK_CMD_KEYS << 16) | 0xC0) || (s32) cmd[1] < 0) {
        svc_close(st->hid);
        st->hid = 0;
        return -1;
    }

    *hidKeys = cmd[2] & KEYS_HID;
    *taken = cmd[3] & KEYS_IR;
    return 0;
}
#endif

static const config* active(state* st) {
    const config* global = (const config*) (CFG_ADDR);
    if(!config_valid(global)) {
        return 0;
    }

    if(st->magic != STATE_MAGIC) {
        u8* clear = (u8*) st;
        for(u32 i = 0; i < sizeof(state); i++) {
            clear[i] = 0;
        }

        st->magic = STATE_MAGIC;
    }

    return st->title.haveGame ? &st->title.game : global;
}

// In place of `bl 0x10F208` at 0x104A88, through ir_cstick (ARM, below): the dead zone, then the direction bits from
// the new position.
__attribute__((used, noinline)) u32 ir_cstick_thumb(s16* position, u32 flags) {
    const config* c = active((state*) (STATE_ADDR));
    if(c != 0 && c->deadzone != 0 && c->deadzone < CPAD_MAX) {
        apply_deadzone(position, c->deadzone);
    }

    return cstick_dirs(position, flags);
}

// The caller's frame: s16 x, y at +8 (the C-Stick), keys at +12.
void ir_keys(u8* frame) {
    state* st = (state*) (STATE_ADDR);
    const config* c = active(st);
    if(c == 0) {
        return;
    }

    follow_title(&st->title, GAME_OFFSET);
    if(st->title.haveGame) {
        c = &st->title.game;   // the game changed: its own table (else the one `active` gave stays right)
    } else {
        c = (const config*) (CFG_ADDR);
    }

    u32* keys = (u32*) (frame + 12);
    s16* stick = (s16*) (frame + 8);
    u8* shared = *(u8**) IR_STATE;
    if(shared != 0) {
        *(u32*) (shared + PHYSICAL_OFFSET) = *keys;
        *(u32*) (shared + PHYSICAL_OFFSET + 4) = PHYSICAL_MAGIC;
        diag_write((u32*) (shared + IR_DIAG_OFFSET), DIAG_MAGIC_IR, 1, &st->title);
    }

    // This module's keys to HID (its rules and its buttons that touch the screen or hold the Circle Pad use them), HID's
    // back (for rules that use them), and which of this module's keys those buttons take now: the game no longer sees them.
    u32 hidKeys = 0;
    u32 consumed = 0;
    if(hook_exchange_keys(st, *keys & KEYS_IR, &hidKeys, &consumed) < 0) {
        hidKeys = 0;
        consumed = 0;
    }

    u32 produced = apply_rules(c, &st->turbo, (*keys | hidKeys) & ~consumed, &consumed) & KEYS_IR;   // a key HID took fires no rule

    // The C-Stick moves a rule takes are hidden; the ones it gives push it all the way.
    if(consumed & CSTICK_BITS) {
        stick[0] = stick[1] = 0;
    }

    if(produced & CSTICK_BITS) {
        s16 dx = (produced & CSTICK_RIGHT) ? CPAD_MAX : (produced & CSTICK_LEFT) ? -CPAD_MAX : 0;
        s16 dy = (produced & CSTICK_UP) ? CPAD_MAX : (produced & CSTICK_DOWN) ? -CPAD_MAX : 0;
        if(dx != 0 && dy != 0) {
            dx = dx > 0 ? CPAD_DIAG : -CPAD_DIAG;
            dy = dy > 0 ? CPAD_DIAG : -CPAD_DIAG;
        }

        stick[0] = dx;
        stick[1] = dy;
    }

    *keys = (*keys & ~consumed) | produced;
}

#ifndef HOOK_HOST
// In place of `ldr r5, =0x11351C` at 0x10061C, once before the module's main loop: sampling from the start, on a New 3DS
// (the patch is there: NSA's remapping is on). No program has connected yet: no place samples, so Initialize starts it.
// Its "session" is APPMEMTYPE's address, which no session object has: in no place, so nothing is marked; the gate lets
// that call through as stock. 24 bytes pushed (8-byte aligned).
// The gates follow, for a New 3DS (on an Old 3DS ir:rst works as stock): each is a `bl` in place of a compare and makes
// it again, on r0 changed. Only r0 (written again before it is read), r12 and lr (both functions saved it on entry)
// change; Shutdown, called from the init gate, keeps r4-r11. Initialize and Shutdown keep the caller's session in r5. In assembly, all sharing their constants: the IR
// hook's room is full.
__attribute__((naked, used, target("arm")))
void ir_start_entry(void) {
    __asm__ volatile(
            "push {r0-r3, r12, lr}\n"
            "ldr r0, 9f\n"
            "ldrb r0, [r0]\n"
            "cmp r0, #6\n"                                 // a New 3DS?
            "ldrhs r0, 9f\n"                               // the session: APPMEMTYPE's address
            "movhs r1, #10\n"                              // every 10 ms; r2 is 0 here (calibrated)
            "blhs irrst_initialize\n"
            "ldr r5, =0x0011351C\n"                        // the replaced instruction
            "pop {r0-r3, r12, pc}\n"
            ".global ir_init_gate\n"
            "ir_init_gate:\n"                              // Initialize, the first program: the start's sampling stopped first
            "ldr r12, 9f\n"
            "cmp r5, r12\n"                                // r5: the session; the start's own call is stock
            "beq 1f\n"
            "cmp r0, #0\n"                                 // no place samples
            "bne 1f\n"
            "ldrb r12, [r12]\n"
            "cmp r12, #6\n"                                // a New 3DS
            "blo 1f\n"
            "push {r1-r3, lr}\n"                           // r1-r3: read again by Initialize
            "ldr r0, 9f\n"
            "bl irrst_shutdown\n"                          // the start's session: stops (an error if not sampling)
            "pop {r1-r3, lr}\n"
            "mov r0, #0\n"
            "1: cmp r0, #2\n"                              // the replaced instruction
            "bx lr\n"
            ".global ir_shutdown_gate\n"
            "ir_shutdown_gate:\n"                          // Shutdown: 2 (never stop); the start's: 0 (stop)
            "ldr r12, 9f\n"
            "cmp r5, r12\n"
            "moveq r0, #0\n"
            "ldrneb r12, [r12]\n"
            "cmpne r12, #5\n"                              // a New 3DS: higher
            "movhi r0, #2\n"
            "cmp r0, #1\n"                                 // the replaced instruction
            "bx lr\n"
            ".global ir_exit_entry\n"
            "ir_exit_entry:\n"                             // leaving the main loop: stop sampling, then free
            "push {r4, lr}\n"
            "ldr r0, 9f\n"                                 // the start's session
            "bl irrst_shutdown\n"
            "pop {r4, lr}\n"
            "b irrst_free\n"                               // the replaced call
            ".global ir_cstick\n"
            "ir_cstick:\n"                                 // ARM (called with bl from ARM code), the rest Thumb
            "ldr r12, =ir_cstick_thumb\n"
            "bx r12\n"
            ".ltorg\n"
            "9: .word " XSTR(APPMEMTYPE) "\n");
}

// In place of `ldr r0, =0x113340` at 0x1048EC. Nothing the loop keeps in r1-r3, r12 or lr is read again before being
// written; they are kept anyway. 24 bytes pushed: the caller's frame is at sp + 24, and the stack stays 8-byte aligned.
__attribute__((naked, section(".text.entry"), used, target("arm")))
void ir_keys_entry(void) {
    __asm__ volatile(
            "push {r1-r4, r12, lr}\n"
            "add r0, sp, #24\n"
            "bl ir_keys\n"
            "pop {r1-r4, r12, lr}\n"
            "ldr r0, =0x00113340\n"
            "bx lr\n"
            ".ltorg\n");
}
#endif
