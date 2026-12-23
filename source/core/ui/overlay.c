#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>

#include "error.h"
#include "overlay.h"
#include "coach.h"
#include "ui.h"
#include "../i18n.h"
#include "../icons.h"
#include "../screen.h"
#include "../stringutil.h"
#include "../theme.h"

// The view underneath keeps drawing its top screen, content and title bar.
static void overlay_draw_parent_top(ui_view* parent, float x1, float y1, float x2, float y2) {
    if(parent != NULL && parent->drawTop != NULL) {
        parent->drawTop(parent, parent->data, x1, y1, x2, y2);
    }
}

static void overlay_draw_parent_bottom(ui_view* parent, float x1, float y1, float x2, float y2) {
    if(parent != NULL && parent->drawBottom != NULL) {
        parent->drawBottom(parent, parent->data, x1, y1, x2, y2);
    }
}

static void overlay_draw_parent_title(ui_view* parent, float x1, float y1, float x2, float y2) {
    if(parent != NULL && parent->drawTitleBar != NULL) {
        parent->drawTitleBar(parent, parent->data, x1, y1, x2, y2);
    }
}

// ---- popover ----

// As wide as the screen allows: a group's name and its icons share one line when they fit.
#define POPOVER_WIDTH 304
#define POPOVER_PAD 8
#define POPOVER_OPTION_HEIGHT 24
#define POPOVER_CHIP_GAP 4
#define POPOVER_GROUP_GAP 6
#define POPOVER_ICON_CHIP 34
#define POPOVER_ICON_CHIP_MIN 26

typedef struct {
    ui_view* parent;
    popover_def def;
    void* data;
    u32 group;
    u32 option;

    // Layout, relative to the card's content top (before scrolling).
    float optionX[POPOVER_GROUPS_MAX][POPOVER_OPTIONS_MAX];
    float optionY[POPOVER_GROUPS_MAX][POPOVER_OPTIONS_MAX];
    float optionW[POPOVER_GROUPS_MAX][POPOVER_OPTIONS_MAX];
    float labelY[POPOVER_GROUPS_MAX];
    float contentHeight;

    float scroll;
    bool touching;
    bool dragged;
    bool barDrag;     // A finger holds the scrollbar.
    u16 touchStartY;
    u16 lastTouchY;
    widget_press press;   // Index: group * POPOVER_OPTIONS_MAX + option.
    u64 opened;           // For the card's entrance.
    widget_repeat repeat;   // A direction held: it moves on, and stops at the ends.
    widget_scroller scroller;   // A flick's coasting.
} popover_data;

static float popover_chip_width(popover_group* group, u32 o) {
    if(group->iconOnly) {
        return group->directional ? POPOVER_ICON_CHIP + 10 : POPOVER_ICON_CHIP;
    }

    return widget_text_width(group->options[o], WIDGET_SMALL_SCALE) + (group->icons[o] >= 0 ? 14 : 0) + 20;
}

// A group of chips sits on the line of its name, at the right, when they fit there; otherwise the name goes above and the
// chips flow onto more lines (icons narrow first, to keep one). A segmented choice shares one line under its name.
static void popover_layout(popover_data* p) {
    float inner = POPOVER_WIDTH - 2 * POPOVER_PAD - WIDGET_SCROLLBAR_WIDTH - 4;
    float textH = widget_text_height(WIDGET_SMALL_SCALE);
    float labelH = textH + 4;
    // Room over the first line for the tooltip of an icon on it, which would cover the next group's from under it.
    float y = textH + 8;

    for(u32 g = 0; g < p->def.groupCount; g++) {
        popover_group* group = &p->def.groups[g];

        if(group->multiple || group->iconOnly) {
            float total = 0;
            for(u32 o = 0; o < group->count; o++) {
                total += popover_chip_width(group, o) + (o > 0 ? POPOVER_CHIP_GAP : 0);
            }

            float labelW = widget_text_width(group->label, WIDGET_SMALL_SCALE) + 10;
            bool inlineLabel = labelW + total <= inner;
            float squeeze = 0;
            if(inlineLabel) {
                p->labelY[g] = y + (POPOVER_OPTION_HEIGHT - textH) / 2;
            } else {
                p->labelY[g] = y;
                y += labelH;
                if(group->iconOnly && !group->directional && total > inner) {
                    squeeze = (inner - (group->count - 1) * POPOVER_CHIP_GAP) / group->count;
                    squeeze = squeeze < POPOVER_ICON_CHIP_MIN ? POPOVER_ICON_CHIP_MIN : (float) (int) squeeze;
                }
            }

            float x = inlineLabel ? inner - total : 0;
            for(u32 o = 0; o < group->count; o++) {
                float w = squeeze > 0 ? squeeze : popover_chip_width(group, o);
                if(w > inner) {
                    w = inner;
                }

                if(x > 0 && x + w > inner) {
                    x = 0;
                    y += POPOVER_OPTION_HEIGHT + POPOVER_CHIP_GAP;
                }

                p->optionX[g][o] = x;
                p->optionY[g][o] = y;
                p->optionW[g][o] = w;
                x += w + POPOVER_CHIP_GAP;
            }
        } else {
            p->labelY[g] = y;
            y += labelH;
            float w = inner / group->count;
            for(u32 o = 0; o < group->count; o++) {
                p->optionX[g][o] = o * w;
                p->optionY[g][o] = y;
                p->optionW[g][o] = w;
            }
        }

        y += POPOVER_OPTION_HEIGHT + POPOVER_GROUP_GAP;
    }

    p->contentHeight = y - POPOVER_GROUP_GAP;
}

static void popover_card(popover_data* p, float x1, float y1, float x2, float y2, float* cardX, float* cardY, float* cardH) {
    *cardX = x2 - 8 - POPOVER_WIDTH;
    *cardY = y1 + 4;
    float max = y2 - y1 - 8;
    *cardH = p->contentHeight + 2 * POPOVER_PAD;
    if(*cardH > max) {
        *cardH = max;
    }
}

static void popover_clamp_scroll(popover_data* p, float cardH) {
    p->scroll = widget_clamp_scroll(p->scroll, p->contentHeight - (cardH - 2 * POPOVER_PAD));
}

// Scrolls so the focused option, and its group's label, are in view.
static void popover_reveal(popover_data* p, float cardH) {
    float view = cardH - 2 * POPOVER_PAD;
    float top = p->optionY[p->group][p->option];
    if(p->option == 0 && p->labelY[p->group] < top) {
        top = p->labelY[p->group];
    }
    float bottom = p->optionY[p->group][p->option] + POPOVER_OPTION_HEIGHT;
    if(top < p->scroll) {
        p->scroll = top;
    } else if(bottom > p->scroll + view) {
        p->scroll = bottom - view;
    }

    popover_clamp_scroll(p, cardH);
}

static void popover_close(ui_view* view, popover_data* p) {
    ui_pop();
    free(p);
    ui_destroy(view);
}

static void popover_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    popover_data* p = (popover_data*) data;

    view->name = p->parent->name;
    view->info = _(" choose    close");

    float cardX, cardY, cardH;
    popover_card(p, bx1, by1, bx2, by2, &cardX, &cardY, &cardH);

    u32 down = hidKeysDown();
    if(down & KEY_B) {
        popover_close(view, p);
        return;
    }

    widget_scroller_step(&p->scroller, &p->scroll, p->contentHeight - (cardH - 2 * POPOVER_PAD), p->touching && p->dragged);

    bool moved = true;
    bool fresh = false;
    u32 count = p->def.groups[p->group].count;
    if(widget_repeat_step(&p->repeat, KEY_DOWN, &fresh)) {
        if(fresh || p->group + 1 < p->def.groupCount) {
            p->group = (p->group + 1) % p->def.groupCount;
            p->option = 0;
        }
    } else if(widget_repeat_step(&p->repeat, KEY_UP, &fresh)) {
        if(fresh || p->group > 0) {
            p->group = (p->group + p->def.groupCount - 1) % p->def.groupCount;
            p->option = 0;
        }
    } else if(widget_repeat_step(&p->repeat, KEY_RIGHT, &fresh)) {
        if(fresh || p->option + 1 < count) {
            p->option = (p->option + 1) % count;
        }
    } else if(widget_repeat_step(&p->repeat, KEY_LEFT, &fresh)) {
        if(fresh || p->option > 0) {
            p->option = (p->option + count - 1) % count;
        }
    } else {
        moved = false;
    }

    if(moved) {
        widget_scroller_stop(&p->scroller);
        popover_reveal(p, cardH);
    }

    if(down & KEY_A) {
        p->def.select(p->data, p->group, p->option);
    }

    // Touch: a tap toggles an option, a drag scrolls, outside the card closes it.
    touchPosition pos;
    hidTouchRead(&pos);
    float contentTop = cardY + POPOVER_PAD - p->scroll;
    if(down & KEY_TOUCH) {
        if(!widget_touched(&pos, cardX, cardY, POPOVER_WIDTH, cardH)) {
            popover_close(view, p);
            return;
        }

        p->touching = true;
        p->dragged = false;
        widget_scroller_stop(&p->scroller);
        p->touchStartY = p->lastTouchY = pos.py;
        widget_press_end(&p->press);
        float barVisible = cardH - 2 * POPOVER_PAD;
        p->barDrag = widget_scrollbar_touched(&pos, cardX + POPOVER_WIDTH - POPOVER_PAD / 2 - WIDGET_SCROLLBAR_WIDTH, cardY + POPOVER_PAD, barVisible, barVisible, p->contentHeight);
        if(p->barDrag) {
            p->scroll = widget_scrollbar_offset(cardY + POPOVER_PAD, barVisible, barVisible, p->contentHeight, pos.py);
            popover_clamp_scroll(p, cardH);
        }

        for(u32 g = 0; g < p->def.groupCount && !p->barDrag; g++) {
            for(u32 o = 0; o < p->def.groups[g].count; o++) {
                float x = cardX + POPOVER_PAD + p->optionX[g][o];
                float y = contentTop + p->optionY[g][o];
                if(widget_touched(&pos, x, y, p->optionW[g][o], POPOVER_OPTION_HEIGHT)) {
                    widget_press_begin(&p->press, (int) (g * POPOVER_OPTIONS_MAX + o), true, pos.px, pos.py);
                }
            }
        }
    } else if(p->touching && p->barDrag && (hidKeysHeld() & KEY_TOUCH)) {
        float barVisible = cardH - 2 * POPOVER_PAD;
        p->scroll = widget_scrollbar_offset(cardY + POPOVER_PAD, barVisible, barVisible, p->contentHeight, pos.py);
        popover_clamp_scroll(p, cardH);
    } else if(p->touching && (hidKeysHeld() & KEY_TOUCH)) {
        if(abs((int) pos.py - (int) p->touchStartY) > 6) {
            p->dragged = true;
            p->press.cancelled = true;
        }

        if(p->press.index >= 0) {
            u32 g = (u32) p->press.index / POPOVER_OPTIONS_MAX;
            u32 o = (u32) p->press.index % POPOVER_OPTIONS_MAX;
            if(!widget_touched(&pos, cardX + POPOVER_PAD + p->optionX[g][o], contentTop + p->optionY[g][o], p->optionW[g][o], POPOVER_OPTION_HEIGHT)) {
                p->press.cancelled = true;
            }
        }

        if(p->dragged) {
            int dy = (int) pos.py - (int) p->lastTouchY;
            p->scroll -= dy;
            widget_scroller_drag(&p->scroller, dy);
            popover_clamp_scroll(p, cardH);
        }

        p->lastTouchY = pos.py;
    } else if(p->touching && (hidKeysUp() & KEY_TOUCH)) {
        p->touching = false;
        if(p->barDrag) {
            p->barDrag = false;
            return;
        }

        if(widget_press_on(&p->press, p->press.index)) {
            u32 g = (u32) p->press.index / POPOVER_OPTIONS_MAX;
            u32 o = (u32) p->press.index % POPOVER_OPTIONS_MAX;
            p->group = g;
            p->option = o;
            p->def.select(p->data, g, o);
        }

        widget_press_end(&p->press);
    }
}

static void popover_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    overlay_draw_parent_top(((popover_data*) data)->parent, x1, y1, x2, y2);
}

static void popover_draw_title(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    overlay_draw_parent_title(((popover_data*) data)->parent, x1, y1, x2, y2);
}

static void popover_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    popover_data* p = (popover_data*) data;
    const theme_current* t = theme();

    overlay_draw_parent_bottom(p->parent, x1, y1, x2, y2);

    // The card drops a little from the title bar and fades in.
    float e = widget_ease(p->opened, 160);
    screen_fill_rect(x1, y1, x2 - x1, y2 - y1, THEME_ALPHA(t->palette->background, (u32) (0xA0 * e)));

    float cardX, cardY, cardH;
    popover_card(p, x1, y1, x2, y2, &cardX, &cardY, &cardH);
    popover_clamp_scroll(p, cardH);

    screen_set_offset(0, (e - 1) * 10);
    screen_set_base_alpha((u8) (0x30 + e * 0xCF));

    screen_fill_round_rect(cardX + 1, cardY + 3, POPOVER_WIDTH, cardH, t->def->radius, THEME_ALPHA(0, 0x30));
    screen_frame_round_rect(cardX, cardY, POPOVER_WIDTH, cardH, t->def->radius, t->def->border, t->palette->border, t->palette->surface);
    coach_anchor("popover", cardX, cardY, POPOVER_WIDTH, cardH, true);

    float contentTop = cardY + POPOVER_PAD - p->scroll;
    screen_set_clip(cardX, cardY + 3, POPOVER_WIDTH, cardH - 6);

    for(u32 g = 0; g < p->def.groupCount; g++) {
        popover_group* group = &p->def.groups[g];
        float baseX = cardX + POPOVER_PAD;
        screen_draw_text(group->label, baseX, contentTop + p->labelY[g], WIDGET_SMALL_SCALE, t->palette->textMuted);

        bool chips = group->multiple || group->iconOnly;
        if(!chips) {
            // A segmented control: one frame around all the options.
            float width = p->optionX[g][group->count - 1] + p->optionW[g][group->count - 1];
            screen_frame_round_rect(baseX, contentTop + p->optionY[g][0], width, POPOVER_OPTION_HEIGHT, t->def->radiusSmall, t->def->border, t->palette->border, t->palette->surface);
        }

        for(u32 o = 0; o < group->count; o++) {
            float x = baseX + p->optionX[g][o];
            float y = contentTop + p->optionY[g][o];
            float w = p->optionW[g][o];
            float radius = chips ? POPOVER_OPTION_HEIGHT / 2 : t->def->radiusSmall;
            bool on = p->def.isOn(p->data, g, o);
            bool focused = g == p->group && o == p->option;
            u32 ink = on ? t->onAccent : t->palette->text;

            if(focused) {
                // The D-Pad cursor: a ring around the option.
                screen_fill_round_rect(x - 2, y - 2, w + 4, POPOVER_OPTION_HEIGHT + 4, radius + 2, t->palette->text);
                screen_fill_round_rect(x, y, w, POPOVER_OPTION_HEIGHT, radius, t->palette->surface);
            }

            if(on) {
                screen_fill_round_rect(x, y, w, POPOVER_OPTION_HEIGHT, radius, t->accent);
            } else if(chips && !focused) {
                screen_frame_round_rect(x, y, w, POPOVER_OPTION_HEIGHT, radius, t->def->border, t->palette->border, t->palette->surface);
            }

            if(group->iconOnly && group->directional && on) {
                // The icon and, beside it, which way the sort goes: down as it comes, up turned round.
                bool reversed = p->def.isReversed != NULL && p->def.isReversed(p->data, g, o);
                float iy = y + (float) (int) ((POPOVER_OPTION_HEIGHT - 16) / 2);
                float ix = x + (float) (int) ((w - 32) / 2);
                screen_draw_icon((u32) group->icons[o], ix, iy, 16, ink);
                screen_draw_icon(reversed ? ICON_CHEVRON_UP : ICON_CHEVRON_DOWN, ix + 16, iy, 16, ink);
                widget_press_draw(&p->press, (int) (g * POPOVER_OPTIONS_MAX + o), x, y, w, POPOVER_OPTION_HEIGHT, radius, ink, false);
                continue;
            }

            if(group->iconOnly) {
                screen_draw_icon((u32) group->icons[o], x + (float) (int) ((w - 16) / 2), y + (float) (int) ((POPOVER_OPTION_HEIGHT - 16) / 2), 16, ink);
                widget_press_draw(&p->press, (int) (g * POPOVER_OPTIONS_MAX + o), x, y, w, POPOVER_OPTION_HEIGHT, radius, ink, false);
                continue;
            }

            float textW = widget_text_width(group->options[o], WIDGET_SMALL_SCALE);
            float iconW = group->icons[o] >= 0 ? 14 : 0;
            float cx = x + (w - textW - iconW) / 2;
            float ty = y + (POPOVER_OPTION_HEIGHT - widget_text_height(WIDGET_SMALL_SCALE)) / 2;
            if(iconW > 0) {
                screen_draw_icon((u32) group->icons[o], cx - 2, y + (POPOVER_OPTION_HEIGHT - 12) / 2, 12, ink);
            }

            widget_text_fit(group->options[o], cx + iconW, ty, WIDGET_SMALL_SCALE, ink, w - iconW - 8);
            widget_press_draw(&p->press, (int) (g * POPOVER_OPTIONS_MAX + o), x, y, w, POPOVER_OPTION_HEIGHT, radius, ink, false);
        }
    }

    // The label of the icon with the focus (or the chosen one), above it.
    int tipGroup = -1;
    u32 tipOption = 0;
    if(p->def.groups[p->group].iconOnly) {
        tipGroup = (int) p->group;
        tipOption = p->option;
    } else {
        for(u32 g = 0; g < p->def.groupCount && tipGroup < 0; g++) {
            for(u32 o = 0; o < p->def.groups[g].count && p->def.groups[g].iconOnly && !p->def.groups[g].multiple; o++) {
                if(p->def.isOn(p->data, g, o)) {
                    tipGroup = (int) g;
                    tipOption = o;
                    break;
                }
            }
        }
    }

    screen_clear_clip();

    // Above the icon, or under it when that would leave the card (its first line); never for one scrolled out of sight.
    float optionTop = tipGroup >= 0 ? contentTop + p->optionY[tipGroup][tipOption] : 0;
    if(tipGroup >= 0 && optionTop >= cardY && optionTop + POPOVER_OPTION_HEIGHT <= cardY + cardH) {
        const char* label = p->def.groups[tipGroup].options[tipOption];
        float width = widget_text_width(label, WIDGET_SMALL_SCALE) + 16;
        float cx = cardX + POPOVER_PAD + p->optionX[tipGroup][tipOption] + p->optionW[tipGroup][tipOption] / 2;
        float tx = cx - width / 2;
        if(tx < cardX + 4) {
            tx = cardX + 4;
        } else if(tx + width > cardX + POPOVER_WIDTH - 4) {
            tx = cardX + POPOVER_WIDTH - 4 - width;
        }

        float height = widget_text_height(WIDGET_SMALL_SCALE) + 6;
        float ty = optionTop - height - 4;
        bool below = ty < cardY + 2;
        if(below) {
            ty = optionTop + POPOVER_OPTION_HEIGHT + 4;
        }

        screen_fill_round_rect(cx - 4, below ? ty - 3 : ty + height - 5, 8, 8, 2, t->palette->text);
        screen_fill_round_rect(tx, ty, width, height, t->def->radiusSmall, t->palette->text);
        screen_draw_text(label, tx + 8, ty + 3, WIDGET_SMALL_SCALE, t->palette->background);
    }

    float visible = cardH - 2 * POPOVER_PAD;
    widget_scrollbar(cardX + POPOVER_WIDTH - POPOVER_PAD / 2 - WIDGET_SCROLLBAR_WIDTH, cardY + POPOVER_PAD, visible, p->scroll, visible, p->contentHeight);

    screen_set_offset(0, 0);
    screen_set_base_alpha(0xFF);
}

void popover_display(const popover_def* def, void* data) {
    popover_data* p = (popover_data*) calloc(1, sizeof(popover_data));
    if(p == NULL) {
        error_display(NULL, NULL, "Failed to allocate popover.");
        return;
    }

    p->parent = ui_top();
    p->press.index = -1;
    p->opened = osGetTime();
    p->def = *def;
    p->data = data;

    // Icons, with the focused one's name in a tooltip, wherever every option has one: the card stays short.
    for(u32 g = 0; g < p->def.groupCount; g++) {
        popover_group* group = &p->def.groups[g];
        bool icons = group->count > 0;
        for(u32 o = 0; o < group->count; o++) {
            icons = icons && group->icons[o] >= 0;
        }

        group->iconOnly = group->iconOnly || icons;
    }

    popover_layout(p);

    ui_view* view = ui_create();
    view->name = p->parent != NULL ? p->parent->name : "";
    view->info = _(" choose    close");
    view->data = p;
    view->update = popover_update;
    view->drawTop = popover_draw_top;
    view->drawBottom = popover_draw_bottom;
    view->drawTitleBar = popover_draw_title;
    ui_push(view);
}

// ---- sheet ----

#define SHEET_COLUMNS 4
#define SHEET_BUTTON_HEIGHT 50
#define SHEET_GAP 6
#define SHEET_PAD 10
#define SHEET_HEADER 34

// The header (icon and title) only when the caller gives a title.
#define SHEET_HEADER_OF(s) ((s)->title[0] != '\0' ? SHEET_HEADER : 0)

typedef struct {
    ui_view* parent;
    char title[128];
    u32 texture;
    char kicker[64];   // sheet_display_list_for: what the actions are for, over the title, by `icon`.
    u32 icon;
    bool tinted;       // sheet_set_tinted: the header filled with the accent colour.
    sheet_action actions[SHEET_ACTIONS_MAX];
    u32 count;
    void* data;
    u32 selected;
    widget_press press;   // Touched action, run on release over it.
    bool dragged;         // The touch turned into a scroll (list).
    bool barDrag;         // A finger holds the scrollbar (list).
    u16 touchStartX;
    u16 touchStartY;
    u16 lastTouchY;
    u64 opened;           // For the slide up.
    widget_repeat repeat;   // A direction held: it moves on, and stops at the ends.
    bool list;     // One row per action instead of a grid of buttons.
    float scroll;  // List only, when the rows do not all fit.
    widget_scroller scroller;   // List only: a flick's coasting, and the arrows to the top and the end.
    // An action is running in what it opened: back here, the sheet closes if
    // anything was confirmed since (see sheet_confirmed), else it is shown again.
    bool waiting;
    u32 confirmsAtRun;
    // A question (sheet_display_choice).
    bool choice;
    void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2);
    void (*cancel)(void* data);
    bool detailed;   // Some row has a detail line: the rows are taller.
    // A finger on its top (the handle, the header) pulls it down; let go low enough, or flicked, it is put away as B does.
    bool pulling;
    float pulled;          // How far down it is.
    float pullSpeed;       // The finger's last move, for a flick.
    bool leaving;          // Let go low enough: it slides the rest of the way down, then goes.
    bool crossTouch;       // A touch that started on the close cross: let go on it, the sheet closes.
    bool crossOver;        // That touch is on the cross now.
} sheet_data;

// How far a sheet has to be pulled down, of its height, to be put away when let go; or a flick of this many pixels.
#define SHEET_PULL_SHARE 0.3f
#define SHEET_PULL_FLICK 6
// A touch this far above a sheet still takes its top (a finger is wide); higher up it is outside, and closes it.
#define SHEET_PULL_MARGIN 18

// Answers that went ahead (Yes, OK...) since NSA started.
static u32 sheet_confirms = 0;

void sheet_confirmed() {
    sheet_confirms++;
}

static u32 sheet_columns(sheet_data* s) {
    return s->list ? 1 : SHEET_COLUMNS;
}

static float sheet_room(sheet_data* s) {
    return BOTTOM_SCREEN_HEIGHT - WIDGET_TITLE_BAR_HEIGHT - WIDGET_HINT_BAR_HEIGHT - 8 - 2 * SHEET_PAD - SHEET_HEADER_OF(s);
}

// Buttons shrink when there are many rows, so the sheet fits under the title bar.
// Grid buttons shrink when there are many rows, so the sheet fits under the
// title bar; list rows keep their height and scroll instead.
static float sheet_button_height(sheet_data* s) {
    if(s->list) {
        return s->detailed ? WIDGET_ROW_HEIGHT + 12 : WIDGET_ROW_HEIGHT;
    }

    u32 rows = (s->count + SHEET_COLUMNS - 1) / SHEET_COLUMNS;
    float h = (sheet_room(s) + SHEET_GAP) / rows - SHEET_GAP;
    return h < SHEET_BUTTON_HEIGHT ? h : SHEET_BUTTON_HEIGHT;
}

static float sheet_gap(sheet_data* s) {
    return s->list ? WIDGET_ROW_GAP : SHEET_GAP;
}

static float sheet_content_height(sheet_data* s) {
    u32 rows = (s->count + sheet_columns(s) - 1) / sheet_columns(s);
    return rows * (sheet_button_height(s) + sheet_gap(s)) - sheet_gap(s);
}

static float sheet_visible_height(sheet_data* s) {
    float content = sheet_content_height(s);
    return content < sheet_room(s) ? content : sheet_room(s);
}

static float sheet_height(sheet_data* s) {
    return SHEET_PAD + SHEET_HEADER_OF(s) + sheet_visible_height(s) + SHEET_PAD;
}

static void sheet_button_rect(sheet_data* s, u32 i, float x1, float x2, float top, float* x, float* y, float* w) {
    u32 cols = sheet_columns(s);
    float scrollbar = s->list && sheet_content_height(s) > sheet_room(s) ? WIDGET_SCROLLBAR_WIDTH + 6 : 0;
    *w = (x2 - x1 - 2 * SHEET_PAD - scrollbar - (cols - 1) * SHEET_GAP) / cols;
    *x = x1 + SHEET_PAD + (i % cols) * (*w + SHEET_GAP);
    *y = top + SHEET_PAD + SHEET_HEADER_OF(s) + (i / cols) * (sheet_button_height(s) + sheet_gap(s)) - s->scroll;
}

// Keeps the selected row in view (list).
static void sheet_reveal(sheet_data* s) {
    float pitch = sheet_button_height(s) + sheet_gap(s);
    float y = (s->selected / sheet_columns(s)) * pitch;
    float view = sheet_visible_height(s);
    if(y < s->scroll) {
        s->scroll = y;
    } else if(y + sheet_button_height(s) > s->scroll + view) {
        s->scroll = y + sheet_button_height(s) - view;
    }
}

// How far a list scrolls (0 for buttons).
static float sheet_max_scroll(sheet_data* s) {
    float max = sheet_content_height(s) - sheet_visible_height(s);
    return s->list && max > 0 ? max : 0;
}

// The right edge of a list's rows (left of its scrollbar), where the jump arrows float.
static float sheet_rows_right(float x2) {
    return x2 - SHEET_PAD - WIDGET_SCROLLBAR_WIDTH - 6;
}

// Scrolls a list so that `index` is its top row (as far as it goes).
static void sheet_page_to(sheet_data* s, u32 index) {
    float pitch = sheet_button_height(s) + sheet_gap(s);
    float max = sheet_content_height(s) - sheet_visible_height(s);
    s->scroll = index * pitch;
    if(s->scroll > max) {
        s->scroll = max > 0 ? max : 0;
    }
}

static void sheet_close(ui_view* view, sheet_data* s) {
    ui_pop();
    free(s);
    ui_destroy(view);
}

// Backed out of a question: it is answered with the caller's "no".
static void sheet_dismiss(ui_view* view, sheet_data* s) {
    void (*cancel)(void*) = s->choice ? s->cancel : NULL;
    void* data = s->data;
    sheet_close(view, s);
    if(cancel != NULL) {
        cancel(data);
    }
}

// The close cross, with room for a finger: the header's right end.
static bool sheet_on_cross(sheet_data* s, const touchPosition* pos, float x2, float top) {
    return s->title[0] != '\0' && pos->px >= x2 - SHEET_PAD - 24
           && pos->py >= top - SHEET_PULL_MARGIN && pos->py < top + SHEET_PAD + SHEET_HEADER_OF(s);
}

// Behind the cross while it is touched.
static void sheet_draw_cross(sheet_data* s, float x2, float y, u32 ink) {
    float x = x2 - SHEET_PAD - 16;
    if(s->crossTouch && s->crossOver) {
        screen_fill_round_rect(x - 5, y - 5, 26, 26, theme()->def->radiusSmall, THEME_ALPHA(ink, 0x40));
    }

    screen_draw_icon(ICON_X, x, y, 16, ink);
}

static void sheet_run(ui_view* view, sheet_data* s, u32 index) {
    s->crossTouch = false;
    void (*run)(void*) = s->actions[index].run;
    void* data = s->data;
    if(s->choice) {
        // The answer goes ahead from the screen underneath, with the sheet gone.
        sheet_close(view, s);
        if(run != NULL) {
            run(data);
        }

        return;
    }

    if(s->actions[index].stay) {
        if(run != NULL) {
            run(data);
        }

        return;
    }

    // The sheet stays under what the action opens, so that backing out of it
    // (B, No) comes back here; an action that opens nothing closes it now.
    s->waiting = true;
    s->confirmsAtRun = sheet_confirms;
    if(run != NULL) {
        run(data);
    }

    if(ui_top() == view) {
        sheet_close(view, s);
    }
}


static void sheet_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    sheet_data* s = (sheet_data*) data;

    if(s->waiting) {
        s->waiting = false;
        if(sheet_confirms != s->confirmsAtRun) {
            sheet_close(view, s);
            return;
        }
    }

    // Let go low enough: down the rest of the way, quicker as it goes, then put away (no key counts meanwhile).
    if(s->leaving) {
        s->pulled += 8 + s->pulled * 0.25f;
        ui_wake();
        if(s->pulled > sheet_height(s) + WIDGET_HINT_BAR_HEIGHT) {
            sheet_dismiss(view, s);
        }

        return;
    }

    u32 down = hidKeysDown();

    if(down & KEY_B) {
        sheet_dismiss(view, s);
        return;
    }

    widget_scroller_step(&s->scroller, &s->scroll, sheet_max_scroll(s), s->dragged && (hidKeysHeld() & KEY_TOUCH));

    u32 cols = sheet_columns(s);
    u32 last = s->selected;
    // A list turns a page with Left and Right: to the first row that was not shown.
    u32 page = (u32) ((sheet_visible_height(s) - sheet_button_height(s)) / (sheet_button_height(s) + sheet_gap(s))) + 1;
    if(page < 1) {
        page = 1;
    }

    // Held, the focus stops at the ends instead of going round.
    bool fresh = false;
    if(s->count > 0 && (down & KEY_ZL)) {
        // ZL and ZR (a New 3DS) go to the first and the last action, as a list's floating arrows do.
        s->selected = 0;
    } else if(s->count > 0 && (down & KEY_ZR)) {
        s->selected = s->count - 1;
    } else if(cols > 1 && widget_repeat_step(&s->repeat, KEY_RIGHT, &fresh)) {
        if(fresh || s->selected + 1 < s->count) {
            s->selected = (s->selected + 1) % s->count;
        }
    } else if(cols > 1 && widget_repeat_step(&s->repeat, KEY_LEFT, &fresh)) {
        if(fresh || s->selected > 0) {
            s->selected = (s->selected + s->count - 1) % s->count;
        }
    } else if(cols == 1 && s->count > 0 && widget_repeat_step(&s->repeat, KEY_RIGHT, &fresh)) {
        u32 first = (u32) ((s->scroll + sheet_button_height(s) + sheet_gap(s) - 1) / (sheet_button_height(s) + sheet_gap(s)));
        s->selected = first + page < s->count ? first + page : s->count - 1;
        sheet_page_to(s, s->selected);
    } else if(cols == 1 && s->count > 0 && widget_repeat_step(&s->repeat, KEY_LEFT, &fresh)) {
        u32 first = (u32) ((s->scroll + sheet_button_height(s) + sheet_gap(s) - 1) / (sheet_button_height(s) + sheet_gap(s)));
        s->selected = first > page ? first - page : 0;
        sheet_page_to(s, s->selected);
    } else if(widget_repeat_step(&s->repeat, KEY_DOWN, &fresh)) {
        if(s->selected + cols < s->count) {
            s->selected += cols;
        } else if(fresh) {
            s->selected %= cols;
        }
    } else if(widget_repeat_step(&s->repeat, KEY_UP, &fresh)) {
        if(s->selected >= cols) {
            s->selected -= cols;
        } else if(fresh) {
            u32 lastRow = ((s->count - 1) / cols) * cols;
            s->selected = lastRow + s->selected < s->count ? lastRow + s->selected : s->count - 1;
        }
    } else if(down & KEY_A) {
        sheet_run(view, s, s->selected);
        return;
    }

    if(s->selected != last) {
        widget_scroller_stop(&s->scroller);
        sheet_reveal(s);
    }

    touchPosition pos;
    hidTouchRead(&pos);
    float top = by2 - sheet_height(s);
    float listTop = top + SHEET_PAD + SHEET_HEADER_OF(s);
    float listBottom = listTop + sheet_visible_height(s);

    // Pulled down by its top: it follows the finger, and goes back up when let go too soon.
    if(s->pulling) {
        if(hidKeysHeld() & KEY_TOUCH) {
            float pulled = (float) pos.py - (float) s->touchStartY;
            s->pullSpeed = (float) pos.py - (float) s->lastTouchY;
            s->pulled = pulled > 0 ? pulled : 0;
            s->lastTouchY = pos.py;
            return;
        }

        s->pulling = false;
        if(s->pulled > sheet_height(s) * SHEET_PULL_SHARE || s->pullSpeed > SHEET_PULL_FLICK) {
            s->leaving = true;
            ui_wake();
            return;
        }
    } else if(s->pulled > 0) {
        s->pulled = s->pulled < 1 ? 0 : s->pulled * 0.6f;
        ui_wake();
    }

    // The close cross: let go on it, the sheet is put away as B does; slid off it, nothing happens.
    if(s->crossTouch && !(down & KEY_TOUCH)) {
        if(hidKeysHeld() & KEY_TOUCH) {
            s->crossOver = sheet_on_cross(s, &pos, bx2, top);
            return;
        }

        s->crossTouch = false;
        if(s->crossOver) {
            sheet_dismiss(view, s);
        }

        return;
    }

    if(down & KEY_TOUCH) {
        widget_press_end(&s->press);
        s->dragged = false;
        s->lastTouchY = pos.py;
        if(pos.py < top - SHEET_PULL_MARGIN) {
            sheet_dismiss(view, s);
            return;
        }

        s->crossTouch = s->crossOver = sheet_on_cross(s, &pos, bx2, top);
        if(s->crossTouch) {
            return;
        }

        // Its top (the handle and the header, never the close cross), or just above it: a pull.
        if(pos.py < listTop || pos.py < top + 14) {
            s->pulling = true;
            s->pulled = 0;
            s->pullSpeed = 0;
            s->touchStartY = pos.py;
            return;
        }

        widget_scroller_stop(&s->scroller);
        if(s->list && widget_scroller_jump_down(&s->scroller, s->scroll, sheet_max_scroll(s), sheet_rows_right(bx2), listBottom, &pos)) {
            return;
        }

        s->barDrag = s->list && widget_scrollbar_touched(&pos, bx2 - SHEET_PAD - WIDGET_SCROLLBAR_WIDTH, listTop, sheet_visible_height(s), sheet_visible_height(s), sheet_content_height(s));
        for(u32 i = 0; i < s->count && !s->barDrag; i++) {
            float x, y, w;
            sheet_button_rect(s, i, bx1, bx2, top, &x, &y, &w);
            if(pos.py >= listTop && widget_touched(&pos, x, y, w, sheet_button_height(s))) {
                s->selected = i;
                widget_press_begin(&s->press, (int) i, true, pos.px, pos.py);
            }
        }

        s->touchStartX = pos.px;
        s->touchStartY = pos.py;
        if(s->barDrag) {
            s->scroll = widget_scrollbar_offset(listTop, sheet_visible_height(s), sheet_visible_height(s), sheet_content_height(s), pos.py);
        }
    } else if(s->scroller.jumpTouch != WIDGET_JUMP_NONE) {
        int which = widget_scroller_jump_track(&s->scroller, s->scroll, sheet_max_scroll(s), sheet_rows_right(bx2), listBottom, &pos);
        if(which != WIDGET_JUMP_NONE && s->count > 0) {
            s->selected = which == WIDGET_JUMP_TOP ? 0 : s->count - 1;
            sheet_reveal(s);
        }
    } else if(s->barDrag && (hidKeysHeld() & KEY_TOUCH)) {
        // The scrollbar: the list follows the finger along it.
        s->scroll = widget_scrollbar_offset(listTop, sheet_visible_height(s), sheet_visible_height(s), sheet_content_height(s), pos.py);
    } else if(hidKeysHeld() & KEY_TOUCH) {
        // A list scrolls under the finger; moving off an action cancels it.
        if(s->list && sheet_content_height(s) > sheet_room(s) && (s->dragged || abs((int) pos.py - (int) s->touchStartY) > 6)) {
            s->dragged = true;
            s->press.cancelled = true;
            int dy = (int) pos.py - (int) s->lastTouchY;
            s->scroll -= dy;
            widget_scroller_drag(&s->scroller, dy);
            float max = sheet_content_height(s) - sheet_visible_height(s);
            if(s->scroll > max) s->scroll = max;
            if(s->scroll < 0) s->scroll = 0;
        }

        // Nothing to scroll: a finger sliding over the actions moves the focus to the one under it, and letting go there
        // runs nothing.
        int moved = abs((int) pos.px - (int) s->touchStartX) + abs((int) pos.py - (int) s->touchStartY);
        if(!(s->list && sheet_content_height(s) > sheet_room(s)) && moved > 8 && pos.py >= listTop) {
            for(u32 i = 0; i < s->count; i++) {
                float x, y, w;
                sheet_button_rect(s, i, bx1, bx2, top, &x, &y, &w);
                if(widget_touched(&pos, x, y, w, sheet_button_height(s))) {
                    if(i != s->selected) {
                        s->selected = i;
                        s->press.cancelled = true;
                    }

                    break;
                }
            }
        }

        if(s->press.index >= 0) {
            float x, y, w;
            sheet_button_rect(s, (u32) s->press.index, bx1, bx2, top, &x, &y, &w);
            if(!widget_touched(&pos, x, y, w, sheet_button_height(s))) {
                s->press.cancelled = true;
            }
        }

        s->lastTouchY = pos.py;
    } else if(hidKeysUp() & KEY_TOUCH) {
        if(s->barDrag) {
            s->barDrag = false;
            return;
        }

        int index = s->press.index;
        bool run = widget_press_on(&s->press, index);
        widget_press_end(&s->press);
        if(run) {
            sheet_run(view, s, (u32) index);
            return;
        }
    }
}

static void sheet_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    sheet_data* s = (sheet_data*) data;
    if(s->drawTop != NULL) {
        s->drawTop(view, s->data, x1, y1, x2, y2);
        return;
    }

    overlay_draw_parent_top(s->parent, x1, y1, x2, y2);
}

static void sheet_draw_title(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    overlay_draw_parent_title(((sheet_data*) data)->parent, x1, y1, x2, y2);
}

static void sheet_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    sheet_data* s = (sheet_data*) data;
    const theme_current* t = theme();

    overlay_draw_parent_bottom(s->parent, x1, y1, x2, y2);

    // The scrim darkens in while the sheet slides up from the bottom.
    float e = widget_ease(s->opened, 200);
    // Pulled down, the scrim lightens with it.
    float left = 1 - s->pulled / (sheet_height(s) + 1);
    left = left < 0 ? 0 : left;
    screen_fill_rect(x1, y1, x2 - x1, y2 - y1, THEME_ALPHA(t->palette->scrim, (u32) (((t->palette->scrim >> 24) & 0xFF) * e * left)));
    float slide = (1 - e) * (sheet_height(s) + WIDGET_HINT_BAR_HEIGHT) + s->pulled;
    screen_set_offset(0, slide);

    // The sheet runs into the hint bar: only its top corners are round.
    float top = y2 - sheet_height(s);
    float r = t->def->radius + 4;
    screen_fill_round_rect(x1, top, x2 - x1, y2 - top + r, r, t->palette->surface);
    screen_fill_rect(x1, top + r, x2 - x1, 1, t->palette->surface);
    // The handle that says it can be pulled down.
    screen_fill_round_rect((x1 + x2) / 2 - 14, top + 3, 28, 3, 1, t->palette->border);

    if(s->title[0] != '\0' && s->kicker[0] != '\0') {
        // What the actions are for: a tinted icon, the kind in the accent colour, the name under it.
        float hx = x1 + SHEET_PAD;
        float hy = top + SHEET_PAD;
        // Tinted: the whole header in the accent colour, its text in the colour that goes on it.
        u32 kickerInk = t->accent;
        u32 titleInk = t->palette->text;
        u32 closeInk = t->palette->textMuted;
        if(s->tinted) {
            screen_fill_round_rect(x1, top, x2 - x1, hy + 31 - top + r, r, t->accent);
            screen_fill_rect(x1, hy + 31, x2 - x1, r + 1, t->palette->surface);
            screen_fill_round_rect((x1 + x2) / 2 - 14, top + 3, 28, 3, 1, THEME_ALPHA(t->onAccent, 0x80));
            kickerInk = THEME_ALPHA(t->onAccent, 0xD8);
            titleInk = t->onAccent;
            closeInk = t->onAccent;
            screen_fill_round_rect(hx, hy, 26, 26, t->def->radiusSmall, THEME_ALPHA(t->onAccent, 0x30));
            screen_draw_icon(s->icon, hx + 5, hy + 5, 16, t->onAccent);
        } else {
            screen_fill_round_rect(hx, hy, 26, 26, t->def->radiusSmall, t->accentSoft);
            screen_draw_icon(s->icon, hx + 5, hy + 5, 16, t->accent);
        }

        hx += 33;
        float smallH = widget_text_height(WIDGET_SMALL_SCALE);
        widget_text_fit(s->kicker, hx, hy - 1, WIDGET_SMALL_SCALE, kickerInk, x2 - SHEET_PAD - 24 - hx);
        widget_text_fit(s->title, hx, hy + smallH, WIDGET_TEXT_SCALE, titleInk, x2 - SHEET_PAD - 24 - hx);
        sheet_draw_cross(s, x2, hy + 5, closeInk);
        if(!s->tinted) {
            screen_fill_rect(x1 + SHEET_PAD, hy + 30, x2 - x1 - 2 * SHEET_PAD, 1, t->palette->border);
        }
    } else if(s->title[0] != '\0') {
        float hx = x1 + SHEET_PAD;
        float hy = top + SHEET_PAD;
        if(s->texture != 0) {
            screen_draw_texture(s->texture, hx, hy, 26, 26);
            hx += 32;
        }

        widget_text_fit(s->title, hx, hy + (26 - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, t->palette->text, x2 - SHEET_PAD - 24 - hx);
        sheet_draw_cross(s, x2, hy + 5, t->palette->textMuted);
    }

    float listTop = top + SHEET_PAD + SHEET_HEADER_OF(s);
    if(s->list) {
        screen_set_clip(x1, listTop - 2 + slide, x2 - x1, sheet_visible_height(s) + 4);
    }

    for(u32 i = 0; i < s->count; i++) {
        sheet_action* a = &s->actions[i];
        float x, y, w;
        sheet_button_rect(s, i, x1, x2, top, &x, &y, &w);

        float h = sheet_button_height(s);
        if(s->list) {
            if(y + h < listTop || y > listTop + sheet_visible_height(s)) {
                continue;
            }

            // A row: icon and the whole label; the focused one is filled with the accent.
            bool focused = i == s->selected;
            // The night palette's red is light: dark text on it reads better.
            u32 onDanger = t->night ? t->palette->background : t->onAccent;
            u32 ink = focused ? (a->danger ? onDanger : t->onAccent) : a->danger ? t->palette->danger : t->palette->text;
            u32 fill = focused ? (a->danger ? t->palette->danger : t->accent) : a->danger ? theme_mix(t->palette->surface, t->palette->danger, 0x26) : t->palette->surface;
            u32 edge = focused ? fill : a->danger ? t->palette->danger : t->palette->border;
            screen_frame_round_rect(x, y, w, h, t->def->radiusSmall, t->def->border, edge, fill);
            screen_draw_icon(a->icon, x + 9, y + (h - 16) / 2, 16, ink);
            if(a->detail != NULL && a->detail[0] != '\0') {
                float labelH = widget_text_height(WIDGET_TEXT_SCALE);
                float detailH = widget_text_height(WIDGET_SMALL_SCALE);
                float ty = y + (h - labelH - 1 - detailH) / 2;
                widget_text_fit(a->label, x + 31, ty, WIDGET_TEXT_SCALE, ink, w - 40);
                widget_text_fit(a->detail, x + 31, ty + labelH + 1, WIDGET_SMALL_SCALE, focused ? ink : t->palette->textMuted, w - 40);
            } else {
                widget_text_fit(a->label, x + 31, y + (h - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, ink, w - 40);
            }

            widget_press_draw(&s->press, (int) i, x, y, w, h, t->def->radiusSmall, ink, false);
            coach_anchor(a->label, x, y, w, h, focused);
            continue;
        }

        bool focused = i == s->selected;
        coach_anchor(a->label, x, y, w, h, focused);
        u32 ink = a->danger ? t->palette->danger : t->palette->text;
        u32 fill = a->danger ? theme_mix(t->palette->surface, t->palette->danger, 0x26) : t->palette->surface;
        u32 edge = focused ? t->accent : a->danger ? t->palette->danger : t->palette->border;

        screen_frame_round_rect(x, y, w, h, t->def->radiusSmall, focused ? 2 : t->def->border, edge, fill);
        widget_press_draw(&s->press, (int) i, x, y, w, h, t->def->radiusSmall, ink, false);

        // A label too wide for the button goes on two lines, split at the
        // space closest to its middle.
        float scale = WIDGET_SMALL_SCALE;
        float textH = widget_text_height(scale);
        char line1[64];
        char line2[64];
        string_copy(line1, a->label, sizeof(line1));
        line2[0] = '\0';
        if(widget_text_width(a->label, scale) > w - 6) {
            const char* best = NULL;
            size_t len = strlen(a->label);
            for(const char* c = a->label; *c; c++) {
                if(*c == ' ' && (best == NULL || abs((int) (c - a->label) - (int) len / 2) < abs((int) (best - a->label) - (int) len / 2))) {
                    best = c;
                }
            }

            if(best != NULL && (size_t) (best - a->label) < sizeof(line1)) {
                memcpy(line1, a->label, best - a->label);
                line1[best - a->label] = '\0';
                string_copy(line2, best + 1, sizeof(line2));
            }
        }

        u32 lines = line2[0] != '\0' ? 2 : 1;
        float iconY = y + (h - 18 - 2 - lines * textH) / 2;
        screen_draw_icon(a->icon, x + (w - 18) / 2, iconY, 18, ink);
        float labelY = iconY + 20;
        widget_text_fit(line1, x + 3 + (w - 6 - (widget_text_width(line1, scale) < w - 6 ? widget_text_width(line1, scale) : w - 6)) / 2, labelY, scale, ink, w - 6);
        if(lines == 2) {
            widget_text_fit(line2, x + 3 + (w - 6 - (widget_text_width(line2, scale) < w - 6 ? widget_text_width(line2, scale) : w - 6)) / 2, labelY + textH, scale, ink, w - 6);
        }
    }

    if(s->list) {
        screen_clear_clip();
        widget_scrollbar(x2 - SHEET_PAD - WIDGET_SCROLLBAR_WIDTH, listTop, sheet_visible_height(s), s->scroll, sheet_visible_height(s), sheet_content_height(s));
        widget_scroller_draw(&s->scroller, s->scroll, sheet_max_scroll(s), sheet_rows_right(x2), listTop + sheet_visible_height(s));
    }

    screen_set_offset(0, 0);
    coach_anchor("sheet", x1, top, x2 - x1, y2 - top, true);
}

static ui_view* sheet_open(const char* title, u32 texture, const sheet_action* actions, u32 count, void* data, bool list) {
    if(count == 0) {
        return NULL;
    }

    sheet_data* s = (sheet_data*) calloc(1, sizeof(sheet_data));
    if(s == NULL) {
        error_display(NULL, NULL, "Failed to allocate actions.");
        return NULL;
    }

    s->parent = ui_top();
    string_copy(s->title, title != NULL ? title : "", sizeof(s->title));
    s->texture = texture;
    s->count = count < SHEET_ACTIONS_MAX ? count : SHEET_ACTIONS_MAX;
    memcpy(s->actions, actions, s->count * sizeof(sheet_action));
    s->data = data;
    s->press.index = -1;
    s->opened = osGetTime();
    s->list = list;
    for(u32 i = 0; i < s->count; i++) {
        if(list && s->actions[i].detail != NULL) {
            s->detailed = true;
        }
    }

    ui_view* view = ui_create();
    view->name = s->parent != NULL ? s->parent->name : "";
    view->info = _(" run    close");
    view->data = s;
    view->update = sheet_update;
    view->drawTop = sheet_draw_top;
    view->drawBottom = sheet_draw_bottom;
    view->drawTitleBar = sheet_draw_title;
    ui_push(view);
    return view;
}

void sheet_display(const char* title, u32 texture, const sheet_action* actions, u32 count, void* data) {
    sheet_open(title, texture, actions, count, data, false);
}

void sheet_display_list(const char* title, u32 texture, const sheet_action* actions, u32 count, void* data) {
    sheet_open(title, texture, actions, count, data, true);
}

void sheet_display_list_for(const char* kicker, const char* title, u32 icon, const sheet_action* actions, u32 count, void* data) {
    ui_view* view = sheet_open(title != NULL && title[0] != '\0' ? title : " ", 0, actions, count, data, true);
    if(view != NULL) {
        sheet_data* s = (sheet_data*) view->data;
        string_copy(s->kicker, kicker != NULL ? kicker : "", sizeof(s->kicker));
        s->icon = icon;
    }
}

void sheet_display_choice(const char* title, const sheet_action* actions, u32 count, void* data,
                          void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2),
                          void (*cancel)(void* data)) {
    ui_view* view = sheet_open(title, 0, actions, count, data, true);
    if(view == NULL) {
        // Nothing to choose from: it is answered as backed out of.
        if(cancel != NULL) {
            cancel(data);
        }

        return;
    }

    sheet_data* s = (sheet_data*) view->data;
    s->choice = true;
    s->drawTop = drawTop;
    s->cancel = cancel;
    view->info = _(" select    reject");
}

void sheet_set_id(const char* id) {
    ui_view* view = ui_top();
    if(view != NULL && view->update == sheet_update) {
        view->id = id;
    }
}

void sheet_set_tinted(void) {
    ui_view* view = ui_top();
    if(view != NULL && view->update == sheet_update) {
        ((sheet_data*) view->data)->tinted = true;
    }
}

void sheet_set_selected(u32 index) {
    ui_view* view = ui_top();
    if(view != NULL && view->update == sheet_update) {
        sheet_data* s = (sheet_data*) view->data;
        if(index < s->count) {
            s->selected = index;
            sheet_reveal(s);
        }
    }
}

bool sheet_describe(ui_view* view, ui_description* out) {
    if(view == NULL || view->update != sheet_update) {
        return false;
    }

    sheet_data* s = (sheet_data*) view->data;
    out->kind = "sheet";
    out->text = s->title[0] != '\0' ? s->title : NULL;
    out->optionCount = 0;
    for(u32 i = 0; i < s->count && i < UI_DESCRIPTION_OPTIONS_MAX; i++) {
        out->options[out->optionCount] = s->actions[i].label;
        out->buttons[out->optionCount] = KEY_A;
        out->optionCount++;
    }

    out->count = s->count;
    out->selected = (int) s->selected;
    out->selectedName = s->selected < s->count ? s->actions[s->selected].label : NULL;
    return true;
}
