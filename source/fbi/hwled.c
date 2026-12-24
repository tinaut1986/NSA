#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>

#include "resources.h"
#include "section.h"
#include "../core/core.h"

// System -> Hardware tests -> LEDs: the one selected goes through its colours, or on and off, so that it is easy to find
// on the console. Only those the model has are listed. Through mcu::HWC. Two are only explained: the charging one belongs
// to the charger's circuit, and the wireless one follows the network's activity whatever NSA asks (seen on a 2DS).
// Who has which (Nintendo's support, "A System LED Is Not Functioning as Expected"): only the original 3DS has a 3D LED,
// and only it and the 3DS XL a camera one.

#define LED_STEP 1000          // ms each colour lasts.
#define LED_STEPS_MAX 4
#define LED_REG_CAMERA 0x2B    // The MCU's registers with each LED's state.
#define LED_REG_3D 0x2C

typedef enum {
    LED_TEST_NOTIFICATION,
    LED_TEST_POWER,
    LED_TEST_WIFI,
    LED_TEST_3D,
    LED_TEST_CAMERA,
    LED_TEST_CHARGE,
    LED_TEST_COUNT
} led_test;

typedef struct {
    const char* name;      // What it should be now.
    u32 color;             // ABGR; 0: off.
} led_step;

typedef struct {
    const char* name;
    const char* text;
    u32 stepCount;         // 0: NSA does not drive it; the first step is only its colour.
    led_step steps[LED_STEPS_MAX];
} led_info;

#define LED_RED_SEEN 0xFF3030E8
#define LED_GREEN_SEEN 0xFF40C040
#define LED_BLUE_SEEN 0xFFF07830
#define LED_WHITE_SEEN 0xFFF4F4F4
#define LED_ORANGE_SEEN 0xFF1E9AF5
#define LED_YELLOW_SEEN 0xFF28D2F5

// Translated when drawn (i18n_translate_text).
static const led_info led_infos[LED_TEST_COUNT] = {
        [LED_TEST_NOTIFICATION] = {"Notifications", "The one that tells of StreetPass, SpotPass and friends. It should go through four colours; if one is missing or looks wrong, part of it is broken.", 4,
                {{"Red", LED_RED_SEEN}, {"Green", LED_GREEN_SEEN}, {"Blue", LED_BLUE_SEEN}, {"White", LED_WHITE_SEEN}}},
        [LED_TEST_POWER] = {"Power", "Blue while the console is on, red with little battery. It should go blue, red and off.", 3,
                {{"Blue", LED_BLUE_SEEN}, {"Red", LED_RED_SEEN}, {"Unlit", 0}}},
        [LED_TEST_WIFI] = {"Wireless", "The console controls it, not NSA: yellow while the wireless communication is on, blinking when something uses the network. To see it go out, turn the wireless off in the HOME Menu's settings.", 0, {{NULL, LED_YELLOW_SEEN}}},
        [LED_TEST_3D] = {"3D", "Lit when the top screen shows something in 3D. It should turn on and off.", 2,
                {{"Lit", LED_GREEN_SEEN}, {"Unlit", 0}}},
        [LED_TEST_CAMERA] = {"Camera", "Lit while the outer cameras are in use. It should turn on and off.", 2,
                {{"Lit", LED_WHITE_SEEN}, {"Unlit", 0}}},
        [LED_TEST_CHARGE] = {"Battery charge", "NSA cannot turn it on: only the charger does. Plug it in: it should light up in orange while the battery charges, and go out when it is full.", 0, {{NULL, LED_ORANGE_SEEN}}},
};

typedef struct {
    led_test shown[LED_TEST_COUNT];
    u32 count;
    u32 selected;
    bool hwc;
    u8 before[2];           // Camera and 3D as they were.
    bool beforeKnown[2];
    int driving;            // The LED under test, or -1: all of them are the system's.
    u32 step;
    u64 stepAt;
    bool failed;
    bool charging;
    bool away;              // In the HOME menu, or asleep.
    aptHookCookie cookie;
} led_data;

static led_data* led_now = NULL;

// ---- the LEDs ----

// libctru has no call for the camera's (8) nor the 3D's (9).
static Result led_command(u32 id, bool on) {
    u32* cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(id, 1, 0);
    cmd[1] = on ? 1 : 0;
    Result res = svcSendSyncRequest(*mcuHwcGetSessionHandle());
    return R_FAILED(res) ? res : (Result) cmd[1];
}

// Lit in one colour, or put out as led.c does.
static Result led_notification(u8 r, u8 g, u8 b) {
    InfoLedPattern pattern;
    memset(&pattern, 0, sizeof(pattern));
    bool on = r != 0 || g != 0 || b != 0;
    pattern.delay = on ? 16 : 0;
    pattern.loopDelay = on ? 1 : 0xFF;
    memset(pattern.redPattern, r, sizeof(pattern.redPattern));
    memset(pattern.greenPattern, g, sizeof(pattern.greenPattern));
    memset(pattern.bluePattern, b, sizeof(pattern.bluePattern));
    return MCUHWC_SetInfoLedPattern(&pattern);
}

static Result led_apply(led_test led, u32 step) {
    static const u8 colors[4][3] = {{0xFF, 0, 0}, {0, 0xFF, 0}, {0, 0, 0xFF}, {0xFF, 0xFF, 0xFF}};
    static const powerLedState power[3] = {LED_BLUE, LED_RED, LED_OFF};
    switch(led) {
        case LED_TEST_NOTIFICATION: return led_notification(colors[step][0], colors[step][1], colors[step][2]);
        case LED_TEST_POWER: return MCUHWC_SetPowerLedState(power[step]);
        case LED_TEST_CAMERA: return led_command(8, step == 0);
        case LED_TEST_3D: return led_command(9, step == 0);
        default: return 0;
    }
}

// Back to the system.
static void led_release(led_data* d) {
    switch(d->driving) {
        case LED_TEST_NOTIFICATION:
            led_notification(0, 0, 0);
            break;
        case LED_TEST_POWER:
            // 0, not in libctru's list: blue or red by the battery, as the system has it.
            MCUHWC_SetPowerLedState((powerLedState) 0);
            break;
        case LED_TEST_CAMERA:
            led_command(8, d->beforeKnown[0] && d->before[0] != 0);
            break;
        case LED_TEST_3D:
            led_command(9, d->beforeKnown[1] && d->before[1] != 0);
            break;
        default:
            break;
    }

    d->driving = -1;
}

static void led_drive(led_data* d) {
    if(!d->hwc || d->away) {
        return;
    }

    led_test led = d->shown[d->selected];
    u32 steps = led_infos[led].stepCount;
    u64 now = osGetTime();
    if(d->driving != (int) led) {
        led_release(d);
        d->failed = false;
        d->step = 0;
        if(steps == 0) {
            return;
        }

        d->driving = (int) led;
    } else if(now - d->stepAt < LED_STEP) {
        return;
    } else {
        d->step = (d->step + 1) % steps;
    }

    d->stepAt = now;
    d->failed = R_FAILED(led_apply(led, d->step));
}

// ---- the screen ----

#define LED_ROW_H 26
#define LED_ROW_GAP 4

static float led_row_y(float y1, u32 i) {
    return y1 + 8 + (float) i * (LED_ROW_H + LED_ROW_GAP);
}

static void led_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    led_data* d = (led_data*) data;
    const theme_current* t = theme();
    led_test led = d->shown[d->selected];
    const led_info* info = &led_infos[led];

    float x = x1 + 12;
    float y = y1 + 12;
    float w = x2 - x1 - 24;
    widget_card(x, y, w, y2 - y1 - 24);

    // What the LED should look like now.
    bool charge = led == LED_TEST_CHARGE;
    bool wifi = led == LED_TEST_WIFI;
    bool online = osGetWifiStrength() > 0;
    u32 color = charge ? (d->charging ? LED_ORANGE_SEEN : 0) : wifi ? (online ? LED_YELLOW_SEEN : 0) : d->driving == (int) led ? info->steps[d->step].color : 0;
    float cx = x + w / 2;
    float cy = y + 38;
    if(color != 0) {
        screen_fill_circle(cx, cy, 26, THEME_ALPHA(color, 0x50));
    }

    screen_fill_circle(cx, cy, 17, t->palette->border);
    screen_fill_circle(cx, cy, 15, color != 0 ? color : t->palette->background);

    float ty = y + 70;
    widget_text_centered(i18n_translate_text(info->name), x + 8, x + w - 8, ty, WIDGET_TITLE_SCALE, t->palette->text);
    ty += widget_text_height(WIDGET_TITLE_SCALE) + 2;

    const char* state = NULL;
    u32 ink = t->accent;
    if(charge) {
        state = d->charging ? _("The battery is charging: it should be orange.") : _("The battery is not charging.");
    } else if(wifi) {
        // Without a signal it may be on all the same: nothing is said then.
        state = online ? _("Lit") : NULL;
    } else if(!d->hwc || d->failed) {
        state = _("The console did not let NSA use this LED.");
        ink = t->palette->danger;
    } else if(d->driving == (int) led) {
        state = i18n_translate_text(info->steps[d->step].name);
    }

    if(state != NULL) {
        widget_text_centered(state, x + 8, x + w - 8, ty, WIDGET_TEXT_SCALE, ink);
    }

    ty += widget_text_height(WIDGET_TEXT_SCALE) + 6;
    screen_draw_text_wrap_centered(i18n_translate_text(info->text), x + 12, ty, WIDGET_SMALL_SCALE, t->palette->textMuted, x + w - 12);
}

static void led_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    led_data* d = (led_data*) data;
    const theme_current* t = theme();
    for(u32 i = 0; i < d->count; i++) {
        const led_info* info = &led_infos[d->shown[i]];
        float y = led_row_y(y1, i);
        u32 ink;
        widget_item_frame(x1 + 8, y, x2 - x1 - 16, LED_ROW_H, i == d->selected, &ink, NULL);
        screen_draw_icon(ICON_BULB, x1 + 16, y + (LED_ROW_H - 16) / 2, 16, ink);
        widget_text_fit(i18n_translate_text(info->name), x1 + 40, y + (LED_ROW_H - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, ink, x2 - x1 - 130);

        // Its colours, the last one against the edge.
        u32 count = info->stepCount > 0 ? info->stepCount : 1;
        float cx = x2 - 20;
        for(u32 s = count; s-- > 0;) {
            if(info->steps[s].color != 0) {
                screen_fill_circle(cx, y + LED_ROW_H / 2, 6, t->palette->border);
                screen_fill_circle(cx, y + LED_ROW_H / 2, 5, info->steps[s].color);
                cx -= 16;
            }
        }
    }

    coach_anchor("leds", x1 + 8, y1 + 8, x2 - x1 - 16, (float) d->count * (LED_ROW_H + LED_ROW_GAP), true);
}

// ---- opening and leaving ----

// The HOME menu and sleep get the LEDs as they were.
static void led_apt_hook(APT_HookType hook, void* param) {
    led_data* d = (led_data*) param;
    switch(hook) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
            d->away = true;
            led_release(d);
            break;
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            d->away = false;
            break;
        default:
            break;
    }
}

static void led_free(led_data* d) {
    aptUnhook(&d->cookie);
    led_release(d);
    if(d->hwc) {
        mcuHwcExit();
    }

    led_now = NULL;
    free(d);
}

void hwled_exit() {
    if(led_now != NULL) {
        led_free(led_now);
    }
}

static void led_test_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    led_data* d = (led_data*) data;
    u32 down = hidKeysDown();

    if(down & KEY_B) {
        ui_pop();
        ui_destroy(view);
        led_free(d);
        return;
    }

    if(down & KEY_DOWN) {
        d->selected = (d->selected + 1) % d->count;
    } else if(down & KEY_UP) {
        d->selected = (d->selected + d->count - 1) % d->count;
    }

    if(down & KEY_TOUCH) {
        touchPosition pos;
        hidTouchRead(&pos);
        for(u32 i = 0; i < d->count; i++) {
            if(widget_touched(&pos, bx1 + 8, led_row_y(by1, i), bx2 - bx1 - 16, LED_ROW_H)) {
                d->selected = i;
            }
        }
    }

    u8 charging = 0;
    d->charging = R_SUCCEEDED(PTMU_GetBatteryChargeState(&charging)) && charging != 0;
    led_drive(d);

    // The colours change by themselves.
    ui_wake();
}

void hwtest_leds_open() {
    led_data* d = (led_data*) calloc(1, sizeof(led_data));
    if(d == NULL) {
        error_display(NULL, NULL, _("Failed to allocate LED test data."));
        return;
    }

    u8 model = CFG_MODEL_3DS;
    CFGU_GetSystemModel(&model);
    for(u32 i = 0; i < LED_TEST_COUNT; i++) {
        if((i == LED_TEST_3D && model != CFG_MODEL_3DS) || (i == LED_TEST_CAMERA && model != CFG_MODEL_3DS && model != CFG_MODEL_3DSXL)) {
            continue;
        }

        d->shown[d->count++] = (led_test) i;
    }

    d->driving = -1;
    d->hwc = R_SUCCEEDED(mcuHwcInit());
    if(d->hwc) {
        static const u8 regs[2] = {LED_REG_CAMERA, LED_REG_3D};
        for(u32 i = 0; i < 2; i++) {
            d->beforeKnown[i] = R_SUCCEEDED(MCUHWC_ReadRegister(regs[i], &d->before[i], 1));
        }
    }

    led_now = d;
    aptHook(&d->cookie, led_apt_hook, d);

    ui_view* view = ui_create();
    view->name = _("LEDs");
    view->id = "LEDs";
    view->info = _("\uE001 back");
    view->data = d;
    view->update = led_test_update;
    view->drawTop = led_draw_top;
    view->drawBottom = led_draw_bottom;
    view->backArrow = true;
    ui_push(view);
}
