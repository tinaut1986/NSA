#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "../sound.h"
#include "error.h"
#include "prompt.h"
#include "ui.h"
#include "../screen.h"
#include "../i18n.h"
#include "../icons.h"
#include "../stringutil.h"
#include "../theme.h"



typedef struct {
    const char* text;
    char sourceText[1024];  // Before translation: the tests read it, and it is drawn when there is no translation.
    u32 color;
    u32 icon;          // The header's icon and its colour, by kind of dialog.
    u32 iconColor;
    char title[64];
    char options[PROMPT_OPTIONS_MAX][PROMPT_OPTION_TEXT_MAX];
    const char* optionIds[PROMPT_OPTIONS_MAX];
    u32 optionButtons[PROMPT_OPTIONS_MAX];
    u32 numOptions;
    void* data;
    void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2);
    void (*onResponse)(ui_view* view, void* data, u32 response);
    widget_press press;   // Touched button, answered on release over it.
    u64 opened;           // For the card's entrance.
    float width;          // Set by the layout: the card, or the whole screen for a sheet.
    bool danger;          // A warning: the card, the icon and the button that goes ahead in a soft red.
    u32 dangerOption;     // That button: the first one, or the second when the first cancels.
    bool again;           // prompt_display_warning_again: its first button backs out and the second goes ahead.

    // A message taller than the room above the buttons scrolls: D-Pad / Circle Pad up and down, a finger dragging
    // it, or its scrollbar.
    float scroll;
    bool textDrag;        // A finger moves the text.
    bool barDrag;         // A finger holds the scrollbar.
    float lastTouchY;
    // A sheet (HOME) pulled down by its top: let go low enough, or flicked, it is answered as B does (the last option).
    bool pulling;
    float pullStart;
    float pulled;
    float pullSpeed;
    bool leaving;         // Let go low enough: it slides the rest of the way down, then is answered.
} prompt_data;

// What the web page sees of the prompt on top: copied while it is updated, so it is gone a moment after the prompt is.
#define PROMPT_WEB_FRESH_MS 1500
static LightLock prompt_web_lock;
static prompt_web_info prompt_web_current;
static u64 prompt_web_seen = 0;
static int prompt_web_answer_option = -1;
static u32 prompt_web_counter = 0;
static const void* prompt_web_owner = NULL;

__attribute__((constructor)) static void prompt_web_init() {
    LightLock_Init(&prompt_web_lock);
}

bool prompt_web_get(prompt_web_info* out) {
    bool found = false;
    LightLock_Lock(&prompt_web_lock);
    if(prompt_web_seen != 0 && osGetTime() - prompt_web_seen < PROMPT_WEB_FRESH_MS) {
        *out = prompt_web_current;
        found = true;
    }

    LightLock_Unlock(&prompt_web_lock);
    return found;
}

bool prompt_web_answer(u32 id, u32 option) {
    bool accepted = false;
    LightLock_Lock(&prompt_web_lock);
    if(prompt_web_seen != 0 && osGetTime() - prompt_web_seen < PROMPT_WEB_FRESH_MS && prompt_web_current.id == id && option < prompt_web_current.numOptions) {
        prompt_web_answer_option = (int) option;
        accepted = true;
    }

    LightLock_Unlock(&prompt_web_lock);
    if(accepted) {
        ui_wake();
    }

    return accepted;
}

// Called by the question on top every frame: keeps its copy fresh and takes an answer from the web page, -1 with none.
int prompt_web_offer(const void* owner, const char* title, const char* text, const char* const* options, u32 numOptions, int danger) {
    int answer = -1;
    LightLock_Lock(&prompt_web_lock);
    if(prompt_web_owner != owner || prompt_web_seen == 0) {
        memset(&prompt_web_current, 0, sizeof(prompt_web_current));
        prompt_web_owner = owner;
        prompt_web_current.id = ++prompt_web_counter;
        string_copy(prompt_web_current.title, title, sizeof(prompt_web_current.title));
        string_copy(prompt_web_current.text, text, sizeof(prompt_web_current.text));
        for(u32 i = 0; i < numOptions && i < PROMPT_WEB_OPTIONS_MAX; i++) {
            string_copy(prompt_web_current.options[i], options[i], sizeof(prompt_web_current.options[i]));
        }

        prompt_web_current.numOptions = numOptions < PROMPT_WEB_OPTIONS_MAX ? numOptions : PROMPT_WEB_OPTIONS_MAX;
        prompt_web_current.danger = danger;
        prompt_web_answer_option = -1;
    }

    prompt_web_seen = osGetTime();
    answer = prompt_web_answer_option;
    prompt_web_answer_option = -1;
    LightLock_Unlock(&prompt_web_lock);
    return answer;
}

// A question that is answered or closed is not offered any more.
void prompt_web_forget(const void* owner) {
    LightLock_Lock(&prompt_web_lock);
    if(prompt_web_owner == owner) {
        prompt_web_seen = 0;
        prompt_web_answer_option = -1;
    }

    LightLock_Unlock(&prompt_web_lock);
}

// Set by prompt_display_warning for the prompt it is about to create.
static bool prompt_next_danger = false;
static u32 prompt_next_danger_option = 0;

#define PROMPT_WIDTH 288
#define PROMPT_PAD 12
#define PROMPT_BUTTON_HEIGHT 30
#define PROMPT_TEXT_SCALE 0.5f
#define PROMPT_HEADER 24

// Where the modal's buttons are; the same for drawing and touch.
static void prompt_layout(prompt_data* promptData, float bx1, float by1, float bx2, float by2, float* cardX, float* cardY, float* cardH, float* textH) {
    // A sheet (HOME) is as wide as the screen and sits on its bottom; a card floats in the middle.
    bool sheet = theme()->def->sheetPrompts;
    promptData->width = sheet ? bx2 - bx1 : PROMPT_WIDTH;

    float textWidth = 0;
    screen_get_string_size_wrap(&textWidth, textH, promptData->text, PROMPT_TEXT_SCALE, PROMPT_TEXT_SCALE, promptData->width - 2 * PROMPT_PAD);
    *cardH = PROMPT_PAD + PROMPT_HEADER + *textH + PROMPT_PAD + PROMPT_BUTTON_HEIGHT + PROMPT_PAD + (sheet ? 8 : 0);
    float maxH = by2 - by1 - 8;
    if(*cardH > maxH) {
        *cardH = maxH;
        // It scrolls: the text wraps narrower, leaving room for the scrollbar (prompt_draw_bottom).
        screen_get_string_size_wrap(&textWidth, textH, promptData->text, PROMPT_TEXT_SCALE, PROMPT_TEXT_SCALE, promptData->width - 2 * PROMPT_PAD - WIDGET_SCROLLBAR_WIDTH - 6);
    }

    *cardX = bx1 + (bx2 - bx1 - promptData->width) / 2;
    *cardY = sheet ? by2 - *cardH : by1 + (by2 - by1 - *cardH) / 2;
}

static void prompt_button_rect(prompt_data* promptData, u32 i, float cardX, float cardY, float cardH, float* x, float* y, float* w) {
    float gap = 8;
    *w = (promptData->width - 2 * PROMPT_PAD - gap * (promptData->numOptions - 1)) / promptData->numOptions;
    *x = cardX + PROMPT_PAD + (*w + gap) * i;
    *y = cardY + cardH - PROMPT_PAD - PROMPT_BUTTON_HEIGHT;
}

// The room the message has, between the header and the buttons (a sheet keeps 8 px under its buttons).
static void prompt_text_rect(prompt_data* promptData, float cardX, float cardY, float cardH, float* x, float* y, float* w, float* h) {
    float buttonX, buttonY, buttonW;
    prompt_button_rect(promptData, 0, cardX, cardY, cardH, &buttonX, &buttonY, &buttonW);
    *x = cardX + PROMPT_PAD;
    *y = cardY + PROMPT_PAD + PROMPT_HEADER;
    *w = promptData->width - 2 * PROMPT_PAD;
    *h = buttonY - PROMPT_PAD - *y;
    if(*h < 0) {
        *h = 0;
    }
}

static float prompt_max_scroll(float textH, float visibleH) {
    return textH > visibleH ? textH - visibleH : 0;
}

static void prompt_clamp_scroll(prompt_data* promptData, float textH, float visibleH) {
    promptData->scroll = widget_clamp_scroll(promptData->scroll, prompt_max_scroll(textH, visibleH));
}

#define PROMPT_SCROLL_STEP 3

// The answer that backs out (No, Cancel): the last one, but the first in a second warning.
static u32 prompt_back_option(prompt_data* promptData) {
    return promptData->again ? 0 : promptData->numOptions - 1;
}

static void prompt_notify_response(ui_view* view, prompt_data* promptData, u32 response) {
    prompt_web_forget(promptData);
    ui_pop();

    // The one of two or more answers that backs out is not confirmed; any other goes ahead.
    bool back = promptData->numOptions >= 2 && response == prompt_back_option(promptData);
    if(promptData->again) {
        response = back ? PROMPT_NO : PROMPT_YES;
    }

    if(!back) {
        sheet_confirmed();
    }

    if(promptData->onResponse != NULL) {
        promptData->onResponse(view, promptData->data, response);
    }

    free(promptData);
    ui_destroy(view);
}

static void prompt_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    prompt_data* promptData = (prompt_data*) data;

    // Let go low enough: down the rest of the way, quicker as it goes, then answered as B does (nothing else counts meanwhile).
    if(promptData->leaving) {
        float leaveX, leaveY, leaveH, leaveTextH;
        prompt_layout(promptData, bx1, by1, bx2, by2, &leaveX, &leaveY, &leaveH, &leaveTextH);
        promptData->pulled += 8 + promptData->pulled * 0.25f;
        ui_wake();
        if(promptData->pulled > leaveH + WIDGET_HINT_BAR_HEIGHT) {
            prompt_notify_response(view, promptData, prompt_back_option(promptData));
        }

        return;
    }

    const char* webOptions[PROMPT_OPTIONS_MAX];
    u32 webCount = promptData->numOptions < PROMPT_OPTIONS_MAX ? promptData->numOptions : PROMPT_OPTIONS_MAX;
    for(u32 i = 0; i < webCount; i++) {
        webOptions[i] = promptData->options[i];
    }

    int webAnswer = prompt_web_offer(promptData, promptData->title, promptData->text, webOptions, webCount, promptData->danger ? (int) promptData->dangerOption : -1);
    if(webAnswer >= 0 && (u32) webAnswer < promptData->numOptions) {
        prompt_notify_response(view, promptData, (u32) webAnswer);
        return;
    }

    u32 down = hidKeysDown();
    for(u32 i = 0; i < promptData->numOptions; i++) {
        if(down & (promptData->optionButtons[i] & ~KEY_TOUCH)) {
            prompt_notify_response(view, promptData, i);
            return;
        }
    }

    touchPosition pos;
    hidTouchRead(&pos);

    float cardX, cardY, cardH, textH;
    prompt_layout(promptData, bx1, by1, bx2, by2, &cardX, &cardY, &cardH, &textH);

    if(promptData->pulling) {
        if(hidKeysHeld() & KEY_TOUCH) {
            float pulled = pos.py - promptData->pullStart;
            promptData->pullSpeed = pos.py - promptData->lastTouchY;
            promptData->pulled = pulled > 0 ? pulled : 0;
            promptData->lastTouchY = pos.py;
            return;
        }

        promptData->pulling = false;
        if(promptData->numOptions > 0 && (promptData->pulled > cardH * 0.3f || promptData->pullSpeed > 6)) {
            promptData->leaving = true;
            ui_wake();
            return;
        }
    } else if(promptData->pulled > 0) {
        promptData->pulled = promptData->pulled < 1 ? 0 : promptData->pulled * 0.6f;
        ui_wake();
    }

    // A sheet's top (the handle, the title), or just above it (a finger is wide): a pull.
    if((hidKeysDown() & KEY_TOUCH) && theme()->def->sheetPrompts && pos.py >= cardY - 18 && pos.py < cardY + PROMPT_PAD + PROMPT_HEADER) {
        widget_press_end(&promptData->press);
        promptData->pulling = true;
        promptData->pullStart = pos.py;
        promptData->lastTouchY = pos.py;
        promptData->pulled = 0;
        promptData->pullSpeed = 0;
        return;
    }

    // A message that does not fit scrolls.
    float textX, textY, textW, visibleH;
    prompt_text_rect(promptData, cardX, cardY, cardH, &textX, &textY, &textW, &visibleH);
    bool scrolls = prompt_max_scroll(textH, visibleH) > 0;
    float barX = textX + textW - WIDGET_SCROLLBAR_WIDTH;
    if(scrolls) {
        u32 held = hidKeysHeld();
        if(held & KEY_UP) {
            promptData->scroll -= PROMPT_SCROLL_STEP;
        } else if(held & KEY_DOWN) {
            promptData->scroll += PROMPT_SCROLL_STEP;
        }

        prompt_clamp_scroll(promptData, textH, visibleH);
    }

    if((hidKeysDown() & KEY_TOUCH) && scrolls && widget_scrollbar_touched(&pos, barX, textY, visibleH, visibleH, textH)) {
        widget_press_end(&promptData->press);
        promptData->barDrag = true;
        promptData->scroll = widget_scrollbar_offset(textY, visibleH, visibleH, textH, pos.py);
        prompt_clamp_scroll(promptData, textH, visibleH);
    } else if((hidKeysDown() & KEY_TOUCH) && scrolls && widget_touched(&pos, textX, textY, textW, visibleH)) {
        widget_press_end(&promptData->press);
        promptData->textDrag = true;
        promptData->lastTouchY = pos.py;
    } else if((hidKeysHeld() & KEY_TOUCH) && (promptData->textDrag || promptData->barDrag)) {
        if(promptData->barDrag) {
            promptData->scroll = widget_scrollbar_offset(textY, visibleH, visibleH, textH, pos.py);
        } else {
            promptData->scroll += promptData->lastTouchY - pos.py;
            promptData->lastTouchY = pos.py;
        }

        prompt_clamp_scroll(promptData, textH, visibleH);
    } else if(!(hidKeysHeld() & KEY_TOUCH) && (promptData->textDrag || promptData->barDrag)) {
        promptData->textDrag = false;
        promptData->barDrag = false;
    } else if(hidKeysDown() & KEY_TOUCH) {
        widget_press_end(&promptData->press);
        for(u32 i = 0; i < promptData->numOptions; i++) {
            float x, y, w;
            prompt_button_rect(promptData, i, cardX, cardY, cardH, &x, &y, &w);
            if(widget_touched(&pos, x, y, w, PROMPT_BUTTON_HEIGHT)) {
                widget_press_begin(&promptData->press, (int) i, true, pos.px, pos.py);
            }
        }
    } else if((hidKeysHeld() & KEY_TOUCH) && promptData->press.index >= 0) {
        float x, y, w;
        prompt_button_rect(promptData, (u32) promptData->press.index, cardX, cardY, cardH, &x, &y, &w);
        if(!widget_touched(&pos, x, y, w, PROMPT_BUTTON_HEIGHT)) {
            promptData->press.cancelled = true;
        }
    } else if(hidKeysUp() & KEY_TOUCH) {
        int index = promptData->press.index;
        bool answer = widget_press_on(&promptData->press, index);
        widget_press_end(&promptData->press);
        if(answer) {
            prompt_notify_response(view, promptData, (u32) index);
            return;
        }
    }
}

static void prompt_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    prompt_data* promptData = (prompt_data*) data;

    if(promptData->drawTop != NULL) {
        promptData->drawTop(view, promptData->data, x1, y1, x2, y2);
    }
}

static const char* button_strings[32] = {
        "\uE000",
        "\uE001",
        "Select",
        "Start",
        "D-Pad Right",
        "D-Pad Left",
        "D-Pad Up",
        "D-Pad Down",
        "\uE005",
        "\uE004",
        "\uE002",
        "\uE003",
        "",
        "",
        "ZL",
        "ZR",
        "",
        "",
        "",
        "",
        "",
        "",
        "",
        "",
        "C-Stick Right",
        "C-Stick Left",
        "C-Stick Up",
        "C-Stick Down",
        "Circle Pad Right",
        "Circle Pad Left",
        "Circle Pad Up",
        "Circle Pad Down"
};

static void prompt_button_to_string(char* out, size_t size, u32 button) {
    if(button == PROMPT_BUTTON_ANY) {
        // Any button closes it, but A is the one to show.
        snprintf(out, size, "\uE000");
        return;
    }

    size_t pos = 0;
    for(u8 bit = 0; bit < 32 && pos < size; bit++) {
        if(button & (1 << bit)) {
            if(pos > 0) {
                pos += snprintf(out + pos, size - pos, "/");
            }

            pos += snprintf(out + pos, size - pos, button_strings[bit]);
        }
    }
}

static void prompt_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    prompt_data* promptData = (prompt_data*) data;
    const theme_current* t = theme();

    float cardX, cardY, cardH, textH;
    prompt_layout(promptData, x1, y1, x2, y2, &cardX, &cardY, &cardH, &textH);

    // The scrim darkens in while the card rises into place.
    float e = widget_ease(promptData->opened, 180);
    // Pulled down, the scrim lightens with it.
    float left = 1 - promptData->pulled / (cardH + 1);
    left = left < 0 ? 0 : left;
    screen_fill_rect(x1, y1, x2 - x1, y2 - y1, THEME_ALPHA(t->palette->scrim, (u32) (((t->palette->scrim >> 24) & 0xFF) * e * left)));
    bool sheet = t->def->sheetPrompts;
    screen_set_offset(0, (1 - e) * (sheet ? cardH : 14) + promptData->pulled);
    screen_set_base_alpha((u8) (0x40 + e * 0xBF));

    // A sheet is drawn taller than it is, so its bottom corners are off the screen.
    float frameH = sheet ? cardH + t->def->radius * 2 : cardH;
    if(promptData->danger) {
        screen_frame_round_rect(cardX, cardY, promptData->width, frameH, t->def->radius, t->def->border, t->palette->danger, theme_mix(t->palette->surface, t->palette->danger, 0x1A));
    } else {
        screen_frame_round_rect(cardX, cardY, promptData->width, frameH, t->def->radius, t->def->border, t->palette->border, t->palette->surface);
    }

    if(sheet) {
        // The handle that says it can be put away.
        screen_fill_round_rect(cardX + promptData->width / 2 - 14, cardY + 5, 28, 3, 1, promptData->danger ? t->palette->danger : t->palette->border);
    }

    // Header: what kind of dialog it is, by icon and colour.
    screen_draw_icon(promptData->icon, cardX + PROMPT_PAD, cardY + PROMPT_PAD - 1, 16, promptData->iconColor);
    widget_text_fit(promptData->title, cardX + PROMPT_PAD + 22, cardY + PROMPT_PAD, WIDGET_TEXT_SCALE, t->palette->text, promptData->width - 2 * PROMPT_PAD - 22);

    u32 textColor = promptData->color == COLOR_TEXT ? t->palette->text : screen_get_color(promptData->color);
    float textX, textY, textW, visibleH;
    prompt_text_rect(promptData, cardX, cardY, cardH, &textX, &textY, &textW, &visibleH);
    if(prompt_max_scroll(textH, visibleH) > 0) {
        // Too long for the card: clipped to the room above the buttons, with a scrollbar on its right.
        prompt_clamp_scroll(promptData, textH, visibleH);
        float offsetY = (1 - e) * (sheet ? cardH : 14) + promptData->pulled;
        screen_set_clip(textX, textY + offsetY, textW, visibleH);
        screen_draw_text_wrap(promptData->text, textX, textY - promptData->scroll, PROMPT_TEXT_SCALE, textColor, textX + textW - WIDGET_SCROLLBAR_WIDTH - 6);
        screen_clear_clip();
        widget_scrollbar(textX + textW - WIDGET_SCROLLBAR_WIDTH, textY, visibleH, promptData->scroll, visibleH, textH);
    } else {
        screen_draw_text_wrap(promptData->text, textX, textY, PROMPT_TEXT_SCALE, textColor, textX + textW);
    }

    char button[64];
    char label[PROMPT_OPTION_TEXT_MAX + 65];
    for(u32 i = 0; i < promptData->numOptions; i++) {
        float x, y, w;
        prompt_button_rect(promptData, i, cardX, cardY, cardH, &x, &y, &w);

        prompt_button_to_string(button, sizeof(button), promptData->optionButtons[i]);
        snprintf(label, sizeof(label), "%s  %s", button, promptData->options[i]);

        // The first option (Yes, OK) is the one that goes ahead; in a warning, the red one.
        bool red = promptData->danger && i == promptData->dangerOption;
        bool primary = !promptData->danger && i == 0;
        if(red) {
            widget_button_centered_danger(x, y, w, PROMPT_BUTTON_HEIGHT, label, true);
        } else {
            widget_button_centered(x, y, w, PROMPT_BUTTON_HEIGHT, label, primary);
        }

        widget_press_draw(&promptData->press, (int) i, x, y, w, PROMPT_BUTTON_HEIGHT, t->def->radiusSmall, red ? (t->night ? t->palette->background : t->onAccent) : primary ? t->onAccent : t->palette->text, false);
    }

    screen_set_offset(0, 0);
    screen_set_base_alpha(0xFF);
}

ui_view* prompt_display_multi_choice(const char* name, const char* text, u32 color, const char** options, u32* optionButtons, u32 numOptions, void* data, void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2),
                                                                                                                                                          void (*onResponse)(ui_view* view, void* data, u32 response)) {
    prompt_data* promptData = (prompt_data*) calloc(1, sizeof(prompt_data));
    if(promptData == NULL) {
        error_display(NULL, NULL, "Failed to allocate prompt data.");

        return NULL;
    }

    promptData->press.index = -1;
    promptData->opened = osGetTime();

    // Messages are mostly literals, some built at run time: looked up by content.
    string_copy(promptData->sourceText, text != NULL ? text : "", sizeof(promptData->sourceText));
    promptData->text = i18n_translate_text(text);
    // Untranslated, it is the caller's text, which may be built on its stack: keep the copy.
    if(promptData->text == text) {
        promptData->text = promptData->sourceText;
    }
    promptData->color = color;

    const theme_current* t = theme();
    if(name != NULL && (strcmp(name, "Success") == 0)) {
        sound_play(SOUND_SUCCESS);
        promptData->icon = ICON_CHECK;
        promptData->iconColor = t->palette->success;
    } else if(name != NULL && (strcmp(name, "Error") == 0 || strcmp(name, "Failure") == 0)) {
        sound_play(SOUND_ERROR);
        promptData->icon = ICON_ALERT_TRIANGLE;
        promptData->iconColor = t->palette->danger;
    } else {
        promptData->icon = ICON_INFO_CIRCLE;
        promptData->iconColor = t->accent;
    }

    string_copy(promptData->title, i18n_translate_text(name != NULL ? name : ""), sizeof(promptData->title));

    for(u32 i = 0; i < numOptions && i < PROMPT_OPTIONS_MAX; i++) {
        // Options are literals: translated here, as they are copied.
        string_copy(promptData->options[i], _(options[i]), PROMPT_OPTION_TEXT_MAX);
        promptData->optionIds[i] = options[i];
        promptData->optionButtons[i] = optionButtons[i];
    }

    promptData->numOptions = numOptions;
    promptData->data = data;
    promptData->drawTop = drawTop;
    promptData->onResponse = onResponse;

    promptData->danger = prompt_next_danger;
    promptData->dangerOption = prompt_next_danger_option;
    prompt_next_danger = false;
    prompt_next_danger_option = 0;
    if(promptData->danger) {
        promptData->icon = ICON_ALERT_TRIANGLE;
        promptData->iconColor = t->palette->danger;
    }

    ui_view* view = ui_create();
    view->name = i18n_translate_text(name);
    view->id = name;
    view->info = "";
    view->data = promptData;
    view->update = prompt_update;
    view->drawTop = prompt_draw_top;
    view->drawBottom = prompt_draw_bottom;
    ui_push(view);

    return view;
}

ui_view* prompt_display_notify(const char* name, const char* text, u32 color, void* data, void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2),
                                                                                          void (*onResponse)(ui_view* view, void* data, u32 response)) {
    static const char* options[1] = {"OK"};
    static u32 optionButtons[1] = {PROMPT_BUTTON_ANY};
    return prompt_display_multi_choice(name, text, color, options, optionButtons, 1, data, drawTop, onResponse);
}

ui_view* prompt_display_yes_no(const char* name, const char* text, u32 color, void* data, void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2),
                                                                                          void (*onResponse)(ui_view* view, void* data, u32 response)) {
    static const char* options[2] = {"Yes", "No"};
    static u32 optionButtons[2] = {KEY_A, KEY_B};
    return prompt_display_multi_choice(name, text, color, options, optionButtons, 2, data, drawTop, onResponse);
}

bool prompt_describe(ui_view* view, ui_description* out) {
    if(view == NULL || view->update != prompt_update) {
        return false;
    }

    prompt_data* promptData = (prompt_data*) view->data;
    out->kind = "prompt";
    out->text = promptData->sourceText;
    out->optionCount = promptData->numOptions < UI_DESCRIPTION_OPTIONS_MAX ? promptData->numOptions : UI_DESCRIPTION_OPTIONS_MAX;
    for(u32 i = 0; i < out->optionCount; i++) {
        out->options[i] = promptData->optionIds[i];
        out->buttons[i] = promptData->optionButtons[i];
    }

    return true;
}

ui_view* prompt_display_warning(const char* name, const char* text, u32 color, void* data, void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2),
                                                                                          void (*onResponse)(ui_view* view, void* data, u32 response)) {
    prompt_next_danger = true;
    ui_view* view = prompt_display_yes_no(name, text, color, data, drawTop, onResponse);
    prompt_next_danger = false;
    return view;
}

ui_view* prompt_display_warning_again(const char* name, const char* text, const char* goAhead, void* data, void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2),
                                      void (*onResponse)(ui_view* view, void* data, u32 response)) {
    const char* options[2] = {"Cancel", goAhead};
    u32 optionButtons[2] = {KEY_A, KEY_X};
    prompt_next_danger = true;
    prompt_next_danger_option = 1;
    ui_view* view = prompt_display_multi_choice(name, text, COLOR_TEXT, options, optionButtons, 2, data, drawTop, onResponse);
    prompt_next_danger = false;
    prompt_next_danger_option = 0;
    if(view != NULL) {
        ((prompt_data*) view->data)->again = true;
    }

    return view;
}
