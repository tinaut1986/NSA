#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>

#include "remap.h"
#include "stickview.h"
#include "../core/core.h"
#include "../core/ui/keys.h"

// Button remapping -> a remapping -> Circle Pad or C-Stick: the stick's dead zone and full reach, seen (GBAtemp, 2026-12-06:
// "Outer Dead Zone" like AnalogsEnhancerKai's on the Vita, for a C-Stick hard to push to its edge or a stick with a side
// that never gets there). The top screen draws the stick large: the dead zone, the ring past the full reach (counts as
// the edge), how far it has reached in each direction (green where that counts as the edge, amber where it never gets
// there) and where it is now; beside it what a game sees, with remap_stick_apply (the hooks' own arithmetic), so a
// change shows before it is saved. NSA reads the sticks untouched by the remapping through its own title's table
// (remap_self_sync); until NSA restarts with it, the screen says so and does not calibrate.

#define COUNT_OF(a) (sizeof(a) / sizeof(*(a)))

#define SV_RANGE REMAP_STICK_RANGE   // stick units from the centre to the edge
#define SV_SECTORS 48                // directions whose reach is kept
#define SV_INNER_MAX 50              // percent: the largest dead zone (as the old sheet's)
#define SV_GAP 10                    // percent: the least room between the dead zone and the full reach
#define SV_REST_MS 1500              // the stick let go this long gives its rest
#define SV_REST_MOVED 40             // ... unless it moves further than this (still held): it starts again
#define SV_TURN_REACHED 60           // a direction counts as turned through once pushed this far
#define SV_TURN_DONE 40              // back under this, every direction turned through: the calibration ends
#define SV_DRIFT_MARGIN 6            // the dead zone a calibration gives: the rest's wobble and this
#define SV_EDGE_MARGIN 3             // the full reach it gives: the weakest direction less this
#define SV_EDGE_OFF 153              // a weakest direction this far out needs no full reach

typedef enum {
    SV_LIVE,
    SV_REST,     // calibrating: let go of the stick
    SV_TURN      // calibrating: turn it all the way round
} sv_step;

typedef struct {
    bool cstick;
    bool present;            // the console has this stick (an Old 3DS has no C-Stick)
    bool raw;                // NSA reads it untouched by the remapping (remap_self_sticks_raw)
    u8 inner;                // being edited, stick units, 0 = off
    u8 outer;
    u8 startInner;           // as the screen opened
    u8 startOuter;
    s16 x, y;                // the stick as read
    s16 gx, gy;              // what a game sees of it
    u8 reach[SV_SECTORS];    // the furthest it went in each direction (0: not yet)
    sv_step step;
    u64 stepAt;
    u8 restMax;
    bool calibrated;         // the last calibration's result is what is shown
    int row;                 // 0 the dead zone, 1 the full reach
    int pressedButton;
    int pressedAdjust;       // row * 2 + (0 minus, 1 plus) under a finger, or -1
    u64 holdAt[4];

    ui_view* view;
    void* data;
    void (*done)(void* data, u8 inner, u8 outer);
} sv_data;

static u32 sv_percent(u32 units) {
    return (units * 100 + SV_RANGE / 2) / SV_RANGE;
}

static u8 sv_units(u32 percent) {
    return (u8) ((percent * SV_RANGE + 50) / 100);
}

static u32 sv_outer_eff(const sv_data* d) {
    return d->outer != 0 ? d->outer : SV_RANGE;
}

// The dead zone within its limits, and the full reach at least SV_GAP past it (or off).
static void sv_clamp(sv_data* d) {
    if(d->inner > sv_units(SV_INNER_MAX)) {
        d->inner = sv_units(SV_INNER_MAX);
    }

    if(d->outer != 0) {
        u8 low = sv_units(sv_percent(d->inner) + SV_GAP);
        if(d->outer < low) {
            d->outer = low;
        }

        if(d->outer >= SV_RANGE) {
            d->outer = 0;
        }
    }
}

// One step (a percent) of a zone: `row` 0 the dead zone, 1 the full reach; the full reach goes from 99 % to off.
static void sv_adjust(sv_data* d, int row, int delta) {
    d->calibrated = false;
    if(row == 0) {
        int p = (int) sv_percent(d->inner) + delta;
        if(p < 0 || p > SV_INNER_MAX) {
            return;
        }

        if(d->outer != 0 && p + SV_GAP > (int) sv_percent(d->outer)) {
            return;   // the full reach stays where it is: move it first
        }

        d->inner = p == 0 ? 0 : sv_units((u32) p);
        return;
    }

    int p = d->outer == 0 ? 100 : (int) sv_percent(d->outer);
    p += delta;
    if(p >= 100) {
        d->outer = 0;
    } else if(p >= (int) sv_percent(d->inner) + SV_GAP) {
        d->outer = sv_units((u32) p);
    }
}

static u32 sv_sector(s32 x, s32 y) {
    float a = atan2f((float) y, (float) x);   // -pi..pi
    int s = (int) ((a + (float) M_PI) / (2 * (float) M_PI) * SV_SECTORS);
    return (u32) (s < 0 ? 0 : s >= SV_SECTORS ? SV_SECTORS - 1 : s);
}

static u32 sv_radius(s32 x, s32 y) {
    return (u32) (sqrtf((float) (x * x + y * y)) + 0.5f);
}

static u32 sv_covered(const sv_data* d, u32 least, u32* weakest) {
    u32 n = 0;
    u32 low = 255;
    for(u32 i = 0; i < SV_SECTORS; i++) {
        if(d->reach[i] >= least && d->reach[i] > 0) {
            n++;
        }

        if(d->reach[i] < low) {
            low = d->reach[i];
        }
    }

    if(weakest != NULL) {
        *weakest = low;
    }

    return n;
}

static void sv_calibrate_start(sv_data* d) {
    d->step = SV_REST;
    d->stepAt = osGetTime();
    d->restMax = 0;
    d->calibrated = false;
}

// The rest's wobble and the weakest direction give the zones.
static void sv_calibrate_finish(sv_data* d) {
    u32 weakest = 0;
    sv_covered(d, 0, &weakest);
    d->inner = d->restMax > SV_DRIFT_MARGIN ? (u8) (d->restMax + SV_DRIFT_MARGIN) : 0;
    if(weakest >= SV_EDGE_OFF) {
        d->outer = 0;
    } else {
        d->outer = (u8) (weakest > SV_EDGE_MARGIN ? weakest - SV_EDGE_MARGIN : weakest);
        if(d->outer == 0) {
            d->outer = 1;
        }
    }

    // Within the limits: the dead zone gives way (a stick that drifts far and reaches little is worn out anyway).
    if(d->inner > sv_units(SV_INNER_MAX)) {
        d->inner = sv_units(SV_INNER_MAX);
    }

    if(d->outer != 0 && d->outer < sv_units(sv_percent(d->inner) + SV_GAP)) {
        u32 p = sv_percent(d->outer);
        d->inner = p > SV_GAP ? sv_units(p - SV_GAP) : 0;
    }

    sv_clamp(d);
    d->step = SV_LIVE;
    d->calibrated = true;
}

// ---- drawing ----

static void sv_cross(float cx, float cy, float r, u32 color) {
    screen_fill_rect(cx - r, cy, r * 2, 1, color);
    screen_fill_rect(cx, cy - r, 1, r * 2, color);
}

// The stick large: its zones, its reach in each direction, where it is.
static void sv_draw_stick(const sv_data* d, float cx, float cy, float R) {
    const theme_current* t = theme();
    float k = R / SV_RANGE;
    u32 outerEff = sv_outer_eff(d);

    screen_fill_circle(cx, cy, R + 1, t->palette->border);
    if(d->outer != 0) {
        // Past the full reach: counts as the edge.
        screen_fill_circle(cx, cy, R, THEME_ALPHA(t->palette->success, 0x40));
        screen_fill_circle(cx, cy, d->outer * k, t->palette->surface);
    } else {
        screen_fill_circle(cx, cy, R, t->palette->surface);
    }

    if(d->inner != 0) {
        screen_fill_circle(cx, cy, d->inner * k + 1, THEME_ALPHA(t->palette->warning, 0xC0));
        screen_fill_circle(cx, cy, d->inner * k, THEME_ALPHA(t->palette->warning, 0x60));
    }

    sv_cross(cx, cy, R, THEME_ALPHA(t->palette->border, 0xC0));

    // How far it went in each direction.
    for(u32 i = 0; i < SV_SECTORS; i++) {
        if(d->reach[i] == 0) {
            continue;
        }

        float a = ((i + 0.5f) / SV_SECTORS) * 2 * (float) M_PI - (float) M_PI;
        float r = d->reach[i] * k;
        if(r > R + 6) {
            r = R + 6;
        }

        bool full = d->reach[i] + 1 >= outerEff;
        screen_fill_circle(cx + cosf(a) * r, cy - sinf(a) * r, 3, full ? t->palette->success : t->palette->warning);
    }

    if(!d->present) {
        return;
    }

    // Where it is now: a ring.
    float px = d->x * k;
    float py = -d->y * k;
    float len = sqrtf(px * px + py * py);
    if(len > R + 6) {
        px = px * (R + 6) / len;
        py = py * (R + 6) / len;
    }

    screen_fill_circle(cx + px, cy + py, 6, t->palette->text);
    screen_fill_circle(cx + px, cy + py, 4, t->palette->surface);
}

// What a game sees: a smaller stick with a dot, green at the edge.
static void sv_draw_game(const sv_data* d, float cx, float cy, float r, u32 outPercent) {
    const theme_current* t = theme();
    bool full = outPercent >= 99;
    screen_fill_circle(cx, cy, r + (full ? 2 : 1), full ? t->palette->success : t->palette->border);
    screen_fill_circle(cx, cy, r, t->palette->surface);
    sv_cross(cx, cy, r, THEME_ALPHA(t->palette->border, 0xC0));
    if(!d->present) {
        return;
    }

    float k = r / SV_RANGE;
    float px = d->gx * k;
    float py = -d->gy * k;
    screen_fill_circle(cx + px, cy + py, 5, full ? t->palette->success : t->accent);
}

static void sv_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    sv_data* d = (sv_data*) data;
    const theme_current* t = theme();
    float lineH = widget_text_height(WIDGET_SMALL_SCALE) + 3;

    float R = (y2 - y1 - 44) / 2;
    if(R > 90) {
        R = 90;
    }

    float cx = x1 + 18 + R;
    float cy = y1 + 12 + R;
    sv_draw_stick(d, cx, cy, R);
    widget_text_centered(d->cstick ? _("C-Stick") : _("Circle Pad"), cx - R, cx + R, cy + R + 10, WIDGET_SMALL_SCALE, t->palette->textMuted);

    // The right column: what a game sees, then the zones or the calibration's step.
    float colX1 = cx + R + 22;
    float colX2 = x2 - 10;
    float mid = (colX1 + colX2) / 2;
    float gr = 40;
    float gy = y1 + 12 + gr;
    u32 outPercent = sv_percent(sv_radius(d->gx, d->gy));
    if(outPercent > 100) {
        outPercent = 100;
    }

    sv_draw_game(d, mid, gy, gr, outPercent);
    float y = gy + gr + 6;
    widget_text_centered(_("What a game sees"), colX1, colX2, y, WIDGET_SMALL_SCALE, t->palette->textMuted);
    y += lineH + 2;

    char text[96];
    widget_progress(colX1 + 4, y + 4, colX2 - colX1 - 50, 6, outPercent / 100.0f);
    snprintf(text, sizeof(text), "%lu %%", outPercent);
    widget_text_fit(text, colX2 - 40, y, WIDGET_SMALL_SCALE, outPercent >= 99 ? t->palette->success : t->palette->text, 40);
    y += lineH + 6;

    if(!d->present) {
        widget_text_fit(_("This console has no C-Stick."), colX1, y, WIDGET_SMALL_SCALE, t->palette->warning, colX2 - colX1);
        return;
    }

    if(d->step == SV_REST) {
        widget_text_fit(_("Calibrating 1 of 2"), colX1, y, WIDGET_TEXT_SCALE, t->accent, colX2 - colX1);
        y += widget_text_height(WIDGET_TEXT_SCALE) + 4;
        screen_draw_text_wrap(_("Let go of the stick and leave it still."), colX1, y, WIDGET_SMALL_SCALE, t->palette->text, colX2);
        float progress = (float) (osGetTime() - d->stepAt) / SV_REST_MS;
        widget_progress(colX1 + 4, y2 - 16, colX2 - colX1 - 8, 6, progress > 1 ? 1 : progress);
        return;
    }

    if(d->step == SV_TURN) {
        u32 covered = sv_covered(d, SV_TURN_REACHED, NULL);
        widget_text_fit(_("Calibrating 2 of 2"), colX1, y, WIDGET_TEXT_SCALE, t->accent, colX2 - colX1);
        y += widget_text_height(WIDGET_TEXT_SCALE) + 4;
        screen_draw_text_wrap(covered < SV_SECTORS ? _("Turn the stick all the way round, slowly, pressing it against the edge.")
                                                     : _("Done: let go of the stick."),
                                colX1, y, WIDGET_SMALL_SCALE, t->palette->text, colX2);
        widget_progress(colX1 + 4, y2 - 16, colX2 - colX1 - 8, 6, (float) covered / SV_SECTORS);
        return;
    }

    // The zones.
    screen_fill_round_rect(colX1, y + 2, 9, 9, 3, THEME_ALPHA(t->palette->warning, 0xA0));
    if(d->inner == 0) {
        snprintf(text, sizeof(text), "%s: %s", _("Dead zone"), _("Off"));
    } else {
        snprintf(text, sizeof(text), "%s: %lu %%", _("Dead zone"), sv_percent(d->inner));
    }

    widget_text_fit(text, colX1 + 14, y, WIDGET_SMALL_SCALE, t->palette->text, colX2 - colX1 - 14);
    y += lineH;
    screen_fill_round_rect(colX1, y + 2, 9, 9, 3, THEME_ALPHA(t->palette->success, 0xA0));
    if(d->outer == 0) {
        snprintf(text, sizeof(text), "%s: %s", _("Full reach"), _("Off"));
    } else {
        snprintf(text, sizeof(text), "%s: %lu %%", _("Full reach"), sv_percent(d->outer));
    }

    widget_text_fit(text, colX1 + 14, y, WIDGET_SMALL_SCALE, t->palette->text, colX2 - colX1 - 14);
    y += lineH + 4;

    // How far it reaches in its weakest direction, once turned all the way round.
    u32 weakest = 0;
    u32 covered = sv_covered(d, SV_TURN_REACHED, &weakest);
    if(covered < SV_SECTORS) {
        screen_draw_text_wrap(_("Turn the stick all the way round to see how far it reaches."), colX1, y, WIDGET_SMALL_SCALE,
                                t->palette->textMuted, colX2);
    } else {
        bool full = weakest + 1 >= sv_outer_eff(d);
        snprintf(text, sizeof(text), _("Weakest direction: %lu %%"), sv_percent(weakest));
        widget_text_fit(text, colX1, y, WIDGET_SMALL_SCALE, t->palette->text, colX2 - colX1);
        y += lineH;
        screen_draw_text_wrap(full ? _("It reaches the edge in every direction.") : _("In the amber directions it never reaches the edge."),
                                colX1, y, WIDGET_SMALL_SCALE, full ? t->palette->success : t->palette->warning, colX2);
    }
}

// The bottom screen's rows: a zone, its value between - and +.
#define SV_ROW_H 38
#define SV_ADJ_W 34

static float sv_row_y(float by1, int row, bool note) {
    return by1 + (note ? 46 : 12) + row * (SV_ROW_H + 6);
}

static void sv_adjust_rects(float bx2, float ry, float* minusX, float* plusX, float* top, float* h) {
    *plusX = bx2 - 10 - SV_ADJ_W;
    *minusX = *plusX - 70 - SV_ADJ_W;
    *top = ry + 4;
    *h = SV_ROW_H - 8;
}

static void sv_draw_row(const sv_data* d, int row, float bx1, float bx2, float ry) {
    const theme_current* t = theme();
    u32 ink = 0;
    u32 muted = 0;
    bool selected = d->row == row && d->step == SV_LIVE;
    widget_item_frame(bx1 + 8, ry, bx2 - bx1 - 16, SV_ROW_H, selected, &ink, &muted);
    widget_text_fit(row == 0 ? _("Dead zone") : _("Full reach"), bx1 + 18, ry + (SV_ROW_H - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE,
                    ink, 110);

    float minusX = 0, plusX = 0, top = 0, h = 0;
    sv_adjust_rects(bx2, ry, &minusX, &plusX, &top, &h);
    for(int i = 0; i < 2; i++) {
        float x = i == 0 ? minusX : plusX;
        bool pressed = d->pressedAdjust == row * 2 + i;
        screen_frame_round_rect(x, top, SV_ADJ_W, h, 8, 1, t->palette->border, pressed ? t->accentSoft : t->palette->surface);
        float mx = x + SV_ADJ_W / 2;
        float my = top + h / 2;
        screen_fill_rect(mx - 6, my - 1, 12, 2, t->palette->text);   // - and + drawn: the font's are tiny
        if(i == 1) {
            screen_fill_rect(mx - 1, my - 6, 2, 12, t->palette->text);
        }
    }

    u8 value = row == 0 ? d->inner : d->outer;
    char text[24];
    if(value == 0) {
        string_copy(text, _("Off"), sizeof(text));
    } else {
        snprintf(text, sizeof(text), "%lu %%", sv_percent(value));
    }

    widget_text_centered(text, minusX + SV_ADJ_W, plusX, ry + (SV_ROW_H - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, ink);
}

static bool sv_changed(const sv_data* d) {
    return d->inner != d->startInner || d->outer != d->startOuter;
}

static void sv_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    sv_data* d = (sv_data*) data;
    const theme_current* t = theme();

    bool note = !d->raw || !d->present;
    if(note) {
        screen_draw_text_wrap(!d->present ? _("This console has no C-Stick: the zones are kept for the remapping all the same.")
                                            : _("NSA still reads this stick through the remapping: restart NSA to see it (and calibrate it) as it is."),
                                x1 + 12, y1 + 6, WIDGET_SMALL_SCALE, t->palette->warning, x2 - 12);
    }

    for(int row = 0; row < 2; row++) {
        sv_draw_row(d, row, x1, x2, sv_row_y(y1, row, note));
    }

    // What the selected zone does.
    float hy = sv_row_y(y1, 2, note);
    const char* help = d->row == 0 ? _("Movements smaller than this count as none: for a stick that drifts. The rest still reaches the edge.")
                                   : _("From here out the game sees the stick pushed all the way: for a stick hard to push to its edge, or with a side that never gets there.");
    if(d->calibrated) {
        help = _("Calibrated: Save keeps these zones.");
    }

    screen_draw_text_wrap(help, x1 + 12, hy, WIDGET_SMALL_SCALE, d->calibrated ? t->palette->success : t->palette->textMuted, x2 - 12);

    bool calibrating = d->step != SV_LIVE;
    widget_row_button(0, 3, ICON_REFRESH, calibrating ? _("Stop") : _("Calibrate"), d->pressedButton == 0, !d->present || !d->raw, false);
    widget_row_button(1, 3, ICON_ARROW_BACK_UP, _("Off"), d->pressedButton == 1, calibrating, false);
    widget_row_button(2, 3, ICON_CHECK, _("Save"), d->pressedButton == 2, calibrating, true);
}

// ---- input ----

static void sv_close(ui_view* view, sv_data* d, bool keep) {
    ui_pop();
    ui_destroy(view);
    if(keep && d->done != NULL) {
        d->done(d->data, d->inner, d->outer);
    }

    free(d);
}

static void sv_leave_answered(ui_view* view, void* data, u32 response) {
    sv_data* d = (sv_data*) data;
    if(response == PROMPT_YES && ui_top() == d->view) {
        sv_close(d->view, d, false);
    }
}

static void sv_back(ui_view* view, sv_data* d) {
    if(d->step != SV_LIVE) {
        d->step = SV_LIVE;
        return;
    }

    if(sv_changed(d)) {
        prompt_display_yes_no(_("Leave"), _("Leave without saving these zones?"), COLOR_TEXT, d, NULL, sv_leave_answered);
        return;
    }

    sv_close(view, d, false);
}

static void sv_button(ui_view* view, sv_data* d, int button) {
    if(button == 0) {
        if(d->step != SV_LIVE) {
            d->step = SV_LIVE;
        } else if(d->present && d->raw) {
            sv_calibrate_start(d);
        }
    } else if(d->step == SV_LIVE && button == 1) {
        d->inner = 0;
        d->outer = 0;
        d->calibrated = false;
    } else if(d->step == SV_LIVE && button == 2) {
        sv_close(view, d, true);
    }
}

static void sv_read(sv_data* d) {
    if(!d->present) {
        return;
    }

    circlePosition pos;
    if(d->cstick) {
        hidCstickRead(&pos);
    } else {
        hidCircleRead(&pos);
    }

    d->raw = remap_self_sticks_raw(d->cstick);
    d->x = pos.dx;
    d->y = pos.dy;
    d->gx = d->x;
    d->gy = d->y;
    remap_stick_apply(&d->gx, &d->gy, d->inner, d->outer);

    u32 r = sv_radius(d->x, d->y);
    if(d->step == SV_REST) {
        if(r > SV_REST_MOVED) {
            d->stepAt = osGetTime();   // still held: again
            d->restMax = 0;
        } else {
            if(r > d->restMax) {
                d->restMax = (u8) r;
            }

            if(osGetTime() - d->stepAt >= SV_REST_MS) {
                memset(d->reach, 0, sizeof(d->reach));
                d->step = SV_TURN;
                d->stepAt = osGetTime();
            }
        }

        return;
    }

    if(r > SV_REST_MOVED / 2) {
        u32 s = sv_sector(d->x, d->y);
        u8 v = (u8) (r > 255 ? 255 : r);
        if(v > d->reach[s]) {
            d->reach[s] = v;
        }
    }

    if(d->step == SV_TURN && r < SV_TURN_DONE && sv_covered(d, SV_TURN_REACHED, NULL) == SV_SECTORS) {
        sv_calibrate_finish(d);
    }
}

static void sv_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    sv_data* d = (sv_data*) data;
    view->info = d->step != SV_LIVE ? _(" stop") : _(" save     back     calibrate     off");
    sv_read(d);

    u32 down = hidKeysDown();
    if(down & KEY_B) {
        sv_back(view, d);
        return;
    }

    if(d->step == SV_LIVE) {
        if(down & KEY_A) {
            sv_close(view, d, true);
            return;
        }

        if(down & KEY_X) {
            sv_button(view, d, 0);
        } else if(down & KEY_Y) {
            sv_button(view, d, 1);
        }

        if(down & KEY_DUP) {
            d->row = 0;
        } else if(down & KEY_DDOWN) {
            d->row = 1;
        }

        if(keys_hold_repeat(&d->holdAt[0], KEY_DLEFT)) {
            sv_adjust(d, d->row, -1);
        }

        if(keys_hold_repeat(&d->holdAt[1], KEY_DRIGHT)) {
            sv_adjust(d, d->row, 1);
        }
    }

    // A finger: the buttons at the bottom, a row's - and +, or a row itself (chooses it).
    touchPosition pos;
    hidTouchRead(&pos);
    bool note = !d->raw || !d->present;
    if(down & KEY_TOUCH) {
        d->pressedButton = widget_button_row_hit(&pos, 3);
        d->pressedAdjust = -1;
        for(int row = 0; d->pressedButton < 0 && row < 2 && d->step == SV_LIVE; row++) {
            float ry = sv_row_y(by1, row, note);
            float minusX = 0, plusX = 0, top = 0, h = 0;
            sv_adjust_rects(bx2, ry, &minusX, &plusX, &top, &h);
            if(widget_touched(&pos, minusX - 4, top - 4, SV_ADJ_W + 8, h + 8)) {
                d->row = row;
                d->pressedAdjust = row * 2;
            } else if(widget_touched(&pos, plusX - 4, top - 4, SV_ADJ_W + 8, h + 8)) {
                d->row = row;
                d->pressedAdjust = row * 2 + 1;
            } else if(widget_touched(&pos, bx1 + 8, ry, bx2 - bx1 - 16, SV_ROW_H)) {
                d->row = row;
            }
        }
    }

    if(hidKeysHeld() & KEY_TOUCH) {
        if(d->pressedAdjust >= 0 && keys_hold_repeat(&d->holdAt[2], KEY_TOUCH)) {
            sv_adjust(d, d->pressedAdjust / 2, (d->pressedAdjust & 1) ? 1 : -1);
        } else if(d->pressedButton != -1) {
            widget_button_row_hold(&d->pressedButton, &pos, 3);
        }
    } else if(hidKeysUp() & KEY_TOUCH) {
        int button = d->pressedButton;
        d->pressedButton = -1;
        d->pressedAdjust = -1;
        if(button >= 0) {
            sv_button(view, d, button);
            return;
        }
    }

    // The stick moves without keys.
    ui_wake();
}

void stickview_open(const char* title, bool cstick, u8 inner, u8 outer, void* data, void (*done)(void* data, u8 inner, u8 outer)) {
    sv_data* d = (sv_data*) calloc(1, sizeof(sv_data));
    if(d == NULL) {
        error_display(NULL, NULL, _("Failed to allocate stick data."));
        return;
    }

    bool isNew = false;
    d->cstick = cstick;
    d->present = !cstick || (R_SUCCEEDED(APT_CheckNew3DS(&isNew)) && isNew);
    d->inner = inner;
    d->outer = outer;
    sv_clamp(d);
    d->startInner = d->inner;
    d->startOuter = d->outer;
    d->raw = true;
    d->pressedButton = -1;
    d->pressedAdjust = -1;
    d->data = data;
    d->done = done;

    ui_view* view = ui_create();
    view->name = title;
    view->id = "Stick";
    view->info = "";
    view->data = d;
    view->backArrow = true;
    view->update = sv_update;
    view->drawTop = sv_draw_top;
    view->drawBottom = sv_draw_bottom;
    d->view = view;
    ui_push(view);
}
