#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <3ds.h>

#include "rehid.h"
#include "remap.h"
#include "resources.h"
#include "section.h"
#include "task/uitask.h"
#include "../core/core.h"
#include "../core/xferturn.h"

// Utilities -> Button remapping: NSA's own remapping (remap.h). The list: the mode (NSA's remapping, off, or Rehid,
// another HID module: while it is installed nothing here can be changed, and NSA offers to move its remappings over and
// uninstall it), then with NSA's on: every game's (global) remapping, the games that have one of their own, adding a
// game, and what to do when the buttons stop working. A remapping opens in an editor: button rules, buttons that touch
// the screen, touch zones that press buttons, the Circle Pad and the D-Pad, the Circle Pad's dead zone. Every change is
// written at once: the global one to the patch on the SD card (it applies when the console starts again: leaving offers
// to restart), a game's to its own file (the next time that game starts).
//
// Buttons are taken by pressing them, as they are on the console: while a remapping is on the SD card NSA reads the
// buttons HID keeps beside the remapped ones (input_use_physical), so the remapping in use does not get in the way. A
// screen waits for keys to go down and finishes when they are all let go, so any key (B too) can be taken; leaving it is
// a tap on its button.

#define G_A "\xEE\x80\x80"
#define G_B "\xEE\x80\x81"

#define LIST_ROW_HEIGHT 34
#define EDITOR_ROW_HEIGHT 30
#define COUNT_OF(a) (sizeof(a) / sizeof(*(a)))

// Set when a remapping changed, so the list reads the files again when it shows.
static bool remapview_dirty = false;
// Set when the global remapping (the patch) changed: leaving the list offers to restart.
static bool remapview_global_changed = false;

// ---- the console, drawn with keys lit (the top screens) ----

// Keys the player presses in the accent, the keys the game gets in green.
static void rm_key(u32 press, u32 get, u32 key, float x, float y, float w, float h, float radius, const char* label) {
    const theme_current* t = theme();
    u32 fill = t->palette->surface;
    u32 ink = t->palette->text;
    u32 edge = t->palette->border;
    if(press & key) {
        fill = t->accent;
        ink = t->onAccent;
        edge = t->accent;
    } else if(get & key) {
        fill = t->palette->successSoft;
        ink = t->palette->success;
        edge = t->palette->success;
    }

    screen_frame_round_rect(x, y, w, h, radius, 1, edge, fill);
    if(label != NULL) {
        float tw = widget_text_width(label, WIDGET_SMALL_SCALE);
        widget_text_fit(label, x + (w - tw > 8 ? (w - tw) / 2 : 4), y + (h - widget_text_height(WIDGET_SMALL_SCALE)) / 2, WIDGET_SMALL_SCALE, ink, w - 8);
    }
}

static void rm_stick(u32 press, u32 get, float cx, float cy, float r, u32 up, u32 down, u32 left, u32 right, const char* label) {
    const theme_current* t = theme();
    screen_fill_circle(cx, cy, r + 1, t->palette->border);
    screen_fill_circle(cx, cy, r, t->palette->surface);
    const struct {
        u32 key;
        float dx;
        float dy;
    } marks[] = {{up, 0, -1}, {down, 0, 1}, {left, -1, 0}, {right, 1, 0}};
    for(u32 i = 0; i < COUNT_OF(marks); i++) {
        float mx = cx + marks[i].dx * (r - 6);
        float my = cy + marks[i].dy * (r - 6);
        u32 color = (press & marks[i].key) ? t->accent : (get & marks[i].key) ? t->palette->success : t->palette->border;
        screen_fill_circle(mx, my, (press | get) & marks[i].key ? (r > 14 ? 5 : 4) : 2.5f, color);
    }

    widget_text_centered(label, cx - r - 30, cx + r + 30, cy + r + 3, WIDGET_SMALL_SCALE, t->palette->textMuted);
}

// The console from the front (ZL, ZR and the C-Stick are the New 3DS's), in x1..x2 from y: 128 pixels high.
static void rm_draw_console(u32 press, u32 get, float x1, float y, float x2) {
    const theme_current* t = theme();
    float mid = (x1 + x2) / 2;

    rm_key(press, get, KEY_L, x1 + 8, y, 64, 18, 8, "L");
    rm_key(press, get, KEY_ZL, x1 + 76, y, 40, 18, 8, "ZL");
    rm_key(press, get, KEY_R, x2 - 72, y, 64, 18, 8, "R");
    rm_key(press, get, KEY_ZR, x2 - 116, y, 40, 18, 8, "ZR");

    float lx = x1 + 52;
    rm_stick(press, get, lx, y + 44, 20, KEY_CPAD_UP, KEY_CPAD_DOWN, KEY_CPAD_LEFT, KEY_CPAD_RIGHT, _("Circle Pad"));
    float dpy = y + 106;
    float arm = 14;
    rm_key(press, get, KEY_DUP, lx - arm / 2, dpy - arm * 1.5f, arm, arm, 3, NULL);
    rm_key(press, get, KEY_DDOWN, lx - arm / 2, dpy + arm / 2, arm, arm, 3, NULL);
    rm_key(press, get, KEY_DLEFT, lx - arm * 1.5f, dpy - arm / 2, arm, arm, 3, NULL);
    rm_key(press, get, KEY_DRIGHT, lx + arm / 2, dpy - arm / 2, arm, arm, 3, NULL);
    screen_fill_rect(lx - arm / 2 + 1, dpy - arm / 2, arm - 2, arm, t->palette->border);

    float rx = x2 - 52;
    rm_stick(press, get, rx, y + 36, 12, KEY_CSTICK_UP, KEY_CSTICK_DOWN, KEY_CSTICK_LEFT, KEY_CSTICK_RIGHT, _("C-Stick"));
    float fy = y + 100;
    float fr = 10;
    float gap = 17;
    rm_key(press, get, KEY_X, rx - fr, fy - gap - fr, fr * 2, fr * 2, fr, "X");
    rm_key(press, get, KEY_B, rx - fr, fy + gap - fr, fr * 2, fr * 2, fr, "B");
    rm_key(press, get, KEY_Y, rx - gap - fr, fy - fr, fr * 2, fr * 2, fr, "Y");
    rm_key(press, get, KEY_A, rx + gap - fr, fy - fr, fr * 2, fr * 2, fr, "A");

    rm_key(press, get, KEY_SELECT, mid - 62, y + 110, 58, 16, 8, "SELECT");
    rm_key(press, get, KEY_START, mid + 4, y + 110, 58, 16, 8, "START");
}

// A card with an icon, a title and a text.
static void rm_draw_card(float x1, float y1, float x2, float height, u32 icon, const char* title, const char* text) {
    const theme_current* t = theme();
    float cx = x1 + 12;
    float cw = x2 - x1 - 24;
    widget_card(cx, y1 + 10, cw, height);
    screen_draw_icon(icon, cx + 12, y1 + 22, 16, t->accent);
    widget_text_fit(title, cx + 36, y1 + 22, WIDGET_TITLE_SCALE, t->palette->text, cw - 48);
    if(text != NULL) {
        screen_draw_text_wrap(text, cx + 12, y1 + 48, WIDGET_TEXT_SCALE, t->palette->textMuted, cx + cw - 12);
    }
}

// ---- taking buttons ----

typedef struct {
    const char* title;     // English, translated when drawn.
    const char* text;
    u32 ignore;            // Held when the screen opened: taken only once let go and pressed again.
    u32 taken;
    bool cancelPressed;
    void* data;
    void (*done)(void* data, u32 keys);   // 0: left without keys.
} rm_capture;

#define CAPTURE_CANCEL_W 120
#define CAPTURE_CANCEL_H 30

static void rm_capture_cancel_rect(float bx1, float by1, float bx2, float by2, float* x, float* y) {
    *x = (bx1 + bx2 - CAPTURE_CANCEL_W) / 2;
    *y = by2 - CAPTURE_CANCEL_H - 10;
}

static void rm_capture_finish(ui_view* view, rm_capture* c, u32 keys) {
    void* data = c->data;
    void (*done)(void* data, u32 keys) = c->done;
    ui_pop();
    ui_destroy(view);
    free(c);
    // Taken: a sheet this came from (an entry's) closes instead of showing again.
    if(keys != 0) {
        sheet_confirmed();
    }

    done(data, keys);
}

static void rm_capture_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    rm_capture* c = (rm_capture*) data;
    u32 held = hidKeysHeld() & REMAP_KEYS_ALL;
    c->ignore &= held;
    held &= ~c->ignore;
    c->taken |= held;

    // Done when keys were pressed and are all let go.
    if(c->taken != 0 && held == 0) {
        rm_capture_finish(view, c, c->taken);
        return;
    }

    float x = 0;
    float y = 0;
    rm_capture_cancel_rect(bx1, by1, bx2, by2, &x, &y);
    touchPosition pos;
    hidTouchRead(&pos);
    if(hidKeysDown() & KEY_TOUCH) {
        c->cancelPressed = widget_touched(&pos, x, y, CAPTURE_CANCEL_W, CAPTURE_CANCEL_H);
    } else if(c->cancelPressed && (hidKeysUp() & KEY_TOUCH)) {
        c->cancelPressed = false;
        if(c->taken == 0) {
            rm_capture_finish(view, c, 0);
        }
    }
}

static void rm_capture_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    rm_capture* c = (rm_capture*) data;
    rm_draw_console(c->taken, 0, x1, y1 + 30, x2);
    widget_text_centered(i18n_translate_text(c->title), x1, x2, y1 + 8, WIDGET_TEXT_SCALE, theme()->palette->text);
}

static void rm_capture_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    rm_capture* c = (rm_capture*) data;
    const theme_current* t = theme();
    screen_draw_text_wrap(i18n_translate_text(c->text), x1 + 14, y1 + 12, WIDGET_TEXT_SCALE, t->palette->text, x2 - 14);

    char keys[160];
    rehid_keys_label(c->taken, keys, sizeof(keys));
    if(keys[0] != '\0') {
        widget_text_centered(keys, x1, x2, y1 + 92, WIDGET_TITLE_SCALE, t->accent);
    }

    float bx = 0;
    float by = 0;
    rm_capture_cancel_rect(x1, y1, x2, y2, &bx, &by);
    widget_button_centered(bx, by, CAPTURE_CANCEL_W, CAPTURE_CANCEL_H, _("Cancel"), c->cancelPressed);
}

// Opens the screen that takes keys; `done` gets them (0 when cancelled), after it closed.
static void rm_capture_open(const char* title, const char* text, void* data, void (*done)(void* data, u32 keys)) {
    rm_capture* c = (rm_capture*) calloc(1, sizeof(rm_capture));
    if(c == NULL) {
        done(data, 0);
        return;
    }

    c->title = title;
    c->text = text;
    c->ignore = hidKeysHeld() & REMAP_KEYS_ALL;
    c->data = data;
    c->done = done;

    ui_view* view = ui_create();
    view->name = _("Press the buttons");
    view->info = _("Let go of every button to finish");
    view->data = c;
    view->update = rm_capture_update;
    view->drawTop = rm_capture_draw_top;
    view->drawBottom = rm_capture_draw_bottom;
    ui_push(view);
}

// ---- a point or a box of the bottom screen ----

typedef struct {
    bool box;                 // A box (dragged) instead of a point (tapped).
    const char* text;
    bool touching;
    u16 startX;
    u16 startY;
    u16 nowX;
    u16 nowY;
    void* data;
    void (*done)(void* data, bool ok, u16 x, u16 y, u16 w, u16 h);
} rm_place;

// The game's 320x240 screen, drawn at 4:3 in the area: where it is.
static void rm_place_frame(float bx1, float by1, float bx2, float by2, float* x, float* y, float* w, float* h) {
    *h = by2 - by1 - 6;
    *w = *h * 4 / 3;
    *x = (bx1 + bx2 - *w) / 2;
    *y = by1 + 3;
}

static void rm_place_to_screen(float fx, float fy, float fw, float fh, const touchPosition* pos, u16* x, u16* y) {
    float px = (pos->px - fx) * 320 / fw;
    float py = (pos->py - fy) * 240 / fh;
    *x = (u16) (px < 1 ? 1 : px > 319 ? 319 : px);
    *y = (u16) (py < 1 ? 1 : py > 239 ? 239 : py);
}

static void rm_place_finish(ui_view* view, rm_place* p, bool ok) {
    u16 x = p->box ? (p->startX < p->nowX ? p->startX : p->nowX) : p->nowX;
    u16 y = p->box ? (p->startY < p->nowY ? p->startY : p->nowY) : p->nowY;
    u16 w = p->box ? (u16) abs((int) p->nowX - (int) p->startX) : 0;
    u16 h = p->box ? (u16) abs((int) p->nowY - (int) p->startY) : 0;
    void* data = p->data;
    void (*done)(void* data, bool ok, u16 x, u16 y, u16 w, u16 h) = p->done;
    ui_pop();
    ui_destroy(view);
    free(p);
    if(ok) {
        sheet_confirmed();
    }

    done(data, ok, x, y, w, h);
}

static void rm_place_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    rm_place* p = (rm_place*) data;
    if(hidKeysDown() & KEY_B) {
        rm_place_finish(view, p, false);
        return;
    }

    float fx, fy, fw, fh;
    rm_place_frame(bx1, by1, bx2, by2, &fx, &fy, &fw, &fh);
    touchPosition pos;
    hidTouchRead(&pos);
    if((hidKeysDown() & KEY_TOUCH) && widget_touched(&pos, fx, fy, fw, fh)) {
        p->touching = true;
        rm_place_to_screen(fx, fy, fw, fh, &pos, &p->startX, &p->startY);
        p->nowX = p->startX;
        p->nowY = p->startY;
    } else if(p->touching && (hidKeysHeld() & KEY_TOUCH)) {
        rm_place_to_screen(fx, fy, fw, fh, &pos, &p->nowX, &p->nowY);
    } else if(p->touching && !(hidKeysHeld() & KEY_TOUCH)) {
        p->touching = false;
        // A box needs some size: a mere tap starts again.
        if(!p->box || (abs((int) p->nowX - (int) p->startX) >= 8 && abs((int) p->nowY - (int) p->startY) >= 8)) {
            rm_place_finish(view, p, true);
        }
    }
}

static void rm_place_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    rm_place* p = (rm_place*) data;
    rm_draw_card(x1, y1, x2, y2 - y1 - 20, p->box ? ICON_SQUARE : ICON_DEVICE_MOBILE, p->box ? _("Draw the zone") : _("Tap the point"), i18n_translate_text(p->text));
}

static void rm_place_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    rm_place* p = (rm_place*) data;
    const theme_current* t = theme();
    float fx, fy, fw, fh;
    rm_place_frame(x1, y1, x2, y2, &fx, &fy, &fw, &fh);
    screen_frame_round_rect(fx, fy, fw, fh, 4, 1, t->palette->border, t->palette->surface);
    for(u32 i = 1; i < 8; i++) {
        screen_fill_rect(fx + fw * i / 8, fy + 1, 1, fh - 2, THEME_ALPHA(t->palette->border, 0x60));
    }

    for(u32 i = 1; i < 6; i++) {
        screen_fill_rect(fx + 1, fy + fh * i / 6, fw - 2, 1, THEME_ALPHA(t->palette->border, 0x60));
    }

    if(!p->touching) {
        return;
    }

    float sx = fx + p->startX * fw / 320;
    float sy = fy + p->startY * fh / 240;
    float nx = fx + p->nowX * fw / 320;
    float ny = fy + p->nowY * fh / 240;
    if(p->box) {
        float bx = sx < nx ? sx : nx;
        float by = sy < ny ? sy : ny;
        screen_frame_round_rect(bx, by, (sx < nx ? nx - sx : sx - nx) + 1, (sy < ny ? ny - sy : sy - ny) + 1, 2, 1, t->accent, THEME_ALPHA(t->accent, 0x50));
    } else {
        screen_fill_circle(nx, ny, 5, t->accent);
    }

    char where[48];
    snprintf(where, sizeof(where), "%u, %u", p->nowX, p->nowY);
    widget_badge(fx + 4, fy + 4, where, t->palette->surface, t->palette->text);
}

static void rm_place_open(bool box, const char* text, void* data, void (*done)(void* data, bool ok, u16 x, u16 y, u16 w, u16 h)) {
    rm_place* p = (rm_place*) calloc(1, sizeof(rm_place));
    if(p == NULL) {
        done(data, false, 0, 0, 0, 0);
        return;
    }

    p->box = box;
    p->text = text;
    p->data = data;
    p->done = done;

    ui_view* view = ui_create();
    view->name = box ? _("Touch zone") : _("Point on the screen");
    view->info = _(G_B " cancel");
    view->backArrow = true;
    view->data = p;
    view->update = rm_place_update;
    view->drawTop = rm_place_draw_top;
    view->drawBottom = rm_place_draw_bottom;
    ui_push(view);
}

// ---- restarting ----

static void rm_restart_answered(ui_view* view, void* data, u32 response) {
    if(response != PROMPT_YES) {
        return;
    }

    char busy[128];
    if(xferturn_describe(busy, sizeof(busy))) {
        prompt_display_notify(_("Busy"), _("Wait until the transfer ends."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    APT_HardwareResetAsync();
}

static void rm_ask_restart(const char* text) {
    prompt_display_yes_no(_("Restart"), text, COLOR_TEXT, NULL, NULL, rm_restart_answered);
}

void remapview_changed_elsewhere() {
    remapview_dirty = true;
}

void remapview_ask_restart() {
    rm_ask_restart(_("Restart the console now? The remapping changes with it."));
}

static void rm_restart(void* data) {
    rm_ask_restart(_("Restart the console now? The remapping changes with it."));
}

// ---- the editor of one remapping (0: the global one) ----

typedef enum {
    ED_KEY,
    ED_ADD_KEY,
    ED_TOUCH,
    ED_ADD_TOUCH,
    ED_BOX,
    ED_ADD_BOX,
    ED_STICKPOS,
    ED_ADD_STICKPOS,
    ED_STICK,
    ED_DEADZONE,
    ED_CDEADZONE,
    ED_MORE
} ed_kind;

typedef struct {
    ed_kind kind;
    u32 index;
} ed_row;

typedef struct {
    u64 titleId;              // 0: the global remapping.
    char name[128];           // The game's, or "Every game".
    remap_config config;
    bool fileExists;          // A game: it has a file of its own (it does not use the global remapping).
    bool built;
    ed_kind actionKind;
    u32 actionIndex;
    u32 pendingKeys;          // Keys taken for an entry still being made.
    remap_box pendingBox;     // A zone drawn, waiting for its button.
    u32 pendingDirection;     // A Circle Pad position being chosen: its direction (rm_directions).
} ed_data;

static const char* rm_stick_names[4] = {"Normal", "Circle Pad as D-Pad", "D-Pad as Circle Pad", "Swapped"};
static const u8 rm_deadzone_percent[] = {0, 5, 10, 15, 20, 25, 30, 40, 50};
static const u8 rm_turbo_rates[] = {0, 5, 8, 10, 12, 15, 20, 30};   // presses a second

// The Circle Pad positions a button can hold: a direction (x, y in thousandths), then how far.
static const struct {
    const char* name;
    s16 x;
    s16 y;
} rm_directions[8] = {
        {"Up", 0, 1000}, {"Up and right", 707, 707}, {"Right", 1000, 0}, {"Down and right", 707, -707},
        {"Down", 0, -1000}, {"Down and left", -707, -707}, {"Left", -1000, 0}, {"Up and left", -707, 707},
};
static const u8 rm_stick_amounts[] = {25, 50, 75, 100};   // percent of the way to the edge

// Which of rm_directions a position is closest to, and how far it is (percent).
static u32 rm_direction_of(s16 x, s16 y, u32* percent) {
    u32 best = 0;
    s32 bestDot = -0x7FFFFFFF;
    for(u32 i = 0; i < COUNT_OF(rm_directions); i++) {
        s32 dot = x * rm_directions[i].x + y * rm_directions[i].y;
        if(dot > bestDot) {
            bestDot = dot;
            best = i;
        }
    }

    if(percent != NULL) {
        s32 r = (s32) sqrtf((float) (x * x + y * y));
        *percent = (u32) ((r * 100 + REMAP_STICK_RANGE / 2) / REMAP_STICK_RANGE);
    }

    return best;
}

static u32 rm_deadzone_of(u32 percent) {
    return (percent * 156 + 50) / 100;
}

static u32 rm_percent_of(u32 deadzone) {
    return (deadzone * 100 + 78) / 156;
}

static u32 rm_changes(const remap_config* c) {
    return c->keyCount + c->touchCount + c->boxCount + c->stickCount + (c->stick != REMAP_STICK_NONE ? 1 : 0) + (c->deadzone != 0 ? 1 : 0) + (c->cdeadzone != 0 ? 1 : 0);
}

// Reads the remapping being edited again from the SD card (after a failure: what is really there).
static void ed_reload(ed_data* ed) {
    if(ed->titleId == 0) {
        remap_load(&ed->config, NULL);
    } else {
        remap_game_load(ed->titleId, &ed->config);
        ed->fileExists = remap_game_exists(ed->titleId);
    }
}

static void ed_save(ed_data* ed) {
    const char* why = NULL;
    Result res = ed->titleId == 0 ? remap_save(&ed->config, &why) : remap_game_save(ed->titleId, &ed->config, &why);
    if(R_FAILED(res)) {
        prompt_display_notify(_("Failure"), why != NULL ? i18n_translate_text(why) : _("Failed to save the remapping."), COLOR_TEXT, NULL, NULL, NULL);
        ed_reload(ed);
    } else if(ed->titleId == 0) {
        remapview_global_changed = true;
    } else {
        ed->fileExists = true;
        if(remap_hooks_pending()) {
            // The hooks the console runs are not the ones on the SD card yet: leaving offers to restart.
            remapview_global_changed = true;
            prompt_display_notify(_("Button remapping"), _("Saved. NSA's patch changed since the console started: this game's remapping works once the console restarts."), COLOR_TEXT, NULL, NULL, NULL);
        }
    }

    remapview_dirty = true;
    ed->built = false;
}

static void ed_row_text(ed_data* ed, ed_kind kind, u32 index, char* out, size_t size) {
    char a[160];
    char b[160];
    const remap_config* c = &ed->config;
    switch(kind) {
        case ED_KEY:
            rehid_keys_label(c->keys[index].press, a, sizeof(a));
            rehid_keys_label(c->keys[index].get, b, sizeof(b));
            snprintf(out, size, "%s  >  %s", a, b[0] != '\0' ? b : _("Nothing"));
            break;
        case ED_TOUCH:
            rehid_keys_label(c->touch[index].press, a, sizeof(a));
            snprintf(out, size, i18n_translate_text("%s  >  touch at %d, %d"), a, c->touch[index].x, c->touch[index].y);
            break;
        case ED_BOX:
            rehid_keys_label(c->boxes[index].get, b, sizeof(b));
            snprintf(out, size, i18n_translate_text("Zone %u, %u (%u x %u)  >  %s"), c->boxes[index].x, c->boxes[index].y, c->boxes[index].w, c->boxes[index].h, b);
            break;
        case ED_STICKPOS: {
            u32 percent = 0;
            u32 dir = rm_direction_of(c->sticks[index].x, c->sticks[index].y, &percent);
            rehid_keys_label(c->sticks[index].press, a, sizeof(a));
            snprintf(out, size, i18n_translate_text("%s  >  Circle Pad: %s, %lu %%"), a, i18n_translate_text(rm_directions[dir].name), percent);
            break;
        }
        case ED_ADD_STICKPOS: string_copy(out, _("Add a button that moves the Circle Pad"), size); break;
        case ED_ADD_KEY: string_copy(out, _("Add a button"), size); break;
        case ED_ADD_TOUCH: string_copy(out, _("Add a button that touches the screen"), size); break;
        case ED_ADD_BOX: string_copy(out, _("Add a touch zone that presses a button"), size); break;
        case ED_STICK: string_copy(out, _("Circle Pad and D-Pad"), size); break;
        case ED_DEADZONE: string_copy(out, _("Circle Pad dead zone"), size); break;
        case ED_CDEADZONE: string_copy(out, _("C-Stick dead zone"), size); break;
        default: string_copy(out, _("More"), size); break;
    }
}

static void ed_add(linked_list* items, ed_data* ed, ed_kind kind, u32 index) {
    list_item* item = (list_item*) calloc(1, sizeof(list_item));
    ed_row* row = (ed_row*) calloc(1, sizeof(ed_row));
    if(item == NULL || row == NULL) {
        free(item);
        free(row);
        return;
    }

    row->kind = kind;
    row->index = index;
    item->data = row;
    item->color = COLOR_TEXT;
    ed_row_text(ed, kind, index, item->name, sizeof(item->name));
    linked_list_add(items, item);
}

static void ed_clear(linked_list* items) {
    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        free(item->data);
        free(item);
        linked_list_iter_remove(&iter);
    }
}

static void ed_build(ed_data* ed, linked_list* items) {
    // The selection stays on the same row index when the list is made again.
    ed_clear(items);
    const remap_config* c = &ed->config;
    for(u32 i = 0; i < c->keyCount; i++) ed_add(items, ed, ED_KEY, i);
    if(c->keyCount < REMAP_KEYS_MAX) ed_add(items, ed, ED_ADD_KEY, 0);
    for(u32 i = 0; i < c->touchCount; i++) ed_add(items, ed, ED_TOUCH, i);
    if(c->touchCount < REMAP_TOUCH_MAX) ed_add(items, ed, ED_ADD_TOUCH, 0);
    for(u32 i = 0; i < c->boxCount; i++) ed_add(items, ed, ED_BOX, i);
    if(c->boxCount < REMAP_BOXES_MAX) ed_add(items, ed, ED_ADD_BOX, 0);
    for(u32 i = 0; i < c->stickCount; i++) ed_add(items, ed, ED_STICKPOS, i);
    if(c->stickCount < REMAP_STICKS_MAX) ed_add(items, ed, ED_ADD_STICKPOS, 0);
    ed_add(items, ed, ED_STICK, 0);
    ed_add(items, ed, ED_DEADZONE, 0);
    ed_add(items, ed, ED_CDEADZONE, 0);
    if(ed->titleId != 0) {
        ed_add(items, ed, ED_MORE, 0);
    }

    ed->built = true;
}

static u32 ed_icon(ed_kind kind) {
    switch(kind) {
        case ED_KEY: return ICON_ARROWS_SORT;
        case ED_TOUCH: return ICON_DEVICE_MOBILE;
        case ED_BOX: return ICON_SQUARE;
        case ED_STICKPOS: return ICON_DEVICE_GAMEPAD_2;
        case ED_STICK: return ICON_ARROWS_MAXIMIZE;
        case ED_DEADZONE:
        case ED_CDEADZONE: return ICON_ARROWS_DIAGONAL_MINIMIZE_2;
        case ED_MORE: return ICON_DOTS;
        default: return ICON_PLUS;
    }
}

static void ed_draw_row(void* data, list_item* item, float x, float y, float width, float height, bool selected) {
    ed_data* ed = (ed_data*) data;
    ed_row* row = (ed_row*) item->data;
    const theme_current* t = theme();
    u32 ink = 0;
    u32 muted = 0;
    widget_item_frame(x, y, width, height, selected, &ink, &muted);

    bool adding = row->kind == ED_ADD_KEY || row->kind == ED_ADD_TOUCH || row->kind == ED_ADD_BOX || row->kind == ED_ADD_STICKPOS;
    bool turbo = row->kind == ED_KEY && row->index < ed->config.keyCount && ed->config.keys[row->index].turbo != 0;
    screen_draw_icon(turbo ? ICON_BOLT : ed_icon(row->kind), x + 8, y + (height - 16) / 2, 16, adding && !selected ? t->accent : ink);
    float right = x + width - 8;

    const char* value = NULL;
    char percent[32];
    if(turbo) {
        snprintf(percent, sizeof(percent), i18n_translate_text("Turbo %u/s"), ed->config.keys[row->index].turbo);
        value = percent;
    } else if(row->kind == ED_STICK) {
        value = i18n_translate_text(rm_stick_names[ed->config.stick <= REMAP_STICK_SWAP ? ed->config.stick : 0]);
    } else if(row->kind == ED_DEADZONE || row->kind == ED_CDEADZONE) {
        u8 deadzone = row->kind == ED_DEADZONE ? ed->config.deadzone : ed->config.cdeadzone;
        if(deadzone == 0) {
            value = _("Off");
        } else {
            snprintf(percent, sizeof(percent), "%lu %%", rm_percent_of(deadzone));
            value = percent;
        }
    }

    if(value != NULL) {
        float vw = widget_text_width(value, WIDGET_TEXT_SCALE);
        if(vw > width / 2) {
            vw = width / 2;
        }

        widget_text_fit(value, right - vw, y + (height - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, muted, vw);
        right -= vw + 8;
    }

    widget_text_fit(item->name, x + 32, y + (height - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, adding && !selected ? t->accent : ink, right - x - 32);
}

static const char* ed_help(ed_kind kind) {
    switch(kind) {
        case ED_KEY: return "Pressing the first buttons gives the game the second ones (a turbo presses them again and again while held). A combo is taken before a single button.";
        case ED_ADD_KEY: return "A button (or several together) that the game sees as other buttons: press the ones you will press, then the ones the game gets.";
        case ED_TOUCH:
        case ED_ADD_TOUCH: return "A button that touches the bottom screen at a point, for games that need the touch screen for something often.";
        case ED_BOX:
        case ED_ADD_BOX: return "Touching a zone of the bottom screen presses a button: the game does not see that touch.";
        case ED_STICKPOS:
        case ED_ADD_STICKPOS: return "A button that holds the Circle Pad in one direction, as far as you choose: to walk slowly, for one.";
        case ED_STICK: return "The Circle Pad as the D-Pad, the D-Pad as the Circle Pad (pushed all the way), or both swapped.";
        case ED_DEADZONE: return "Small movements of the Circle Pad near its centre count as none: for a Circle Pad that drifts. The rest of its range still reaches the edge.";
        case ED_CDEADZONE: return "The same for the C-Stick of the New 3DS.";
        default: return "Copy the global remapping here, or delete this game's.";
    }
}

static void ed_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2, list_item* selected) {
    ed_data* ed = (ed_data*) data;
    const theme_current* t = theme();
    ed_row* row = selected != NULL ? (ed_row*) selected->data : NULL;

    u32 press = 0;
    u32 get = 0;
    const remap_config* c = &ed->config;
    if(row != NULL) {
        switch(row->kind) {
            case ED_KEY: press = c->keys[row->index].press; get = c->keys[row->index].get; break;
            case ED_TOUCH: press = c->touch[row->index].press; break;
            case ED_BOX: get = c->boxes[row->index].get; break;
            case ED_STICKPOS: {
                const remap_stickpos* s = &c->sticks[row->index];
                press = s->press;
                get = (s->x > 40 ? KEY_CPAD_RIGHT : s->x < -40 ? KEY_CPAD_LEFT : 0) | (s->y > 40 ? KEY_CPAD_UP : s->y < -40 ? KEY_CPAD_DOWN : 0);
                break;
            }
            case ED_STICK: {
                u32 dpad = KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT;
                u32 cpad = KEY_CPAD_UP | KEY_CPAD_DOWN | KEY_CPAD_LEFT | KEY_CPAD_RIGHT;
                if(c->stick == REMAP_STICK_TO_DPAD) { press = cpad; get = dpad; }
                if(c->stick == REMAP_DPAD_TO_STICK) { press = dpad; get = cpad; }
                if(c->stick == REMAP_STICK_SWAP) { press = cpad | dpad; }
                break;
            }
            default: break;
        }
    }

    // Whose remapping this is, the console with the entry lit, what the row does.
    const char* whose = ed->titleId == 0 ? _("Every game that has no remapping of its own, HOME Menu too. It changes when the console restarts.")
                        : ed->fileExists ? _("This game's own remapping, used instead of the global one. It changes the next time the game starts.")
                                         : _("This game uses the global remapping until you change something here.");
    widget_text_fit(ed->name, x1 + 10, y1 + 4, WIDGET_TEXT_SCALE, t->palette->text, x2 - x1 - 20);
    widget_text_fit(whose, x1 + 10, y1 + 20, WIDGET_SMALL_SCALE, t->palette->textMuted, x2 - x1 - 20);

    rm_draw_console(press, get, x1 + 40, y1 + 42, x2 - 40);
    if(row != NULL) {
        screen_draw_text_wrap(i18n_translate_text(ed_help(row->kind)), x1 + 12, y2 - 30, WIDGET_SMALL_SCALE, t->palette->textMuted, x2 - 12);
    }
}

// -- making entries --

static void ed_key_got(void* data, u32 keys) {
    ed_data* ed = (ed_data*) data;
    if(keys == 0) {
        return;
    }

    // The same buttons pressed and got only make sense as their own turbo: it starts on (its speed is changed on the row).
    remap_config* c = &ed->config;
    bool self = keys == ed->pendingKeys;
    if(ed->actionKind == ED_KEY && ed->actionIndex < c->keyCount) {
        u8 turbo = c->keys[ed->actionIndex].turbo;   // its turbo stays
        c->keys[ed->actionIndex] = (remap_key) {ed->pendingKeys, keys, self && turbo == 0 ? REMAP_TURBO_SELF : turbo};
    } else if(c->keyCount < REMAP_KEYS_MAX) {
        c->keys[c->keyCount++] = (remap_key) {ed->pendingKeys, keys, self ? REMAP_TURBO_SELF : 0};
    }

    ed_save(ed);
}

static void ed_key_pressed(void* data, u32 keys) {
    ed_data* ed = (ed_data*) data;
    if(keys == 0) {
        return;
    }

    ed->pendingKeys = keys;
    rm_capture_open("The buttons the game gets", "Now press the buttons the game should see instead (one, or several together), and let go.", ed, ed_key_got);
}

static void ed_start_key(ed_data* ed) {
    rm_capture_open("The buttons you will press", "Press the button you want to change (or several together, as a combo), and let go.", ed, ed_key_pressed);
}

static void ed_touch_placed(void* data, bool ok, u16 x, u16 y, u16 w, u16 h) {
    ed_data* ed = (ed_data*) data;
    if(!ok) {
        return;
    }

    remap_config* c = &ed->config;
    if(ed->actionKind == ED_TOUCH && ed->actionIndex < c->touchCount) {
        c->touch[ed->actionIndex] = (remap_touch) {ed->pendingKeys, x, y};
    } else if(c->touchCount < REMAP_TOUCH_MAX) {
        c->touch[c->touchCount++] = (remap_touch) {ed->pendingKeys, x, y};
    }

    ed_save(ed);
}

static void ed_touch_pressed(void* data, u32 keys) {
    ed_data* ed = (ed_data*) data;
    if(keys == 0) {
        return;
    }

    ed->pendingKeys = keys;
    rm_place_open(false, "Tap the point of the bottom screen the button will touch. The frame is the game's whole bottom screen.", ed, ed_touch_placed);
}

static void ed_start_touch(ed_data* ed) {
    rm_capture_open("The button that touches the screen", "Press the button that will touch the bottom screen, and let go.", ed, ed_touch_pressed);
}

static void ed_box_got(void* data, u32 keys) {
    ed_data* ed = (ed_data*) data;
    if(keys == 0) {
        return;
    }

    remap_config* c = &ed->config;
    remap_box* b = NULL;
    if(ed->actionKind == ED_BOX && ed->actionIndex < c->boxCount) {
        b = &c->boxes[ed->actionIndex];
    } else if(c->boxCount < REMAP_BOXES_MAX) {
        b = &c->boxes[c->boxCount++];
    }

    if(b != NULL) {
        *b = ed->pendingBox;
        b->get = keys;
        ed_save(ed);
    }
}

static void ed_box_placed(void* data, bool ok, u16 x, u16 y, u16 w, u16 h) {
    ed_data* ed = (ed_data*) data;
    if(!ok) {
        return;
    }

    // Changing a zone only moves it; a new one waits in `pendingBox` while its button is taken.
    if(ed->actionKind == ED_BOX && ed->actionIndex < ed->config.boxCount) {
        remap_box* b = &ed->config.boxes[ed->actionIndex];
        b->x = x;
        b->y = y;
        b->w = w;
        b->h = h;
        ed_save(ed);
        return;
    }

    ed->pendingBox = (remap_box) {0, x, y, w, h};
    rm_capture_open("The button the zone presses", "Press the button a touch in that zone should give the game, and let go.", ed, ed_box_got);
}

static void ed_start_box(ed_data* ed) {
    rm_place_open(true, "Draw the zone with your finger, from one corner to the other. A touch in it presses the button you choose next.", ed, ed_box_placed);
}

// A button that moves the Circle Pad: the button, then a direction, then how far (two sheets).
static ed_data* ed_stickpos_target = NULL;

static void ed_stickpos_amount(u32 index) {
    ed_data* ed = ed_stickpos_target;
    if(ed == NULL || index >= COUNT_OF(rm_stick_amounts) || ed->pendingDirection >= COUNT_OF(rm_directions)) {
        return;
    }

    s32 r = REMAP_STICK_RANGE * rm_stick_amounts[index] / 100;
    s16 x = (s16) (rm_directions[ed->pendingDirection].x * r / 1000);
    s16 y = (s16) (rm_directions[ed->pendingDirection].y * r / 1000);
    remap_config* c = &ed->config;
    if(ed->actionKind == ED_STICKPOS && ed->actionIndex < c->stickCount) {
        c->sticks[ed->actionIndex] = (remap_stickpos) {ed->pendingKeys, x, y};
    } else if(c->stickCount < REMAP_STICKS_MAX) {
        c->sticks[c->stickCount++] = (remap_stickpos) {ed->pendingKeys, x, y};
    }

    sheet_confirmed();   // the sheets under this one (the direction, a row's) are done
    ed_save(ed);
}

static void ed_sa_0(void* data) { ed_stickpos_amount(0); }
static void ed_sa_1(void* data) { ed_stickpos_amount(1); }
static void ed_sa_2(void* data) { ed_stickpos_amount(2); }
static void ed_sa_3(void* data) { ed_stickpos_amount(3); }

static void ed_stickpos_direction(u32 index) {
    ed_data* ed = ed_stickpos_target;
    if(ed == NULL || index >= COUNT_OF(rm_directions)) {
        return;
    }

    ed->pendingDirection = index;
    void (*runs[])(void*) = {ed_sa_0, ed_sa_1, ed_sa_2, ed_sa_3};
    _Static_assert(COUNT_OF(runs) == COUNT_OF(rm_stick_amounts), "one action per amount");
    static char labels[COUNT_OF(rm_stick_amounts)][16];
    sheet_action actions[COUNT_OF(rm_stick_amounts)];
    for(u32 i = 0; i < COUNT_OF(rm_stick_amounts); i++) {
        snprintf(labels[i], sizeof(labels[i]), "%u %%", rm_stick_amounts[i]);
        actions[i] = (sheet_action) {ICON_DEVICE_GAMEPAD_2, labels[i], false, runs[i], false,
                                     i == 0 ? _("A little: to walk slowly") : i == COUNT_OF(rm_stick_amounts) - 1 ? _("All the way") : NULL};
    }

    sheet_display_list(_("How far"), 0, actions, COUNT_OF(actions), ed);
    sheet_set_selected(COUNT_OF(rm_stick_amounts) - 1);
}

static void ed_sd_0(void* data) { ed_stickpos_direction(0); }
static void ed_sd_1(void* data) { ed_stickpos_direction(1); }
static void ed_sd_2(void* data) { ed_stickpos_direction(2); }
static void ed_sd_3(void* data) { ed_stickpos_direction(3); }
static void ed_sd_4(void* data) { ed_stickpos_direction(4); }
static void ed_sd_5(void* data) { ed_stickpos_direction(5); }
static void ed_sd_6(void* data) { ed_stickpos_direction(6); }
static void ed_sd_7(void* data) { ed_stickpos_direction(7); }

static void ed_stickpos_pressed(void* data, u32 keys) {
    ed_data* ed = (ed_data*) data;
    if(keys == 0) {
        return;
    }

    if((keys & ~REMAP_KEYS_HID) != 0) {
        prompt_display_notify(_("Button remapping"), _("ZL, ZR and the C-Stick cannot move the Circle Pad yet."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    ed->pendingKeys = keys;
    void (*runs[])(void*) = {ed_sd_0, ed_sd_1, ed_sd_2, ed_sd_3, ed_sd_4, ed_sd_5, ed_sd_6, ed_sd_7};
    _Static_assert(COUNT_OF(runs) == COUNT_OF(rm_directions), "one action per direction");
    sheet_action actions[COUNT_OF(rm_directions)];
    for(u32 i = 0; i < COUNT_OF(rm_directions); i++) {
        actions[i] = (sheet_action) {ICON_DEVICE_GAMEPAD_2, i18n_translate_text(rm_directions[i].name), false, runs[i], false, NULL};
    }

    u32 current = 0;
    if(ed->actionKind == ED_STICKPOS && ed->actionIndex < ed->config.stickCount) {
        current = rm_direction_of(ed->config.sticks[ed->actionIndex].x, ed->config.sticks[ed->actionIndex].y, NULL);
    }

    ed_stickpos_target = ed;
    sheet_display_list(_("Which way"), 0, actions, COUNT_OF(actions), ed);
    sheet_set_selected(current);
}

static void ed_start_stickpos(ed_data* ed) {
    rm_capture_open("The button that moves the Circle Pad", "Press the button that will hold the Circle Pad (or several together), and let go.", ed, ed_stickpos_pressed);
}

// A rule's turbo.
static ed_data* ed_turbo_target = NULL;

static void ed_set_turbo(u32 index) {
    ed_data* ed = ed_turbo_target;
    if(ed != NULL && index < COUNT_OF(rm_turbo_rates) && ed->actionKind == ED_KEY && ed->actionIndex < ed->config.keyCount) {
        ed->config.keys[ed->actionIndex].turbo = rm_turbo_rates[index];
        sheet_confirmed();   // the row's sheet under this one is done
        ed_save(ed);
    }
}

static void ed_tb_0(void* data) { ed_set_turbo(0); }
static void ed_tb_1(void* data) { ed_set_turbo(1); }
static void ed_tb_2(void* data) { ed_set_turbo(2); }
static void ed_tb_3(void* data) { ed_set_turbo(3); }
static void ed_tb_4(void* data) { ed_set_turbo(4); }
static void ed_tb_5(void* data) { ed_set_turbo(5); }
static void ed_tb_6(void* data) { ed_set_turbo(6); }
static void ed_tb_7(void* data) { ed_set_turbo(7); }

static void ed_turbo_open(void* data) {
    ed_data* ed = (ed_data*) data;
    if(ed->actionKind != ED_KEY || ed->actionIndex >= ed->config.keyCount) {
        return;
    }

    void (*runs[])(void*) = {ed_tb_0, ed_tb_1, ed_tb_2, ed_tb_3, ed_tb_4, ed_tb_5, ed_tb_6, ed_tb_7};
    _Static_assert(COUNT_OF(runs) == COUNT_OF(rm_turbo_rates), "one action per rate");
    static char labels[COUNT_OF(rm_turbo_rates)][32];
    sheet_action actions[COUNT_OF(rm_turbo_rates)];
    u32 current = 0;
    for(u32 i = 0; i < COUNT_OF(rm_turbo_rates); i++) {
        if(rm_turbo_rates[i] == 0) {
            string_copy(labels[i], _("Off"), sizeof(labels[i]));
        } else {
            snprintf(labels[i], sizeof(labels[i]), i18n_translate_text("%u presses a second"), rm_turbo_rates[i]);
        }

        if(rm_turbo_rates[i] == ed->config.keys[ed->actionIndex].turbo) {
            current = i;
        }

        actions[i] = (sheet_action) {ICON_BOLT, labels[i], false, runs[i], false,
                                     i == 0 ? _("Held for as long as you hold it") : i == 1 ? _("Slow: for games that miss fast presses") : NULL};
    }

    ed_turbo_target = ed;
    sheet_display_list(_("Turbo"), 0, actions, COUNT_OF(actions), ed);
    sheet_set_selected(current);
}

// -- an entry's sheet --

static void ed_entry_change(void* data) {
    ed_data* ed = (ed_data*) data;
    switch(ed->actionKind) {
        case ED_KEY: ed_start_key(ed); break;
        case ED_TOUCH: ed_start_touch(ed); break;
        case ED_BOX: ed_start_box(ed); break;
        case ED_STICKPOS: ed_start_stickpos(ed); break;
        default: break;
    }
}

static void ed_remove_at(void* list, u32 size, u32* count, u32 index) {
    if(index >= *count) {
        return;
    }

    u8* bytes = (u8*) list;
    memmove(bytes + index * size, bytes + (index + 1) * size, (*count - index - 1) * size);
    (*count)--;
}

static void ed_entry_delete(void* data) {
    ed_data* ed = (ed_data*) data;
    remap_config* c = &ed->config;
    switch(ed->actionKind) {
        case ED_KEY: ed_remove_at(c->keys, sizeof(*c->keys), &c->keyCount, ed->actionIndex); break;
        case ED_TOUCH: ed_remove_at(c->touch, sizeof(*c->touch), &c->touchCount, ed->actionIndex); break;
        case ED_BOX: ed_remove_at(c->boxes, sizeof(*c->boxes), &c->boxCount, ed->actionIndex); break;
        case ED_STICKPOS: ed_remove_at(c->sticks, sizeof(*c->sticks), &c->stickCount, ed->actionIndex); break;
        default: return;
    }

    ed_save(ed);
}

// -- the Circle Pad --

static ed_data* ed_sheet_target = NULL;   // The editor a Circle Pad sheet changes.

static void ed_set_stick(u8 mode) {
    if(ed_sheet_target != NULL) {
        ed_sheet_target->config.stick = mode;
        ed_save(ed_sheet_target);
    }
}

static void ed_stick_0(void* data) { ed_set_stick(REMAP_STICK_NONE); }
static void ed_stick_1(void* data) { ed_set_stick(REMAP_STICK_TO_DPAD); }
static void ed_stick_2(void* data) { ed_set_stick(REMAP_DPAD_TO_STICK); }
static void ed_stick_3(void* data) { ed_set_stick(REMAP_STICK_SWAP); }

static void ed_stick_open(ed_data* ed) {
    void (*runs[4])(void*) = {ed_stick_0, ed_stick_1, ed_stick_2, ed_stick_3};
    static const char* details[4] = {"Each works as itself", "The game sees the D-Pad, the Circle Pad stays still",
                                     "The D-Pad pushes the Circle Pad all the way", "Each one works as the other"};
    sheet_action actions[4];
    for(u32 i = 0; i < 4; i++) {
        actions[i] = (sheet_action) {i == ed->config.stick ? ICON_CHECK : ICON_ARROWS_MAXIMIZE, i18n_translate_text(rm_stick_names[i]), false, runs[i], false,
                                     i18n_translate_text(details[i])};
    }

    ed_sheet_target = ed;
    sheet_display_list(_("Circle Pad and D-Pad"), 0, actions, COUNT_OF(actions), ed);
    sheet_set_selected(ed->config.stick <= REMAP_STICK_SWAP ? ed->config.stick : 0);
}

static bool ed_sheet_cstick = false;   // The dead zone sheet is the C-Stick's.

static void ed_set_deadzone(u32 index) {
    if(ed_sheet_target != NULL && index < COUNT_OF(rm_deadzone_percent)) {
        u8 value = (u8) rm_deadzone_of(rm_deadzone_percent[index]);
        if(ed_sheet_cstick) {
            ed_sheet_target->config.cdeadzone = value;
        } else {
            ed_sheet_target->config.deadzone = value;
        }

        ed_save(ed_sheet_target);
    }
}

static void ed_dz_0(void* data) { ed_set_deadzone(0); }
static void ed_dz_1(void* data) { ed_set_deadzone(1); }
static void ed_dz_2(void* data) { ed_set_deadzone(2); }
static void ed_dz_3(void* data) { ed_set_deadzone(3); }
static void ed_dz_4(void* data) { ed_set_deadzone(4); }
static void ed_dz_5(void* data) { ed_set_deadzone(5); }
static void ed_dz_6(void* data) { ed_set_deadzone(6); }
static void ed_dz_7(void* data) { ed_set_deadzone(7); }
static void ed_dz_8(void* data) { ed_set_deadzone(8); }

static void ed_deadzone_open(ed_data* ed, bool cstick) {
    void (*runs[])(void*) = {ed_dz_0, ed_dz_1, ed_dz_2, ed_dz_3, ed_dz_4, ed_dz_5, ed_dz_6, ed_dz_7, ed_dz_8};
    _Static_assert(COUNT_OF(runs) == COUNT_OF(rm_deadzone_percent), "one action per dead zone");
    static char labels[COUNT_OF(rm_deadzone_percent)][24];
    sheet_action actions[COUNT_OF(rm_deadzone_percent)];
    u32 current = 0;
    for(u32 i = 0; i < COUNT_OF(rm_deadzone_percent); i++) {
        if(rm_deadzone_percent[i] == 0) {
            string_copy(labels[i], _("Off"), sizeof(labels[i]));
        } else {
            snprintf(labels[i], sizeof(labels[i]), "%u %%", rm_deadzone_percent[i]);
        }

        if(rm_deadzone_of(rm_deadzone_percent[i]) == (cstick ? ed->config.cdeadzone : ed->config.deadzone)) {
            current = i;
        }

        actions[i] = (sheet_action) {ICON_ARROWS_DIAGONAL_MINIMIZE_2, labels[i], false, runs[i], false,
                                     i == 0 ? _("The Circle Pad as the console reads it") : i <= 2 ? _("For a slight drift") : i <= 5 ? _("For a clear drift") : _("For a strong drift")};
    }

    ed_sheet_target = ed;
    ed_sheet_cstick = cstick;
    sheet_display_list(cstick ? _("C-Stick dead zone") : _("Circle Pad dead zone"), 0, actions, COUNT_OF(actions), ed);
    sheet_set_selected(current);
}

// -- More (a game's) --

static void ed_copy_global(void* data) {
    ed_data* ed = (ed_data*) data;
    remap_config global;
    remap_load(&global, NULL);
    ed->config = global;
    ed_save(ed);
}

static void ed_delete_answered(ui_view* view, void* data, u32 response) {
    ed_data* ed = (ed_data*) data;
    if(response != PROMPT_YES) {
        return;
    }

    if(!remap_game_delete(ed->titleId)) {
        error_display(NULL, NULL, _("Failed to delete the game's remapping."));
        return;
    }

    remap_config_init(&ed->config);
    ed->fileExists = false;
    ed->built = false;
    remapview_dirty = true;
}

static void ed_delete(void* data) {
    prompt_display_warning(_("Confirmation"), _("Delete this game's remapping? It uses the global one again."), COLOR_TEXT, data, NULL, ed_delete_answered);
}

static void ed_more(ed_data* ed) {
    sheet_action actions[2];
    u32 count = 0;
    actions[count++] = (sheet_action) {ICON_COPY, _("Copy the global remapping here"), false, ed_copy_global};
    if(ed->fileExists) {
        actions[count++] = (sheet_action) {ICON_TRASH, _("Delete this game's remapping"), true, ed_delete};
    }

    sheet_display_list(NULL, 0, actions, count, ed);
}

static void ed_update(ui_view* view, void* data, linked_list* items, list_item* selected, bool selectedTouched) {
    ed_data* ed = (ed_data*) data;
    if(hidKeysDown() & KEY_B) {
        ui_pop();
        ed_clear(items);
        list_destroy(view);
        if(ed_sheet_target == ed) {
            ed_sheet_target = NULL;
        }

        if(ed_stickpos_target == ed) {
            ed_stickpos_target = NULL;
        }

        if(ed_turbo_target == ed) {
            ed_turbo_target = NULL;
        }

        free(ed);
        return;
    }

    if(!ed->built) {
        ed_build(ed, items);
    }

    if(selected == NULL || selected->data == NULL || !(selectedTouched || (hidKeysDown() & KEY_A))) {
        return;
    }

    ed_row* row = (ed_row*) selected->data;
    ed->actionKind = row->kind;
    ed->actionIndex = row->index;
    switch(row->kind) {
        case ED_ADD_KEY: ed_start_key(ed); break;
        case ED_ADD_TOUCH: ed_start_touch(ed); break;
        case ED_ADD_BOX: ed_start_box(ed); break;
        case ED_ADD_STICKPOS: ed_start_stickpos(ed); break;
        case ED_STICK: ed_stick_open(ed); break;
        case ED_DEADZONE: ed_deadzone_open(ed, false); break;
        case ED_CDEADZONE: ed_deadzone_open(ed, true); break;
        case ED_MORE: ed_more(ed); break;
        case ED_KEY: {
            sheet_action actions[] = {
                    {ICON_PENCIL, _("Change"), false, ed_entry_change},
                    {ICON_BOLT, _("Turbo"), false, ed_turbo_open},
                    {ICON_TRASH, _("Delete"), true, ed_entry_delete},
            };
            sheet_display_list(selected->name, 0, actions, COUNT_OF(actions), ed);
            break;
        }
        default: {
            sheet_action actions[] = {
                    {ICON_PENCIL, _("Change"), false, ed_entry_change},
                    {ICON_TRASH, _("Delete"), true, ed_entry_delete},
            };
            sheet_display_list(selected->name, 0, actions, COUNT_OF(actions), ed);
            break;
        }
    }
}

// A game's own remapping is only read while NSA's remapping is on and Luma3DS loads it (it can be opened from Titles
// whatever the mode): said when one is opened, with the way to fix it.
static void ed_turn_on_answered(ui_view* view, void* data, u32 response) {
    if(response != PROMPT_YES) {
        return;
    }

    if(remap_luma_modules() != 1 && !remap_set_luma_modules(true)) {
        prompt_display_notify(_("Failure"), _("Luma3DS's options were not found (/luma/config.ini). Luma3DS 13 or later writes that file; with an older one, change them in its menu (hold SELECT while the console starts)."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    if(remap_get_mode() != REMAP_MODE_NSA) {
        remap_config config;
        remap_load(&config, NULL);   // What was kept aside when it was turned off, or none.
        const char* why = NULL;
        if(R_FAILED(remap_save(&config, &why))) {
            prompt_display_notify(_("Failure"), why != NULL ? i18n_translate_text(why) : _("Failed to turn the remapping on."), COLOR_TEXT, NULL, NULL, NULL);
            return;
        }
    }

    remapview_dirty = true;
    rm_ask_restart(_("NSA's remapping is on. This game's remapping is used from the next start of the console.\n\nRestart it now?"));
}

static void ed_check_active() {
    remap_mode mode = remap_get_mode();
    if(mode == REMAP_MODE_OFF) {
        prompt_display_yes_no(_("Button remapping"), _("NSA's remapping is off, so this game's own remapping is not used. Turn it on? It applies when the console restarts."),
                              COLOR_TEXT, NULL, NULL, ed_turn_on_answered);
    } else if(mode == REMAP_MODE_REHID) {
        prompt_display_notify(_("Button remapping"), _("Rehid is installed, so this game's own remapping is not used. Move Rehid's remappings to NSA in Button remapping, in Utilities."),
                              COLOR_TEXT, NULL, NULL, NULL);
    } else if(mode == REMAP_MODE_OTHER) {
        prompt_display_notify(_("Button remapping"), _("Another patch of the HID module is in /luma/sysmodules, so this game's own remapping is not used. Button remapping, in Utilities, can set it aside."), COLOR_TEXT, NULL, NULL, NULL);
    } else if(remap_luma_modules() == 0) {
        prompt_display_yes_no(_("Button remapping"), _("Luma3DS's option \"Enable loading external FIRMs and modules\" is off, so NSA's remapping is not loaded and this game's own remapping is not used. Turn the option on?"),
                              COLOR_TEXT, NULL, NULL, ed_turn_on_answered);
    }
}

static void ed_open(u64 titleId, const char* name) {
    ed_data* ed = (ed_data*) calloc(1, sizeof(ed_data));
    if(ed == NULL) {
        error_display(NULL, NULL, "Failed to allocate remapping data.");
        return;
    }

    ed->titleId = titleId;
    string_copy(ed->name, name, sizeof(ed->name));
    if(titleId == 0) {
        remap_load(&ed->config, NULL);
    } else {
        ed->fileExists = remap_game_exists(titleId);
        if(R_FAILED(remap_game_load(titleId, &ed->config))) {
            // Not a table NSA wrote: the hook ignores it (the game uses the global one); saving writes it again.
            prompt_display_notify(_("Button remapping"), _("This game's remapping file is damaged: the game uses the global remapping. A change here writes it again."),
                                  COLOR_TEXT, NULL, NULL, NULL);
        }
    }

    ui_view* view = list_display(titleId == 0 ? _("Global remapping") : _("Game remapping"), _(G_A " change    " G_B " back"), ed, ed_update, ed_draw_top);
    if(view == NULL) {
        free(ed);
        return;
    }

    list_style style = {.rowHeight = EDITOR_ROW_HEIGHT, .drawRow = ed_draw_row};
    list_set_style(view, &style);
    list_show_title_bar(view);
    if(titleId != 0) {
        ed_check_active();
    }
}

// ---- the list: the mode, the remappings, adding a game ----

typedef enum {
    RV_MODE,
    RV_GLOBAL,
    RV_TITLE,
    RV_ADD,
    RV_HELP
} rv_kind;

typedef struct {
    rv_kind kind;
    u64 titleId;
    list_item* title;      // task_title_item's (name and icon), or NULL.
    bool installed;
    u32 changes;
    bool readable;
} rv_entry;

typedef struct {
    ui_view* view;
    bool populated;
    remap_mode mode;
    int luma;                 // remap_luma_modules()
    bool pending;             // The patch on the SD card is newer than the console's start.
    bool askedRehid;
} rv_data;

static bool rv_title_installed(u64 titleId, FS_MediaType* media) {
    static const FS_MediaType medias[] = {MEDIATYPE_SD, MEDIATYPE_NAND, MEDIATYPE_GAME_CARD};
    for(u32 i = 0; i < COUNT_OF(medias); i++) {
        AM_TitleEntry entry;
        if(R_SUCCEEDED(AM_GetTitleInfo(medias[i], 1, &titleId, &entry))) {
            *media = medias[i];
            return true;
        }
    }

    return false;
}

static void rv_free_entries(linked_list* items) {
    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        rv_entry* entry = (rv_entry*) item->data;
        if(entry != NULL) {
            task_free_title(entry->title);
            free(entry);
        }

        free(item);
        linked_list_iter_remove(&iter);
    }
}

static void rv_add_entry(linked_list* items, rv_kind kind, u64 titleId, const char* name) {
    list_item* item = (list_item*) calloc(1, sizeof(list_item));
    rv_entry* entry = (rv_entry*) calloc(1, sizeof(rv_entry));
    if(item == NULL || entry == NULL) {
        free(item);
        free(entry);
        return;
    }

    entry->kind = kind;
    entry->titleId = titleId;
    entry->readable = true;
    item->data = entry;
    item->color = COLOR_TEXT;
    string_copy(item->name, name, sizeof(item->name));

    remap_config config;
    if(kind == RV_GLOBAL) {
        remap_load(&config, NULL);
        entry->changes = rm_changes(&config);
    } else if(kind == RV_TITLE) {
        entry->readable = R_SUCCEEDED(remap_game_load(titleId, &config));
        entry->changes = rm_changes(&config);
        FS_MediaType media = MEDIATYPE_SD;
        entry->installed = rv_title_installed(titleId, &media);
        if(entry->installed) {
            entry->title = task_title_item(media, titleId);
            if(entry->title != NULL && ((title_info*) entry->title->data)->hasMeta) {
                string_copy(item->name, entry->title->name, sizeof(item->name));
            }
        }
    }

    linked_list_add(items, item);
}

static int rv_compare(void* data, const void* p1, const void* p2) {
    const list_item* a = (const list_item*) p1;
    const list_item* b = (const list_item*) p2;
    const rv_entry* ea = (const rv_entry*) a->data;
    const rv_entry* eb = (const rv_entry*) b->data;
    if(ea->kind != eb->kind) {
        return (int) ea->kind - (int) eb->kind;
    }

    return strcasecmp(a->name, b->name);
}

static void rv_populate(rv_data* d, linked_list* items) {
    rv_free_entries(items);
    d->mode = remap_get_mode();
    d->luma = remap_luma_modules();
    if(d->mode == REMAP_MODE_NSA) {
        // Written by an older NSA: the same remapping with this NSA's hook (from the next start).
        bool hookCurrent = true;
        remap_config config;
        remap_load(&config, &hookCurrent);
        if(!hookCurrent) {
            const char* why = NULL;
            if(R_SUCCEEDED(remap_save(&config, &why))) {
                remapview_global_changed = true;   // the new hook works from the next start: leaving offers to restart
            }
        }
    }

    if(d->mode == REMAP_MODE_NSA) {
        remap_cleanup_rehid_ir();
        remap_cleanup_unused();
    }

    d->pending = d->mode == REMAP_MODE_NSA && remap_restart_pending();
    input_use_physical(d->mode == REMAP_MODE_NSA || d->mode == REMAP_MODE_REHID);

    rv_add_entry(items, RV_MODE, 0, _("Remapping"));
    if(d->mode == REMAP_MODE_NSA) {
        rv_add_entry(items, RV_GLOBAL, 0, _("Every game (global)"));
        u64 titles[256];
        u32 count = remap_game_list(titles, COUNT_OF(titles));
        for(u32 i = 0; i < count; i++) {
            char name[32];
            snprintf(name, sizeof(name), "%016llX", titles[i]);
            rv_add_entry(items, RV_TITLE, titles[i], name);
        }

        rv_add_entry(items, RV_ADD, 0, _("Add a game"));
    }

    rv_add_entry(items, RV_HELP, 0, _("If the buttons stop working"));
    linked_list_sort(items, d, rv_compare);
    d->populated = true;
    remapview_dirty = false;
}

// The mode row's tag and line.
static const char* rv_mode_tag(rv_data* d, bool* good, bool* bad) {
    *good = false;
    *bad = false;
    switch(d->mode) {
        case REMAP_MODE_NSA:
            *good = !d->pending && d->luma == 1;
            *bad = d->luma != 1;
            return _("On");
        case REMAP_MODE_REHID: return "Rehid";
        case REMAP_MODE_OTHER:
            *bad = true;
            return _("Another patch");
        default: return _("Off");
    }
}

static const char* rv_mode_line(rv_data* d) {
    switch(d->mode) {
        case REMAP_MODE_NSA:
            return d->luma != 1 ? _("Luma3DS does not load it") : d->pending ? _("Restart the console to apply the changes") : _("Active");
        case REMAP_MODE_REHID: return _("Rehid is installed: nothing to change here");
        case REMAP_MODE_OTHER: return _("A patch of the HID module that is not NSA's");
        default: return _("The console's own buttons");
    }
}

static void rv_draw_row(void* data, list_item* item, float x, float y, float width, float height, bool selected) {
    rv_data* d = (rv_data*) data;
    rv_entry* entry = (rv_entry*) item->data;
    const theme_current* t = theme();
    u32 ink = 0;
    u32 muted = 0;
    widget_item_frame(x, y, width, height, selected, &ink, &muted);

    float icon = height - 10;
    title_info* info = entry->title != NULL ? (title_info*) entry->title->data : NULL;
    if(info != NULL && info->hasMeta && info->meta.texture != 0) {
        widget_texture_rounded(info->meta.texture, x + 5, y + 5, icon, 4, t->palette->surface);
    } else {
        u32 glyph = entry->kind == RV_MODE ? ICON_DEVICE_GAMEPAD_2 : entry->kind == RV_GLOBAL ? ICON_WORLD : entry->kind == RV_ADD ? ICON_PLUS
                    : entry->kind == RV_HELP ? ICON_INFO_CIRCLE : ICON_DEVICE_GAMEPAD_2;
        widget_icon_placeholder(x + 5, y + 5, icon, glyph, selected ? THEME_ALPHA(t->onAccent, 0x40) : t->palette->background,
                                selected ? t->onAccent : entry->kind == RV_ADD ? t->accent : t->palette->textMuted);
    }

    float tx = x + 5 + icon + 8;
    float right = x + width - 8;
    char line[96];
    line[0] = '\0';
    const char* tag = NULL;
    bool good = false;
    bool bad = false;
    switch(entry->kind) {
        case RV_MODE:
            tag = rv_mode_tag(d, &good, &bad);
            string_copy(line, rv_mode_line(d), sizeof(line));
            break;
        case RV_GLOBAL:
        case RV_TITLE:
            if(!entry->readable) {
                tag = _("Damaged");
                bad = true;
            } else if(entry->changes == 0) {
                tag = _("None");
            } else {
                snprintf(line, sizeof(line), i18n_translate_text(entry->changes == 1 ? "%lu change" : "%lu changes"), entry->changes);
            }

            if(entry->kind == RV_TITLE && !entry->installed) {
                string_copy(line, _("Not on the console"), sizeof(line));
            } else if(entry->kind == RV_TITLE && entry->title != NULL) {
                char more[96];
                snprintf(more, sizeof(more), "%s%s%016llX", line, line[0] != '\0' ? "   " : "", entry->titleId);
                string_copy(line, more, sizeof(line));
            }

            break;
        case RV_ADD: string_copy(line, _("A remapping for one game only"), sizeof(line)); break;
        default: string_copy(line, _("How to get the buttons back"), sizeof(line)); break;
    }

    float tagW = 0;
    if(tag != NULL) {
        u32 back = selected ? THEME_ALPHA(t->onAccent, 0x40) : good ? t->palette->successSoft : bad ? THEME_ALPHA(t->palette->warning, 0x30) : t->accentSoft;
        u32 fore = selected ? t->onAccent : good ? t->palette->success : bad ? t->palette->warning : t->accent;
        tagW = widget_badge_right(right, y + 4, tag, back, fore);
    }

    widget_text_fit(item->name, tx, y + 4, WIDGET_TEXT_SCALE, ink, right - tagW - 6 - tx);
    widget_text_fit(line, tx, y + height - 4 - widget_text_height(WIDGET_SMALL_SCALE), WIDGET_SMALL_SCALE, muted, right - tx);
}

static void rv_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2, list_item* selected) {
    rv_data* d = (rv_data*) data;
    rv_entry* entry = selected != NULL ? (rv_entry*) selected->data : NULL;
    if(entry == NULL) {
        return;
    }

    switch(entry->kind) {
        case RV_MODE: {
            const char* text = NULL;
            switch(d->mode) {
                case REMAP_MODE_NSA:
                    text = d->luma != 1 ? _("NSA's remapping is on the SD card, but Luma3DS does not load it: its option \"Enable loading external FIRMs and modules\" is off. Press " G_A " to turn it on.")
                                        : _("NSA changes what the buttons do in every game, HOME Menu too, and in each game that has a remapping of its own. Press " G_A " to restart or turn the remapping off.");
                    break;
                case REMAP_MODE_REHID:
                    text = _("Rehid (another remapping, a module Luma3DS loads instead of the console's own) is installed, and NSA's remapping cannot go with it. Press " G_A " to move Rehid's remappings to NSA and uninstall Rehid.");
                    break;
                case REMAP_MODE_OTHER:
                    text = _("/luma/sysmodules/0004013000001D02.ips is a patch of the HID module that is not NSA's. Press " G_A " to set it aside (it is kept) and use NSA's remapping.");
                    break;
                default:
                    text = _("The buttons are the console's own. Press " G_A " to turn NSA's remapping on: it changes what the buttons do in every game, or in one.");
                    break;
            }

            rm_draw_card(x1, y1, x2, y2 - y1 - 20, ICON_DEVICE_GAMEPAD_2, _("Button remapping"), text);
            break;
        }
        case RV_GLOBAL:
            rm_draw_card(x1, y1, x2, y2 - y1 - 20, ICON_WORLD, _("Every game (global)"),
                         _("The remapping of every title that has none of its own, HOME Menu too. It changes when the console restarts. A game with a remapping of its own uses only that one."));
            break;
        case RV_TITLE:
            if(entry->title != NULL) {
                task_draw_title_info(view, entry->title->data, x1, y1, x2, y2);
            } else {
                char text[200];
                snprintf(text, sizeof(text), i18n_translate_text("Title %016llX is not on the console. Its remapping stays in /nsa/remap until you delete it."), entry->titleId);
                rm_draw_card(x1, y1, x2, y2 - y1 - 20, ICON_DEVICE_GAMEPAD_2, selected->name, text);
            }

            break;
        case RV_ADD:
            rm_draw_card(x1, y1, x2, y2 - y1 - 20, ICON_PLUS, _("Add a game"),
                         _("Choose a game installed on the console: its remapping is used instead of the global one, from the next time it starts. No restart needed."));
            break;
        default:
            rm_draw_card(x1, y1, x2, y2 - y1 - 20, ICON_INFO_CIRCLE, _("If the buttons stop working"),
                         _("Turn the console on holding SELECT: Luma3DS's menu opens before the remapping is loaded, and turning off \"Enable loading external FIRMs and modules\" gives the console its own buttons back. Press " G_A " for every step."));
            break;
    }
}

// ---- Luma3DS's option ----

typedef void (*rv_then)(rv_data* d);
static rv_then rv_luma_then = NULL;

static void rv_luma_answered(ui_view* view, void* data, u32 response) {
    rv_data* d = (rv_data*) data;
    if(response != PROMPT_YES) {
        return;
    }

    if(!remap_set_luma_modules(true)) {
        prompt_display_notify(_("Luma3DS"), _("Luma3DS's options were not found (/luma/config.ini). Luma3DS 13 or later writes that file; with an older one, change them in its menu (hold SELECT while the console starts)."),
                              COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    d->luma = 1;
    d->populated = false;
    if(rv_luma_then != NULL) {
        rv_luma_then(d);
    }
}

// Asks to turn Luma3DS's option on, then runs `then` (NULL: nothing more).
static void rv_ask_luma(rv_data* d, rv_then then) {
    rv_luma_then = then;
    prompt_display_yes_no(_("Luma3DS"), _("NSA's remapping needs Luma3DS's option \"Enable loading external FIRMs and modules\". Turn it on? It changes that one line of /luma/config.ini."),
                          COLOR_TEXT, d, NULL, rv_luma_answered);
}

static void rv_luma(void* data) {
    rv_ask_luma((rv_data*) data, NULL);
}

// ---- turning it on and off ----

static void rv_turn_on_now(rv_data* d) {
    remap_config config;
    remap_load(&config, NULL);   // What was kept aside when it was turned off, or none.
    const char* why = NULL;
    if(R_FAILED(remap_save(&config, &why))) {
        prompt_display_notify(_("Failure"), why != NULL ? i18n_translate_text(why) : _("Failed to turn the remapping on."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    // Done: the mode's sheet closes (a "No" to restarting would show it again, with actions that no longer apply).
    sheet_confirmed();
    remapview_global_changed = true;
    d->populated = false;
    if(remap_config_empty(&config)) {
        prompt_display_notify(_("Button remapping"), _("NSA's remapping is on. Choose every game's remapping, or add a game, below: it applies when the console starts again."), COLOR_TEXT, NULL, NULL, NULL);
    } else {
        rm_ask_restart(_("NSA's remapping is on again, as it was. It applies when the console starts again.\n\nRestart it now?"));
    }
}

static void rv_turn_on(void* data) {
    rv_data* d = (rv_data*) data;
    if(d->luma != 1) {
        rv_ask_luma(d, rv_turn_on_now);
        return;
    }

    rv_turn_on_now(d);
}

static void rv_turn_off_answered(ui_view* view, void* data, u32 response) {
    rv_data* d = (rv_data*) data;
    if(response != PROMPT_YES) {
        return;
    }

    if(!remap_turn_off()) {
        error_display(NULL, NULL, _("Failed to move the remapping's patch in /luma/sysmodules."));
        return;
    }

    remapview_global_changed = false;
    d->populated = false;
    rm_ask_restart(_("The remapping is off from the next start of the console: the buttons are the console's own again. NSA keeps it, to turn it on again as it was.\n\nRestart it now?"));
}

static void rv_turn_off(void* data) {
    prompt_display_yes_no(_("Button remapping"), _("Turn the remapping off? From the next start the console has its own buttons; NSA keeps the remapping."), COLOR_TEXT, data, NULL, rv_turn_off_answered);
}

// Someone else's patch of the HID module: set aside in /nsa/remap (kept, not deleted), then NSA's goes in its place.
static void rv_replace_other_answered(ui_view* view, void* data, u32 response) {
    rv_data* d = (rv_data*) data;
    if(response != PROMPT_YES) {
        return;
    }

    if(!remap_set_aside_other()) {
        error_display(NULL, NULL, _("Failed to move the other patch to /nsa/remap."));
        return;
    }

    d->mode = remap_get_mode();
    d->populated = false;
    remapview_dirty = true;
    rv_turn_on(d);
}

static void rv_replace_other(void* data) {
    prompt_display_yes_no(_("Button remapping"), _("Use NSA's remapping instead of the other patch of the HID module? That patch goes to /nsa/remap/other-hid.ips: it is kept, not deleted."),
                          COLOR_TEXT, data, NULL, rv_replace_other_answered);
}

// ---- Rehid ----

static char rv_report[1024];
static remap_config rv_imported;

static void rv_rehid_done(rv_data* d, bool imported) {
    sheet_confirmed();   // As rv_turn_on_now: the mode's sheet no longer applies.
    remapview_global_changed = true;
    d->populated = false;
    if(imported) {
        rm_ask_restart(_("Rehid is uninstalled and NSA's remapping has its remappings. Both change when the console starts again.\n\nRestart it now?"));
    } else {
        rm_ask_restart(_("Rehid is uninstalled: the console has its own buttons from the next start.\n\nRestart it now?"));
    }
}

static void rv_rehid_move_now(rv_data* d) {
    // Games' own remappings first (files of NSA's), then Rehid goes, then NSA's patch takes HID.
    char report[16];
    remap_import_rehid(&rv_imported, true, report, sizeof(report));
    if(!remap_uninstall_rehid()) {
        error_display(NULL, NULL, _("Failed to delete Rehid's module in /luma/sysmodules."));
        return;
    }

    const char* why = NULL;
    if(R_FAILED(remap_save(&rv_imported, &why))) {
        d->populated = false;
        prompt_display_notify(_("Failure"), why != NULL ? i18n_translate_text(why) : _("Failed to save the remapping."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    if(d->luma != 1) {
        rv_ask_luma(d, NULL);
    }

    rv_rehid_done(d, true);
}

static void rv_rehid_report_answered(ui_view* view, void* data, u32 response) {
    if(response == PROMPT_YES) {
        rv_rehid_move_now((rv_data*) data);
    }
}

static void rv_rehid_move(void* data) {
    rv_data* d = (rv_data*) data;

    // Checked before anything goes: on a console whose HID NSA does not know, Rehid stays.
    const char* why = NULL;
    if(!remap_hid_supported(&why)) {
        prompt_display_notify(_("Button remapping"), i18n_translate_text(why), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    if(!remap_import_rehid(&rv_imported, false, rv_report, sizeof(rv_report))) {
        static char text[1200];
        snprintf(text, sizeof(text), "%s\n\n%s", rv_report, _("Uninstall Rehid without its remapping?"));
        prompt_display_warning(_("Rehid"), text, COLOR_TEXT, d, NULL, rv_rehid_report_answered);
        return;
    }

    if(rv_report[0] != '\0') {
        static char text[1400];
        snprintf(text, sizeof(text), "%s\n\n%s\n\n%s", _("These parts of Rehid's remapping have nothing like them in NSA's, and stay behind (in /rehid, as a copy):"), rv_report,
                 _("Move the rest to NSA and uninstall Rehid?"));
        prompt_display_yes_no(_("Rehid"), text, COLOR_TEXT, d, NULL, rv_rehid_report_answered);
        return;
    }

    rv_rehid_move_now(d);
}

static void rv_rehid_uninstall_answered(ui_view* view, void* data, u32 response) {
    rv_data* d = (rv_data*) data;
    if(response != PROMPT_YES) {
        return;
    }

    if(!remap_uninstall_rehid()) {
        error_display(NULL, NULL, _("Failed to delete Rehid's module in /luma/sysmodules."));
        return;
    }

    rv_rehid_done(d, false);
}

static void rv_rehid_uninstall(void* data) {
    prompt_display_warning(_("Rehid"), _("Uninstall Rehid without moving its remapping to NSA? Its files in /rehid stay, as a copy."), COLOR_TEXT, data, NULL, rv_rehid_uninstall_answered);
}

static void rv_rehid_offer_answered(ui_view* view, void* data, u32 response) {
    if(response == PROMPT_YES) {
        rv_rehid_move(data);
    }
}

// ---- recovery ----

static void rv_help_open(void* data) {
    prompt_display_notify(_("If the buttons stop working"),
                          _("1. Hold POWER for a few seconds: the console turns off, whatever is on the screen.\n"
                            "2. Turn it on holding SELECT: Luma3DS's menu opens before the remapping is loaded. Untick \"Enable loading external FIRMs and modules\" and start: the console has its own buttons again.\n"
                            "3. Or take the SD card to a computer and delete /luma/sysmodules/0004013000001D02.ips.\n\n"
                            "Then open NSA and fix or turn off the remapping."),
                          COLOR_TEXT, NULL, NULL, NULL);
}

// What the remapping is doing now (the files, Luma3DS, the hooks' own report) and the report for people to send.
static void rv_check(void* data) {
    const char* verdict = NULL;
    const char* path = remap_report_save(&verdict);
    char text[768];
    if(path != NULL) {
        snprintf(text, sizeof(text), i18n_translate_text("%s\n\nEvery detail is in %s: send that file if the remapping does not work."),
                 verdict != NULL ? i18n_translate_text(verdict) : "", path);
    } else {
        snprintf(text, sizeof(text), "%s\n\n%s", verdict != NULL ? i18n_translate_text(verdict) : "", _("The report could not be written to the SD card."));
    }

    prompt_display_notify(_("Check the remapping"), text, COLOR_TEXT, NULL, NULL, NULL);
}

static void rv_mode_open(rv_data* d) {
    sheet_action actions[6];
    u32 count = 0;
    switch(d->mode) {
        case REMAP_MODE_OFF:
            actions[count++] = (sheet_action) {ICON_POWER, _("Turn NSA's remapping on"), false, rv_turn_on};
            break;
        case REMAP_MODE_NSA:
            if(d->luma != 1) {
                actions[count++] = (sheet_action) {ICON_PUZZLE, _("Let Luma3DS load it"), false, rv_luma};
            }

            if(d->pending) {
                actions[count++] = (sheet_action) {ICON_REFRESH, _("Restart the console"), false, rm_restart};
            }

            actions[count++] = (sheet_action) {ICON_POWER, _("Turn the remapping off"), true, rv_turn_off};
            break;
        case REMAP_MODE_REHID:
            actions[count++] = (sheet_action) {ICON_ARROWS_SORT, _("Move to NSA's remapping"), false, rv_rehid_move, false, _("Brings Rehid's remappings, then uninstalls Rehid")};
            actions[count++] = (sheet_action) {ICON_TRASH, _("Uninstall Rehid"), true, rv_rehid_uninstall};
            break;
        case REMAP_MODE_OTHER:
            actions[count++] = (sheet_action) {ICON_ARROWS_SORT, _("Use NSA's remapping instead"), false, rv_replace_other, false, _("The other patch is kept in /nsa/remap")};
            break;
        default:
            break;
    }

    actions[count++] = (sheet_action) {ICON_FILE_TEXT, _("Check the remapping"), false, rv_check, false, _("Whether it works, and a report to send")};
    actions[count++] = (sheet_action) {ICON_INFO_CIRCLE, _("If the buttons stop working"), false, rv_help_open};
    sheet_display_list(_("Button remapping"), 0, actions, count, d);
}

// -- picking a game: Titles' own screen (rows or grid, filters, search) --

static void rv_chosen(void* data, u64 titleId, FS_MediaType mediaType, const char* name) {
    ed_open(titleId, name);
}

static void rv_pick_open() {
    titles_choose(_("Choose a game"), NULL, rv_chosen);
}

// -- the list itself --

static void rv_update(ui_view* view, void* data, linked_list* items, list_item* selected, bool selectedTouched) {
    rv_data* d = (rv_data*) data;
    if(hidKeysDown() & KEY_B) {
        bool ask = remapview_global_changed && d->mode == REMAP_MODE_NSA && d->luma == 1 && remap_restart_pending();
        remapview_global_changed = false;
        ui_pop();
        rv_free_entries(items);
        list_destroy(view);
        free(d);
        if(ask) {
            rm_ask_restart(_("The remapping changes when the console starts again. Restart it now?"));
        }

        return;
    }

    if(!d->populated || remapview_dirty) {
        rv_populate(d, items);
    }

    // Rehid found: offered once, when the screen opens.
    if(!d->askedRehid) {
        d->askedRehid = true;
        if(d->mode == REMAP_MODE_REHID) {
            prompt_display_yes_no(_("Rehid"), _("Rehid is installed. NSA now has a button remapping of its own, that keeps the console's HID module (Rehid replaces it), and the two cannot go together.\n\nMove Rehid's remappings to NSA and uninstall Rehid?"),
                                  COLOR_TEXT, d, NULL, rv_rehid_offer_answered);
            return;
        }
    }

    if(selected == NULL || selected->data == NULL || !(selectedTouched || (hidKeysDown() & KEY_A))) {
        return;
    }

    rv_entry* entry = (rv_entry*) selected->data;
    switch(entry->kind) {
        case RV_MODE: rv_mode_open(d); break;
        case RV_GLOBAL: ed_open(0, selected->name); break;
        case RV_TITLE: ed_open(entry->titleId, selected->name); break;
        case RV_ADD: rv_pick_open(); break;
        default: rv_help_open(NULL); break;
    }
}

void remapview_open() {
    rv_data* d = (rv_data*) calloc(1, sizeof(rv_data));
    if(d == NULL) {
        error_display(NULL, NULL, "Failed to allocate remapping data.");
        return;
    }

    ui_view* view = list_display(_("Button remapping"), _(G_A " open    " G_B " back"), d, rv_update, rv_draw_top);
    if(view == NULL) {
        free(d);
        return;
    }

    d->view = view;
    list_style style = {.rowHeight = LIST_ROW_HEIGHT, .drawRow = rv_draw_row};
    list_set_style(view, &style);
    list_show_title_bar(view);
}

void remapview_open_title(u64 titleId) {
    char name[128];
    snprintf(name, sizeof(name), "%016llX", titleId);
    FS_MediaType media = MEDIATYPE_SD;
    if(rv_title_installed(titleId, &media)) {
        list_item* item = task_title_item(media, titleId);
        if(item != NULL) {
            if(((title_info*) item->data)->hasMeta) {
                string_copy(name, item->name, sizeof(name));
            }

            task_free_title(item);
        }
    }

    ed_open(titleId, name);
}
