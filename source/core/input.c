#include <3ds.h>

// This file reads the real hardware, so it must not see the redirections.
#include "input.h"
#include "ui/coach.h"
#undef hidKeysDown
#undef hidKeysHeld
#undef hidKeysUp
#undef hidTouchRead

static u32 keys_down = 0;
static u32 keys_held = 0;
static u32 keys_up = 0;
static touchPosition touch = {0, 0};

// Written by the FTP thread, consumed by input_scan on the main one.
static volatile u32 inject_keys = 0;
static volatile u32 inject_frames = 0;
static volatile u16 inject_x = 0;
static volatile u16 inject_y = 0;
static volatile u16 inject_y_to = 0;
static volatile u16 inject_x_to = 0;
static volatile u32 inject_total = 0;   // A drag: how many frames it lasts.
static u32 injected_last = 0;
static u32 swallowed = 0;   // Held, but hidden from the rest of the last frame (input_swallow).

// libctru's mapping of HID's shared memory. A remapping (NSA's patch of HID, Rehid) changes only the entries libctru
// reads: the headers keep the hardware's state. Pad header: the buttons as read (0x1C), the Circle Pad's raw position
// (0x20); touch header (at 0xA8): the raw touch, its "pressed" byte at 0xC4.
extern vu32* hidSharedMem;

#define PHYSICAL_BUTTONS 0x00000FFFu   // A to Y: the Circle Pad's bits are left as HID gives them

// ZL, ZR and the C-Stick (ir:rst): NSA's IR hook leaves them as pressed in ir:rst's shared memory, past its ring, with a
// mark (tools/hidhook/irhook.c).
extern vu32* irrstSharedMem;
#define PHYSICAL_IR_KEYS 0x0F00C000u
#define PHYSICAL_IR_OFFSET 0x100
#define PHYSICAL_IR_MAGIC 0x53594850u   // "PHYS"

static bool physical = false;

void input_use_physical(bool on) {
    physical = on;
}

static void input_physical(u32* held, touchPosition* pos) {
    // Emulators fill only the entries: no raw Circle Pad position at all (the hardware's centre is far from 0).
    if(hidSharedMem == NULL || hidSharedMem[8] == 0) {
        return;
    }

    *held = (*held & ~PHYSICAL_BUTTONS) | (hidSharedMem[7] & PHYSICAL_BUTTONS);
    if(irrstSharedMem != NULL && irrstSharedMem[PHYSICAL_IR_OFFSET / 4 + 1] == PHYSICAL_IR_MAGIC) {
        *held = (*held & ~PHYSICAL_IR_KEYS) | (irrstSharedMem[PHYSICAL_IR_OFFSET / 4] & PHYSICAL_IR_KEYS);
    }

    if((hidSharedMem[49] & 0xFF) == 0) {
        *held &= ~KEY_TOUCH;
        pos->px = 0;
        pos->py = 0;
    }
}

void input_scan() {
    hidScanInput();

    u32 held = hidKeysHeld();
    hidTouchRead(&touch);
    if(physical) {
        input_physical(&held, &touch);
    }

    u32 injected = 0;
    if(inject_frames > 0) {
        injected = inject_keys;
        inject_frames--;

        if(injected & KEY_TOUCH) {
            touch.px = inject_x;
            touch.py = inject_y;

            if(inject_total > 1) {
                // Frames are counted down: how far along the drag is.
                u32 done = inject_total - inject_frames - 1;
                int steps = (int) (inject_total - 1);
                touch.px = (u16) (inject_x + ((int) inject_x_to - (int) inject_x) * (int) done / steps);
                touch.py = (u16) (inject_y + ((int) inject_y_to - (int) inject_y) * (int) done / steps);
            }
        }
    }

    // Down and up come from the combined state, so an injected press behaves
    // exactly like a real one.
    u32 previous = keys_held;
    u32 taken = swallowed;
    swallowed = 0;
    // A guided tour lets through only what its step asks for (coach.h).
    keys_held = coach_filter(held | injected, &touch);
    // One swallowed in the last frame and still held is not a new press.
    keys_down = keys_held & ~(previous | taken);
    keys_up = previous & ~keys_held;
    injected_last = injected;
}

void input_swallow(u32 keys) {
    swallowed |= keys_held & keys;
    keys_down &= ~keys;
    keys_held &= ~keys;
}

u32 input_keys_down() {
    return keys_down;
}

u32 input_keys_held() {
    return keys_held;
}

u32 input_keys_up() {
    return keys_up;
}

void input_touch_read(touchPosition* pos) {
    *pos = touch;
}

void input_inject_keys(u32 keys, u32 frames) {
    inject_keys = keys;
    inject_frames = frames > 0 ? frames : 1;
}

void input_inject_tap(u16 x, u16 y, u32 frames) {
    inject_x = x;
    inject_y = y;
    inject_total = 0;
    input_inject_keys(KEY_TOUCH, frames);
}

void input_inject_drag(u16 x, u16 y1, u16 y2, u32 frames) {
    input_inject_slide(x, y1, x, y2, frames);
}

void input_inject_slide(u16 x1, u16 y1, u16 x2, u16 y2, u32 frames) {
    inject_x = x1;
    inject_x_to = x2;
    inject_y = y1;
    inject_y_to = y2;
    inject_total = frames > 1 ? frames : 2;
    input_inject_keys(KEY_TOUCH, inject_total);
}
