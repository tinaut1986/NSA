#include <math.h>
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "ui.h"
#include "widgets.h"
#include "../backdrop.h"
#include "../i18n.h"
#include "../qrencode.h"
#include "../icons.h"
#include "../screen.h"
#include "../fs.h"
#include "../uiprof.h"
#include "../stringutil.h"
#include "../theme.h"

float widget_text_width(const char* text, float scale) {
    float width = 0;
    screen_get_string_size(&width, NULL, text, scale, scale);
    return width;
}

float widget_text_height(float scale) {
    return screen_get_font_height(scale);
}

void widget_text_fit(const char* text, float x, float y, float scale, u32 color, float maxWidth) {
    if(text == NULL) {
        return;
    }

    UIPROF_START(fitStart);

    // One line: titles' descriptions often carry line breaks.
    char buf[256];
    size_t len = strlen(text);
    if(len >= sizeof(buf) - 4) {
        len = sizeof(buf) - 4;
    }

    for(size_t i = 0; i < len; i++) {
        buf[i] = text[i] == '\n' || text[i] == '\r' ? ' ' : text[i];
    }

    buf[len] = '\0';

    if(widget_text_width(buf, scale) <= maxWidth) {
        screen_draw_text(buf, x, y, scale, color);
        UIPROF_STOP(fitStart, UIPROF_FIT);
        return;
    }

    // Whole UTF-8 characters, as many as leave room for the dots.
    strcpy(buf + screen_cut_line(buf, maxWidth - widget_text_width("...", scale), scale), "...");
    screen_draw_text(buf, x, y, scale, color);
    UIPROF_STOP(fitStart, UIPROF_FIT);
}

void widget_text_centered(const char* text, float x1, float x2, float y, float scale, u32 color) {
    float width = widget_text_width(text, scale);
    screen_draw_text(text, x1 + (x2 - x1 - width) / 2, y, scale, color);
}

void widget_background(float width, float height) {
    screen_fill_rect(0, 0, width, height, theme()->palette->background);
}

void widget_card(float x, float y, float width, float height) {
    const theme_current* t = theme();
    screen_frame_round_rect(x, y, width, height, t->def->radius, t->def->border, t->palette->border, t->palette->surface);
}

float widget_info_card(float x1, float y1, float x2, const char* name) {
    widget_card(8, y1 + 8, x2 - x1 - 16, 84);
    float ty = y1 + 16;
    widget_text_fit(name, 18, ty, WIDGET_TEXT_SCALE, theme()->palette->text, x2 - 18 - 18);
    return ty + widget_text_height(WIDGET_TEXT_SCALE) + 4;
}

void widget_button_row_rect(int i, int count, float* x, float* y, float* width, float* height) {
    float gap = 6;
    *width = (BOTTOM_SCREEN_WIDTH - 16 - gap * (count - 1)) / count;
    *height = 40;
    *x = 8 + i * (*width + gap);
    *y = BOTTOM_SCREEN_HEIGHT - WIDGET_HINT_BAR_HEIGHT - 8 - *height;
}

void widget_row_button(int i, int count, u32 icon, const char* label, bool pressed, bool disabled, bool primary) {
    const theme_current* t = theme();
    float x, y, w, h;
    widget_button_row_rect(i, count, &x, &y, &w, &h);
    u32 fill = pressed ? t->accent : primary ? t->accentSoft : t->palette->surface;
    u32 edge = pressed ? t->accent : primary ? t->accent : t->palette->border;
    u32 ink = pressed ? t->onAccent : disabled ? t->palette->textMuted : primary ? t->accent : t->palette->text;
    screen_frame_round_rect(x, y, w, h, t->def->radiusSmall, t->def->border, edge, fill);

    if(label == NULL) {
        screen_draw_icon(icon, x + (w - 16) / 2, y + (h - 16) / 2, 16, ink);
    } else {
        float tw = widget_text_width(label, WIDGET_TEXT_SCALE);
        float bx = x + (w - (16 + 6 + tw)) / 2;
        screen_draw_icon(icon, bx, y + (h - 16) / 2, 16, ink);
        screen_draw_text(label, bx + 22, y + (h - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, ink);
    }
}

int widget_button_row_hit(const touchPosition* pos, int count) {
    int hit = -1;
    for(int i = 0; i < count; i++) {
        float x, y, w, h;
        widget_button_row_rect(i, count, &x, &y, &w, &h);
        if(widget_touched(pos, x, y, w, h)) {
            hit = i;
        }
    }

    return hit;
}

void widget_button_row_hold(int* pressed, const touchPosition* pos, int count) {
    // A finger that went down elsewhere (panning, a bar) lights nothing on its way.
    if(*pressed == -1) {
        return;
    }

    // Like the menus, the button under the finger is the one lit (and pressed on release); between buttons, none.
    int hit = widget_button_row_hit(pos, count);
    *pressed = hit >= 0 ? hit : WIDGET_BUTTON_ROW_OFF;
}

void widget_item_frame(float x, float y, float width, float height, bool selected, u32* ink, u32* muted) {
    const theme_current* t = theme();
    u32 fill = selected ? t->accent : t->palette->surface;
    u32 edge = selected ? t->accent : t->palette->border;
    screen_frame_round_rect(x, y, width, height, t->def->radiusSmall, t->def->border, edge, fill);
    if(ink != NULL) {
        *ink = selected ? t->onAccent : t->palette->text;
    }

    if(muted != NULL) {
        *muted = selected ? THEME_ALPHA(t->onAccent, 0xC0) : t->palette->textMuted;
    }
}

void widget_texture_rounded(u32 texture, float x, float y, float size, float radius, u32 backdrop) {
    x = floorf(x + 0.5f);
    y = floorf(y + 0.5f);
    size = floorf(size + 0.5f);
    screen_draw_texture(texture, x, y, size, size);
    screen_round_corners(x, y, size, size, radius, backdrop);
}

void widget_tile_frame(float x, float y, float size, bool selected) {
    const theme_current* t = theme();
    if(selected) {
        screen_fill_round_rect(x - 3, y - 3, size + 6, size + 6, t->def->radius + 2, t->accent);
        screen_fill_round_rect(x, y, size, size, t->def->radius, t->accentSoft);
    } else {
        screen_frame_round_rect(x, y, size, size, t->def->radius, t->def->border, t->palette->border, t->palette->surface);
    }
}

void widget_qr_code(const qr_code* qr, float x, float y, float side) {
    int total = qr->size + 8;
    int module = (int) (side / total);
    if(module < 1) {
        return;
    }

    float drawn = (float) (module * total);
    // On whole pixels too: a half pixel rounds differently for each eye in 3D, and some columns come out wider.
    float ox = floorf(x + (side - drawn) / 2);
    float oy = floorf(y + (side - drawn) / 2);
    screen_fill_rect(ox, oy, drawn, drawn, 0xFFFFFFFF);
    for(int my = 0; my < qr->size; my++) {
        for(int mx = 0; mx < qr->size; mx++) {
            if(qr_dark(qr, mx, my)) {
                screen_fill_rect(ox + (mx + 4) * module, oy + (my + 4) * module, module, module, 0xFF000000);
            }
        }
    }
}

void widget_icon_placeholder(float x, float y, float size, u32 icon, u32 background, u32 foreground) {
    screen_fill_round_rect(x, y, size, size, size / 6, background);
    screen_draw_icon(icon, x + size / 4, y + size / 4, size / 2, foreground);
}

float widget_clamp_scroll(float scroll, float max) {
    if(scroll > max) {
        scroll = max;
    }

    return scroll < 0 ? 0 : scroll;
}

void widget_skeleton(float x, float y, float width, float height, float icon, bool selected) {
    const theme_current* t = theme();
    u32 block = selected ? THEME_ALPHA(t->onAccent, 0x40) : t->palette->border;
    screen_fill_round_rect(x, y, icon, icon, icon / 6, block);
    if(width > icon + 30) {
        float tx = x + icon + 8;
        screen_fill_round_rect(tx, y + 4, (width - icon - 8) * 0.55f, 8, 4, block);
        screen_fill_round_rect(tx, y + height - 12, (width - icon - 8) * 0.35f, 6, 3, block);
    }
}

void widget_fade_in(u64 since) {
    screen_set_content_motion(0, 0, (u8) (widget_ease(since, 250) * 0xFF));
}

void widget_float_button(float x, float y, float size, u32 icon, float alpha, bool pressed) {
    const theme_current* t = theme();
    if(alpha <= 0) {
        return;
    }

    u32 a = (u32) ((alpha > 1 ? 1 : alpha) * 0xFF);
    float r = size / 2;
    float border = t->def->border > 0 ? t->def->border : 1;
    screen_fill_circle(x + r, y + r, r, THEME_ALPHA(t->palette->border, a));
    screen_fill_circle(x + r, y + r, r - border, THEME_ALPHA(pressed ? t->accentSoft : t->palette->surface, a));
    screen_draw_icon(icon, x + r - 8, y + r - 8, 16, THEME_ALPHA(t->accent, a));
}

#define WIDGET_JUMP_SHOW 1500   // How long (ms) the arrows stay after the content last moved.

void widget_scroller_drag(widget_scroller* s, int dy) {
    s->velocity = s->velocity * 0.5f + dy * 0.5f;
}

void widget_scroller_stop(widget_scroller* s) {
    s->velocity = 0;
}

bool widget_scroller_coast(widget_scroller* s, float* scroll) {
    if(s->velocity == 0) {
        return false;
    }

    *scroll -= s->velocity;
    s->velocity *= 0.92f;
    if(s->velocity > -0.3f && s->velocity < 0.3f) {
        s->velocity = 0;
    }

    return true;
}

void widget_scroller_fade(widget_scroller* s, float scroll, float max) {
    u64 now = osGetTime();
    if(scroll != s->lastScroll) {
        s->lastScroll = scroll;
        s->movedTime = now;
    }

    bool show = s->jumpTouch != WIDGET_JUMP_NONE || s->demo
                || (s->movedTime != 0 && now - s->movedTime < WIDGET_JUMP_SHOW && max > 0);
    s->jumpAlpha += show ? 0.15f : -0.08f;
    s->jumpAlpha = s->jumpAlpha > 1 ? 1 : s->jumpAlpha < 0 ? 0 : s->jumpAlpha;
    if(s->velocity != 0 || show || s->jumpAlpha > 0) {
        ui_wake();
    }
}

void widget_scroller_step(widget_scroller* s, float* scroll, float max, bool dragging) {
    if(max < 0) {
        max = 0;
    }

    if(!dragging) {
        widget_scroller_coast(s, scroll);
    }

    if(*scroll > max) {
        *scroll = max;
        s->velocity = 0;
    } else if(*scroll < 0) {
        *scroll = 0;
        s->velocity = 0;
    }

    widget_scroller_fade(s, *scroll, max);
}

bool widget_scroller_jump_rect(widget_scroller* s, float scroll, float max, int which, float right, float bottom, float* x, float* y) {
    *x = right - WIDGET_JUMP_SIZE - 2;
    *y = bottom - WIDGET_JUMP_SIZE - 4;
    if(which == WIDGET_JUMP_TOP) {
        *y -= WIDGET_JUMP_SIZE + 6;
    }

    if(s->demo) {
        return true;
    }

    if(s->hidden) {
        return false;
    }

    return which == WIDGET_JUMP_TOP ? scroll > 1 : scroll < max - 1;
}

static int widget_scroller_jump_hit(widget_scroller* s, float scroll, float max, float right, float bottom, const touchPosition* pos) {
    if(s->jumpAlpha < 0.5f) {
        return WIDGET_JUMP_NONE;
    }

    for(int which = WIDGET_JUMP_TOP; which <= WIDGET_JUMP_END; which++) {
        float x, y;
        // A little room around it, for a finger.
        if(widget_scroller_jump_rect(s, scroll, max, which, right, bottom, &x, &y)
           && widget_touched(pos, x - 3, y - 3, WIDGET_JUMP_SIZE + 6, WIDGET_JUMP_SIZE + 6)) {
            return which;
        }
    }

    return WIDGET_JUMP_NONE;
}

bool widget_scroller_jump_down(widget_scroller* s, float scroll, float max, float right, float bottom, const touchPosition* pos) {
    s->jumpTouch = widget_scroller_jump_hit(s, scroll, max, right, bottom, pos);
    s->jumpOn = s->jumpTouch != WIDGET_JUMP_NONE;
    if(s->jumpOn) {
        s->velocity = 0;
    }

    return s->jumpOn;
}

int widget_scroller_jump_track(widget_scroller* s, float scroll, float max, float right, float bottom, const touchPosition* pos) {
    if(hidKeysHeld() & KEY_TOUCH) {
        s->jumpOn = widget_scroller_jump_hit(s, scroll, max, right, bottom, pos) == s->jumpTouch;
        return WIDGET_JUMP_NONE;
    }

    int which = s->jumpOn ? s->jumpTouch : WIDGET_JUMP_NONE;
    s->jumpTouch = WIDGET_JUMP_NONE;
    s->jumpOn = false;
    return which;
}

void widget_scroller_draw(widget_scroller* s, float scroll, float max, float right, float bottom) {
    for(int which = WIDGET_JUMP_TOP; which <= WIDGET_JUMP_END && s->jumpAlpha > 0; which++) {
        float x, y;
        if(widget_scroller_jump_rect(s, scroll, max, which, right, bottom, &x, &y)) {
            widget_float_button(x, y, WIDGET_JUMP_SIZE, which == WIDGET_JUMP_TOP ? ICON_CHEVRON_UP : ICON_CHEVRON_DOWN, s->jumpAlpha,
                                s->jumpTouch == which && s->jumpOn);
        }
    }
}

void widget_count_badge(u32 count, float x, float y) {
    const theme_current* t = theme();
    char text[8];
    snprintf(text, sizeof(text), "%lu", count);
    float r = 8;
    screen_fill_circle(x, y, r + 1.5f, t->palette->surface);
    screen_fill_circle(x, y, r, t->accent);
    float w = widget_text_width(text, WIDGET_SMALL_SCALE);
    screen_draw_text(text, x - w / 2, y - widget_text_height(WIDGET_SMALL_SCALE) / 2, WIDGET_SMALL_SCALE, t->onAccent);
}

float widget_badge_right(float right, float y, const char* text, u32 background, u32 foreground) {
    float w = widget_text_width(text, WIDGET_SMALL_SCALE) + 12;
    widget_badge(right - w, y, text, background, foreground);
    return w;
}

void widget_cell(float x, float y, float width, const char* label, const char* value) {
    const theme_current* t = theme();
    screen_frame_round_rect(x, y, width, WIDGET_CELL_HEIGHT, t->def->radiusSmall, t->def->border, t->palette->border, t->palette->surface);
    screen_draw_text(label, x + 8, y + 3, WIDGET_SMALL_SCALE, t->palette->textMuted);
    float scale = widget_text_width(value, WIDGET_TEXT_SCALE) <= width - 14 ? WIDGET_TEXT_SCALE : WIDGET_SMALL_SCALE;
    widget_text_fit(value, x + 8, y + 3 + widget_text_height(WIDGET_SMALL_SCALE), scale, t->palette->text, width - 14);
}

void widget_loading_card(float x1, float y1, float x2) {
    widget_card(x1 + 10, y1 + 10, x2 - x1 - 20, 76);
    widget_skeleton(x1 + 20, y1 + 20, x2 - x1 - 40, 56, 56, false);
    widget_text_centered(_("Loading..."), x1, x2, y1 + 110, WIDGET_TEXT_SCALE, theme()->palette->textMuted);
}

void widget_badge(float x, float y, const char* text, u32 background, u32 foreground) {
    float width = widget_text_width(text, WIDGET_SMALL_SCALE);
    float height = widget_text_height(WIDGET_SMALL_SCALE) + 2;
    screen_fill_round_rect(x, y, width + 12, height, 6, background);
    screen_draw_text(text, x + 6, y + 1, WIDGET_SMALL_SCALE, foreground);
}

// The colours of a button: the accent, or a soft red for what is dangerous.
static void widget_button_colors(bool selected, bool danger, u32* fill, u32* edge, u32* ink) {
    const theme_current* t = theme();
    if(danger) {
        u32 onDanger = t->night ? t->palette->background : t->onAccent;
        *fill = selected ? t->palette->danger : theme_mix(t->palette->surface, t->palette->danger, 0x26);
        *edge = t->palette->danger;
        *ink = selected ? onDanger : t->palette->danger;
    } else {
        *fill = selected ? t->accent : t->palette->surface;
        *edge = selected ? t->accent : t->palette->border;
        *ink = selected ? t->onAccent : t->palette->text;
    }
}

static void widget_button_draw(float x, float y, float width, float height, int icon, const char* label, bool selected, bool danger) {
    const theme_current* t = theme();
    u32 fill, edge, ink;
    widget_button_colors(selected, danger, &fill, &edge, &ink);
    screen_frame_round_rect(x, y, width, height, t->def->radiusSmall, t->def->border, edge, fill);

    float textHeight = widget_text_height(WIDGET_TEXT_SCALE);
    float tx = x + 9;
    if(icon >= 0) {
        float size = 16;
        screen_draw_icon((u32) icon, tx, y + (height - size) / 2, size, ink);
        tx += size + 6;
    }

    // A long label gets the smaller size before it is cut.
    float room = x + width - 6 - tx;
    float scale = widget_text_width(label, WIDGET_TEXT_SCALE) <= room ? WIDGET_TEXT_SCALE : WIDGET_SMALL_SCALE;
    textHeight = widget_text_height(scale);
    widget_text_fit(label, tx, y + (height - textHeight) / 2, scale, ink, room);
}

void widget_button(float x, float y, float width, float height, int icon, const char* label, bool selected) {
    widget_button_draw(x, y, width, height, icon, label, selected, false);
}

void widget_button_danger(float x, float y, float width, float height, int icon, const char* label, bool selected) {
    widget_button_draw(x, y, width, height, icon, label, selected, true);
}

void widget_button_centered_danger(float x, float y, float width, float height, const char* label, bool selected) {
    const theme_current* t = theme();
    u32 fill, edge, ink;
    widget_button_colors(selected, true, &fill, &edge, &ink);
    screen_frame_round_rect(x, y, width, height, t->def->radiusSmall, t->def->border, edge, fill);

    float scale = widget_text_width(label, WIDGET_TEXT_SCALE) <= width - 12 ? WIDGET_TEXT_SCALE : WIDGET_SMALL_SCALE;
    widget_text_centered(label, x, x + width, y + (height - widget_text_height(scale)) / 2, scale, ink);
}

void widget_button_centered(float x, float y, float width, float height, const char* label, bool selected) {
    const theme_current* t = theme();
    u32 fill = selected ? t->accent : t->palette->surface;
    u32 edge = selected ? t->accent : t->palette->border;
    u32 ink = selected ? t->onAccent : t->palette->text;
    screen_frame_round_rect(x, y, width, height, t->def->radiusSmall, t->def->border, edge, fill);

    float scale = widget_text_width(label, WIDGET_TEXT_SCALE) <= width - 12 ? WIDGET_TEXT_SCALE : WIDGET_SMALL_SCALE;
    widget_text_centered(label, x, x + width, y + (height - widget_text_height(scale)) / 2, scale, ink);
}

// JKSM: the app's own icon (from its SMDH, 48x48) shrunk to 20x20 and reduced to a few colours.
static const u32 jksm_palette[] = {THEME_RGB(0xFFFFFF), THEME_RGB(0xFFFDFF), THEME_RGB(0xEBE9EB), THEME_RGB(0xE4E4E4), THEME_RGB(0xE2E0E2), THEME_RGB(0xDEDEDE), THEME_RGB(0xD7D5D7), THEME_RGB(0xA7A399), THEME_RGB(0x746942), THEME_RGB(0x5A595A), THEME_RGB(0x3A382D), THEME_RGB(0x181818)};
static const char* const jksm_art[20] = {
    "65555555555555555556",
    "52111111111111111335",
    "52000000000000001235",
    "53333333333333333335",
    "57999999999999999567",
    "57999999999999999569",
    "57999999999999999569",
    "57999999999999999569",
    "57999999999999999569",
    "57999999999999999569",
    "5799999999999A88888A",
    "5799999999999888888A",
    "5799999999999A88888A",
    "5799999999999BBBBBBA",
    "579999999999ABBBBBBA",
    "5799999999999BBBBBBA",
    "5433333333337BBBBBBA",
    "5321000000007BBBBBBA",
    "5332222222227BBBBBBA",
    "7555555555557BBBBBBA"};

// PKSM: the app's own icon (from its SMDH, 48x48) shrunk to 20x20 and reduced to a few colours.
static const u32 pksm_palette[] = {THEME_RGB(0xF0F99A), THEME_RGB(0xEBF899), THEME_RGB(0xEEF69C), THEME_RGB(0xEEF698), THEME_RGB(0xECF699), THEME_RGB(0xB5C489), THEME_RGB(0x738980), THEME_RGB(0x41688B), THEME_RGB(0x235FA9), THEME_RGB(0x11427A), THEME_RGB(0x002853), THEME_RGB(0x012351)};
static const char* const pksm_art[20] = {
    "AAAAAB96544569BAAAAA",
    "AAAB650144444056BAAA",
    "AAB61322222222316BAA",
    "AB5422224444222246BA",
    "A612222400004222216A",
    "B53222157BB75122235B",
    "9011116BAAAAB6111109",
    "766666BA9999AB666667",
    "B888898989888998A98A",
    "A899898899888988888A",
    "A8999A88899888989B8A",
    "B8BABA8988888898BB8A",
    "766666BA9999AB666667",
    "9011116BAAAAB6111109",
    "B53222157BB75222235B",
    "A612222400004222216A",
    "AB6122224444222246BA",
    "AAB51322222222316BAA",
    "AAAB650144444056BAAA",
    "AAAAAB96544569BAAAAA"
};

// A badge drawn from a 20x20 picture of up to 16 colours (one digit or letter each), in runs of one colour.
static void widget_draw_art_badge(float bx, float by, const u32* palette, const char* const* art) {
    for(int row = 0; row < 20; row++) {
        int col = 0;
        while(col < 20) {
            int end = col;
            while(end < 20 && art[row][end] == art[row][col]) {
                end++;
            }

            char c = art[row][col];
            screen_fill_rect(bx + col, by + row, (float) (end - col), 1, palette[c <= '9' ? c - '0' : c - 'A' + 10]);
            col = end;
        }
    }
}

// A row whose box is `frameHeight` tall and whose selector line is `height` tall at its top.
static void widget_row_draw(float x, float y, float width, float frameHeight, float height, int icon, const char* label, u32 labelColor, const char* value, bool selected) {
    const theme_current* t = theme();
    u32 fill = selected ? t->accent : t->palette->surface;
    u32 edge = selected ? t->accent : t->palette->border;
    u32 ink = selected ? t->onAccent : labelColor;
    u32 muted = selected ? t->onAccent : t->palette->textMuted;
    screen_frame_round_rect(x, y, width, frameHeight, t->def->radiusSmall, t->def->border, edge, fill);

    float textHeight = widget_text_height(WIDGET_TEXT_SCALE);
    float ty = y + (height - textHeight) / 2;
    float tx = x + 9;
    if(icon == ICON_CHECKPOINT) {
        // Checkpoint's logo keeps its own colours (a pale flag on navy): a badge that tells its backups apart.
        float size = 16;
        float iy = (float) (int) (y + (height - size) / 2);
        screen_fill_round_rect(tx - 2, iy - 2, size + 4, size + 4, 4, THEME_RGB(0x0E1936));
        screen_draw_icon((u32) icon, tx, iy, size, THEME_RGB(0xA8E2F0));
        tx += size + 8;
    } else if(icon == WIDGET_ICON_JKSM || icon == WIDGET_ICON_PKSM) {
        float bx = tx - 2;
        float by = (float) (int) (y + (height - 16) / 2) - 2;
        if(icon == WIDGET_ICON_JKSM) {
            widget_draw_art_badge(bx, by, jksm_palette, jksm_art);
        } else {
            widget_draw_art_badge(bx, by, pksm_palette, pksm_art);
        }

        tx += 16 + 8;
    } else if(icon == WIDGET_ICON_NSA) {
        // NSA's icon made small: the blue window with its title bar, and the N of its "NSA", pixel by pixel.
        static const char* n[] = {"##....##", "###...##", "####..##", "##.##.##", "##..####", "##...###", "##....##"};
        u32 dark = THEME_RGB(0x185FA5);
        u32 mid = THEME_RGB(0x378ADD);
        u32 white = THEME_RGB(0xFFFFFF);
        float bx = tx - 2;
        float by = (float) (int) (y + (height - 16) / 2) - 2;
        screen_fill_round_rect(bx, by, 20, 20, 4, dark);
        screen_fill_rect(bx + 2, by + 2, 16, 4, mid);
        screen_fill_rect(bx + 2, by + 6, 16, 12, white);
        for(int dot = 0; dot < 3; dot++) {
            screen_fill_rect(bx + 4 + dot * 3, by + 3, 1, 2, white);
        }

        for(int row = 0; row < 7; row++) {
            for(int col = 0; col < 8; col++) {
                if(n[row][col] == '#') {
                    screen_fill_rect(bx + 6 + col, by + 7 + row, 1, 1, dark);
                }
            }
        }

        screen_fill_rect(bx + 4, by + 15, 12, 1, mid);
        tx += 16 + 8;
    } else if(icon >= 0) {
        float size = 16;
        screen_draw_icon((u32) icon, tx, y + (height - size) / 2, size, ink);
        tx += size + 6;
    }

    float right = x + width - 8;
    if(value != NULL) {
        float arrow = 12;
        float valueWidth = widget_text_width(value, WIDGET_SMALL_SCALE);
        float valueHeight = widget_text_height(WIDGET_SMALL_SCALE);
        screen_draw_icon(ICON_CHEVRON_RIGHT, right - arrow, y + (height - arrow) / 2, arrow, muted);
        float vx = right - arrow - 2 - valueWidth;
        screen_draw_text(value, vx, y + (height - valueHeight) / 2, WIDGET_SMALL_SCALE, muted);
        screen_draw_icon(ICON_CHEVRON_LEFT, vx - 2 - arrow, y + (height - arrow) / 2, arrow, muted);
        right = vx - 2 - arrow - 6;
    }

    widget_text_fit(label, tx, ty, WIDGET_TEXT_SCALE, ink, right - tx);
}

float widget_row_chevron(float right, float y, float height, bool selected) {
    const theme_current* t = theme();
    float size = 16;
    screen_draw_icon(ICON_CHEVRON_RIGHT, right - size, y + (float) (int) ((height - size) / 2), size, selected ? THEME_ALPHA(t->onAccent, 0xC0) : t->palette->textMuted);
    return right - size - 6;
}

void widget_row(float x, float y, float width, float height, int icon, const char* label, u32 labelColor, const char* value, bool selected) {
    widget_row_draw(x, y, width, height, height, icon, label, labelColor, value, selected);
}

float widget_row_slider_height() {
    return WIDGET_ROW_HEIGHT + WIDGET_SLIDER_EXTRA;
}

void widget_row_slider_track(float x, float y, float width, float* trackX, float* trackWidth, float* centerY) {
    *trackX = x + 12;
    *trackWidth = width - 12 - 46;
    *centerY = y + WIDGET_ROW_HEIGHT + WIDGET_SLIDER_EXTRA / 2 - 1;
}

void widget_row_with_slider(float x, float y, float width, int icon, const char* label, u32 labelColor, const char* value, bool selected, float fraction, const char* sliderText) {
    const theme_current* t = theme();
    widget_row_draw(x, y, width, widget_row_slider_height(), WIDGET_ROW_HEIGHT, icon, label, labelColor, value, selected);

    float trackX, trackWidth, centerY;
    widget_row_slider_track(x, y, width, &trackX, &trackWidth, &centerY);
    if(fraction < 0) {
        fraction = 0;
    } else if(fraction > 1) {
        fraction = 1;
    }

    // The track and what is filled, then a knob where a finger can take it.
    u32 track = selected ? THEME_ALPHA(t->onAccent, 0x55) : t->palette->border;
    u32 filled = selected ? t->onAccent : t->accent;
    screen_fill_round_rect(trackX, centerY - 3, trackWidth, 6, 3, track);
    if(fraction > 0) {
        screen_fill_round_rect(trackX, centerY - 3, trackWidth * fraction, 6, 3, filled);
    }

    float knobX = trackX + trackWidth * fraction;
    screen_fill_round_rect(knobX - 4, centerY - 7, 8, 14, 4, filled);

    if(sliderText != NULL) {
        float w = widget_text_width(sliderText, WIDGET_SMALL_SCALE);
        screen_draw_text(sliderText, x + width - 8 - w, centerY - widget_text_height(WIDGET_SMALL_SCALE) / 2, WIDGET_SMALL_SCALE, selected ? t->onAccent : t->palette->textMuted);
    }
}


void widget_busy(float cx, float cy, float radius, u32 color) {
    const u32 dots = 8;
    float dot = radius * 0.28f;
    u32 lead = (u32) (osGetTime() / 90) % dots;
    for(u32 i = 0; i < dots; i++) {
        float angle = (float) i * 2 * (float) M_PI / dots - (float) M_PI / 2;
        u32 behind = (lead + dots - i) % dots;
        u8 alpha = (u8) (0xFF - behind * 0xFF / (dots + 1));
        float size = dot * (1 - behind * 0.07f);
        screen_fill_circle(cx + cosf(angle) * radius, cy + sinf(angle) * radius, size, THEME_ALPHA(color, alpha));
    }
}

void widget_progress(float x, float y, float width, float height, float progress) {
    const theme_current* t = theme();
    if(progress < 0) {
        progress = 0;
    } else if(progress > 1) {
        progress = 1;
    }

    if(t->def->blockBars) {
        // Blocks, 2 px apart, from the left: the theme's look for a bar.
        float block = height >= 8 ? 4 : 3;
        u32 count = (u32) ((width + 2) / (block + 2));
        if(count == 0) {
            count = 1;
        }

        float pitch = (width + 2) / count;
        u32 on = (u32) (count * progress + 0.5f);
        if(progress > 0 && on == 0) {
            on = 1;
        }

        for(u32 i = 0; i < count; i++) {
            screen_fill_rect((float) (int) (x + i * pitch), y, pitch - 2 >= 1 ? pitch - 2 : 1, height, i < on ? t->accent : t->palette->border);
        }

        return;
    }

    screen_fill_round_rect(x, y, width, height, height / 2, t->palette->border);
    if(progress > 0) {
        float filled = width * progress;
        screen_fill_round_rect(x, y, filled < height ? height : filled, height, height / 2, t->accent);
    }
}

// The bar is thin, so a finger may land a little off it; but rows and buttons end 4 px to its left, and 16 px there took
// taps on their right end as a grab of the bar. Only that gap on the left, more room on the right (the screen's edge).
#define SCROLLBAR_GRAB_LEFT 4
#define SCROLLBAR_GRAB_RIGHT 14

bool widget_scrollbar_touched(const touchPosition* pos, float x, float y, float height, float visible, float total) {
    return total > visible && total > 0 && pos->px >= x - SCROLLBAR_GRAB_LEFT && pos->px <= x + WIDGET_SCROLLBAR_WIDTH + SCROLLBAR_GRAB_RIGHT &&
           pos->py >= y - 4 && pos->py <= y + height + 4;
}

float widget_scrollbar_offset(float y, float height, float visible, float total, float py) {
    float thumb = height * visible / total;
    if(thumb < 12) {
        thumb = 12;
    }

    float fraction = (py - y - thumb / 2) / (height - thumb);
    fraction = fraction < 0 ? 0 : fraction > 1 ? 1 : fraction;
    return fraction * (total - visible);
}

void widget_scrollbar(float x, float y, float height, float offset, float visible, float total) {
    if(total <= visible || total <= 0) {
        return;
    }

    const theme_current* t = theme();
    float w = WIDGET_SCROLLBAR_WIDTH;
    float thumb = height * visible / total;
    if(thumb < 12) {
        thumb = 12;
    }

    float maxOffset = total - visible;
    float ty = y + (height - thumb) * (offset < 0 ? 0 : offset > maxOffset ? 1 : offset / maxOffset);
    screen_fill_round_rect(x, y, w, height, w / 2, t->palette->border);
    screen_fill_round_rect(x, ty, w, thumb, w / 2, t->accent);
}

float widget_toast_height(const char* text, float progress) {
    int lineCount = 1;
    for(const char* c = text; *c != '\0' && lineCount < 3; c++) {
        lineCount += *c == '\n';
    }

    bool bar = progress >= 0 || progress == WIDGET_PROGRESS_UNKNOWN;
    return lineCount * widget_text_height(WIDGET_SMALL_SCALE) + (lineCount - 1) * 2 + (bar ? 18 : 10);
}

void widget_toast(const char* text, float progress, float bottom) {
    const theme_current* t = theme();

    // Each line on its own, cut to the card's width when too long.
    char buf[256];
    string_copy(buf, text, sizeof(buf));
    const char* lines[3];
    int lineCount = 0;
    char* line = buf;
    while(line != NULL && lineCount < 3) {
        lines[lineCount++] = line;
        char* end = strchr(line, '\n');
        if(end != NULL) {
            *end = '\0';
            line = end + 1;
        } else {
            line = NULL;
        }
    }

    bool bar = progress >= 0 || progress == WIDGET_PROGRESS_UNKNOWN;
    float textHeight = widget_text_height(WIDGET_SMALL_SCALE);
    float lineGap = 2;
    float height = lineCount * textHeight + (lineCount - 1) * lineGap + (bar ? 18 : 10);
    float x = 8;
    float width = BOTTOM_SCREEN_WIDTH - 16;
    float y = bottom - 6 - height;

    u32 ink = t->onAccent;
    screen_fill_round_rect(x, y, width, height, t->def->radiusSmall, t->night ? t->accent : t->palette->text);
    if(!t->night) {
        ink = t->palette->surface;
    }

    for(int i = 0; i < lineCount; i++) {
        widget_text_fit(lines[i], x + 10, y + 5 + i * (textHeight + lineGap), WIDGET_SMALL_SCALE, i == 0 ? ink : THEME_ALPHA(ink, 0xC0), width - 20);
    }

    if(bar) {
        float barX = x + 10;
        float barY = y + height - 9;
        float barW = width - 20;
        screen_fill_round_rect(barX, barY, barW, 4, 2, THEME_ALPHA(ink, 0x50));
        if(progress >= 0) {
            screen_fill_round_rect(barX, barY, barW * (progress > 1 ? 1 : progress), 4, 2, ink);
        } else {
            // A piece that crosses the bar every two seconds (drawn at the idle pace, a few times a second).
            float piece = barW * 0.3f;
            float start = (float) (osGetTime() % 2000) / 2000.0f * (barW + piece) - piece;
            float from = start < 0 ? 0 : start;
            float to = start + piece > barW ? barW : start + piece;
            if(to - from >= 4) {
                screen_fill_round_rect(barX + from, barY, to - from, 4, 2, ink);
            }
        }
    }
}

void widget_modal(float screenWidth, float screenHeight, float width, float height, float* x, float* y) {
    const theme_current* t = theme();
    screen_fill_rect(0, 0, screenWidth, screenHeight, t->palette->scrim);

    *x = (screenWidth - width) / 2;
    *y = (screenHeight - height) / 2;
    screen_frame_round_rect(*x, *y, width, height, t->def->radius, t->def->border, t->palette->border, t->palette->surface);
}

bool widget_touched(const touchPosition* pos, float x, float y, float width, float height) {
    return pos->px >= x && pos->px < x + width && pos->py >= y && pos->py < y + height;
}

// ---- presses ----

void widget_press_begin(widget_press* p, int index, bool touch, float x, float y) {
    p->index = index;
    p->touch = touch;
    p->cancelled = false;
    p->fired = false;
    p->x = x;
    p->y = y;
    p->start = osGetTime();
}

void widget_press_end(widget_press* p) {
    p->index = -1;
    p->cancelled = false;
    p->fired = false;
}

bool widget_press_on(const widget_press* p, int index) {
    return p->index >= 0 && p->index == index && !p->cancelled && !p->fired;
}

float widget_press_progress(const widget_press* p) {
    if(p->index < 0 || p->cancelled) {
        return 0;
    }

    u64 held = osGetTime() - p->start;
    if(held <= WIDGET_LONG_PRESS_DELAY) {
        return 0;
    }

    float progress = (float) (held - WIDGET_LONG_PRESS_DELAY) / (WIDGET_LONG_PRESS_TIME - WIDGET_LONG_PRESS_DELAY);
    return progress > 1 ? 1 : progress;
}

bool widget_press_long_due(widget_press* p) {
    if(p->index < 0 || p->cancelled || p->fired || widget_press_progress(p) < 1) {
        return false;
    }

    p->fired = true;
    return true;
}

void widget_press_draw(const widget_press* p, int index, float x, float y, float width, float height, float radius, u32 ink, bool fill) {
    if(!widget_press_on(p, index)) {
        return;
    }

    screen_fill_round_rect(x, y, width, height, radius, THEME_ALPHA(ink, 0x22));

    float progress = fill ? widget_press_progress(p) : 0;
    if(progress <= 0) {
        return;
    }

    // Out to the farthest corner, easing out.
    float dx = p->x - x > x + width - p->x ? p->x - x : x + width - p->x;
    float dy = p->y - y > y + height - p->y ? p->y - y : y + height - p->y;
    float reach = sqrtf(dx * dx + dy * dy);
    float eased = 1 - (1 - progress) * (1 - progress);

    screen_clip_within(x, y, width, height);
    screen_fill_circle(p->x, p->y, reach * eased, THEME_ALPHA(ink, 0x38));
    screen_restore_clip();
}

// ---- motion ----

bool widget_repeat_step(widget_repeat* r, u32 key, bool* fresh) {
    if(hidKeysDown() & key) {
        r->key = key;
        r->at = osGetTime() + 400;
        *fresh = true;
        return true;
    }

    if(r->key == key && (hidKeysHeld() & key) && osGetTime() >= r->at) {
        r->at = osGetTime() + 90;
        *fresh = false;
        return true;
    }

    return false;
}

float widget_ease(u64 start, u32 duration) {
    u64 now = osGetTime();
    if(now >= start + duration) {
        return 1;
    }

    float t = (float) (now - start) / duration;
    return 1 - (1 - t) * (1 - t) * (1 - t);
}

// ---- storage ----

#define STORAGE_MEDIA 4

static struct {
    bool known;
    u64 free;
    u64 total;
    u64 time;
} storage_cache[STORAGE_MEDIA];

static void widget_size_text(char* out, size_t size, u64 bytes) {
    snprintf(out, size, "%.1f %s", ui_get_display_size(bytes), ui_get_display_size_units(bytes));
}

void widget_storage(FS_SystemMediaType media, float x, float y, float width) {
    // Drawn once, not again with a card's leaving contents.
    if((u32) media >= STORAGE_MEDIA || screen_get_shapes_hidden()) {
        return;
    }

    // Installs and deletes change it: look again every couple of seconds, but not while the SD card is busy with a long
    // operation (fs_long_op): the question would wait for it to end and the screen would stand still meanwhile.
    bool busy = media == SYSTEM_MEDIATYPE_SD && fs_long_op_running();
    if(!busy && (!storage_cache[media].known || osGetTime() >= storage_cache[media].time + 2000)) {
        FS_ArchiveResource resource = {0};
        UIPROF_START(storageStart);
        Result res = FSUSER_GetArchiveResource(&resource, media);
        UIPROF_STOP(storageStart, UIPROF_STORAGE);
        if(R_SUCCEEDED(res)) {
            storage_cache[media].free = (u64) resource.freeClusters * resource.clusterSize;
            storage_cache[media].total = (u64) resource.totalClusters * resource.clusterSize;
            storage_cache[media].known = true;
        }

        storage_cache[media].time = osGetTime();
    }

    if(!storage_cache[media].known || storage_cache[media].total == 0) {
        return;
    }

    const char* name = media == SYSTEM_MEDIATYPE_SD ? _("SD card") : media == SYSTEM_MEDIATYPE_CTR_NAND ? "CTR NAND" : media == SYSTEM_MEDIATYPE_TWL_NAND ? "TWL NAND" : "TWL Photo";
    u32 icon = media == SYSTEM_MEDIATYPE_SD ? ICON_DEVICE_SD_CARD : media == SYSTEM_MEDIATYPE_TWL_PHOTO ? ICON_PHOTO : ICON_CPU;

    char freeText[32];
    char totalText[32];
    char text[96];
    widget_size_text(freeText, sizeof(freeText), storage_cache[media].free);
    widget_size_text(totalText, sizeof(totalText), storage_cache[media].total);
    snprintf(text, sizeof(text), _("%s free of %s"), freeText, totalText);

    // Not part of what changes with a selection: it stays still.
    float motionX;
    float motionY;
    u8 alpha;
    screen_get_content_motion(&motionX, &motionY, &alpha);
    screen_set_content_motion(0, 0, 0xFF);

    // Narrow: "X/Y GiB" (each with its unit when they differ: "X MiB/Y GiB"),
    // or only what is free.
    float room = width - 17 - widget_text_width(name, WIDGET_SMALL_SCALE) - 8;
    if(widget_text_width(text, WIDGET_SMALL_SCALE) > room) {
        u64 freeBytes = storage_cache[media].free;
        u64 totalBytes = storage_cache[media].total;
        const char* freeUnits = ui_get_display_size_units(freeBytes);
        const char* totalUnits = ui_get_display_size_units(totalBytes);
        if(strcmp(freeUnits, totalUnits) == 0) {
            snprintf(text, sizeof(text), "%.1f/%.1f %s", ui_get_display_size(freeBytes), ui_get_display_size(totalBytes), totalUnits);
        } else {
            snprintf(text, sizeof(text), "%s/%s", freeText, totalText);
        }

        if(widget_text_width(text, WIDGET_SMALL_SCALE) > room) {
            snprintf(text, sizeof(text), "%s", freeText);
        }
    }

    const theme_current* t = theme();
    screen_draw_icon(icon, x, y - 1, 13, t->palette->textMuted);
    screen_draw_text(name, x + 17, y, WIDGET_SMALL_SCALE, t->palette->text);
    float textW = widget_text_width(text, WIDGET_SMALL_SCALE);
    screen_draw_text(text, x + width - textW, y, WIDGET_SMALL_SCALE, t->palette->textMuted);

    float used = 1 - (float) storage_cache[media].free / storage_cache[media].total;
    widget_progress(x, y + widget_text_height(WIDGET_SMALL_SCALE) + 3, width, 5, used);

    screen_set_content_motion(motionX, motionY, alpha);
}

void widget_crossfade(float progress, void (*draw)(void* context, bool leaving), void* context, bool hasLeaving) {
    if(progress >= 1) {
        draw(context, false);
        return;
    }

    // What arrives drops in from a little above; what leaves sinks a little
    // and fades, without its boxes (they are the same ones).
    screen_set_content_motion(0, -(1 - progress) * WIDGET_CROSSFADE_DISTANCE, (u8) (progress * 0xFF));
    draw(context, false);

    if(hasLeaving) {
        screen_set_shapes_hidden(true);
        screen_set_content_motion(0, progress * WIDGET_CROSSFADE_DISTANCE, (u8) ((1 - progress) * 0xFF));
        draw(context, true);
        screen_set_shapes_hidden(false);
    }

    screen_set_content_motion(0, 0, 0xFF);
}

// ---- status ----

// Digits centred between x1 and x2 with the 1 narrower: the font's digits all
// advance the same, so "100" would show a wide gap after the 1. Each glyph is
// centred in its cell and placed on whole pixels.
static void widget_text_packed(const char* text, float x1, float x2, float y, float scale, u32 color) {
    float cells[16];
    float advances[16];
    u32 count = 0;
    float total = 0;
    for(const char* c = text; *c != '\0' && count < 16; c++, count++) {
        advances[count] = screen_get_char_width(*c, scale);
        cells[count] = *c == '1' ? advances[count] * 0.6f : advances[count];
        total += cells[count];
    }

    float cursor = x1 + (x2 - x1 - total) / 2;
    for(u32 i = 0; i < count; i++) {
        char glyph[2] = {text[i], '\0'};
        float gx = cursor + (cells[i] - advances[i]) / 2;
        screen_draw_text(glyph, (float) (int) (gx + 0.5f), (float) (int) (y + 0.5f), scale, color);
        cursor += cells[i];
    }
}

void widget_battery_state(int* percent, u8* level, bool* charging) {
    static bool known = false;
    static bool hwcTried = false;
    static bool hwc = false;
    static int lastPercent = -1;
    static u8 lastLevel = 0;
    static bool lastCharging = false;
    static u64 lastTime = 0;

    if(!known || osGetTime() >= lastTime + 2000) {
        // The exact percentage needs mcu::HWC; without it, PTM's 0..5 levels.
        if(!hwcTried) {
            hwc = R_SUCCEEDED(mcuHwcInit());
            hwcTried = true;
        }

        u8 value = 0;
        lastPercent = hwc && R_SUCCEEDED(MCUHWC_GetBatteryLevel(&value)) ? (value > 100 ? 100 : value) : -1;

        if(R_FAILED(PTMU_GetBatteryLevel(&lastLevel))) {
            lastLevel = 0;
        }

        u8 state = 0;
        lastCharging = R_SUCCEEDED(PTMU_GetBatteryChargeState(&state)) && state;
        lastTime = osGetTime();
        known = true;
    }

    *percent = lastPercent;
    *level = lastLevel;
    *charging = lastCharging;
}

// ---- the charging battery ----

// While it charges, its charge has the lights of the chosen background (backdrop.c), each moving as it does there but
// coming in by the terminal and going left, as the charge does; without a background, a band of light. Drawn whenever the
// bar is (ten times a second with nothing else to draw), so it asks for no frames of its own.
#define CHARGE_PERIOD 4800   // ms; every movement below fits a whole number of times in it.
#define CHARGE_PI 3.14159265f
#define CHARGE_RGB(r, g, b) ((u32) (r) | ((u32) (g) << 8) | ((u32) (b) << 16))

typedef struct {
    float x;
    float y;
    float w;
    float h;
    float t;   // 0..1 of CHARGE_PERIOD.
} charge_area;

static void charge_circle(const charge_area* a, float x, float y, float radius, u32 rgb, float alpha) {
    if(alpha > 0) {
        screen_draw_dot(a->x + x, a->y + y, radius, ((u32) ((alpha > 1 ? 1 : alpha) * 255.0f) << 24) | (rgb & 0x00FFFFFF));
    }
}

// How far light `i` of `count` has gone: 0 at the terminal, 1 at the left end.
static float charge_way(const charge_area* a, u32 i, u32 count) {
    float way = a->t + (float) i / (float) count;
    return way - (float) (int) way;
}

// Fading in on the way in and out on the way out.
static float charge_fade(float way, float in, float out) {
    float fade = way / in < (1 - way) / out ? way / in : (1 - way) / out;
    return fade > 1 ? 1 : fade;
}

static float charge_frac(float value) {
    return value - floorf(value);
}

// Rising bubbles.
static void charge_bubbles(const charge_area* a, u32 color, u32 surface) {
    static const float radii[] = {1.7f, 1.1f, 2.0f, 1.3f, 1.5f, 1.0f};
    for(u32 i = 0; i < 6; i++) {
        float way = charge_way(a, i, 6);
        float fade = charge_fade(way, 0.15f, 0.25f);
        float r = radii[i];
        float y = a->h + 2 - charge_frac(a->t * (1 + i % 2) + i * 0.37f) * (a->h + 4);
        float x = a->w + 1 - way * (a->w + 2) + 0.9f * sinf(y * 0.8f + i);
        charge_circle(a, x, y, r, color, 0.62f * fade);
        charge_circle(a, x, y, r * 0.6f, surface, 0.35f * fade);
        charge_circle(a, x - r * 0.35f, y - r * 0.35f, r * 0.3f, 0xFFFFFF, 0.9f * fade);
    }
}

// Falling flakes.
static void charge_snow(const charge_area* a, u32 color) {
    static const float radii[] = {0.8f, 0.55f, 0.95f};
    for(u32 i = 0; i < 9; i++) {
        float way = charge_way(a, i, 9);
        float y = -1 + charge_frac(a->t * (i % 3 == 1 ? 2 : 1) + i * 0.41f) * (a->h + 2);
        float x = a->w + 1 - way * (a->w + 2) + 0.8f * sinf(4 * CHARGE_PI * a->t + i);
        charge_circle(a, x, y, radii[i % 3], color, 0.85f * charge_fade(way, 0.15f, 0.25f));
    }
}

// Twinkling stars, some with a small cross.
static void charge_stars(const charge_area* a, u32 color) {
    static const float radii[] = {0.55f, 0.8f, 0.5f};
    static const float cross[] = {-1.4f, -0.8f, 0.8f, 1.4f};
    for(u32 i = 0; i < 9; i++) {
        float way = charge_way(a, i, 9);
        float x = a->w - way * a->w;
        float y = 1 + charge_frac(i * 0.618f) * (a->h - 2);
        float twinkle = 0.675f + 0.325f * sinf(6 * CHARGE_PI * a->t + i * 2.2f);
        float alpha = charge_fade(way, 0.15f, 0.25f) * twinkle;
        charge_circle(a, x, y, radii[i % 3], color, alpha);
        for(u32 k = 0; i % 3 == 1 && k < 4; k++) {
            charge_circle(a, x + cross[k], y, 0.35f, color, alpha * 0.6f);
            charge_circle(a, x, y + cross[k], 0.35f, color, alpha * 0.6f);
        }
    }
}

// Wandering lights that glow and fade.
static void charge_fireflies(const charge_area* a, u32 color) {
    for(u32 i = 0; i < 4; i++) {
        float way = charge_way(a, i, 4);
        float x = a->w - way * a->w + 1.4f * sinf(4 * CHARGE_PI * a->t + i * 2.0f);
        float y = a->h / 2 + sinf(2 * CHARGE_PI * a->t * (1 + i % 2) + i * 1.7f) * (a->h / 2 - 1.6f);
        float glow = (0.65f + 0.35f * sinf(4 * CHARGE_PI * a->t + i * 1.9f)) * charge_fade(way, 0.15f, 0.25f);
        charge_circle(a, x, y, 2.7f, color, 0.16f * glow);
        charge_circle(a, x, y, 1.6f, color, 0.32f * glow);
        charge_circle(a, x, y, 0.8f, color, 0.95f * glow);
    }
}

// Two lights, a golden one and a green one, going in loops with a tail.
static void charge_forest(const charge_area* a, bool night) {
    for(u32 i = 0; i < 2; i++) {
        bool green = i == 1;
        u32 core = night ? (green ? CHARGE_RGB(210, 255, 170) : CHARGE_RGB(255, 236, 150)) : (green ? CHARGE_RGB(60, 130, 30) : CHARGE_RGB(196, 124, 0));
        u32 glow = night ? (green ? CHARGE_RGB(140, 230, 110) : CHARGE_RGB(255, 200, 90)) : (green ? CHARGE_RGB(80, 160, 50) : CHARGE_RGB(214, 150, 30));
        float head = charge_way(a, i, 2);
        float fade = charge_fade(head, 0.1f, 0.2f);
        for(int k = 12; k >= 0; k--) {
            float way = head - k * 0.0133f;
            if(way < 0) {
                continue;
            }

            float angle = 4 * CHARGE_PI * way + i * 2;
            float x = a->w - way * a->w + 2.2f * cosf(angle);
            float y = a->h / 2 + sinf(angle) * (a->h / 2 - 1.8f);
            if(k > 0) {
                charge_circle(a, x, y, 0.9f * (1 - k / 16.0f), glow, fade * 0.55f * (1 - k / 13.0f));
            } else {
                charge_circle(a, x, y, 2.4f, glow, 0.2f * fade);
                charge_circle(a, x, y, 1.5f, glow, 0.4f * fade);
                charge_circle(a, x, y, 0.8f, core, fade);
            }
        }
    }
}

// Three swaying threads, brightest at their heads.
static void charge_threads(const charge_area* a, bool night) {
    for(u32 i = 0; i < 3; i++) {
        u32 color = i == 0 ? (night ? CHARGE_RGB(235, 250, 255) : CHARGE_RGB(60, 110, 170))
                  : i == 1 ? (night ? CHARGE_RGB(170, 225, 255) : CHARGE_RGB(40, 130, 190))
                  : (night ? CHARGE_RGB(200, 240, 255) : CHARGE_RGB(70, 120, 180));
        float head = a->w - charge_way(a, i, 3) * (a->w + 14);
        for(u32 k = 0; k < 20; k++) {
            float x = head + k * 0.7f;
            if(x < 0 || x > a->w) {
                continue;
            }

            float sway = 1 + 0.8f * (1 - x / a->w);
            float y = a->h / 2 + ((float) i - 1) * 2.4f + sinf(x / 3.2f + i * 2 + 2 * CHARGE_PI * a->t) * sway;
            float edge = x / 4 + 0.25f;
            charge_circle(a, x, y, 0.65f * (1 - k / 32.0f), color, (1 - k / 20.0f) * 0.9f * (edge > 1 ? 1 : edge));
        }
    }
}

// Mist that spreads as it goes, and bright motes through it.
static void charge_energy(const charge_area* a, bool night) {
    u32 mist = night ? CHARGE_RGB(120, 235, 170) : CHARGE_RGB(20, 120, 62);
    u32 bright = night ? CHARGE_RGB(210, 255, 225) : CHARGE_RGB(16, 110, 56);
    for(u32 i = 0; i < 9; i++) {
        float way = charge_way(a, i, 9);
        float fade = charge_fade(way, 0.08f, 0.6f);
        float x = a->w + 1 - way * (a->w + 1);
        float y = a->h / 2 + sinf(2 * CHARGE_PI * (way * 1.5f + i * 0.37f)) * a->h * 0.32f;
        float r = 1.6f + 2.2f * way;
        charge_circle(a, x, y, r, mist, 0.2f * fade);
        charge_circle(a, x + 0.4f, y + 0.3f, r * 0.6f, mist, 0.24f * fade);
    }

    for(u32 i = 0; i < 3; i++) {
        float way = charge_frac(a->t * 2 + i / 3.0f);
        float fade = charge_fade(way, 0.15f, 0.25f);
        float x = a->w - way * a->w;
        float y = a->h / 2 + 3 * sinf(2 * CHARGE_PI * (way + i / 3.0f));
        charge_circle(a, x, y, 1.5f, bright, 0.25f * fade);
        charge_circle(a, x, y, 0.7f, bright, 0.9f * fade);
    }
}

// No background: a slanted band of light sweeps in, with a fainter one behind it.
static void charge_band(const charge_area* a, u32 color, bool night) {
    for(u32 row = 0; row * 2 < (u32) a->h; row++) {
        for(u32 column = 0; column < (u32) a->w; column++) {
            float alpha = 0;
            for(u32 i = 0; i < 2; i++) {
                float center = a->w + 6 - charge_frac(a->t * 2 + i * 0.5f) * (a->w + 12) - ((float) row - 2) * 0.9f;
                float away = (column + 0.5f - center) / 2.4f;
                alpha += (i == 0 ? 1.0f : 0.55f) * expf(-away * away);
            }

            alpha *= night ? 0.6f : 0.55f;
            if(alpha > 0.03f) {
                screen_draw_bar(a->x + column, a->y + row * 2, 1, 2, ((u32) (alpha * 255.0f) << 24) | (color & 0x00FFFFFF));
            }
        }
    }
}

static void widget_battery_charging(float x, float y, float width, float height, u32 color) {
    const theme_current* t = theme();
    charge_area area = {x, y, width, height, (float) (osGetTime() % CHARGE_PERIOD) / CHARGE_PERIOD};
    // The first four backgrounds are in the accent colour, too close to the charge's at night.
    u32 light = t->night ? theme_mix(t->accent, 0xFFFFFFFF, 0xC0) : t->accent;

    screen_clip_within(x, y, width, height);
    switch(backdrop_get()) {
        case BACKDROP_BUBBLES:
            charge_bubbles(&area, t->night ? theme_mix(t->accent, 0xFFFFFFFF, 0x70) : t->accent, t->palette->surface);
            break;
        case BACKDROP_SNOW:
            charge_snow(&area, light);
            break;
        case BACKDROP_STARS:
            charge_stars(&area, light);
            break;
        case BACKDROP_FIREFLIES:
            charge_fireflies(&area, light);
            break;
        case BACKDROP_FOREST:
            charge_forest(&area, t->night);
            break;
        case BACKDROP_THREADS:
            charge_threads(&area, t->night);
            break;
        case BACKDROP_ENERGY:
            charge_energy(&area, t->night);
            break;
        default:
            charge_band(&area, t->night ? theme_mix(color, 0xFFFFFFFF, 0xD8) : color, t->night);
            break;
    }

    screen_restore_clip();
}

float widget_battery(float right, float y, float height) {
    const theme_current* t = theme();
    int percent;
    u8 level;
    bool charging;
    widget_battery_state(&percent, &level, &charging);

    float fraction = percent >= 0 ? percent / 100.0f : level / 5.0f;
    u32 color = fraction > 0.3f ? t->palette->success : fraction > 0.15f ? t->palette->warning : t->palette->danger;

    float nub = 2;
    float w = 28;
    float x = right - nub - w;
    // The terminal: 2 px wide and 4 tall on whole pixels (a fractional edge
    // left a stray pixel under it).
    screen_fill_rect(x + w, y + (float) (int) ((height - 4) / 2), nub, 4, color);
    screen_frame_round_rect(x, y, w, height, 3, 1, color, t->palette->surface);

    float inner = w - 4;
    if(fraction > 0) {
        float filled = inner * fraction < 3 ? 3 : inner * fraction;
        screen_fill_round_rect(x + 2, y + 2, filled, height - 4, 2, theme_mix(t->palette->surface, color, charging ? 0x5C : 0x70));
        if(charging) {
            widget_battery_charging(x + 2, y + 2, filled, height - 4, color);
        }
    }

    if(percent >= 0) {
        char text[8];
        snprintf(text, sizeof(text), "%d", percent);
        if(charging && fraction > 0 && backdrop_get() != BACKDROP_OFF) {
            // The lights are fainter behind the number, so it stays easy to read.
            float half = 4.0f * strlen(text);
            float shadeLeft = x + w / 2 - half;
            float edge = x + 2 + (inner * fraction < 3 ? 3 : inner * fraction);
            float shadeRight = x + w / 2 + half < edge ? x + w / 2 + half : edge;
            if(shadeLeft < x + 2) {
                shadeLeft = x + 2;
            }

            if(shadeRight > shadeLeft) {
                screen_fill_rect(shadeLeft, y + 2, shadeRight - shadeLeft, height - 4, (theme_mix(t->palette->surface, color, 0x5C) & 0x00FFFFFF) | 0x48000000);
            }
        }

        // Digits 8 px tall, one pixel of battery above and below them: the
        // baseline goes on the second-last inner row. (The console's system
        // font; Azahar's stand-in sits differently.)
        float scale = 0.41f;
        float baseline = screen_get_font_baseline(scale);
        widget_text_packed(text, x, x + w, y + height - 2 - baseline, scale, t->palette->text);
    }

    return w + nub;
}

float widget_wifi(float x, float y, float height) {
    const theme_current* t = theme();
    // Asked twice a second: the answer comes from a system service.
    static bool online = false;
    static u64 asked = 0;
    u64 now = osGetTime();
    if(now - asked >= 500) {
        asked = now;
        u32 status = 0;
        UIPROF_START(wifiStart);
        online = R_SUCCEEDED(ACU_GetWifiStatus(&status)) && status;
        UIPROF_STOP(wifiStart, UIPROF_WIFI);
    }

    u8 strength = online ? osGetWifiStrength() : 0;

    float barW = 3;
    float gap = 2;
    for(u32 i = 0; i < 3; i++) {
        float h = height * (i + 2) / 4;
        bool on = online && i < strength;
        screen_fill_round_rect(x + i * (barW + gap), y + height - h, barW, h, 1, on ? t->palette->text : t->palette->border);
    }

    return 3 * barW + 2 * gap;
}
