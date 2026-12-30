#pragma once

// The themed building blocks every screen draws with (theme.h decides the
// look). Coordinates are in the current screen's pixels.

#define WIDGET_TEXT_SCALE 0.5f
#define WIDGET_SMALL_SCALE 0.42f
#define WIDGET_TITLE_SCALE 0.6f

// Bars of the screen chrome (ui.c).
#define WIDGET_TOP_BAR_HEIGHT 22
#define WIDGET_TITLE_BAR_HEIGHT 26
#define WIDGET_HINT_BAR_HEIGHT 22

#define WIDGET_ROW_HEIGHT 26
#define WIDGET_ROW_GAP 4
#define WIDGET_SCROLLBAR_WIDTH 4

float widget_text_width(const char* text, float scale);
float widget_text_height(float scale);
// Text cut to fit `maxWidth`, with "..." when it does not.
void widget_text_fit(const char* text, float x, float y, float scale, u32 color, float maxWidth);
void widget_text_centered(const char* text, float x1, float x2, float y, float scale, u32 color);

void widget_background(float width, float height);
void widget_card(float x, float y, float width, float height);
// A pill with text, for statuses ("Installed").
void widget_badge(float x, float y, const char* text, u32 background, u32 foreground);

// A button: icon (or -1) and label; `selected` fills it with the accent.
void widget_button(float x, float y, float width, float height, int icon, const char* label, bool selected);
// The same in a soft red, for what can harm the console.
void widget_button_danger(float x, float y, float width, float height, int icon, const char* label, bool selected);
void widget_button_centered_danger(float x, float y, float width, float height, const char* label, bool selected);
// A button with its label centred (modal buttons).
void widget_button_centered(float x, float y, float width, float height, const char* label, bool selected);
// A list row: icon (or -1), label on the left and, if given, a value on the
// right between ‹ › (an option that changes in place). ICON_CHECKPOINT, WIDGET_ICON_NSA, WIDGET_ICON_JKSM and WIDGET_ICON_PKSM are drawn as badges in
// their logos' colours (the backups of a title's data).
#define WIDGET_ICON_NSA ICON_COUNT
#define WIDGET_ICON_JKSM (ICON_COUNT + 1)
#define WIDGET_ICON_PKSM (ICON_COUNT + 2)
// The "opens another screen" mark at the right end of a row; returns where the row's text must stop.
float widget_row_chevron(float right, float y, float height, bool selected);
void widget_row(float x, float y, float width, float height, int icon, const char* label, u32 labelColor, const char* value, bool selected);
// The same with a slider under the selector, in one box: `fraction` 0..1, `sliderText` at its right.
#define WIDGET_SLIDER_EXTRA 20
float widget_row_slider_height();
void widget_row_with_slider(float x, float y, float width, int icon, const char* label, u32 labelColor, const char* value, bool selected, float fraction, const char* sliderText);
// Where its bar is (to take a finger on it): x and width of the track, and the y of its centre.
void widget_row_slider_track(float x, float y, float width, float* trackX, float* trackWidth, float* centerY);

void widget_progress(float x, float y, float width, float height, float progress);
// Something with no measure is going on: a ring of dots of `radius` around (cx, cy) turning in `color` (the brightest
// leads, the others fade behind it).
void widget_busy(float cx, float cy, float radius, u32 color);
void widget_scrollbar(float x, float y, float height, float offset, float visible, float total);
// A finger on a scrollbar takes it, from a wider area than the bar (x is the bar's left), and the
// scroll offset that puts the thumb under the finger. Nothing to take while all of it is visible.
bool widget_scrollbar_touched(const touchPosition* pos, float x, float y, float height, float visible, float total);
float widget_scrollbar_offset(float y, float height, float visible, float total, float py);

// A progress for widget_toast: something goes on, but how far is not known (a bar that moves).
#define WIDGET_PROGRESS_UNKNOWN (-2.0f)

// The bottom screen's toast, just above `bottom`: one line, or a few separated by '\n', and a bar when progress is
// known (>= 0) or WIDGET_PROGRESS_UNKNOWN.
void widget_toast(const char* text, float progress, float bottom);
// The toast's height for that text (widget_toast draws it ending 6 pixels above `bottom`).
float widget_toast_height(const char* text, float progress);

// A modal: dims the screen and draws the card; returns its content area.
void widget_modal(float screenWidth, float screenHeight, float width, float height, float* x, float* y);

bool widget_touched(const touchPosition* pos, float x, float y, float width, float height);

// ---- a viewer's buttons ----

// A viewer's card at the top of the bottom screen, with `name` on its first line; returns where the next line goes
// (x 18, up to x2 - 18).
float widget_info_card(float x1, float y1, float x2, const char* name);

// Where button `i` of a row of `count` sits: 40 px tall, side by side over the bottom screen's hint bar.
void widget_button_row_rect(int i, int count, float* x, float* y, float* width, float* height);
// Draws that button: its icon, and its label beside it when there is one. `primary` draws it in the accent (the player's
// play button); `disabled` greys its icon.
void widget_row_button(int i, int count, u32 icon, const char* label, bool pressed, bool disabled, bool primary);
// The button of the row a finger is on, or -1.
int widget_button_row_hit(const touchPosition* pos, int count);
// A finger that went down on the row and is now off every button: nothing is pressed.
#define WIDGET_BUTTON_ROW_OFF (-2)
// While a finger that went down on the row is held: the button under it is pressed (*pressed), or none
// (WIDGET_BUTTON_ROW_OFF); a finger that went down elsewhere (*pressed == -1) presses nothing.
void widget_button_row_hold(int* pressed, const touchPosition* pos, int count);

// ---- items of a list ----

// The frame of a row of a list (accent when selected) and the colours for what is drawn on it: `ink` for its text,
// `muted` for its second line. Either may be NULL.
void widget_item_frame(float x, float y, float width, float height, bool selected, u32* ink, u32* muted);
// The frame of a tile of a grid: a ring of accent around it when selected.
void widget_tile_frame(float x, float y, float size, bool selected);
// A title's icon (a 48x48 texture) on whole pixels, with the corners rounded as the theme rounds `radius`; `backdrop` is
// the colour behind it. Without whole pixels the last column picked up the texture's black padding.
void widget_texture_rounded(u32 texture, float x, float y, float size, float radius, u32 backdrop);
// An item without an icon of its own: `icon` at half size in a rounded square of `background`.
void widget_icon_placeholder(float x, float y, float size, u32 icon, u32 background, u32 foreground);
// A QR code (qrencode.h) on white with its quiet zone, as large as fits in a square of `side`, centred there, in whole
// pixels per module (a blurred edge is harder for a camera).
struct qr_code_s;
void widget_qr_code(const struct qr_code_s* qr, float x, float y, float side);
// `scroll` kept within 0..max (0 when max is below 0).
float widget_clamp_scroll(float scroll, float max);
// While an item loads: grey blocks where its icon (`icon` wide) and its two lines of text will be.
void widget_skeleton(float x, float y, float width, float height, float icon, bool selected);
// An item's contents fade in over 250 ms from `since` (when it loaded); screen_set_content_motion(0, 0, 0xFF) ends it.
void widget_fade_in(u64 since);
// A round badge with a number (how many updates and DLC wait under a game), centred on x, y.
void widget_count_badge(u32 count, float x, float y);
// A round button floating over a list (jump to its top or end): `icon` in the accent on the surface, `size` wide with x, y
// its top left corner, at `alpha` (0..1) while it fades in or out; `pressed` while a finger holds it.
void widget_float_button(float x, float y, float size, u32 icon, float alpha, bool pressed);

// ---- coasting and the jump arrows of a scrolling area (lists, Settings, sheets, popovers) ----

// A drag let go keeps the content moving, slowing down; while it moves, and for a while after, two round arrows float
// at the bottom right of the area (only the ways it can still go), to its top and its end. `right` is the area's right
// edge (left of its scrollbar), `bottom` its bottom; `max` how far it scrolls.
#define WIDGET_JUMP_SIZE 26
#define WIDGET_JUMP_NONE 0
#define WIDGET_JUMP_TOP 1
#define WIDGET_JUMP_END 2

typedef struct {
    float velocity;   // Left by a flick.
    float lastScroll;
    u64 movedTime;
    float jumpAlpha;
    int jumpTouch;    // The arrow a finger went down on.
    bool jumpOn;      // And is still over it.
    bool demo;        // Set by the screen: both arrows show, also with nothing to scroll (a guided tour points at them).
    bool hidden;      // Set by the screen: no arrows (a grid in pages), unless `demo`.
} widget_scroller;

// A finger dragging moved by `dy` (its move this frame): the speed is kept for when it lifts.
void widget_scroller_drag(widget_scroller* s, int dy);
// Stops the coasting (a touch, a key move, a jump).
void widget_scroller_stop(widget_scroller* s);
// Moves `*scroll` on by the flick's speed, slowing it down; whether it moved (not clamped).
bool widget_scroller_coast(widget_scroller* s, float* scroll);
// Once a frame, after the scroll moved: fades the arrows in while it moves (and a while after), else out.
void widget_scroller_fade(widget_scroller* s, float scroll, float max);
// Both of the above for a plain area: coasts unless a finger drags, keeps `*scroll` in 0..max, fades the arrows.
void widget_scroller_step(widget_scroller* s, float* scroll, float max, bool dragging);
// Where an arrow is (its top left), and whether it shows.
bool widget_scroller_jump_rect(widget_scroller* s, float scroll, float max, int which, float right, float bottom, float* x, float* y);
// On a touch down: whether it is on an arrow (it takes the touch).
bool widget_scroller_jump_down(widget_scroller* s, float scroll, float max, float right, float bottom, const touchPosition* pos);
// While s->jumpTouch is set, every frame: the arrow let go over (WIDGET_JUMP_TOP or _END), else WIDGET_JUMP_NONE.
int widget_scroller_jump_track(widget_scroller* s, float scroll, float max, float right, float bottom, const touchPosition* pos);
void widget_scroller_draw(widget_scroller* s, float scroll, float max, float right, float bottom);
// widget_badge right-aligned at `right`; returns its width.
float widget_badge_right(float right, float y, const char* text, u32 background, u32 foreground);
// A box with a small label over its value (the details on the top screen), WIDGET_CELL_HEIGHT tall.
#define WIDGET_CELL_HEIGHT 34
void widget_cell(float x, float y, float width, const char* label, const char* value);
// The top screen's card while the selected item loads: a skeleton and "Loading...".
void widget_loading_card(float x1, float y1, float x2);

// ---- presses ----

// A finger (or a button) held on a target: it looks pressed while held, acts
// on release over it, and a long hold fills it in a circle from where it was
// pressed until the long press is due.
#define WIDGET_LONG_PRESS_DELAY 150   // ms before the fill shows (a tap never sees it).
#define WIDGET_LONG_PRESS_TIME 650    // ms until the long press.

typedef struct {
    int index;         // The target held, or -1.
    bool touch;        // By touch; else by a button.
    bool cancelled;    // Moved off or dragged: nothing on release.
    bool fired;        // The long press has run.
    float x, y;        // Where the fill grows from.
    u64 start;
} widget_press;

void widget_press_begin(widget_press* p, int index, bool touch, float x, float y);
void widget_press_end(widget_press* p);
// True for the target held and not cancelled.
bool widget_press_on(const widget_press* p, int index);
// 0..1 towards the long press.
float widget_press_progress(const widget_press* p);
// True once, when a long press becomes due.
bool widget_press_long_due(widget_press* p);
// The pressed look over a target drawn at x, y, w, h with corner `radius`;
// `ink` is the colour of what is on it (text). `fill` draws the long press fill.
void widget_press_draw(const widget_press* p, int index, float x, float y, float width, float height, float radius, u32 ink, bool fill);

// ---- held keys ----

// A direction pressed on a layer moves once, then again every 90 ms after 400 ms while held. Only a press made while
// the layer is open counts: one held since before does nothing.
typedef struct {
    u32 key;   // The key held since it was pressed here.
    u64 at;    // When it moves again.
} widget_repeat;

// True when `key` moves now; `fresh` says whether it is the press itself (a list may wrap round then, not while held).
bool widget_repeat_step(widget_repeat* r, u32 key, bool* fresh);

// ---- motion ----

// 0..1 from `start` over `duration` ms, easing out (fast, then settling).
float widget_ease(u64 start, u32 duration);

#define WIDGET_CROSSFADE_TIME 220
#define WIDGET_CROSSFADE_DISTANCE 8

// A card's contents changing (`progress` 0..1): `draw` runs for what arrives
// (leaving false) and, while `hasLeaving`, for what leaves (true).
void widget_crossfade(float progress, void (*draw)(void* context, bool leaving), void* context, bool hasLeaving);

// ---- storage ----

// One line with the medium's name and "X free of Y" over a bar of how full it
// is, `width` wide (about 22 px tall). The space is looked up every couple of
// seconds. Not drawn when it cannot be read.
void widget_storage(FS_SystemMediaType media, float x, float y, float width);

// ---- status ----

// The battery as the system reports it, looked up every couple of seconds:
// `percent` is -1 when only the 0..5 `level` is known.
void widget_battery_state(int* percent, u8* level, bool* charging);
// A battery drawn with its percentage inside, coloured by how much is left,
// and moving while it charges: lights like the animated
// background's come in by its terminal. Right-aligned at `right`; returns
// the width used.
float widget_battery(float right, float y, float height);
// Wi-Fi strength as three bars rising left to right. Returns the width used.
float widget_wifi(float x, float y, float height);
