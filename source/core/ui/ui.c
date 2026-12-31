#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <3ds.h>
#include <malloc.h>

#include "ui.h"
#include "../error.h"
#include "../backdrop.h"
#include "../screen.h"
#include "../sound.h"
#include "../led.h"
#include "../speedlog.h"
#include "../uiprof.h"
#include "../bgmusic.h"
#include "../appinfo.h"
#include "../i18n.h"
#include "../datefmt.h"
#include "../data/smdh.h"
#include "../icons.h"
#include "../theme.h"
#include "widgets.h"
#include "coach.h"
#include "prompt.h"

#define MAX_UI_VIEWS 16

static ui_view* ui_stack[MAX_UI_VIEWS];
static int ui_stack_top = -1;

static Handle ui_stack_mutex = 0;


static void (*ui_status_corner)(char* out, size_t size) = NULL;
static bool (*ui_status_notice)(char* out, size_t size, float* progress) = NULL;
static u32 (*ui_status_activity)() = NULL;
static bool (*ui_status_tap)() = NULL;

void ui_set_status_tap(bool (*tap)()) {
    ui_status_tap = tap;
}

// A touch on the bottom toast goes to ui_status_tap (a download in the background opens again), not to the view.
static void ui_toast_touch() {
    if(ui_status_tap == NULL || ui_status_notice == NULL || !(hidKeysDown() & KEY_TOUCH)) {
        return;
    }

    char notice[256];
    float progress = -1;
    if(!ui_status_notice(notice, sizeof(notice), &progress)) {
        return;
    }

    touchPosition pos;
    hidTouchRead(&pos);
    float bottom = BOTTOM_SCREEN_HEIGHT - WIDGET_HINT_BAR_HEIGHT;
    float top = bottom - 6 - widget_toast_height(notice, progress);
    if(pos.py >= top && pos.py < bottom - 6 && pos.px >= 8 && pos.px < BOTTOM_SCREEN_WIDTH - 8 && ui_status_tap()) {
        input_swallow(KEY_TOUCH);
    }
}

static u64 ui_fade_begin_time = 0;
static u8 ui_fade_alpha = 0;

void ui_init() {
    if(ui_stack_mutex == 0) {
        svcCreateMutex(&ui_stack_mutex, false);
    }

    ui_fade_begin_time = osGetTime();
}

void ui_exit() {
    if(ui_stack_mutex != 0) {
        svcCloseHandle(ui_stack_mutex);
        ui_stack_mutex = 0;
    }
}

ui_view* ui_create() {
    ui_view* view = (ui_view*) calloc(1, sizeof(ui_view));
    if(view == NULL) {
        error_panic("Failed to allocate UI view.");
        return NULL;
    }

    Result res = 0;
    if(R_FAILED(res = svcCreateEvent(&view->active, RESET_STICKY))) {
        error_panic("Failed to create view active event: 0x%08lX", res);

        free(view);
        return NULL;
    }

    return view;
}

void ui_destroy(ui_view* view) {
    if(view != NULL) {
        svcCloseHandle(view->active);
        free(view);
    }
}

u32 ui_depth() {
    svcWaitSynchronization(ui_stack_mutex, U64_MAX);
    u32 depth = (u32) (ui_stack_top + 1);
    svcReleaseMutex(ui_stack_mutex);

    return depth;
}

ui_view* ui_top() {
    svcWaitSynchronization(ui_stack_mutex, U64_MAX);

    ui_view* ui = NULL;
    if(ui_stack_top >= 0) {
        ui = ui_stack[ui_stack_top];
    }

    svcReleaseMutex(ui_stack_mutex);

    return ui;
}

bool ui_push(ui_view* view) {
    if(view == NULL) {
        return false;
    }

    svcWaitSynchronization(ui_stack_mutex, U64_MAX);

    bool space = ui_stack_top < MAX_UI_VIEWS - 1;
    if(space) {
        ui_stack[++ui_stack_top] = view;

        svcClearEvent(view->active);
    }

    svcReleaseMutex(ui_stack_mutex);

    return space;
}

void ui_pop() {
    svcWaitSynchronization(ui_stack_mutex, U64_MAX);

    if(ui_stack_top >= 0) {
        svcSignalEvent(ui_stack[ui_stack_top]->active);

        ui_stack[ui_stack_top--] = NULL;
    }

    svcReleaseMutex(ui_stack_mutex);
}

static void ui_draw_top_bar() {
    const theme_current* t = theme();
    float height = WIDGET_TOP_BAR_HEIGHT;
    float textY = (height - widget_text_height(WIDGET_SMALL_SCALE)) / 2;

    screen_fill_rect(0, 0, TOP_SCREEN_WIDTH, height, t->palette->surface);
    screen_fill_rect(0, height - 1, TOP_SCREEN_WIDTH, 1, t->palette->border);

    // Left: the app and its version.
    char version[64];
    snprintf(version, sizeof(version), APP_NAME " %s%s", VERSION_STRING, NSA_DEBUG ? " DEBUG" : "");
    float left = 8 + widget_text_width(version, WIDGET_SMALL_SCALE);
    screen_draw_text(version, 8, textY, WIDGET_SMALL_SCALE, t->palette->text);

    // Right, from the edge: battery, Wi-Fi and, when it runs, the FTP server
    // with the end of the console's address (the rest is the network's).
    float x = TOP_SCREEN_WIDTH - 8;
    x -= widget_battery(x, 5, height - 10);

    x -= 8 + 13;
    widget_wifi(x, 6, height - 12);

    u32 activity = ui_status_activity != NULL ? ui_status_activity() : 0;

    // A blinking icon breathes like the music note below (and keeps the bar drawing while it does).
    float pulse = 0.5f + 0.5f * sinf((float) (osGetTime() % 100000) / 1000.0f * 6.0f);

    if(ui_status_corner != NULL) {
        char corner[64] = "";
        ui_status_corner(corner, sizeof(corner));
        if(corner[0] != '\0') {
            // "FTP 192.168.1.133:5021" -> ".133"
            char tail[16] = "";
            char* dot = strrchr(corner, '.');
            if(dot != NULL) {
                snprintf(tail, sizeof(tail), "%s", dot);
                char* colon = strchr(tail, ':');
                if(colon != NULL) {
                    *colon = '\0';
                }
            }

            float tailW = widget_text_width(tail, WIDGET_SMALL_SCALE);
            x -= 8 + tailW;
            screen_draw_text(tail, x, textY, WIDGET_SMALL_SCALE, t->accent);
            x -= 15;
            u32 color = (activity & UI_STATUS_FTP_BUSY) ? THEME_ALPHA(t->accent, (u32) (0x50 + pulse * 0xAF)) : t->accent;
            screen_draw_icon(ICON_SERVER, x, (height - 14) / 2, 14, color);
        }
    }

    // The web server: the page for a computer's browser.
    if(activity & UI_STATUS_WEB) {
        x -= 19;
        screen_draw_icon(ICON_DEVICE_DESKTOP, x, (height - 14) / 2, 14, t->accent);
    }

    // The audio player, left playing behind the other screens.
    if(activity & UI_STATUS_PLAYER) {
        x -= 15;
        screen_draw_icon(ICON_PLAYER_PLAY, x, (height - 14) / 2, 14, t->accent);
    }

    // While a song is being made for the background music, a note that breathes.
    bgmusic_status music;
    bgmusic_get_status(&music);
    if(music.generating) {
        x -= 15;
        screen_draw_icon(ICON_MUSIC, x, (height - 14) / 2, 14, THEME_ALPHA(t->accent, (u32) (0x50 + pulse * 0xAF)));
    }

    // Centre: date and time, or only the time when the date does not fit.
    time_t now = time(NULL);
    struct tm* local = gmtime(&now);
    char clock[32];
    char day[8];
    char hour[12];
    datefmt_day_month(day, sizeof(day), local);
    datefmt_time(hour, sizeof(hour), local);
    snprintf(clock, sizeof(clock), "%s  %s", day, hour);
    float clockWidth = widget_text_width(clock, WIDGET_SMALL_SCALE);
    float clockX = (TOP_SCREEN_WIDTH - clockWidth) / 2;
    if(clockX < left + 8 || clockX + clockWidth > x - 8) {
        snprintf(clock, sizeof(clock), "%s", hour);
        clockWidth = widget_text_width(clock, WIDGET_SMALL_SCALE);
        clockX = left + (x - left - clockWidth) / 2;
    }

    if(clockX >= left + 4 && clockX + clockWidth <= x - 4) {
        screen_draw_text(clock, clockX, textY, WIDGET_SMALL_SCALE, t->palette->text);
    }
}

// Pixels each eye moves per unit of depth with the 3D slider all the way up.
#define UI_STEREO_SHIFT 1.2f

// The top screen's layers in 3D: the background and the bar on the screen's plane
// (the bar touches the screen's edges, so in front of the plane the frame would cut
// it: a window violation) and the view's content (cards) a little in front.
// Cards put their icon one unit further. At full depth: cards 2 px, icons 4 px.
#define UI_DEPTH_BAR 0.0f
#define UI_DEPTH_CONTENT 1.0f

// What the top screen shows over its background (and the animated background).
static void ui_draw_top_content(ui_view* ui, gfx3dSide_t side) {
    coach_screen_begin(GFX_TOP, side == GFX_LEFT);
    coach_anchor("top", 0, WIDGET_TOP_BAR_HEIGHT, TOP_SCREEN_WIDTH, TOP_SCREEN_HEIGHT - WIDGET_TOP_BAR_HEIGHT, false);

    screen_set_base_alpha(ui_fade_alpha);

    if(ui->drawTop != NULL) {
        screen_set_depth(UI_DEPTH_CONTENT);
        ui->drawTop(ui, ui->data, 0, WIDGET_TOP_BAR_HEIGHT, TOP_SCREEN_WIDTH, TOP_SCREEN_HEIGHT);
    }

    screen_set_offset(0, 0);
    screen_set_depth(UI_DEPTH_BAR);
    ui_draw_top_bar();
    screen_set_depth(0);

    screen_set_base_alpha(0xFF);
    coach_draw(GFX_TOP);
}

// `cached`: with an animated background, the content comes from its picture (screen_cache_*), drawn again into it only
// when `refresh` (something changed) or when there is none yet.
static void ui_draw_top_eye(ui_view* ui, gfx3dSide_t side, float shift, bool cached, bool refresh) {
    if(cached && (refresh || !screen_cache_ready(GFX_TOP, side))) {
        cached = screen_cache_begin(GFX_TOP, side, shift);
        if(cached) {
            ui_draw_top_content(ui, side);
            screen_cache_end();
        }
    }

    screen_select_eye(GFX_TOP, side, shift);
    widget_background(TOP_SCREEN_WIDTH, TOP_SCREEN_HEIGHT);
    backdrop_draw(TOP_SCREEN_WIDTH, TOP_SCREEN_HEIGHT);
    if(cached) {
        screen_cache_draw(GFX_TOP, side);
    } else {
        ui_draw_top_content(ui, side);
    }
}

static void ui_draw_top(ui_view* ui, bool cached, bool refresh) {
    // In front of the screen: the left eye sees things moved right.
    float slider = osGet3DSliderState();
    bool stereo = slider > 0.01f;
    if(stereo != gfxIs3D()) {
        gfxSet3D(stereo);
    }

    backdrop_update();
    ui_draw_top_eye(ui, GFX_LEFT, stereo ? slider * UI_STEREO_SHIFT : 0, cached, refresh);
    if(stereo) {
        ui_draw_top_eye(ui, GFX_RIGHT, -slider * UI_STEREO_SHIFT, cached, refresh);
    }
}

void ui_set_status(void (*corner)(char* out, size_t size), bool (*notice)(char* out, size_t size, float* progress), u32 (*activity)()) {
    ui_status_corner = corner;
    ui_status_notice = notice;
    ui_status_activity = activity;
}

// The back arrow of a view that asks for one: pressed while a finger holds it, B when the finger lifts on it.
#define UI_BACK_ARROW_WIDTH 28
#define UI_BACK_ARROW_SIZE 22
static bool ui_back_touching = false;

static bool ui_back_arrow_at(const touchPosition* pos) {
    return pos->py < WIDGET_TITLE_BAR_HEIGHT && pos->px < UI_BACK_ARROW_WIDTH;
}

// ---- the hint bar: as many of the view's buttons as fit at their size, and an (i) that lists them all ----

#define UI_HINT_HELP_WIDTH 26
#define UI_HINT_PIECES_MAX 16

static bool ui_hint_touching = false;
static ui_view* ui_hint_help_view = NULL;   // The list the (i) opened: no (i) of its own.

typedef struct {
    const char* start;
    u32 len;
} ui_hint_piece;

// A hint is its buttons separated by three spaces or more ("A open   B back").
static u32 ui_hint_split(const char* hint, ui_hint_piece* pieces, u32 max) {
    u32 count = 0;
    const char* p = hint;
    while(*p != '\0' && count < max) {
        while(*p == ' ') {
            p++;
        }

        if(*p == '\0') {
            break;
        }

        const char* end = strstr(p, "   ");
        u32 len = end != NULL ? (u32) (end - p) : (u32) strlen(p);
        while(len > 0 && p[len - 1] == ' ') {
            len--;
        }

        pieces[count++] = (ui_hint_piece) {p, len};
        p += len;
    }

    return count;
}

static bool ui_hint_has_help(ui_view* ui) {
    if(ui == NULL || ui->info == NULL || ui == ui_hint_help_view) {
        return false;
    }

    const char* hint = i18n_translate_text(ui->info);
    return hint[0] != '\0';
}

static bool ui_hint_help_at(const touchPosition* pos) {
    return pos->py >= BOTTOM_SCREEN_HEIGHT - WIDGET_HINT_BAR_HEIGHT && pos->px < UI_HINT_HELP_WIDTH;
}

static void ui_hint_help_closed(ui_view* view, void* data, u32 response) {
    ui_hint_help_view = NULL;
}

// The top screen stays the one of the view the buttons are of.
static void ui_hint_help_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    ui_view* parent = (ui_view*) data;
    if(parent != NULL && parent->drawTop != NULL) {
        parent->drawTop(parent, parent->data, x1, y1, x2, y2);
    }
}

// Every button of the view, one a line, in the text's size.
static void ui_hint_help_open(ui_view* ui) {
    static char text[1024];
    ui_hint_piece pieces[UI_HINT_PIECES_MAX];
    u32 count = ui_hint_split(i18n_translate_text(ui->info), pieces, UI_HINT_PIECES_MAX);
    text[0] = '\0';
    for(u32 i = 0; i < count; i++) {
        size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, "%s%.*s", i > 0 ? "\n" : "", (int) pieces[i].len, pieces[i].start);
    }

    ui_hint_help_view = prompt_display_notify(_("Buttons"), text, COLOR_TEXT, ui, ui_hint_help_draw_top, ui_hint_help_closed);
}

// A tap on the (i): the view under it never sees that finger.
static void ui_update_hint_help(ui_view* ui) {
    if(!ui_hint_has_help(ui)) {
        ui_hint_touching = false;
        return;
    }

    touchPosition pos;
    hidTouchRead(&pos);
    // Swallowed, the held finger reads as a new press every frame and its release as nothing: the release is the frame
    // with no touch at all.
    if(ui_hint_touching && !(hidKeysHeld() & KEY_TOUCH)) {
        ui_hint_touching = false;
        ui_hint_help_open(ui);
        return;
    }

    if(hidKeysDown() & KEY_TOUCH) {
        ui_hint_touching = ui_hint_help_at(&pos);
    }

    if(ui_hint_touching) {
        input_swallow(KEY_TOUCH);
    }
}

static void ui_draw_hint_bar(ui_view* ui, float top) {
    const theme_current* t = theme();
    if(ui->info == NULL) {
        return;
    }

    const char* hint = i18n_translate_text(ui->info);
    if(hint[0] == '\0') {
        return;
    }

    bool help = ui_hint_has_help(ui);
    float left = help ? UI_HINT_HELP_WIDTH : 6;
    float room = BOTTOM_SCREEN_WIDTH - 6 - left;
    float y = top + (WIDGET_HINT_BAR_HEIGHT - widget_text_height(WIDGET_SMALL_SCALE)) / 2;
    if(help) {
        if(ui_hint_touching) {
            screen_fill_round_rect(3, top + 2, UI_HINT_HELP_WIDTH - 6, WIDGET_HINT_BAR_HEIGHT - 4, 5, THEME_ALPHA(t->palette->text, 0x22));
        }

        screen_draw_icon(ICON_INFO_CIRCLE, 6, top + (WIDGET_HINT_BAR_HEIGHT - 14) / 2, 14, t->accent);
    }

    // The whole hint when it fits; else the first buttons and the last (usually back), with what is left out in the (i).
    char line[512];
    ui_hint_piece pieces[UI_HINT_PIECES_MAX];
    u32 count = ui_hint_split(hint, pieces, UI_HINT_PIECES_MAX);
    u32 shown = count;
    while(true) {
        line[0] = '\0';
        for(u32 i = 0; i < count; i++) {
            if(i + 1 < count && i >= shown - 1) {
                continue;
            }

            size_t used = strlen(line);
            snprintf(line + used, sizeof(line) - used, "%s%.*s", used > 0 ? "   " : "", (int) pieces[i].len, pieces[i].start);
        }

        if(widget_text_width(line, WIDGET_SMALL_SCALE) <= room || shown <= 1 || !help) {
            break;
        }

        shown--;
    }

    float scale = WIDGET_SMALL_SCALE;
    float width = widget_text_width(line, scale);
    if(width > room) {
        scale *= room / width;
        y = top + (WIDGET_HINT_BAR_HEIGHT - widget_text_height(scale)) / 2;
    }

    widget_text_centered(line, left, BOTTOM_SCREEN_WIDTH - 6, y, scale, t->palette->textMuted);
}

static void ui_update_back_arrow(ui_view* ui) {
    if(ui == NULL || !ui->backArrow) {
        ui_back_touching = false;
        return;
    }

    touchPosition pos;
    hidTouchRead(&pos);
    if(hidKeysDown() & KEY_TOUCH) {
        ui_back_touching = ui_back_arrow_at(&pos);
    } else if(hidKeysHeld() & KEY_TOUCH) {
        if(ui_back_touching && !ui_back_arrow_at(&pos)) {
            ui_back_touching = false;
        }
    } else if(hidKeysUp() & KEY_TOUCH) {
        if(ui_back_touching) {
            input_inject_keys(KEY_B, 1);
        }

        ui_back_touching = false;
    }
}

static void ui_draw_bottom_content(ui_view* ui) {
    const theme_current* t = theme();

    coach_screen_begin(GFX_BOTTOM, true);
    widget_background(BOTTOM_SCREEN_WIDTH, BOTTOM_SCREEN_HEIGHT);

    screen_set_base_alpha(ui_fade_alpha);

    float contentTop = WIDGET_TITLE_BAR_HEIGHT;
    float contentBottom = BOTTOM_SCREEN_HEIGHT - WIDGET_HINT_BAR_HEIGHT;

    if(ui->drawBottom != NULL) {
        ui->drawBottom(ui, ui->data, 0, contentTop, BOTTOM_SCREEN_WIDTH, contentBottom);
    }

    // Title bar.
    screen_fill_rect(0, 0, BOTTOM_SCREEN_WIDTH, contentTop, t->palette->surface);
    screen_fill_rect(0, contentTop - 1, BOTTOM_SCREEN_WIDTH, 1, t->palette->border);
    if(ui->drawTitleBar != NULL) {
        ui->drawTitleBar(ui, ui->data, 0, 0, BOTTOM_SCREEN_WIDTH, contentTop);
    } else if(ui->name != NULL && ui->backArrow) {
        float cy = (contentTop - UI_BACK_ARROW_SIZE) / 2;
        if(ui_back_touching) {
            screen_fill_round_rect(3, cy, UI_BACK_ARROW_SIZE, UI_BACK_ARROW_SIZE, 6, THEME_ALPHA(t->palette->text, 0x22));
        }

        screen_draw_icon(ICON_ARROW_LEFT, 6, cy + 3, 16, t->palette->text);
        coach_anchor("back", 3, cy, UI_BACK_ARROW_SIZE, UI_BACK_ARROW_SIZE, true);
        widget_text_fit(ui->name, UI_BACK_ARROW_WIDTH, (contentTop - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, t->palette->text, BOTTOM_SCREEN_WIDTH - UI_BACK_ARROW_WIDTH - 6);
    } else if(ui->name != NULL) {
        widget_text_centered(ui->name, 0, BOTTOM_SCREEN_WIDTH, (contentTop - widget_text_height(WIDGET_TEXT_SCALE)) / 2, WIDGET_TEXT_SCALE, t->palette->text);
    }

    // Hint bar: the view's buttons.
    screen_fill_rect(0, contentBottom, BOTTOM_SCREEN_WIDTH, WIDGET_HINT_BAR_HEIGHT, t->palette->surface);
    screen_fill_rect(0, contentBottom, BOTTOM_SCREEN_WIDTH, 1, t->palette->border);
    coach_anchor("hints", 0, contentBottom, BOTTOM_SCREEN_WIDTH, WIDGET_HINT_BAR_HEIGHT, false);
    ui_draw_hint_bar(ui, contentBottom);

    char notice[256];
    float progress = -1;
    if(ui_status_notice != NULL && ui_status_notice(notice, sizeof(notice), &progress)) {
        widget_toast(notice, progress, contentBottom);
    }

    screen_set_base_alpha(0xFF);
    coach_draw(GFX_BOTTOM);
}

static void ui_draw_bottom(ui_view* ui, bool cached, bool refresh) {
    if(cached && (refresh || !screen_cache_ready(GFX_BOTTOM, GFX_LEFT))) {
        cached = screen_cache_begin(GFX_BOTTOM, GFX_LEFT, 0);
        if(cached) {
            ui_draw_bottom_content(ui);
            screen_cache_end();
        }
    }

    screen_select(GFX_BOTTOM);
    if(cached) {
        screen_cache_draw(GFX_BOTTOM, GFX_LEFT);
    } else {
        ui_draw_bottom_content(ui);
    }
}

// Drawing every frame costs the app core much of its time (on an Old 3DS over
// half, with nothing moving), time a download or an install could use. So a
// frame is drawn while something happens (input, a view opening or closing,
// the 3D slider) and for a while after, for the animations to finish; past
// that, a few times a second, enough for progress and clocks.
#define UI_ACTIVE_TIME 1500
#define UI_IDLE_FRAME 100
// With only an animated background moving: about 30 frames a second on a New 3DS, which its slow particles need (core 0
// 42% -> 26% against every frame, New 3DS XL at the main menu; 4% without it), and 20 on an Old 3DS, about 3 times slower.
#define UI_BACKDROP_FRAME_NEW 32
#define UI_BACKDROP_FRAME_OLD 48

static u64 ui_backdrop_frame() {
    static u64 frame = 0;
    if(frame == 0) {
        bool isNew = false;
        APT_CheckNew3DS(&isNew);
        frame = isNew ? UI_BACKDROP_FRAME_NEW : UI_BACKDROP_FRAME_OLD;
    }

    return frame;
}

static u64 ui_last_active = 0;
static u64 ui_last_draw = 0;   // Any frame.
static u64 ui_last_full = 0;   // A frame that drew everything: the idle ones count from it, not from the background's.
static ui_view* ui_last_view = NULL;
static u32 ui_last_depth = 0;
static float ui_last_slider = 0;

void ui_wake() {
    ui_last_active = osGetTime();
}

// 0: nothing to draw; 1: only the animated background moved (the rest comes from its pictures); 2: everything.
static int ui_should_draw(ui_view* ui) {
    u64 now = osGetTime();
    float slider = osGet3DSliderState();
    if((hidKeysHeld() | hidKeysDown() | hidKeysUp()) != 0 || ui != ui_last_view || ui_depth() != ui_last_depth
       || slider != ui_last_slider || ui_last_active == 0) {
        ui_last_active = now;
        ui_last_view = ui;
        ui_last_depth = ui_depth();
        ui_last_slider = slider;
    }

    if(now - ui_last_active < UI_ACTIVE_TIME || now - ui_last_full >= UI_IDLE_FRAME) {
        ui_last_draw = now;
        ui_last_full = now;
        return 2;
    }

    // An animated background moves on its own: drawn often enough for it then.
    if(backdrop_active() && now - ui_last_draw >= ui_backdrop_frame()) {
        ui_last_draw = now;
        return 1;
    }

    return 0;
}

static u32 ui_frames = 0;

u32 ui_frame() {
    return ui_frames;
}

bool ui_update() {
    ui_view* ui = NULL;

    ui_frames++;
    UIPROF_START(updateStart);
    input_scan();

    // Feedback for the buttons, wherever they are pressed.
    u32 down = hidKeysDown();
    if(down != 0) {
        UIPROF_HIT(UIPROF_PRESS);
    }

    if((down & KEY_B) && ui_depth() > 1) {
        sound_play(SOUND_BACK);
    } else if(down & (KEY_DUP | KEY_DDOWN | KEY_DLEFT | KEY_DRIGHT | KEY_TOUCH)) {
        sound_play(SOUND_TICK);
    } else if(down & KEY_A) {
        sound_play(SOUND_CLICK);
    }

    sound_update();
    led_update();
    bgmusic_update();
    coach_update();

    ui_toast_touch();
    ui = ui_top();
    UIPROF_START(backStart);
    ui_update_back_arrow(ui);
    ui_update_hint_help(ui);
    UIPROF_STOP(backStart, UIPROF_BACK);
    UIPROF_START(viewStart);
    if(ui != NULL && ui->update != NULL) {
        ui->update(ui, ui->data, 0, WIDGET_TITLE_BAR_HEIGHT, BOTTOM_SCREEN_WIDTH, BOTTOM_SCREEN_HEIGHT - WIDGET_HINT_BAR_HEIGHT);
    }

    UIPROF_STOP(viewStart, UIPROF_VIEW);
    u64 time = osGetTime();
    if(!envIsHomebrew() && time - ui_fade_begin_time < 500) {
        ui_fade_alpha = (u8) (((time - ui_fade_begin_time) / 500.0f) * 0xFF);
    } else {
        ui_fade_alpha = 0xFF;
    }

    theme_update();

    ui = ui_top();
    if(ui != NULL) {
        int draw = ui_should_draw(ui);
        if(draw != 0) {
            // With an animated background the screens' contents go through their pictures: drawn again only when
            // something changed (2), else only the background moves (1) and the guide keeps the last frame's anchors.
            bool cached = backdrop_enabled();
            bool refresh = draw == 2;
            speedlog_frame();
            UIPROF_STOP(updateStart, UIPROF_UPDATE);
            screen_begin_frame();
            UIPROF_START(topStart);
            if(refresh) {
                coach_frame_begin();
            }

            ui_draw_top(ui, cached, refresh);
            UIPROF_STOP(topStart, UIPROF_TOP);
            UIPROF_START(bottomStart);
            ui_draw_bottom(ui, cached, refresh);
            UIPROF_STOP(bottomStart, UIPROF_BOTTOM);
#if NSA_DEBUG
            u32 waited = uiprof_ticks[UIPROF_BEGIN];
#endif
            UIPROF_START(submitStart);
            screen_end_frame();
            UIPROF_STOP(submitStart, UIPROF_SUBMIT);
#if NSA_DEBUG
            if(refresh && uiprof_ticks[UIPROF_BEGIN] >= waited) {
                uiprof_frame((u32) (svcGetSystemTick() - updateStart) - (uiprof_ticks[UIPROF_BEGIN] - waited));
            }
#endif
        } else {
            // The screens keep the last frame; wait for the next one as drawing would.
            gspWaitForVBlank();
        }
    }

    return ui != NULL;
}

const char* ui_get_display_eta(u32 seconds) {
    static char disp[12];

    u8 hours     = seconds / 3600;
    seconds     -= hours * 3600;
    u8 minutes   = seconds / 60;
    seconds     -= minutes* 60;

    snprintf(disp, 12, "%02u:%02u:%02u", hours, minutes, (u8) seconds);
    return disp;
}

double ui_get_display_size(u64 size) {
    double s = size;
    if(s >= 1024) {
        s /= 1024;
    }

    if(s >= 1024) {
        s /= 1024;
    }

    if(s >= 1024) {
        s /= 1024;
    }

    return s;
}

const char* ui_get_display_size_units(u64 size) {
    if(size >= 1024 * 1024 * 1024) {
        return "GiB";
    }

    if(size >= 1024 * 1024) {
        return "MiB";
    }

    if(size >= 1024) {
        return "KiB";
    }

    return "B";
}

void ui_format_size(char* out, size_t size, u64 bytes) {
    snprintf(out, size, bytes < 1024 ? "%.0f %s" : "%.1f %s", ui_get_display_size(bytes), ui_get_display_size_units(bytes));
}
