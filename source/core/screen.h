#pragma once

typedef struct __sFILE FILE;

#define TOP_SCREEN_WIDTH 400
#define TOP_SCREEN_HEIGHT 240

#define BOTTOM_SCREEN_WIDTH 320
#define BOTTOM_SCREEN_HEIGHT 240

#define MAX_TEXTURES 1024
#define MAX_COLORS 32

#define COLOR_TEXT 0

void screen_init();
void screen_exit();
void screen_set_base_alpha(u8 alpha);
void screen_set_color(u32 id, u32 color);
u32 screen_get_color(u32 id);
u32 screen_allocate_free_texture();
void screen_load_texture_untiled(u32 id, void* data, u32 size, u32 width, u32 height, GPU_TEXCOLOR format, bool linearFilter);
void screen_load_texture_path(u32 id, const char* path, bool linearFilter);
void screen_load_texture_file(u32 id, FILE* fd, bool linearFilter);
void screen_load_texture_tiled(u32 id, void* data, u32 size, u32 width, u32 height, GPU_TEXCOLOR format, bool linearFilter);
void screen_unload_texture(u32 id);
void screen_get_texture_size(u32* width, u32* height, u32 id);
void screen_begin_frame();
void screen_end_frame();
void screen_select(gfxScreen_t screen);
// The top screen in 3D: one eye, whose drawings move `shift` pixels per unit
// of depth (screen_set_depth; 0 is the screen's plane).
void screen_select_eye(gfxScreen_t screen, gfx3dSide_t side, float shift);
// Draws `draw` (with the usual drawing calls, y down from the top left, no clipping) into a picture of its own instead
// of a screen and writes it to `rgba` (R G B A bytes, top row first). Between frames only (a view's update); `width`
// and `height` powers of two from 8 to 1024.
bool screen_render_offscreen(u32 width, u32 height, void (*draw)(void* data), void* data, u8* rgba);
// What a screen shows drawn into a picture of its own (core/ui/ui.c, with an animated background): begin, draw as on
// the screen (transparent where nothing is drawn), end; then each frame screen_cache_draw puts it on the screen.
bool screen_cache_begin(gfxScreen_t screen, gfx3dSide_t side, float shift);
void screen_cache_end();
bool screen_cache_ready(gfxScreen_t screen, gfx3dSide_t side);
void screen_cache_draw(gfxScreen_t screen, gfx3dSide_t side);
// The eye the top screen is being drawn for (GFX_LEFT too in 2D and on the bottom screen).
gfx3dSide_t screen_get_eye();
void screen_set_depth(float value);
float screen_get_depth();
// Moves and fades only text, icons and images drawn after it (not shapes);
// reset by screen_select.
void screen_set_content_motion(float dx, float dy, u8 alpha);
void screen_get_content_motion(float* dx, float* dy, u8* alpha);
// Leaves out shapes (fills, frames, circles) so only contents are drawn: for
// what a card held a moment ago, fading out over what it holds now.
void screen_set_shapes_hidden(bool hidden);
bool screen_get_shapes_hidden();
// Moves everything drawn after it (animations); reset by screen_select.
void screen_set_offset(float x, float y);
void screen_draw_texture(u32 id, float x, float y, float width, float height);
void screen_draw_texture_crop(u32 id, float x, float y, float width, float height);
// The Pixel theme's font on or off (the theme sets it); sizes then come from the text scale.
void screen_set_pixel_font(bool on);
// Draws Simplified Chinese from the font in hanfont.c instead of the system font (see tools/make_hanfont.py).
void screen_set_han_font(bool on);
// Every rounded rectangle drawn square (a theme without rounding sets it).
void screen_set_square_corners(bool on);
bool screen_get_pixel_font();
// The line's baseline and a character's advance for text drawn at `scale`.
float screen_get_font_baseline(float scale);
float screen_get_char_width(char c, float scale);
float screen_get_font_height(float scaleY);
void screen_get_string_size(float* width, float* height, const char* text, float scaleX, float scaleY);
void screen_get_string_size_wrap(float* width, float* height, const char* text, float scaleX, float scaleY, float wrapWidth);
// How many bytes of `text` go on its first line when it is wrapped at `maxWidth`, as screen_draw_text_wrap breaks it: at
// spaces, between Chinese and Japanese characters, and inside a word that has no room. At least one character (with any
// space after the line's last word); the end of the text or a newline ends the line too (the newline is counted).
size_t screen_fit_line(const char* text, float maxWidth, float scale);
void screen_draw_string(const char* text, float x, float y, float scaleX, float scaleY, u32 colorId, bool centerLines);
void screen_draw_string_wrap(const char* text, float x, float y, float scaleX, float scaleY, u32 colorId, bool centerLines, float wrapX);

// Shapes and text in any colour (0xAABBGGRR, like the colour IDs), for the
// themed widgets. All honour screen_set_base_alpha.
// Writes what the screen shows to a 24-bit BMP. Main thread, between frames.
bool screen_capture(gfxScreen_t screen, const char* path);
// The same in two steps: the screen as a BMP in memory (malloc'd, NULL on failure), then that to a file (freed).
u8* screen_capture_bmp(gfxScreen_t screen, u32* size);
bool screen_write_bmp(const char* path, u8* bmp, u32 size);
// The screen as RGB565, row by row from the top: `out` holds at least 400 * 240 values. False when there is no frame.
bool screen_capture_rgb565(gfxScreen_t screen, u16* out, u32* width, u32* height);

// Clips drawing to a rectangle of the current screen until screen_clear_clip.
void screen_set_clip(float x, float y, float width, float height);
void screen_clear_clip();
// Narrows the clip to a rectangle inside it for a moment; screen_restore_clip
// goes back to the one screen_set_clip set (or none).
void screen_clip_within(float x, float y, float width, float height);
void screen_restore_clip();
void screen_fill_rect(float x, float y, float width, float height, u32 color);
void screen_fill_round_rect(float x, float y, float width, float height, float radius, u32 color);
// A rounded rectangle filled with fillColor inside a `border` px edge of borderColor.
void screen_frame_round_rect(float x, float y, float width, float height, float radius, float border, u32 borderColor, u32 fillColor);
// Covers the four corners of a picture with `color` (what is behind it), rounded as a round rect of `radius` is.
void screen_round_corners(float x, float y, float width, float height, float radius, u32 color);
void screen_fill_circle(float cx, float cy, float radius, u32 color);
// Many circles and rectangles in one draw call (the animated background's particles): between begin and end they are
// gathered (with the current offset and 3D depth), and end draws them. Without the particles' shader, one by one.
void screen_batch_begin();
void screen_batch_circle(float cx, float cy, float radius, u32 color);
void screen_batch_rect(float x, float y, float width, float height, u32 color);
void screen_batch_end();
// An icon from romfs:/icons.png (icons.h), drawn in `size` px and tinted.
void screen_draw_icon(u32 icon, float x, float y, float size, u32 color);
void screen_draw_text(const char* text, float x, float y, float scale, u32 color);
void screen_draw_text_wrap(const char* text, float x, float y, float scale, u32 color, float wrapX);
void screen_draw_text_wrap_centered(const char* text, float x, float y, float scale, u32 color, float wrapX);