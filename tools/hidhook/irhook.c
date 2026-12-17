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
// Old games read them through the Circle Pad Pro instead (ir:USER), which this module emulates from the same hardware:
// ir_cpp_entry, in place of `ldrb r0, [sp, #0x61]` at 0x105724, gives each packet's ZL and ZR the same rules (ir_cpp_keys),
// and its C-Stick the same dead zone and full reach (the module turns the raw position into the report's at 0x10A030,
// called from 0x105858, with no other step: ir_cstick's place in ir:rst has no counterpart there).
//
// The module samples for ir:rst only while a program asks it to (Initialize): games that use neither ir:rst nor the
// Circle Pad Pro would never reach the remapping. So on a New 3DS, once a program has started sampling, it never stops
// while the hardware is not needed elsewhere; NSA's "session" for it is APPMEMTYPE's address (in no place):
// - ir_shutdown_gate, in place of `cmp r0, #1` at 0x103FA0 in Shutdown (a program's own, or its session closing): 2,
//   so sampling goes on; the program's place is only marked as no longer sampling. NSA's session: 0 (stop).
// - ir_init_gate, in place of `cmp r0, #2` at 0x104208 in Initialize (r0: how many places sample): when none does, NSA's
//   sampling is stopped first, so the program starts it as stock, at its own period.
// - ir_cpp_connect, in place of `ldr r4, =0x1132D8` at 0x105A24, when a game connects to the emulated Circle Pad Pro
//   (0x105A04, its mutex held): NSA's sampling is stopped first, as in the stock module, where HOME Menu stops ir:rst
//   when a game starts. Connected while ir:rst samples, the emulation never gets the hardware's interrupt (0x1087C8 is
//   skipped) and the game disconnects again: Majora's Mask 3D lost ZL and ZR (NSA 1.1.4 and the first gates; seen
//   with Rosalina's debugger, 2026-12-02).
// - ir_exit_entry, in place of `bl 0x100D38` at 0x10097C, where the module leaves its main loop (the console turns off
//   or restarts) and frees the shared memory: sampling is stopped first; else the sampling thread wrote to the freed
//   memory (ir crashed at 0x104920).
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

// In place of `bl 0x10F208` at 0x104A88 (the patch writes a `blx`: this is Thumb): the dead zone, then the direction
// bits from the new position.
__attribute__((used, noinline)) u32 ir_cstick(s16* position, u32 flags) {
    const config* c = active((state*) (STATE_ADDR));
    if(c != 0) {   // zones 0 give the same position back (no test: the room is full)
        apply_deadzone(position, c->deadzone);
    }

    return cstick_dirs(position, flags);
}

// The caller's frame: s16 x, y at +8 (the C-Stick), keys at +12. Returns IR_STATE, what the replaced instruction loads.
u32 ir_keys(u8* frame) {
    state* st = (state*) (STATE_ADDR);
    const config* c = active(st);
    if(c == 0) {
        return IR_STATE;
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
    return IR_STATE;
}

// The Circle Pad Pro that old games use (ir:USER) is emulated by this module from the same hardware: each packet read
// (5 bytes: 0x81, buttons with ZR in bit 1 and ZL in bit 2, the C-Stick's x and y, raw around 0x80) goes through the
// rules too, as ir:rst's keys do; a C-Stick move a rule hides or gives is written back as a raw position, and so is
// the C-Stick through its zones when no rule moves it (with no zones it stays as read).
#define CPP_UNTOUCHED 1   // ir_keys writes 0, CPAD_DIAG or CPAD_MAX (either sign), never 1
// Returns the buttons byte as read, what the replaced `ldrb r0, [sp, #0x61]` loaded: the module keeps it (0x10572C) for the
// packet of a period with nothing new (the patch at 0x105604 sends that through here too), so the rules see the buttons
// as pressed again, not as they gave them.
__attribute__((used, noinline)) u32 ir_cpp_keys(u8* packet) {
    struct {
        u32 unused[2];
        s16 stick[2];
        u32 keys;
    } frame;
    *(u16*) (packet + 6) = *(u16*) (packet + 2);   // the raw C-Stick, kept in the ring's spare bytes (0x105604)
    frame.stick[0] = CPP_UNTOUCHED;
    u32 read = packet[1];
    frame.keys = ((read & 6) * 0x5000) & 0xC000;   // bit 1 -> ZR 0x8000, bit 2 -> ZL 0x4000
    ir_keys((u8*) &frame);
    packet[1] = (u8) ((read & ~6u) | ((((frame.keys >> 14) & 3) * 5) & 6));   // and back
    if(frame.stick[0] == CPP_UNTOUCHED) {   // no rule moved it: the C-Stick's dead zone and full reach, as ir_cstick's
        const config* c = active((state*) (STATE_ADDR));
        if(c != 0 && c->deadzone != 0) {
            // The inverse of the conversion below: x = (a - b) / sqrt(2), y = (a + b) / sqrt(2) in raw units, 55 / 64 ~
            // 16/13 / sqrt(2) in Circle Pad units. With no zones the packet stays as read, to the raw unit.
            s32 a = (s32) packet[2] - 0x80;
            s32 b = (s32) packet[3] - 0x80;
            frame.stick[0] = (s16) (((a - b) * 55) >> 6);
            frame.stick[1] = (s16) (((a + b) * 55) >> 6);
            apply_deadzone(frame.stick, c->deadzone);
        }
    }

    if(frame.stick[0] != CPP_UNTOUCHED) {   // ir_keys wrote both: centred, or pushed (CPAD_MAX 156 -> 126 raw units)
        // The raw axes a, b are the C-Stick's turned by 45 degrees: the module gives x = (a - b) / sqrt(2) and
        // y = (a + b) / sqrt(2) (0x10A030), so a = (x + y) / sqrt(2), b = (y - x) / sqrt(2). 37 / 64 ~ 13/16 / sqrt(2)
        // (no literal: the room is full); a diagonal's 2 * CPAD_DIAG gives +-127/128, still in a byte.
        s32 x = frame.stick[0];
        s32 y = frame.stick[1];
        packet[2] = (u8) (0x80 + (((x + y) * 37) >> 6));
        packet[3] = (u8) (0x80 + (((y - x) * 37) >> 6));
    }

    return read;
}

#ifndef HOOK_HOST
// On a New 3DS (on an Old 3DS ir:rst works as stock) NSA keeps ir:rst sampling when no program asks for it, so that the
// rules work in games that never use ir:rst; its "session" is APPMEMTYPE's address, which no session object has (in no
// place). The gates are each a `bl` in place of a compare and make it again, on r0 changed; only r0 (written again before
// it is read), r12 and lr (both functions saved it on entry) change, and Shutdown, called from them, keeps r4-r11.
// Initialize and Shutdown keep the caller's session in r5. ir_cpp_connect is a `bl` in place of `ldr r4, =0x1132D8`
// at 0x105A24, the emulated Circle Pad Pro's connection: NSA's sampling is stopped first (stock: HOME Menu stops ir:rst
// when a game starts); r0-r3 and r12 are kept. ir_cpp_entry, in place of `ldrb r0, [sp, #0x61]` at 0x105724,
// after the packet is read. In assembly, sharing their constants: the IR hook's room is small.
__attribute__((naked, used, target("arm")))
void ir_gates(void) {
    __asm__ volatile(
            ".global ir_init_gate\n"
            "ir_init_gate:\n"                              // Initialize, the first program: NSA's sampling stopped first
            "cmp r0, #0\n"                                 // no place samples
            "bne 1f\n"
            "mov r12, lr\n"
            "bl 2f\n"                                      // r0 kept: still 0
            "mov lr, r12\n"
            "1: cmp r0, #2\n"                              // the replaced instruction
            "bx lr\n"
            "2: push {r0-r3, r12, lr}\n"                   // stops NSA's sampling (an error if nothing samples); r0-r3, r12 kept
            "ldr r0, 9f\n"
            "bl irrst_shutdown\n"
            "pop {r0-r3, r12, pc}\n"
            ".global ir_shutdown_gate\n"
            "ir_shutdown_gate:\n"                          // Shutdown: 2 (never stop); NSA's session: 0 (stop)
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
            "mov r12, lr\n"
            "bl 2b\n"
            "mov lr, r12\n"
            "b irrst_free\n"                               // the replaced call
            ".global ir_cpp_connect\n"
            "ir_cpp_connect:\n"                            // a game connects to the Circle Pad Pro: NSA's sampling stops
            "mov r12, lr\n"                                // r12: written before it is read there
            "bl 2b\n"
            "ldr r4, =0x001132D8\n"                        // the replaced instruction
            "bx r12\n"
            ".global ir_cpp_entry\n"
            "ir_cpp_entry:\n"                              // a Circle Pad Pro packet read, at the caller's sp + 0x60
            "add r0, sp, #0x60\n"
            "ldr r12, =ir_cpp_keys\n"                      // returns there itself; r0: the buttons byte
            "bx r12\n"
            ".ltorg\n"
            "9: .word " XSTR(APPMEMTYPE) "\n");
}

// In place of `ldr r0, =0x113340` at 0x1048EC: the caller's frame is its sp; ir_keys returns there itself (Thumb's pop
// to pc switches back to ARM) with r0 as the replaced instruction leaves it. Nothing the loop keeps in r1-r3, r12 or lr
// is read again before being written (r4-r11 are ir_keys' to keep).
__attribute__((naked, section(".text.entry"), used, target("arm")))
void ir_keys_entry(void) {
    __asm__ volatile(
            "mov r0, sp\n"
            "ldr r12, =ir_keys\n"
            "bx r12\n"
            ".ltorg\n");
}
#endif
