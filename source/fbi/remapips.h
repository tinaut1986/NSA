#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// NSA's own button remapping, as Luma3DS patches of two of the console's modules: HID (0004013000001D02: the buttons,
// the Circle Pad, the touch screen) and IR (0004013000003302: ZL, ZR and the C-Stick of the New 3DS, read through
// ir:rst). Luma applies /luma/sysmodules/<title ID>.ips to a module's code when the console starts ("Enable loading
// external FIRMs and modules"). Each patch holds only NSA's own: the module's calls redirected to NSA's hook
// (tools/hidhook/hook.c and irhook.c, built into remaphook.h) and the remapping as a table the hook reads. Nothing of
// the console's code is in them: they are applied to the modules the console already has, and only to the versions
// NSA was made for (remap.c checks them first). The tables are the remapping's only copy: NSA reads them back.
//
// A game can have a remapping of its own: the same two tables in a file of the SD card, /nsa/remap/<title ID>.bin (the
// HID's, then the IR's: remap_game_file_build), that the hooks read when that game starts (they ask Luma's pm:dbg which
// application runs) and use instead of the global ones. No restart needed for those: the next time the game starts.
//
// What the hooks do, every time their module reads the controls: the Circle Pad's and the C-Stick's dead zones,
// Circle Pad <-> D-Pad, touch zones that press buttons, button rules (combos first; a rule's buttons are hidden from
// the game) and buttons that touch the screen. A rule stays within one module: HID's buttons, or ZL / ZR / the C-Stick.
//
// No dependency on the console, for the host tests (tests/remapips_test.c).

#define REMAP_KEYS_MAX 16
#define REMAP_TOUCH_MAX 8
#define REMAP_BOXES_MAX 8
#define REMAP_STICKS_MAX 8
#define REMAP_DEADZONE_MAX 155
#define REMAP_STICK_RANGE 156   // a Circle Pad position: -156..156 on each axis
#define REMAP_TURBO_MAX 30      // presses per second
#define REMAP_TURBO_SELF 10     // a button made the turbo of itself (the same buttons pressed and got) starts at this

// The buttons' bits (the same as libctru's KEY_*). HID's:
#define REMAP_KEY_A 0x00000001u
#define REMAP_KEY_B 0x00000002u
#define REMAP_KEY_SELECT 0x00000004u
#define REMAP_KEY_START 0x00000008u
#define REMAP_KEY_DRIGHT 0x00000010u
#define REMAP_KEY_DLEFT 0x00000020u
#define REMAP_KEY_DUP 0x00000040u
#define REMAP_KEY_DDOWN 0x00000080u
#define REMAP_KEY_R 0x00000100u
#define REMAP_KEY_L 0x00000200u
#define REMAP_KEY_X 0x00000400u
#define REMAP_KEY_Y 0x00000800u
#define REMAP_KEY_CPAD_RIGHT 0x10000000u
#define REMAP_KEY_CPAD_LEFT 0x20000000u
#define REMAP_KEY_CPAD_UP 0x40000000u
#define REMAP_KEY_CPAD_DOWN 0x80000000u
#define REMAP_KEYS_HID 0xF0000FFFu
// The IR module's (New 3DS):
#define REMAP_KEY_ZL 0x00004000u
#define REMAP_KEY_ZR 0x00008000u
#define REMAP_KEY_CSTICK_RIGHT 0x01000000u
#define REMAP_KEY_CSTICK_LEFT 0x02000000u
#define REMAP_KEY_CSTICK_UP 0x04000000u
#define REMAP_KEY_CSTICK_DOWN 0x08000000u
#define REMAP_KEYS_IR 0x0F00C000u
#define REMAP_KEYS_ALL (REMAP_KEYS_HID | REMAP_KEYS_IR)

typedef enum {
    REMAP_STICK_NONE,
    REMAP_STICK_TO_DPAD,   // The Circle Pad presses the D-Pad; the game sees it centred.
    REMAP_DPAD_TO_STICK,   // The D-Pad pushes the Circle Pad all the way; the game no longer sees the D-Pad.
    REMAP_STICK_SWAP       // Both.
} remap_stick;

typedef struct {
    uint32_t press;   // Buttons held together.
    uint32_t get;     // What the game sees instead (0: nothing).
    uint8_t turbo;    // 0, or presses per second (1 to REMAP_TURBO_MAX): `get` is given, then not, while held.
} remap_key;

typedef struct {
    uint32_t press;   // Buttons held together touch the bottom screen at x, y.
    uint16_t x;
    uint16_t y;
} remap_touch;

typedef struct {
    uint32_t press;   // Buttons held together hold the Circle Pad at x, y (the game does not see them).
    int16_t x;
    int16_t y;
} remap_stickpos;

typedef struct {
    uint32_t get;     // A touch in the box presses these (the game does not see the touch).
    uint16_t x;
    uint16_t y;
    uint16_t w;
    uint16_t h;
} remap_box;

typedef struct {
    remap_key keys[REMAP_KEYS_MAX];   // HID's and the IR module's rules together.
    uint32_t keyCount;
    remap_touch touch[REMAP_TOUCH_MAX];
    uint32_t touchCount;
    remap_box boxes[REMAP_BOXES_MAX];
    uint32_t boxCount;
    remap_stickpos sticks[REMAP_STICKS_MAX];
    uint32_t stickCount;
    uint8_t deadzone;     // Circle Pad, 0 (off) to REMAP_DEADZONE_MAX; full range is 156.
    uint8_t stick;        // remap_stick.
    uint8_t cdeadzone;    // C-Stick, the same.
    uint8_t outer;        // Circle Pad: from this far out it counts as the edge. 0 (off) or deadzone < outer < 156.
    uint8_t couter;       // C-Stick, the same.
} remap_config;

// What a game sees of a stick at (x, y) with these zones (the hooks' own arithmetic, hookcommon.h's apply_deadzone):
// radius inner..outer is spread over 0..REMAP_STICK_RANGE, inside inner is the centre, past outer the edge.
void remap_stick_apply(int16_t* x, int16_t* y, uint8_t inner, uint8_t outer);

// Where the patches go (addresses of the console's modules, the same on every model).
#define REMAP_TEXT_BASE 0x00100000u
// HID:
#define REMAP_CALL_SITE 0x00103908u   // bl 0x107A24 (reading the buttons) in HID's sampling function
#define REMAP_COMMAND_SITE 0x00103664u // mov r0, #0x40: HID's answer to a command it does not know (the IR hook's)
#define REMAP_HOOK_ADDR 0x001094C0u   // unused end of HID's code
#define REMAP_HOOK_END 0x0010A000u
#define REMAP_HOOK_ROOM (REMAP_HOOK_END - REMAP_HOOK_ADDR)
#define REMAP_CFG_ADDR 0x0010B300u    // unused end of HID's read-only data: the global table
#define REMAP_CFG_ADDR_V1 0x00109C00u // where the first patches (2026-11-27, never released) had it: still read
#define REMAP_CFG_SIZE 432u      // a table (version 2: turbos and buttons that move the Circle Pad)
#define REMAP_CFG_V1_SIZE 300u   // version 1 (the first 300 bytes of version 2): still read
// IR:
#define REMAP_IR_KEYS_SITE 0x001048ECu     // ldr r0, =0x113340 in ir:rst's sampling thread, before pressed/released
#define REMAP_IR_CSTICK_SITE 0x00104A88u   // bl 0x10F208 (the C-Stick's direction bits)
#define REMAP_IR_START_SITE 0x0010061Cu    // ldr r5, =0x11351C: NSA 1.1.4's start (read, never written now)
#define REMAP_IR_INIT_SITE 0x00104208u     // cmp r0, #2 in ir:rst's Initialize (places sampling): a call to its gate
#define REMAP_IR_SHUTDOWN_SITE 0x00103FA0u // cmp r0, #1 in ir:rst's Shutdown (places sampling): a call to its gate
#define REMAP_IR_EXIT_SITE 0x0010097Cu     // bl 0x100D38 (frees the shared memory) after the module's main loop
#define REMAP_IR_CPP_CONNECT_SITE 0x00105A24u // ldr r4, =0x1132D8 when a game connects to the emulated Circle Pad Pro
#define REMAP_IR_CPP_KEYS_SITE 0x00105724u // ldrb r0, [sp, #0x61] after a Circle Pad Pro packet is read
#define REMAP_IR_CPP_IDLE_SITE 0x00105604u // the emulated Circle Pad Pro's period with no new packet
#define REMAP_IR_CPP_IDLE_SIZE 68
#define REMAP_IR_CPP_READ_SITE 0x001056CCu // its packet: the module's neutral one, the period's again, or the hardware's
#define REMAP_IR_CPP_READ_SIZE 88
#define REMAP_IR_HOOK_ADDR 0x00110900u     // unused end of the IR module's code
#define REMAP_IR_HOOK_END 0x00111000u
#define REMAP_IR_HOOK_ROOM (REMAP_IR_HOOK_END - REMAP_IR_HOOK_ADDR)
#define REMAP_IR_CFG_ADDR 0x00112600u      // unused end of its read-only data: the global table

// The largest patches remap_ips_build and remap_ir_ips_build make, and a game's file.
#define REMAP_IPS_MAX (5 + 2 * (5 + 4) + (5 + REMAP_HOOK_ROOM) + (5 + REMAP_CFG_SIZE) + 3)
#define REMAP_IR_IPS_MAX (5 + 7 * (5 + 4) + (5 + REMAP_IR_CPP_IDLE_SIZE) + (5 + REMAP_IR_CPP_READ_SIZE) + (5 + REMAP_IR_HOOK_ROOM) + (5 + REMAP_CFG_SIZE) + 3)
#define REMAP_GAME_FILE_SIZE (2 * REMAP_CFG_SIZE)

void remap_config_init(remap_config* config);
bool remap_config_empty(const remap_config* config);
// Within the hooks' limits. `why` gets the reason (an English literal) when not.
bool remap_config_valid(const remap_config* config, const char** why);
// The configuration uses ZL, ZR or the C-Stick, alone or with other buttons (needs the IR module's patch).
bool remap_config_uses_ir(const remap_config* config);

// The tables alone (REMAP_CFG_SIZE bytes each): HID's part of `config`, and the IR module's (both have every rule).
// False when not valid.
bool remap_table_build(const remap_config* config, uint8_t* out);
bool remap_ir_table_build(const remap_config* config, uint8_t* out);
// Reads HID's table into `out` (it is cleared first); the IR's adds its rules and C-Stick dead zone to `out`.
bool remap_table_parse(const uint8_t* data, size_t size, remap_config* out);
bool remap_ir_table_parse(const uint8_t* data, size_t size, remap_config* out);

// A game's own file: the two tables (REMAP_GAME_FILE_SIZE bytes). Reading takes the version 1 files too: 300 bytes
// (HID's only) or 600.
bool remap_game_file_build(const remap_config* config, uint8_t* out);
bool remap_game_file_parse(const uint8_t* data, size_t size, remap_config* out);

// The HID patch for `config` with `hook` as the hook's code (`commandEntry`: where in it HID's unknown commands go);
// its size, or 0 when the configuration is not valid or `max` too small. Rules are written with combos first (the hook
// takes the first rule that matches).
size_t remap_ips_build(const remap_config* config, const uint8_t* hook, size_t hookSize, uint32_t commandEntry, uint8_t* out, size_t max);
// Reads a HID patch NSA wrote into `out` (cleared first): false when it is not one (another patch of HID, a damaged
// file). `hookCurrent` (may be NULL) tells whether its hook is `hook`: an older NSA's hook is replaced by saving the
// same configuration again.
bool remap_ips_parse(const uint8_t* data, size_t size, const uint8_t* hook, size_t hookSize, uint32_t commandEntry, remap_config* out,
                     bool* hookCurrent);

// The same for the IR module: its seven calls go to `keysEntry`, `cstickEntry`, `initGate`, `shutdownGate`, `exitEntry`,
// `cppConnect` and `cppEntry` (addresses in its hook; a patch of an older NSA, without some of them or with NSA 1.1.4's
// start, reads as not current). Reading adds the IR's part to `out` (HID's is read first).
size_t remap_ir_ips_build(const remap_config* config, const uint8_t* hook, size_t hookSize, uint32_t keysEntry, uint32_t cstickEntry,
                          uint32_t initGate, uint32_t shutdownGate, uint32_t exitEntry, uint32_t cppConnect, uint32_t cppEntry, uint8_t* out,
                          size_t max);
bool remap_ir_ips_parse(const uint8_t* data, size_t size, const uint8_t* hook, size_t hookSize, uint32_t keysEntry, uint32_t cstickEntry,
                        uint32_t initGate, uint32_t shutdownGate, uint32_t exitEntry, uint32_t cppConnect, uint32_t cppEntry, remap_config* out,
                        bool* hookCurrent);
