#include <math.h>
#include <errno.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>

#include <3ds.h>
#include <citro3d.h>

#include "error.h"
#include "icons.h"
#include "screen.h"
#include "uiprof.h"
#include "../libs/stb_image/stb_image.h"
#include "pixelfont.h"
#include "hanfont.h"

#include "default_shbin.h"

static bool c3d_initialized;

static bool shader_initialized;
static DVLB_s* dvlb;
static shaderProgram_s program;

static C3D_RenderTarget* target_top;
static C3D_RenderTarget* target_top_right;
static C3D_RenderTarget* target_bottom;

// Added to every quad: a translation (animations) and, on the top screen in
// 3D, the eye's shift for the current depth.
static float offset_x = 0;
static float offset_y = 0;
static float stereo_shift = 0;   // Pixels per unit of depth for this eye.
static float depth = 0;

// Moves and fades only text, icons and images (not shapes): a card's
// contents change while the card stays put.
static float content_dx = 0;
static float content_dy = 0;
static u8 content_alpha = 0xFF;
static bool shapes_hidden = false;   // Only the contents are drawn.
static C3D_Mtx projection_top;
static C3D_Mtx projection_bottom;
static u32 current_width = TOP_SCREEN_WIDTH;

static C3D_Tex* glyph_sheets;
static u32 glyph_count;
static float font_scale;

// The Pixel theme's own font (pixelfont.c): fixed sizes picked from the text scale. What it lacks
// (the button glyphs) comes from the system font, sized to match.
static bool pixel_font_on = false;
static u32 pixel_atlas = 0;

// The font of Simplified Chinese (hanfont.c): one size scaled like the system font's, in place of it for
// the characters it holds, because the console's own font may not have them. Its texture is loaded when
// first drawn and freed when the language changes.
static bool han_font_on = false;
static bool han_loaded = false;
static u32 han_atlas = 0;

static u8 base_alpha = 0xFF;

static u32 color_config[MAX_COLORS] = {0xFF000000};

static struct {
    bool allocated;
    C3D_Tex tex;
    u32 width;
    u32 height;
} textures[MAX_TEXTURES];

// White masks the shapes are tinted from, and the icon atlas.
#define SHAPE_CIRCLE_SIZE 128
static u32 shape_circle = 0;
static u32 shape_corner = 0;   // The disc turned inside out: what a rounded corner leaves out of a square.
// Icon atlases, one per cell size: an icon is drawn from the one closest to
// its size, at whole pixels when the sizes match.
static u32 shape_icons16 = 0;
static u32 shape_icons32 = 0;

// ---- the quads, gathered ----

// Everything on the screens is a quad: a glyph, an icon, a piece of a card. Drawn one by one each costs the CPU a round of
// GPU state and a draw call (an Old 2DS: ~25 us, and a list is 700-1500 of them). So they are gathered, each vertex with its
// colour, and one draw call draws all those in a row that share a texture. What changes the GPU's state (texture, target,
// scissor, blending) draws first what is waiting: the order on the screen is the order of the calls.
typedef struct {
    float x;
    float y;
    float z;
    float u;
    float v;
    u32 color;   // 0xAABBGGRR: R, G, B, A in memory, as the shader reads them.
} quad_vertex;

//
// None of it touches the GPU at once: a frame is written down (its quads and, in order, what to do with them) while the GPU
// still draws the one before, and handed over in screen_end_frame. Waiting for the GPU first and then drawing took an Old
// 2DS the sum of both (~15 + 11 ms), so two screen refreshes a frame.
#define MAX_QUADS 5120   // In a frame, both screens and eyes. Two frames' vertices: their indices fit in 16 bits.
#define MAX_STEPS 4096
static quad_vertex* quad_vertices = NULL;   // Linear memory: the GPU reads it when the frame is drawn.
static u16* quad_indices = NULL;            // Two triangles a quad, in the order they are drawn: written in screen_play.
static u32 quad_first = 0;                  // Where this frame's begin: 0 or MAX_QUADS, in turns.
static u32 quad_used = 0;
static u32 quad_start = 0;                  // The first one not in a step yet.
static C3D_Tex* quad_tex = NULL;            // Those: their texture and whether it is only a mask for the colour.
static bool quad_tint = false;

// For the next quads.
static C3D_Tex* draw_tex = NULL;
static bool draw_tint = false;
static u32 draw_color = 0xFFFFFFFF;

typedef struct {
    float x1, y1, x2, y2;
} quad_box;

static quad_box quad_bounds;                // Of those not in a step yet.

typedef enum {
    STEP_QUADS,
    STEP_TARGET,       // Cleared and drawn on from here.
    STEP_PROJECTION,
    STEP_SCISSOR,
    STEP_BLEND
} step_kind;

typedef struct {
    step_kind kind;
    union {
        struct {
            C3D_Tex* tex;
            u16 start;
            u16 count;
            u16 next;        // More quads of the same texture, drawn right after these: a step's number; 0, none.
            u16 last;        // The last of that chain (in its first step).
            bool tint;
            bool head;       // Not chained to another.
            quad_box box;
            quad_box all;    // The whole chain's (in its first step).
        } quads;
        C3D_RenderTarget* target;
        const C3D_Mtx* projection;   // Kept until the frame is handed over: only static ones.
        struct {
            u16 mode;
            u16 box[4];
        } scissor;
        struct {
            u16 color;
            u16 alpha;
        } blend;
    };
} draw_step;

static draw_step steps[MAX_STEPS];
static u32 step_count = 1;   // The first is not used: 0 is "none".

// The steps with quads since the last one of another kind, in the order they are drawn, without those chained to another.
static u16 heads[MAX_STEPS];
static u32 head_count = 0;
#define HEADS_BACK 32   // How far back a texture is looked for.

static draw_step* screen_step(step_kind kind) {
    static draw_step spare;
    draw_step* step = step_count < MAX_STEPS ? &steps[step_count++] : &spare;
    step->kind = kind;
    return step;
}

static bool screen_boxes_touch(const quad_box* a, const quad_box* b) {
    return a->x1 < b->x2 && b->x1 < a->x2 && a->y1 < b->y2 && b->y1 < a->y2;
}

static void screen_box_add(quad_box* box, const quad_box* other) {
    box->x1 = other->x1 < box->x1 ? other->x1 : box->x1;
    box->y1 = other->y1 < box->y1 ? other->y1 : box->y1;
    box->x2 = other->x2 > box->x2 ? other->x2 : box->x2;
    box->y2 = other->y2 > box->y2 ? other->y2 : box->y2;
}

static bool screen_chain_touches(const draw_step* head, const quad_box* box) {
    if(!screen_boxes_touch(&head->quads.all, box)) {
        return false;
    }

    for(const draw_step* step = head; ; step = &steps[step->quads.next]) {
        if(screen_boxes_touch(&step->quads.box, box)) {
            return true;
        }

        if(step->quads.next == 0) {
            return false;
        }
    }
}

// The quads waiting become a step. A list draws tile after tile, each with its frame, its icon and its text: a call for
// each piece. So they join earlier quads of the same texture when nothing drawn since then is under them: all the frames
// in one call, then all the icons...
static void screen_flush() {
    if(quad_used == quad_start || step_count == MAX_STEPS) {
        return;
    }

    u16 id = (u16) step_count;
    draw_step* step = screen_step(STEP_QUADS);
    step->quads.tex = quad_tex;
    step->quads.tint = quad_tint;
    step->quads.start = (u16) quad_start;
    step->quads.count = (u16) (quad_used - quad_start);
    step->quads.next = 0;
    step->quads.head = false;
    step->quads.last = id;
    step->quads.box = quad_bounds;
    step->quads.all = quad_bounds;
    quad_start = quad_used;

    for(u32 back = 0; back < head_count && back < HEADS_BACK; back++) {
        draw_step* head = &steps[heads[head_count - 1 - back]];
        if(head->quads.tex == quad_tex && head->quads.tint == quad_tint) {
            steps[head->quads.last].quads.next = id;
            head->quads.last = id;
            screen_box_add(&head->quads.all, &quad_bounds);
            return;
        }

        if(screen_chain_touches(head, &quad_bounds)) {
            break;
        }
    }

    heads[head_count++] = id;
    UIPROF_HIT(UIPROF_DRAW);
}

static void screen_close_heads() {
    for(u32 i = 0; i < head_count; i++) {
        steps[heads[i]].quads.head = true;
    }

    head_count = 0;
}

// A step of another kind: what comes after it stays after it.
static draw_step* screen_state_step(step_kind kind) {
    screen_flush();
    screen_close_heads();
    return screen_step(kind);
}

static void screen_quads_begin() {
    quad_first = quad_first == 0 ? MAX_QUADS : 0;
    quad_used = quad_first;
    quad_start = quad_first;
    step_count = 1;
    head_count = 0;
}

static void screen_play_quads(const draw_step* step, u16** indices) {
    // Freed since it was drawn with.
    if(step->quads.tex->data == NULL) {
        return;
    }

    GPU_TEVSRC color = step->quads.tint ? GPU_PRIMARY_COLOR : GPU_TEXTURE0;
    C3D_TexEnv* env = C3D_GetTexEnv(0);
    C3D_TexEnvInit(env);
    C3D_TexEnvSrc(env, C3D_RGB, color, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_RGB, GPU_REPLACE);
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEXTURE0, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_MODULATE);
    C3D_TexBind(0, step->quads.tex);

    u16* first = *indices;
    u16* out = first;
    for(const draw_step* part = step; ; part = &steps[part->quads.next]) {
        u32 vertex = part->quads.start * 4;
        for(u32 i = 0; i < part->quads.count; i++, vertex += 4, out += 6) {
            out[0] = (u16) vertex;
            out[1] = (u16) (vertex + 2);
            out[2] = (u16) (vertex + 1);
            out[3] = (u16) (vertex + 1);
            out[4] = (u16) (vertex + 2);
            out[5] = (u16) (vertex + 3);
        }

        if(part->quads.next == 0) {
            break;
        }
    }

    *indices = out;
    C3D_DrawElements(GPU_TRIANGLES, out - first, C3D_UNSIGNED_SHORT, first);
}

// What was written down, given to the GPU: between C3D_FrameBegin and C3D_FrameEnd.
static void screen_play() {
    int projection = shaderInstanceGetUniformLocation(program.vertexShader, "projection");
    u16* first = &quad_indices[quad_first * 6];
    u16* indices = first;
    for(u32 i = 1; i < step_count; i++) {
        const draw_step* step = &steps[i];
        switch(step->kind) {
            case STEP_QUADS:
                if(step->quads.head) {
                    screen_play_quads(step, &indices);
                }
                break;
            case STEP_TARGET:
                C3D_RenderTargetClear(step->target, C3D_CLEAR_ALL, 0, 0);
                C3D_FrameDrawOn(step->target);
                break;
            case STEP_PROJECTION:
                C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, projection, step->projection);
                break;
            case STEP_SCISSOR:
                C3D_SetScissor((GPU_SCISSORMODE) step->scissor.mode, step->scissor.box[0], step->scissor.box[1], step->scissor.box[2], step->scissor.box[3]);
                break;
            case STEP_BLEND:
                C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, (GPU_BLENDFACTOR) step->blend.color, GPU_ONE_MINUS_SRC_ALPHA,
                               (GPU_BLENDFACTOR) step->blend.alpha, GPU_ONE_MINUS_SRC_ALPHA);
                break;
        }
    }

    GSPGPU_FlushDataCache(first, (indices - first) * sizeof(u16));
}

// A texture let go may still be in the frame the GPU is drawing: its memory is freed once that frame is done.
#define MAX_DISCARDED 512
static C3D_Tex discarded[MAX_DISCARDED];
static u32 discarded_count = 0;
static LightLock discarded_lock = 1;   // Tasks load and let go of textures too. 1: unlocked, as LightLock_Init leaves it.

static void screen_discard_texture(C3D_Tex* tex) {
    if(tex->data == NULL) {
        return;
    }

    LightLock_Lock(&discarded_lock);
    bool kept = discarded_count < MAX_DISCARDED;
    if(kept) {
        discarded[discarded_count++] = *tex;
    }
    LightLock_Unlock(&discarded_lock);

    // Hundreds in one frame: at worst a wrong picture for a frame, rather than memory never freed.
    if(!kept) {
        C3D_TexDelete(tex);
    }

    tex->data = NULL;
}

// Only while the GPU has nothing to draw.
static void screen_free_discarded() {
    LightLock_Lock(&discarded_lock);
    for(u32 i = 0; i < discarded_count; i++) {
        C3D_TexDelete(&discarded[i]);
    }

    discarded_count = 0;
    LightLock_Unlock(&discarded_lock);
}

// Hands the frame over; false when the GPU takes none.
static bool screen_submit(bool sync) {
    screen_flush();
    screen_close_heads();
    GSPGPU_FlushDataCache(&quad_vertices[quad_first * 4], (quad_used - quad_first) * 4 * sizeof(quad_vertex));
    UIPROF_START(beginStart);
    bool begun = C3D_FrameBegin(sync ? C3D_FRAME_SYNCDRAW : 0);
    UIPROF_STOP(beginStart, UIPROF_BEGIN);
    if(begun) {
        screen_free_discarded();
        screen_play();
        C3D_FrameEnd(0);
    }

    return begun;
}

static void screen_bind(C3D_Tex* tex) {
    draw_tex = tex;
}

// How the next quads are drawn: the texture as a mask for the colour, or with its own colours and the colour's alpha.
static void screen_set_tint(u32 color, bool tint) {
    draw_color = color;
    draw_tint = tint;
}

static void screen_target(C3D_RenderTarget* target) {
    screen_state_step(STEP_TARGET)->target = target;
}

static void screen_projection(const C3D_Mtx* projection) {
    screen_state_step(STEP_PROJECTION)->projection = projection;
}

static void screen_scissor(GPU_SCISSORMODE mode, u32 left, u32 top, u32 right, u32 bottom) {
    static u32 last[5] = {0};
    u32 wanted[5] = {mode, left, top, right, bottom};
    if(memcmp(last, wanted, sizeof(last)) != 0) {
        memcpy(last, wanted, sizeof(last));
        draw_step* step = screen_state_step(STEP_SCISSOR);
        step->scissor.mode = (u16) mode;
        for(u32 i = 0; i < 4; i++) {
            step->scissor.box[i] = (u16) wanted[i + 1];
        }
    }
}

static void screen_alpha_blend(GPU_BLENDFACTOR srcColor, GPU_BLENDFACTOR srcAlpha) {
    draw_step* step = screen_state_step(STEP_BLEND);
    step->blend.color = (u16) srcColor;
    step->blend.alpha = (u16) srcAlpha;
}

static void screen_init_shapes();

void screen_init() {
    if(!C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 4)) {
        error_panic("Failed to initialize the GPU.");
        return;
    }

    c3d_initialized = true;

    u32 displayFlags = GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) | GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8) | GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);

    target_top = C3D_RenderTargetCreate(TOP_SCREEN_HEIGHT, TOP_SCREEN_WIDTH, GPU_RB_RGB8, 0);
    if(target_top == NULL) {
        error_panic("Failed to initialize the top screen target.");
        return;
    }

    C3D_RenderTargetSetOutput(target_top, GFX_TOP, GFX_LEFT, displayFlags);

    target_top_right = C3D_RenderTargetCreate(TOP_SCREEN_HEIGHT, TOP_SCREEN_WIDTH, GPU_RB_RGB8, 0);
    if(target_top_right == NULL) {
        error_panic("Failed to initialize the top screen's right eye target.");
        return;
    }

    C3D_RenderTargetSetOutput(target_top_right, GFX_TOP, GFX_RIGHT, displayFlags);

    target_bottom = C3D_RenderTargetCreate(BOTTOM_SCREEN_HEIGHT, BOTTOM_SCREEN_WIDTH, GPU_RB_RGB8, 0);
    if(target_bottom == NULL) {
        error_panic("Failed to initialize the bottom screen target.");
        return;
    }

    C3D_RenderTargetSetOutput(target_bottom, GFX_BOTTOM, GFX_LEFT, displayFlags);

    Mtx_OrthoTilt(&projection_top, 0.0, TOP_SCREEN_WIDTH, TOP_SCREEN_HEIGHT, 0.0, 0.0, 1.0, true);
    Mtx_OrthoTilt(&projection_bottom, 0.0, BOTTOM_SCREEN_WIDTH, BOTTOM_SCREEN_HEIGHT, 0.0, 0.0, 1.0, true);

    dvlb = DVLB_ParseFile((u32*) default_shbin, default_shbin_len);
    if(dvlb == NULL) {
        error_panic("Failed to parse shader.");
        return;
    }

    Result progInitRes = shaderProgramInit(&program);
    if(R_FAILED(progInitRes)) {
        error_panic("Failed to initialize shader program: 0x%08lX", progInitRes);
        return;
    }

    shader_initialized = true;

    Result progSetVshRes = shaderProgramSetVsh(&program, &dvlb->DVLE[0]);
    if(R_FAILED(progSetVshRes)) {
        error_panic("Failed to set up vertex shader: 0x%08lX", progInitRes);
        return;
    }

    C3D_BindProgram(&program);

    quad_vertices = (quad_vertex*) linearAlloc(2 * MAX_QUADS * 4 * sizeof(quad_vertex));
    quad_indices = (u16*) linearAlloc(2 * MAX_QUADS * 6 * sizeof(u16));
    if(quad_vertices == NULL || quad_indices == NULL) {
        error_panic("Failed to allocate the quads' memory.");
        return;
    }

    C3D_AttrInfo* attrInfo = C3D_GetAttrInfo();
    if(attrInfo == NULL) {
        error_panic("Failed to retrieve attribute info.");
        return;
    }

    AttrInfo_Init(attrInfo);
    AttrInfo_AddLoader(attrInfo, 0, GPU_FLOAT, 3);
    AttrInfo_AddLoader(attrInfo, 1, GPU_FLOAT, 2);
    AttrInfo_AddLoader(attrInfo, 2, GPU_UNSIGNED_BYTE, 4);

    C3D_BufInfo* bufInfo = C3D_GetBufInfo();
    BufInfo_Init(bufInfo);
    BufInfo_Add(bufInfo, quad_vertices, sizeof(quad_vertex), 3, 0x210);
    C3D_CullFace(GPU_CULL_NONE);

    C3D_DepthTest(true, GPU_GEQUAL, GPU_WRITE_ALL);

    Result fontMapRes = fontEnsureMapped();
    if(R_FAILED(fontMapRes)) {
        error_panic("Failed to map system font: 0x%08lX", fontMapRes);
        return;
    }

    TGLP_s* glyphInfo = fontGetGlyphInfo(NULL);

    glyph_count = glyphInfo->nSheets;
    glyph_sheets = calloc(glyph_count, sizeof(C3D_Tex));
    if(glyph_sheets == NULL) {
        error_panic("Failed to allocate font glyph texture data.");
        return;
    }

    for(int i = 0; i < glyph_count; i++) {
        C3D_Tex* tex = &glyph_sheets[i];
        tex->data = fontGetGlyphSheetTex(NULL, i);
        tex->fmt = (GPU_TEXCOLOR) glyphInfo->sheetFmt;
        tex->size = glyphInfo->sheetSize;
        tex->width = glyphInfo->sheetWidth;
        tex->height = glyphInfo->sheetHeight;
        tex->param = GPU_TEXTURE_MAG_FILTER(GPU_LINEAR) | GPU_TEXTURE_MIN_FILTER(GPU_LINEAR) | GPU_TEXTURE_WRAP_S(GPU_CLAMP_TO_EDGE) | GPU_TEXTURE_WRAP_T(GPU_CLAMP_TO_EDGE);
    }

    font_scale = 30.0f / glyphInfo->cellHeight; // 30 is cellHeight in J machines

    screen_init_shapes();
}

static void screen_cache_free();

void screen_exit() {
    screen_cache_free();
    for(u32 id = 0; id < MAX_TEXTURES; id++) {
        screen_unload_texture(id);
    }

    if(glyph_sheets != NULL) {
        free(glyph_sheets);
        glyph_sheets = NULL;
    }

    if(shader_initialized) {
        shaderProgramFree(&program);
        shader_initialized = false;
    }

    linearFree(quad_vertices);
    quad_vertices = NULL;
    linearFree(quad_indices);
    quad_indices = NULL;

    if(dvlb != NULL) {
        DVLB_Free(dvlb);
        dvlb = NULL;
    }

    if(target_top != NULL) {
        C3D_RenderTargetDelete(target_top);
        if(target_top_right != NULL) {
            C3D_RenderTargetDelete(target_top_right);
            target_top_right = NULL;
        }

        target_top = NULL;
    }

    if(target_bottom != NULL) {
        C3D_RenderTargetDelete(target_bottom);
        target_bottom = NULL;
    }

    if(c3d_initialized) {
        C3D_Fini();
        c3d_initialized = false;
    }
}

void screen_set_base_alpha(u8 alpha) {
    base_alpha = alpha;
}

void screen_set_color(u32 id, u32 color) {
    if(id >= MAX_COLORS) {
        error_panic("Attempted to draw string with invalid color ID \"%lu\".", id);
        return;
    }

    color_config[id] = color;
}

u32 screen_get_color(u32 id) {
    return id < MAX_COLORS ? color_config[id] : color_config[COLOR_TEXT];
}

static u32 screen_next_pow_2(u32 i) {
    i--;
    i |= i >> 1;
    i |= i >> 2;
    i |= i >> 4;
    i |= i >> 8;
    i |= i >> 16;
    i++;

    return i;
}

u32 screen_allocate_free_texture() {
    u32 id = 0;
    for(u32 i = 1; i < MAX_TEXTURES; i++) {
        if(!textures[i].allocated) {
            textures[i].allocated = true;

            id = i;
            break;
        }
    }

    if(id == 0) {
        error_panic("Out of free textures.");
        return 0;
    }

    return id;
}

static void screen_prepare_texture(u32* pow2WidthOut, u32* pow2HeightOut, u32 id, u32 width, u32 height, GPU_TEXCOLOR format, bool linearFilter) {
    if(id >= MAX_TEXTURES) {
        error_panic("Attempted to prepare invalid texture ID \"%lu\".", id);
        return;
    }

    u32 pow2Width = screen_next_pow_2(width);
    if(pow2Width < 64) {
        pow2Width = 64;
    }

    u32 pow2Height = screen_next_pow_2(height);
    if(pow2Height < 64) {
        pow2Height = 64;
    }

    if(textures[id].tex.data != NULL && (textures[id].tex.width != pow2Width || textures[id].tex.height != pow2Height || textures[id].tex.fmt != format)) {
        screen_discard_texture(&textures[id].tex);
    }

    if(textures[id].tex.data == NULL && !C3D_TexInit(&textures[id].tex, (u16) pow2Width, (u16) pow2Height, format)) {
        error_panic("Failed to initialize texture with ID \"%lu\".", id);
        return;
    }

    // Linear both ways: shrinking with nearest drops whole rows of texels
    // (thin lines in icons and title icons vanish).
    C3D_TexSetFilter(&textures[id].tex, linearFilter ? GPU_LINEAR : GPU_NEAREST, linearFilter ? GPU_LINEAR : GPU_NEAREST);

    textures[id].allocated = true;
    textures[id].width = width;
    textures[id].height = height;

    if(pow2WidthOut != NULL) {
        *pow2WidthOut = pow2Width;
    }

    if(pow2HeightOut != NULL) {
        *pow2HeightOut = pow2Height;
    }
}

void screen_load_texture_tiled(u32 id, void* data, u32 size, u32 width, u32 height, GPU_TEXCOLOR format, bool linearFilter) {
    u32 pow2Width = 0;
    u32 pow2Height = 0;
    screen_prepare_texture(&pow2Width, &pow2Height, id, width, height, format, linearFilter);

    if(width != pow2Width || height != pow2Height) {
        u32 pixelSize = size / width / height;

        memset(textures[id].tex.data, 0, textures[id].tex.size);
        for(u32 y = 0; y < height; y += 8) {
            u32 dstPos = y * pow2Width * pixelSize;
            u32 srcPos = y * width * pixelSize;

            memcpy(&((u8*) textures[id].tex.data)[dstPos], &((u8*) data)[srcPos], width * 8 * pixelSize);
        }
    } else {
        memcpy(textures[id].tex.data, data, textures[id].tex.size);
    }

    C3D_TexFlush(&textures[id].tex);
}

void screen_load_texture_untiled(u32 id, void* data, u32 size, u32 width, u32 height, GPU_TEXCOLOR format, bool linearFilter) {
    u32 pow2Width = 0;
    u32 pow2Height = 0;
    screen_prepare_texture(&pow2Width, &pow2Height, id, width, height, format, linearFilter);

    u32 pixelSize = size / width / height;

    memset(textures[id].tex.data, 0, textures[id].tex.size);
    for(u32 x = 0; x < width; x++) {
        for(u32 y = 0; y < height; y++) {
            u32 dstPos = ((((y >> 3) * (pow2Width >> 3) + (x >> 3)) << 6) + ((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3))) * pixelSize;
            u32 srcPos = (y * width + x) * pixelSize;

            memcpy(&((u8*) textures[id].tex.data)[dstPos], &((u8*) data)[srcPos], pixelSize);
        }
    }

    C3D_TexFlush(&textures[id].tex);
}

void screen_load_texture_path(u32 id, const char* path, bool linearFilter) {
    if(id >= MAX_TEXTURES) {
        error_panic("Attempted to load path \"%s\" to invalid texture ID \"%lu\".", path, id);
        return;
    }

    FILE* fd = fopen(path, "rb");
    if(fd == NULL) {
        error_panic("Failed to load PNG file \"%s\": %s", path, strerror(errno));
        return;
    }

    screen_load_texture_file(id, fd, linearFilter);

    fclose(fd);
}

void screen_load_texture_file(u32 id, FILE* fd, bool linearFilter) {
    if(id >= MAX_TEXTURES) {
        error_panic("Attempted to load file to invalid texture ID \"%lu\".", id);
        return;
    }

    int width;
    int height;
    int depth;
    u8* image = stbi_load_from_file(fd, &width, &height, &depth, STBI_rgb_alpha);

    if(image == NULL) {
        error_panic("Failed to load PNG file to texture ID \"%lu\".", id);
        return;
    }

    for(u32 x = 0; x < width; x++) {
        for(u32 y = 0; y < height; y++) {
            u32 pos = (y * width + x) * 4;

            u8 c1 = image[pos + 0];
            u8 c2 = image[pos + 1];
            u8 c3 = image[pos + 2];
            u8 c4 = image[pos + 3];

            image[pos + 0] = c4;
            image[pos + 1] = c3;
            image[pos + 2] = c2;
            image[pos + 3] = c1;
        }
    }

    screen_load_texture_untiled(id, image, (u32) (width * height * 4), (u32) width, (u32) height, GPU_RGBA8, linearFilter);

    free(image);
}

void screen_unload_texture(u32 id) {
    if(id >= MAX_TEXTURES) {
        error_panic("Attempted to unload invalid texture ID \"%lu\".", id);
        return;
    }

    screen_discard_texture(&textures[id].tex);

    textures[id].allocated = false;
    textures[id].width = 0;
    textures[id].height = 0;
}

void screen_get_texture_size(u32* width, u32* height, u32 id) {
    if(id >= MAX_TEXTURES) {
        error_panic("Attempted to get size of invalid texture ID \"%lu\".", id);
        return;
    }

    if(width) {
        *width = textures[id].width;
    }

    if(height) {
        *height = textures[id].height;
    }
}

void screen_begin_frame() {
    screen_quads_begin();
}

void screen_end_frame() {
    // At most one frame a refresh of the screen: waits for one only when none has passed since the last frame.
    static u32 last = 0;
    if(!screen_submit(C3D_FrameCounter(0) == last)) {
        error_panic("Failed to begin frame.");
        return;
    }

    last = C3D_FrameCounter(0);
}

void screen_select(gfxScreen_t screen) {
    screen_select_eye(screen, GFX_LEFT, 0);
}

static gfx3dSide_t current_eye = GFX_LEFT;

gfx3dSide_t screen_get_eye() {
    return current_eye;
}

void screen_select_eye(gfxScreen_t screen, gfx3dSide_t side, float shift) {
    current_eye = screen == GFX_TOP ? side : GFX_LEFT;
    C3D_RenderTarget* target = screen == GFX_TOP ? (side == GFX_RIGHT ? target_top_right : target_top) : target_bottom;
    current_width = screen == GFX_TOP ? TOP_SCREEN_WIDTH : BOTTOM_SCREEN_WIDTH;
    stereo_shift = screen == GFX_TOP ? shift : 0;
    depth = 0;
    offset_x = 0;
    offset_y = 0;
    content_dx = 0;
    content_dy = 0;
    content_alpha = 0xFF;
    shapes_hidden = false;
    screen_clear_clip();

    screen_target(target);
    screen_projection(screen == GFX_TOP ? &projection_top : &projection_bottom);
}

static void screen_draw_quad(float x1, float y1, float x2, float y2, float left, float bottom, float right, float top);

// ---- what a screen shows, kept as a picture (an animated background redraws only itself) ----

// With an animated background the top screen changes every frame, but what is drawn over it (cards, text, the bars)
// rarely does, and drawing it is what costs: every glyph, icon and corner is a quad the CPU sends. So it is drawn into a
// texture when it changes (transparent where the background shows), and each frame only the background, the particles
// and that one texture are drawn. One for each eye of the top screen (each has its own 3D shift) and one for the bottom.
#define CACHE_WIDTH 512
#define CACHE_HEIGHT 256
#define CACHE_SLOTS 3

static C3D_Tex cache_tex[CACHE_SLOTS];
static C3D_RenderTarget* cache_target[CACHE_SLOTS];
static bool cache_drawing = false;   // Drawing into a cache: its projection and scissor are not the screens'.

static u32 screen_cache_slot(gfxScreen_t screen, gfx3dSide_t side) {
    return screen == GFX_BOTTOM ? 2 : side == GFX_RIGHT ? 1 : 0;
}

static void screen_cache_free() {
    for(u32 i = 0; i < CACHE_SLOTS; i++) {
        if(cache_target[i] != NULL) {
            C3D_RenderTargetDelete(cache_target[i]);
            cache_target[i] = NULL;
            C3D_TexDelete(&cache_tex[i]);
        }
    }
}

bool screen_cache_begin(gfxScreen_t screen, gfx3dSide_t side, float shift) {
    u32 slot = screen_cache_slot(screen, side);
    if(cache_target[slot] == NULL) {
        if(!C3D_TexInitVRAM(&cache_tex[slot], CACHE_WIDTH, CACHE_HEIGHT, GPU_RGBA8)) {
            return false;
        }

        C3D_TexSetFilter(&cache_tex[slot], GPU_NEAREST, GPU_NEAREST);
        cache_target[slot] = C3D_RenderTargetCreateFromTex(&cache_tex[slot], GPU_TEXFACE_2D, 0, -1);
        if(cache_target[slot] == NULL) {
            C3D_TexDelete(&cache_tex[slot]);
            return false;
        }
    }

    current_eye = screen == GFX_TOP ? side : GFX_LEFT;
    current_width = screen == GFX_TOP ? TOP_SCREEN_WIDTH : BOTTOM_SCREEN_WIDTH;
    stereo_shift = screen == GFX_TOP ? shift : 0;
    depth = 0;
    offset_x = 0;
    offset_y = 0;
    content_dx = 0;
    content_dy = 0;
    content_alpha = 0xFF;
    shapes_hidden = false;
    cache_drawing = true;
    screen_clear_clip();

    screen_target(cache_target[slot]);

    // The picture's top row first, as screen_render_offscreen draws.
    static C3D_Mtx projection;
    Mtx_Ortho(&projection, 0.0f, (float) CACHE_WIDTH, (float) CACHE_HEIGHT, 0.0f, 1.0f, -1.0f, true);
    screen_projection(&projection);

    // Colours premultiplied by their alpha, and the alpha added up: drawn over the background later, the picture then
    // looks as if it had been drawn straight on it.
    screen_alpha_blend(GPU_SRC_ALPHA, GPU_ONE);
    return true;
}

void screen_cache_end() {
    cache_drawing = false;
    screen_clear_clip();
    screen_alpha_blend(GPU_SRC_ALPHA, GPU_SRC_ALPHA);
}

bool screen_cache_ready(gfxScreen_t screen, gfx3dSide_t side) {
    return cache_target[screen_cache_slot(screen, side)] != NULL;
}

void screen_cache_draw(gfxScreen_t screen, gfx3dSide_t side) {
    u32 slot = screen_cache_slot(screen, side);
    if(cache_target[slot] == NULL) {
        return;
    }

    float width = screen == GFX_TOP ? TOP_SCREEN_WIDTH : BOTTOM_SCREEN_WIDTH;
    float savedDepth = depth;
    float savedX = offset_x;
    float savedY = offset_y;
    depth = 0;
    offset_x = 0;
    offset_y = 0;
    screen_alpha_blend(GPU_ONE, GPU_ONE);
    screen_set_tint(0xFFFFFFFF, false);
    screen_bind(&cache_tex[slot]);
    screen_draw_quad(0, 0, width, 240, 0, 1.0f - 240.0f / CACHE_HEIGHT, width / CACHE_WIDTH, 1.0f);
    screen_alpha_blend(GPU_SRC_ALPHA, GPU_SRC_ALPHA);
    depth = savedDepth;
    offset_x = savedX;
    offset_y = savedY;
}

bool screen_render_offscreen(u32 width, u32 height, void (*draw)(void* data), void* data, u8* rgba) {
    // The GPU draws only into VRAM; the picture is copied out to memory the CPU reads.
    C3D_Tex tex;
    if(!C3D_TexInitVRAM(&tex, (u16) width, (u16) height, GPU_RGBA8)) {
        return false;
    }

    u8* copy = (u8*) linearAlloc(tex.size);
    C3D_RenderTarget* target = copy != NULL ? C3D_RenderTargetCreateFromTex(&tex, GPU_TEXFACE_2D, 0, -1) : NULL;
    if(target == NULL) {
        linearFree(copy);
        C3D_TexDelete(&tex);
        return false;
    }

    screen_quads_begin();
    current_eye = GFX_LEFT;
    current_width = width;
    stereo_shift = 0;
    depth = 0;
    offset_x = 0;
    offset_y = 0;
    content_dx = 0;
    content_dy = 0;
    content_alpha = 0xFF;
    shapes_hidden = false;
    screen_clear_clip();
    screen_target(target);

    static C3D_Mtx projection;
    Mtx_Ortho(&projection, 0.0f, (float) width, (float) height, 0.0f, 1.0f, -1.0f, true);
    screen_projection(&projection);
    draw(data);
    bool drawn = screen_submit(true);
    // Waits for the GPU to finish it.
    if(drawn && C3D_FrameBegin(C3D_FRAME_SYNCDRAW)) {
        C3D_FrameEnd(0);
    }

    if(drawn) {
        GSPGPU_InvalidateDataCache(copy, tex.size);
        // Twice: the wait inside ends at once if a transfer of an earlier frame left its signal behind, and the picture's
        // first pixels were read before they were there. The second wait can only end with the first copy done.
        for(u32 i = 0; i < 2; i++) {
            C3D_SyncTextureCopy((u32*) tex.data, 0, (u32*) copy, 0, tex.size, 8);
        }

        GSPGPU_InvalidateDataCache(copy, tex.size);

        // 8x8 tiles in Morton order, the picture's top row first (with this projection). Texels are A, B, G, R.
        const u8* src = copy;
        for(u32 y = 0; y < height; y++) {
            u32 row = y;
            for(u32 x = 0; x < width; x++) {
                u32 morton = 0;
                for(u32 bit = 0; bit < 3; bit++) {
                    morton |= ((x >> bit) & 1) << (bit * 2);
                    morton |= ((row >> bit) & 1) << (bit * 2 + 1);
                }

                const u8* texel = src + (((row / 8) * (width / 8) + x / 8) * 64 + morton) * 4;
                u8* out = rgba + (y * width + x) * 4;
                out[0] = texel[3];
                out[1] = texel[2];
                out[2] = texel[1];
                out[3] = texel[0];
            }
        }
    }

    C3D_RenderTargetDelete(target);
    C3D_TexDelete(&tex);
    linearFree(copy);
    current_width = TOP_SCREEN_WIDTH;
    return drawn;
}

void screen_set_offset(float x, float y) {
    offset_x = x;
    offset_y = y;
}

void screen_set_content_motion(float dx, float dy, u8 alpha) {
    content_dx = dx;
    content_dy = dy;
    content_alpha = alpha;
}

void screen_get_content_motion(float* dx, float* dy, u8* alpha) {
    *dx = content_dx;
    *dy = content_dy;
    *alpha = content_alpha;
}

void screen_set_shapes_hidden(bool hidden) {
    shapes_hidden = hidden;
}

bool screen_get_shapes_hidden() {
    return shapes_hidden;
}

void screen_set_depth(float value) {
    depth = value;
}

float screen_get_depth() {
    return depth;
}

static void screen_draw_quad(float x1, float y1, float x2, float y2, float left, float bottom, float right, float top) {
    // Whole pixels per eye: a fractional shift blends edges differently in
    // each eye, and thin lines show in one and fade in the other.
    float dx = offset_x + roundf(depth * stereo_shift);
    x1 += dx;
    x2 += dx;
    y1 += offset_y;
    y2 += offset_y;

    if(quad_used == quad_first + MAX_QUADS) {
        return;
    }

    if(quad_used != quad_start && (draw_tex != quad_tex || draw_tint != quad_tint)) {
        screen_flush();
    }

    UIPROF_HIT(UIPROF_QUAD);
    quad_box box = {x1, y1, x2, y2};
    if(quad_used == quad_start) {
        quad_bounds = box;
    } else {
        screen_box_add(&quad_bounds, &box);
    }

    quad_tex = draw_tex;
    quad_tint = draw_tint;
    quad_vertex* v = &quad_vertices[quad_used++ * 4];
    v[0] = (quad_vertex) {x1, y1, 0.5f, left, top, draw_color};
    v[1] = (quad_vertex) {x2, y1, 0.5f, right, top, draw_color};
    v[2] = (quad_vertex) {x1, y2, 0.5f, left, bottom, draw_color};
    v[3] = (quad_vertex) {x2, y2, 0.5f, right, bottom, draw_color};
}

void screen_draw_texture(u32 id, float x, float y, float width, float height) {
    x += content_dx;
    y += content_dy;
    u8 savedAlpha = base_alpha;
    base_alpha = (u8) (base_alpha * content_alpha / 0xFF);

    if(id >= MAX_TEXTURES) {
        error_panic("Attempted to draw invalid texture ID \"%lu\".", id);
        base_alpha = savedAlpha;
        return;
    }

    if(textures[id].tex.data == NULL) {
        base_alpha = savedAlpha;
        return;
    }

    screen_set_tint((base_alpha << 24) | 0xFFFFFF, false);
    screen_bind(&textures[id].tex);
    screen_draw_quad(x, y, x + width, y + height, 0, (float) (textures[id].tex.height - textures[id].height) / (float) textures[id].tex.height, (float) textures[id].width / (float) textures[id].tex.width, 1.0f);

    base_alpha = savedAlpha;
}

void screen_draw_texture_crop(u32 id, float x, float y, float width, float height) {
    x += content_dx;
    y += content_dy;
    u8 savedAlpha = base_alpha;
    base_alpha = (u8) (base_alpha * content_alpha / 0xFF);

    if(id >= MAX_TEXTURES) {
        error_panic("Attempted to draw invalid texture ID \"%lu\".", id);
        base_alpha = savedAlpha;
        return;
    }

    if(textures[id].tex.data == NULL) {
        base_alpha = savedAlpha;
        return;
    }

    screen_set_tint((base_alpha << 24) | 0xFFFFFF, false);
    screen_bind(&textures[id].tex);
    screen_draw_quad(x, y, x + width, y + height, 0, (float) (textures[id].tex.height - textures[id].height) / (float) textures[id].tex.height, width / (float) textures[id].tex.width, (textures[id].tex.height - textures[id].height + height) / (float) textures[id].tex.height);

    base_alpha = savedAlpha;
}

void screen_set_pixel_font(bool on) {
    pixel_font_on = on;
}

bool screen_get_pixel_font() {
    return pixel_font_on;
}

static const pixelfont_size* pixel_size_for(float scaleY) {
    return &pixelfont_sizes[scaleY < 0.46f ? 0 : scaleY < 0.56f ? 1 : 2];
}

static const pixelfont_glyph* pixel_find(const pixelfont_size* size, u32 code) {
    int low = 0;
    int high = (int) size->count - 1;
    while(low <= high) {
        int mid = (low + high) / 2;
        u32 found = size->glyphs[mid].code;
        if(found == code) {
            return &size->glyphs[mid];
        }

        if(found < code) {
            low = mid + 1;
        } else {
            high = mid - 1;
        }
    }

    return NULL;
}

// The system font's scale that makes its line as tall as the pixel font's.
static float pixel_fallback_scale(const pixelfont_size* size) {
    return (float) size->lineHeight / (float) fontGetInfo(NULL)->lineFeed;
}

// The glyph for `code`: always in Simplified Chinese (one font, so the characters match), and in any other
// language for what the console's own font lacks (the language list names 简体中文 whatever is selected).
static const hanfont_glyph* han_find(u32 code) {
    if(code < 0x3000 || code > 0xFFEF) {
        return NULL;
    }

    int low = 0;
    int high = (int) hanfont_count - 1;
    while(low <= high) {
        int mid = (low + high) / 2;
        u32 found = hanfont_glyphs[mid].code;
        if(found == code) {
            const hanfont_glyph* glyph = &hanfont_glyphs[mid];
            if(!han_font_on && fontGlyphIndexFromCodePoint(NULL, code) != fontGetInfo(NULL)->alterCharIndex) {
                return NULL;
            }

            return glyph;
        }

        if(found < code) {
            low = mid + 1;
        } else {
            high = mid - 1;
        }
    }

    return NULL;
}

// Pixels per atlas unit, so that its line is as tall as the one the text is drawn in (the pixel font's
// or the system font's).
static float han_scale(float scale) {
    float line = pixel_font_on ? (float) pixel_size_for(scale)->lineHeight : scale * font_scale * (float) fontGetInfo(NULL)->lineFeed;
    return line / (float) hanfont_line;
}

void screen_set_han_font(bool on) {
    if(!on && han_loaded) {
        screen_unload_texture(han_atlas);
        han_loaded = false;
    }

    han_font_on = on;
}

// The system font's glyphs, as at scale 1. Asking the font each time cost an Old 2DS ~10 us a character, and a screen of text
// asks for hundreds, twice or more in a frame: the last ones asked for are kept.
typedef struct {
    u32 code;   // 0: an empty place.
    float advance;
    fontGlyphPos_s pos;
} font_glyph;

#define FONT_GLYPHS 512
static font_glyph font_glyphs[FONT_GLYPHS];

static const font_glyph* font_glyph_of(u32 code) {
    font_glyph* glyph = &font_glyphs[code % FONT_GLYPHS];
    if(glyph->code != code) {
        int index = fontGlyphIndexFromCodePoint(NULL, code);
        glyph->code = code;
        glyph->advance = fontGetCharWidthInfo(NULL, index)->charWidth;
        fontCalcGlyphPos(&glyph->pos, NULL, index, GLYPH_POS_CALC_VTXCOORD, 1, 1);
        if(glyph->pos.sheetIndex >= glyph_count) {
            fontCalcGlyphPos(&glyph->pos, NULL, fontGlyphIndexFromCodePoint(NULL, 0xFFFD), GLYPH_POS_CALC_VTXCOORD, 1, 1);
        }
    }

    return glyph;
}

// How far the pen moves for `code`, and the height of a line, in pixels.
static float font_char_width(u32 code, float scaleX, float scaleY) {
    const hanfont_glyph* han = han_find(code);
    if(han != NULL) {
        return han->advance * han_scale(pixel_font_on ? scaleY : scaleX);
    }

    if(pixel_font_on) {
        const pixelfont_size* size = pixel_size_for(scaleY);
        const pixelfont_glyph* glyph = pixel_find(size, code);
        if(glyph != NULL) {
            return glyph->advance;
        }

        return pixel_fallback_scale(size) * font_glyph_of(code)->advance;
    }

    return scaleX * font_scale * font_glyph_of(code)->advance;
}

static float font_line_feed(float scaleY) {
    if(pixel_font_on) {
        return pixel_size_for(scaleY)->lineHeight;
    }

    return scaleY * font_scale * fontGetInfo(NULL)->lineFeed;
}

float screen_get_font_height(float scaleY) {
    return pixel_font_on ? pixel_size_for(scaleY)->lineHeight : scaleY * fontGetInfo(NULL)->lineFeed;
}

float screen_get_font_baseline(float scale) {
    return pixel_font_on ? pixel_size_for(scale)->ascent : fontGetGlyphInfo(NULL)->baselinePos * scale;
}

float screen_get_char_width(char c, float scale) {
    return font_char_width((u8) c, scale, scale);
}

#define MAX_LINES 64

// Japanese has no spaces: a line may break after any of its characters, except
// before the closing marks and the small kana that must stay with the one before.
static bool screen_is_cjk(u32 code) {
    return (code >= 0x3000 && code <= 0x9FFF) || (code >= 0xFF00 && code <= 0xFFEF);
}

static bool screen_stays_with_previous(u32 code) {
    switch(code) {
        case 0x3001: case 0x3002: case 0x3009: case 0x300B: case 0x300D: case 0x300F: case 0x3011: // 、。〉》」』】
        case 0x30FC: case 0x30FB: case 0x3041: case 0x3043: case 0x3045: case 0x3047: case 0x3049:  // ー・ぁぃぅぇぉ
        case 0x30A1: case 0x30A3: case 0x30A5: case 0x30A7: case 0x30A9: case 0x3063: case 0x30C3:  // ァィゥェォっッ
        case 0x3083: case 0x3085: case 0x3087: case 0x30E3: case 0x30E5: case 0x30E7:               // ゃゅょャュョ
        case 0xFF01: case 0xFF09: case 0xFF0C: case 0xFF0E: case 0xFF1A: case 0xFF1B: case 0xFF1F:  // ！），．：；？
            return true;
        default:
            return false;
    }
}

inline static void screen_wrap_string_finish_line(float* w, float* h, float* lw, float* lh, u32* line, u32* linePos, u32* lastAlignPos,
                                                  u32* lines, float* lineWidths, float* lineHeights,
                                                  u32 maxLines) {
    if(*lw > *w) {
        *w = *lw;
    }

    *h += *lh;

    if(*line < maxLines)  {
        if(lines != NULL) {
            lines[*line] = *linePos;
        }

        if(lineWidths != NULL) {
            lineWidths[*line] = *lw;
        }

        if(lineHeights != NULL) {
            lineHeights[*line] = *lh;
        }

        (*line)++;
    }

    *lw = 0;
    *lh = 0;
    *linePos = 0;
    *lastAlignPos = 0;
}

static void screen_wrap_string(u32* lines, float* lineWidths, float* lineHeights, u32* numLines, float* totalWidth, float* totalHeight,
                               const char* text, u32 maxLines, float maxWidth, float scaleX, float scaleY, bool wordWrap) {
    UIPROF_START(layoutStart);
    float w = 0;
    float h = 0;

    u32 line = 0;
    float lw = 0;
    float lh = 0;
    u32 linePos = 0;
    u32 lastAlignPos = 0;
    int wordPos = -1;
    float ww = 0;

    const uint8_t* p = (const uint8_t*) text;
    u32 code = 0;
    ssize_t units = -1;

    while(*p && (units = decode_utf8(&code, p)) != -1 && code > 0) {
        p += units;

        float charWidth = 1;
        if(code == '\t') {
            code = ' ';
            charWidth = 4 - (linePos - lastAlignPos) % 4;

            lastAlignPos = linePos;
        }

        charWidth *= font_char_width(code, scaleX, scaleY);

        // A place to break a line, before the overflow is looked at.
        if(screen_is_cjk(code) && !screen_stays_with_previous(code)) {
            wordPos = -1;
            ww = 0;
        }

        if(code == '\n' || (wordWrap && lw + charWidth >= maxWidth)) {
            if(code == '\n') {
                linePos++;
                lh = font_line_feed(scaleY);
            }

            u32 oldLinePos = linePos;

            // The word goes down to the next line, unless it is the whole line (an address with no
            // spaces): that one is cut where the line ends, not moved after an empty line.
            bool moveWord = code != '\n' && wordPos > 0;
            if(moveWord) {
                linePos = (u32) wordPos;
                lw -= ww;
            }

            screen_wrap_string_finish_line(&w, &h, &lw, &lh, &line, &linePos, &lastAlignPos,
                                           lines, lineWidths, lineHeights,
                                           maxLines);

            if(moveWord) {
                linePos = oldLinePos - wordPos;
                lw = ww;
            }

            wordPos = -1;
            ww = 0;
        }

        if(code == ' ') {
            wordPos = -1;
            ww = 0;
        } else if(wordPos == -1) {
            wordPos = (int) linePos;
            ww = 0;
        }

        if(code != '\n') {
            if(wordPos != -1) {
                ww += charWidth;
            }

            lw += charWidth;
            lh = font_line_feed(scaleY);

            linePos++;
        }
    }

    if(linePos > 0)  {
        screen_wrap_string_finish_line(&w, &h, &lw, &lh, &line, &linePos, &lastAlignPos,
                                       lines, lineWidths, lineHeights,
                                       maxLines);
    }

    if(numLines != NULL) {
        *numLines = line;
    }

    if(totalWidth != NULL) {
        *totalWidth = w;
    }

    if(totalHeight != NULL) {
        *totalHeight = h;
    }

    UIPROF_STOP(layoutStart, UIPROF_LAYOUT);
}

// A screen measures the same texts in every frame: their sizes are kept.
#define SIZES_KEPT 256
#define SIZES_TEXT 48   // Longer ones are measured every time.

typedef struct {
    char text[SIZES_TEXT];
    float scaleX;
    float scaleY;
    float wrapWidth;   // Below 0: not wrapped.
    float width;
    float height;
    u8 font;           // 0: empty.
} kept_size;

static kept_size kept_sizes[SIZES_KEPT];

static void screen_measure(float* width, float* height, const char* text, float scaleX, float scaleY, float wrapWidth) {
    u32 hash = 2166136261u;
    u32 length = 0;
    while(length < SIZES_TEXT && text[length] != '\0') {
        hash = (hash ^ (u8) text[length++]) * 16777619u;
    }

    if(length == SIZES_TEXT) {
        screen_wrap_string(NULL, NULL, NULL, NULL, width, height, text, 0, wrapWidth, scaleX, scaleY, wrapWidth >= 0);
        return;
    }

    u8 font = (u8) (1 | (pixel_font_on ? 2 : 0) | (han_font_on ? 4 : 0));
    hash += (u32) (scaleX * 1024) * 31;
    kept_size* kept = &kept_sizes[(hash ^ (hash >> 13)) % SIZES_KEPT];
    if(kept->font != font || kept->scaleX != scaleX || kept->scaleY != scaleY || kept->wrapWidth != wrapWidth || memcmp(kept->text, text, length + 1) != 0) {
        memcpy(kept->text, text, length + 1);
        kept->scaleX = scaleX;
        kept->scaleY = scaleY;
        kept->wrapWidth = wrapWidth;
        kept->font = font;
        screen_wrap_string(NULL, NULL, NULL, NULL, &kept->width, &kept->height, text, 0, wrapWidth, scaleX, scaleY, wrapWidth >= 0);
    }

    if(width != NULL) {
        *width = kept->width;
    }

    if(height != NULL) {
        *height = kept->height;
    }
}

void screen_get_string_size(float* width, float* height, const char* text, float scaleX, float scaleY) {
    screen_measure(width, height, text, scaleX, scaleY, -1);
}

void screen_get_string_size_wrap(float* width, float* height, const char* text, float scaleX, float scaleY, float wrapWidth) {
    screen_measure(width, height, text, scaleX, scaleY, wrapWidth > 0 ? wrapWidth : 0);
}

size_t screen_fit_line(const char* text, float maxWidth, float scale) {
    u32 chars = 0;
    u32 numLines = 0;
    screen_wrap_string(&chars, NULL, NULL, &numLines, NULL, NULL, text, 1, maxWidth, scale, scale, true);

    // The line's characters as bytes; at least one, so that a caller always moves on.
    const uint8_t* p = (const uint8_t*) text;
    u32 code = 0;
    ssize_t units = 0;
    for(u32 i = 0; *p && (i < chars || i == 0) && (units = decode_utf8(&code, p)) > 0; i++) {
        p += units;
    }

    return (size_t) ((const char*) p - text);
}

// A text's glyphs, put off to be drawn one texture after another: the system font keeps few characters in each, so in the
// order of the text nearly every one would be a draw call. They do not overlap: the order does not show.
typedef struct {
    int sheet;   // -1: drawn.
    float x1;
    float y1;
    float x2;
    float y2;
    float left;
    float bottom;
    float right;
    float top;
} text_glyph;

#define TEXT_WAITING 128

static void screen_draw_glyphs(text_glyph* glyphs, u32 count) {
    for(u32 i = 0; i < count; i++) {
        int sheet = glyphs[i].sheet;
        if(sheet < 0) {
            continue;
        }

        screen_bind(&glyph_sheets[sheet]);
        for(u32 j = i; j < count; j++) {
            text_glyph* g = &glyphs[j];
            if(g->sheet == sheet) {
                screen_draw_quad(g->x1, g->y1, g->x2, g->y2, g->left, g->bottom, g->right, g->top);
                g->sheet = -1;
            }
        }
    }
}

size_t screen_cut_line(const char* text, float maxWidth, float scale) {
    const uint8_t* p = (const uint8_t*) text;
    float width = 0;
    u32 code = 0;
    ssize_t units = 0;
    while(*p && (units = decode_utf8(&code, p)) > 0) {
        width += font_char_width(code, scale, scale);
        if(width > maxWidth) {
            break;
        }

        p += units;
    }

    return (size_t) ((const char*) p - text);
}

static void screen_draw_string_internal(const char* text, float x, float y, float scaleX, float scaleY, u32 color, bool centerLines, bool wrap, float wrapX) {
    if(text == NULL) {
        return;
    }

    UIPROF_START(textStart);
    x += content_dx;
    y += content_dy;
    wrapX += content_dx;
    u32 blendColor = content_alpha == 0xFF ? color : (((((color >> 24) & 0xFF) * content_alpha / 0xFF) << 24) | (color & 0x00FFFFFF));
    if(base_alpha != 0xFF) {
        float alpha1 = ((blendColor >> 24) & 0xFF) / 255.0f;
        float alpha2 = base_alpha / 255.0f;
        float blendedAlpha = alpha1 * alpha2;

        blendColor = (((u32) (blendedAlpha * 0xFF)) << 24) | (blendColor & 0x00FFFFFF);
    }

    screen_set_tint(blendColor, true);

    u32 lines[MAX_LINES];
    float lineWidths[MAX_LINES];
    float lineHeights[MAX_LINES];
    u32 numLines = 0;
    float totalWidth = 0;
    float totalHeight = 0;
    if(!wrap && strchr(text, '\n') == NULL) {
        // One line from x: nothing to lay out.
        lines[0] = UINT32_MAX;
        lineWidths[0] = 0;
        lineHeights[0] = 0;
        numLines = 1;
    } else {
        screen_wrap_string(lines, lineWidths, lineHeights, &numLines, &totalWidth, &totalHeight, text, MAX_LINES, wrapX - x, scaleX, scaleY, wrap);
    }

    float currX = x;
    float currY = y;

    u32 linePos = 0;
    u32 lastAlignPos = 0;
    int lastSheet = -1;
    text_glyph glyphs[TEXT_WAITING];
    u32 waiting = 0;

    // The system font's scale (for the pixel font, only for what it lacks).
    const pixelfont_size* pixelSize = pixel_font_on ? pixel_size_for(scaleY) : NULL;
    float sysScaleX = pixelSize != NULL ? pixel_fallback_scale(pixelSize) : scaleX * font_scale;
    float sysScaleY = pixelSize != NULL ? pixel_fallback_scale(pixelSize) : scaleY * font_scale;

    const uint8_t* p = (const uint8_t*) text;
    u32 code = 0;
    ssize_t units = -1;

    for(u32 i = 0; i < numLines; i++) {
        currX = x;
        if(centerLines) {
            currX += (totalWidth - lineWidths[i]) / 2;
        }

        while(linePos < lines[i] && *p && (units = decode_utf8(&code, p)) != -1 && code > 0) {
            p += units;

            if(code != '\n') {
                u32 num = 1;
                if(code == '\t') {
                    code = ' ';
                    num = 4 - (linePos - lastAlignPos) % 4;

                    lastAlignPos = linePos;
                }

                const hanfont_glyph* hanGlyph = han_find(code);
                if(hanGlyph != NULL && !han_loaded) {
                    han_atlas = screen_allocate_free_texture();
                    screen_load_texture_path(han_atlas, "romfs:/hanfont.png", true);
                    han_loaded = textures[han_atlas].tex.data != NULL;
                }

                if(hanGlyph != NULL && han_loaded) {
                    if(lastSheet != -3) {
                        lastSheet = -3;
                        screen_bind(&textures[han_atlas].tex);
                    }

                    float kx = han_scale(pixelSize != NULL ? scaleY : scaleX);
                    float ky = han_scale(scaleY);
                    float baseline = currY + (pixelSize != NULL ? (float) pixelSize->ascent : (float) fontGetGlyphInfo(NULL)->baselinePos * sysScaleY);
                    float uScale = (float) textures[han_atlas].width / textures[han_atlas].tex.width;
                    float vScale = (float) textures[han_atlas].height / textures[han_atlas].tex.height;
                    float gx = (float) (int) (currX + 0.5f) + hanGlyph->xoff * kx;
                    float gy = (float) (int) (baseline + 0.5f) + hanGlyph->yoff * ky;
                    float u1 = (float) hanGlyph->x / hanfont_atlas_width * uScale;
                    float u2 = (float) (hanGlyph->x + hanGlyph->w) / hanfont_atlas_width * uScale;
                    float v1 = (float) hanGlyph->y / hanfont_atlas_height;
                    float v2 = (float) (hanGlyph->y + hanGlyph->h) / hanfont_atlas_height;

                    for(u32 j = 0; j < num; j++) {
                        if(hanGlyph->w > 0) {
                            screen_draw_quad(gx, gy, gx + hanGlyph->w * kx, gy + hanGlyph->h * ky, u1, 1.0f - v2 * vScale, u2, 1.0f - v1 * vScale);
                        }

                        currX += hanGlyph->advance * kx;
                        gx += hanGlyph->advance * kx;
                    }

                    linePos++;
                    continue;
                }

                const pixelfont_glyph* pixelGlyph = pixelSize != NULL ? pixel_find(pixelSize, code) : NULL;
                if(pixelGlyph != NULL && textures[pixel_atlas].tex.data != NULL) {
                    if(lastSheet != -2) {
                        lastSheet = -2;
                        screen_bind(&textures[pixel_atlas].tex);
                    }

                    // Whole pixels, one texel each.
                    float uScale = (float) textures[pixel_atlas].width / textures[pixel_atlas].tex.width;
                    float vScale = (float) textures[pixel_atlas].height / textures[pixel_atlas].tex.height;
                    float gx = (float) (int) (currX + 0.5f) + pixelGlyph->xoff;
                    float gy = (float) (int) (currY + 0.5f) + pixelGlyph->yoff;
                    float u1 = (float) pixelGlyph->x / pixelfont_atlas_width * uScale;
                    float u2 = (float) (pixelGlyph->x + pixelGlyph->w) / pixelfont_atlas_width * uScale;
                    float v1 = (float) pixelGlyph->y / pixelfont_atlas_height;
                    float v2 = (float) (pixelGlyph->y + pixelGlyph->h) / pixelfont_atlas_height;

                    for(u32 j = 0; j < num; j++) {
                        if(pixelGlyph->w > 0) {
                            screen_draw_quad(gx, gy, gx + pixelGlyph->w, gy + pixelGlyph->h, u1, 1.0f - v2 * vScale, u2, 1.0f - v1 * vScale);
                        }

                        currX += pixelGlyph->advance;
                        gx += pixelGlyph->advance;
                    }

                    linePos++;
                    continue;
                }

                const fontGlyphPos_s* data = &font_glyph_of(code)->pos;
                // A blank only moves the pen.
                if(code != ' ' && code != 0x3000 && data->sheetIndex < glyph_count) {
                    if(waiting == TEXT_WAITING) {
                        screen_draw_glyphs(glyphs, waiting);
                        waiting = 0;
                        lastSheet = -1;
                    }

                    glyphs[waiting++] = (text_glyph) {data->sheetIndex,
                                                      currX + data->vtxcoord.left * sysScaleX, currY + data->vtxcoord.top * sysScaleY,
                                                      currX + data->vtxcoord.right * sysScaleX, currY + data->vtxcoord.bottom * sysScaleY,
                                                      data->texcoord.left, data->texcoord.bottom, data->texcoord.right, data->texcoord.top};
                }

                currX += data->xAdvance * sysScaleX * num;
            }

            linePos++;
        }

        currY += lineHeights[i];

        linePos = 0;
        lastAlignPos = 0;
    }

    screen_draw_glyphs(glyphs, waiting);
    UIPROF_STOP(textStart, UIPROF_TEXT);
}

static u32 screen_color_of(u32 colorId) {
    if(colorId >= MAX_COLORS) {
        error_panic("Attempted to draw string with invalid color ID \"%lu\".", colorId);
        return 0xFF000000;
    }

    return color_config[colorId];
}

void screen_draw_string(const char* text, float x, float y, float scaleX, float scaleY, u32 colorId, bool centerLines) {
    screen_draw_string_internal(text, x, y, scaleX, scaleY, screen_color_of(colorId), centerLines, false, 0);
}

void screen_draw_string_wrap(const char* text, float x, float y, float scaleX, float scaleY, u32 colorId, bool centerLines, float wrapX) {
    screen_draw_string_internal(text, x, y, scaleX, scaleY, screen_color_of(colorId), centerLines, true, wrapX);
}

void screen_draw_text(const char* text, float x, float y, float scale, u32 color) {
    screen_draw_string_internal(text, x, y, scale, scale, color, false, false, 0);
}

void screen_draw_text_wrap(const char* text, float x, float y, float scale, u32 color, float wrapX) {
    screen_draw_string_internal(text, x, y, scale, scale, color, false, true, wrapX);
}

void screen_draw_text_wrap_centered(const char* text, float x, float y, float scale, u32 color, float wrapX) {
    screen_draw_string_internal(text, x, y, scale, scale, color, true, true, wrapX);
}

// ---- themed shapes ----

// The framebuffers are portrait (240 wide): the scissor box is in their
// rotated coordinates.
static bool clip_on = false;
static float clip_rect[4];

static void screen_apply_clip(float x, float y, float width, float height) {
    int left = (int) x;
    int top = (int) y;
    int right = (int) (x + width);
    int bottom = (int) (y + height);
    if(left < 0) left = 0;
    if(top < 0) top = 0;
    if(right > (int) current_width) right = (int) current_width;
    if(bottom > 240) bottom = 240;
    if(right <= left || bottom <= top) {
        right = left + 1;
        bottom = top + 1;
    }

    // A cache's texture is not rotated, but its scissor counts rows from its bottom.
    if(cache_drawing) {
        screen_scissor(GPU_SCISSOR_NORMAL, left, CACHE_HEIGHT - bottom, right, CACHE_HEIGHT - top);
        return;
    }

    screen_scissor(GPU_SCISSOR_NORMAL, 240 - bottom, current_width - right, 240 - top, current_width - left);
}

void screen_set_clip(float x, float y, float width, float height) {
    clip_on = true;
    clip_rect[0] = x;
    clip_rect[1] = y;
    clip_rect[2] = width;
    clip_rect[3] = height;
    screen_apply_clip(x, y, width, height);
}

void screen_clear_clip() {
    clip_on = false;
    screen_scissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
}

void screen_clip_within(float x, float y, float width, float height) {
    float x2 = x + width;
    float y2 = y + height;
    if(clip_on) {
        if(x < clip_rect[0]) x = clip_rect[0];
        if(y < clip_rect[1]) y = clip_rect[1];
        if(x2 > clip_rect[0] + clip_rect[2]) x2 = clip_rect[0] + clip_rect[2];
        if(y2 > clip_rect[1] + clip_rect[3]) y2 = clip_rect[1] + clip_rect[3];
    }

    screen_apply_clip(x, y, x2 - x, y2 - y);
}

void screen_restore_clip() {
    if(clip_on) {
        screen_apply_clip(clip_rect[0], clip_rect[1], clip_rect[2], clip_rect[3]);
    } else {
        screen_scissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    }
}

static void screen_init_shapes() {
    // RGBA8 texels are stored A, B, G, R (see screen_load_texture_file).
    u8* circle = (u8*) malloc(SHAPE_CIRCLE_SIZE * SHAPE_CIRCLE_SIZE * 4);
    if(circle == NULL) {
        error_panic("Failed to allocate shape textures.");
        return;
    }

    // An anti-aliased disc: 4x4 samples per texel.
    float r = SHAPE_CIRCLE_SIZE / 2.0f;
    for(u32 y = 0; y < SHAPE_CIRCLE_SIZE; y++) {
        for(u32 x = 0; x < SHAPE_CIRCLE_SIZE; x++) {
            u32 inside = 0;
            for(u32 sy = 0; sy < 4; sy++) {
                for(u32 sx = 0; sx < 4; sx++) {
                    float dx = x + (sx + 0.5f) / 4.0f - r;
                    float dy = y + (sy + 0.5f) / 4.0f - r;
                    if(dx * dx + dy * dy <= r * r) {
                        inside++;
                    }
                }
            }

            u8* texel = &circle[(y * SHAPE_CIRCLE_SIZE + x) * 4];
            texel[0] = (u8) (inside * 255 / 16);
            texel[1] = texel[2] = texel[3] = 0xFF;
        }
    }

    u8* corner = (u8*) malloc(SHAPE_CIRCLE_SIZE * SHAPE_CIRCLE_SIZE * 4);
    if(corner != NULL) {
        memcpy(corner, circle, SHAPE_CIRCLE_SIZE * SHAPE_CIRCLE_SIZE * 4);
        for(u32 i = 0; i < SHAPE_CIRCLE_SIZE * SHAPE_CIRCLE_SIZE; i++) {
            corner[i * 4] = (u8) (0xFF - corner[i * 4]);
        }

        shape_corner = screen_allocate_free_texture();
        screen_load_texture_untiled(shape_corner, corner, SHAPE_CIRCLE_SIZE * SHAPE_CIRCLE_SIZE * 4, SHAPE_CIRCLE_SIZE, SHAPE_CIRCLE_SIZE, GPU_RGBA8, true);
        free(corner);
    }

    shape_circle = screen_allocate_free_texture();
    screen_load_texture_untiled(shape_circle, circle, SHAPE_CIRCLE_SIZE * SHAPE_CIRCLE_SIZE * 4, SHAPE_CIRCLE_SIZE, SHAPE_CIRCLE_SIZE, GPU_RGBA8, true);

    free(circle);

    shape_icons16 = screen_allocate_free_texture();
    screen_load_texture_path(shape_icons16, "romfs:/icons16.png", true);
    shape_icons32 = screen_allocate_free_texture();
    screen_load_texture_path(shape_icons32, "romfs:/icons32.png", true);
    pixel_atlas = screen_allocate_free_texture();
    screen_load_texture_path(pixel_atlas, "romfs:/pixelfont.png", false);
}

static u32 screen_apply_base_alpha(u32 color) {
    if(base_alpha == 0xFF) {
        return color;
    }

    u32 alpha = ((color >> 24) & 0xFF) * base_alpha / 0xFF;
    return (alpha << 24) | (color & 0x00FFFFFF);
}

// Draws a region of a mask texture, tinted. fx/fy are fractions of the image,
// from its top left corner.
static void screen_draw_mask_any(u32 id, float x1, float y1, float x2, float y2, float fx1, float fy1, float fx2, float fy2, u32 color) {
    C3D_Tex* tex = &textures[id].tex;
    if(tex->data == NULL || x2 <= x1 || y2 <= y1) {
        return;
    }

    float uScale = (float) textures[id].width / tex->width;
    float vScale = (float) textures[id].height / tex->height;

    screen_set_tint(screen_apply_base_alpha(color), true);
    screen_bind(tex);
    screen_draw_quad(x1, y1, x2, y2, fx1 * uScale, 1.0f - fy2 * vScale, fx2 * uScale, 1.0f - fy1 * vScale);
}

// A shape (not an icon): left out while only contents are drawn.
static void screen_draw_mask(u32 id, float x1, float y1, float x2, float y2, float fx1, float fy1, float fx2, float fy2, u32 color) {
    if(!shapes_hidden) {
        screen_draw_mask_any(id, x1, y1, x2, y2, fx1, fy1, fx2, fy2, color);
    }
}

// The disc's centre is solid: rectangles and rounded corners share a texture, so they go in one draw call.
void screen_fill_rect(float x, float y, float width, float height, u32 color) {
    screen_draw_mask(shape_circle, x, y, x + width, y + height, 0.5f, 0.5f, 0.5f, 0.5f, color);
}

static bool square_corners = false;

void screen_set_square_corners(bool on) {
    square_corners = on;
}

void screen_fill_round_rect(float x, float y, float width, float height, float radius, u32 color) {
    if(square_corners) {
        radius = 0;
    }

    float max = (width < height ? width : height) / 2;
    if(radius > max) {
        radius = max;
    }

    if(radius < 1) {
        screen_fill_rect(x, y, width, height, color);
        return;
    }

    float r = radius;
    screen_fill_rect(x + r, y, width - 2 * r, height, color);
    screen_fill_rect(x, y + r, r, height - 2 * r, color);
    screen_fill_rect(x + width - r, y + r, r, height - 2 * r, color);

    screen_draw_mask(shape_circle, x, y, x + r, y + r, 0, 0, 0.5f, 0.5f, color);
    screen_draw_mask(shape_circle, x + width - r, y, x + width, y + r, 0.5f, 0, 1, 0.5f, color);
    screen_draw_mask(shape_circle, x, y + height - r, x + r, y + height, 0, 0.5f, 0.5f, 1, color);
    screen_draw_mask(shape_circle, x + width - r, y + height - r, x + width, y + height, 0.5f, 0.5f, 1, 1, color);
}

void screen_frame_round_rect(float x, float y, float width, float height, float radius, float border, u32 borderColor, u32 fillColor) {
    if(border <= 0) {
        screen_fill_round_rect(x, y, width, height, radius, fillColor);
        return;
    }

    screen_fill_round_rect(x, y, width, height, radius, borderColor);
    screen_fill_round_rect(x + border, y + border, width - 2 * border, height - 2 * border, radius > border ? radius - border : 0, fillColor);
}

void screen_round_corners(float x, float y, float width, float height, float radius, u32 color) {
    if(square_corners) {
        return;
    }

    float max = (width < height ? width : height) / 2;
    if(radius > max) {
        radius = max;
    }

    if(radius < 1 || shape_corner == 0) {
        return;
    }

    // Content: it moves with the item (not its fade: the corners must stay covered).
    x += content_dx;
    y += content_dy;
    float r = radius;
    screen_draw_mask_any(shape_corner, x, y, x + r, y + r, 0, 0, 0.5f, 0.5f, color);
    screen_draw_mask_any(shape_corner, x + width - r, y, x + width, y + r, 0.5f, 0, 1, 0.5f, color);
    screen_draw_mask_any(shape_corner, x, y + height - r, x + r, y + height, 0, 0.5f, 0.5f, 1, color);
    screen_draw_mask_any(shape_corner, x + width - r, y + height - r, x + width, y + height, 0.5f, 0.5f, 1, 1, color);
}

void screen_fill_circle(float cx, float cy, float radius, u32 color) {
    screen_draw_mask(shape_circle, cx - radius, cy - radius, cx + radius, cy + radius, 0, 0, 1, 1, color);
}

void screen_draw_dot(float cx, float cy, float radius, u32 color) {
    screen_set_tint(color, true);
    screen_bind(&textures[shape_circle].tex);
    screen_draw_quad(cx - radius, cy - radius, cx + radius, cy + radius, 0, 0, 1, 1);
}

void screen_draw_bar(float x, float y, float width, float height, u32 color) {
    screen_set_tint(color, true);
    screen_bind(&textures[shape_circle].tex);
    screen_draw_quad(x, y, x + width, y + height, 0.5f, 0.5f, 0.5f, 0.5f);
}

void screen_draw_icon(u32 icon, float x, float y, float size, u32 color) {
    bool small = size <= 22;
    u32 atlas = small ? shape_icons16 : shape_icons32;
    float cell = small ? 16 : 32;
    if(icon >= ICON_COUNT || textures[atlas].width == 0) {
        return;
    }

    float cellW = cell / textures[atlas].width;
    float cellH = cell / textures[atlas].height;
    float fx = (icon % ICON_COLUMNS) * cellW;
    float fy = (icon / ICON_COLUMNS) * cellH;
    x += content_dx;
    y += content_dy;
    if(content_alpha != 0xFF) {
        color = ((((color >> 24) & 0xFF) * content_alpha / 0xFF) << 24) | (color & 0x00FFFFFF);
    }

    // At its own size, on whole pixels: every line one texel, one pixel.
    if(size == cell) {
        x = (float) (int) (x + 0.5f);
        y = (float) (int) (y + 0.5f);
    }

    screen_draw_mask_any(atlas, x, y, x + size, y + size, fx, fy, fx + cellW, fy + cellH, color);
}

u8* screen_capture_bmp(gfxScreen_t screen, u32* size) {
    u16 fbWidth = 0;
    u16 fbHeight = 0;
    u8* fb = gfxGetFramebuffer(screen, GFX_LEFT, &fbWidth, &fbHeight);
    if(fb == NULL) {
        return NULL;
    }

    // The framebuffer is portrait: fbWidth (240) is the screen's height.
    u32 width = fbHeight;
    u32 height = fbWidth;
    u32 rowSize = width * 3;
    u32 imageSize = rowSize * height;

    u8 header[54] = {'B', 'M'};
    u32 fileSize = sizeof(header) + imageSize;
    memcpy(&header[2], &fileSize, 4);
    header[10] = sizeof(header);
    header[14] = 40;
    memcpy(&header[18], &width, 4);
    memcpy(&header[22], &height, 4);
    header[26] = 1;
    header[28] = 24;
    memcpy(&header[34], &imageSize, 4);

    u8* file = (u8*) malloc(sizeof(header) + imageSize);
    if(file == NULL) {
        return NULL;
    }

    memcpy(file, header, sizeof(header));
    u8* image = file + sizeof(header);

    // BMP rows go bottom-up; each framebuffer column is one screen column, from the bottom.
    for(u32 r = 0; r < height; r++) {
        u8* row = &image[r * rowSize];
        for(u32 x = 0; x < width; x++) {
            u8* px = &fb[(x * fbWidth + r) * 3];
            row[x * 3 + 0] = px[0];
            row[x * 3 + 1] = px[1];
            row[x * 3 + 2] = px[2];
        }
    }

    *size = sizeof(header) + imageSize;
    return file;
}

bool screen_write_bmp(const char* path, u8* bmp, u32 size) {
    if(bmp == NULL) {
        return false;
    }

    FILE* f = fopen(path, "wb");
    if(f == NULL) {
        free(bmp);
        return false;
    }

    // One write with no stdio buffer in between: through its small default buffer the SD card took the file 1 KB at a
    // time, ~30 KB/s (a 2DS: 9 s for the top screen's 288 KB).
    setvbuf(f, NULL, _IONBF, 0);
    bool ok = fwrite(bmp, 1, size, f) == size;
    free(bmp);
    ok = fclose(f) == 0 && ok;
    return ok;
}

bool screen_capture(gfxScreen_t screen, const char* path) {
    u32 size = 0;
    u8* bmp = screen_capture_bmp(screen, &size);
    return screen_write_bmp(path, bmp, size);
}

bool screen_capture_rgb565(gfxScreen_t screen, u16* out, u32* width, u32* height) {
    u16 fbWidth = 0;
    u16 fbHeight = 0;
    u8* fb = gfxGetFramebuffer(screen, GFX_LEFT, &fbWidth, &fbHeight);
    if(fb == NULL) {
        return false;
    }

    // As in screen_capture: the framebuffer is portrait, each column is one screen column from the bottom.
    *width = fbHeight;
    *height = fbWidth;
    for(u32 y = 0; y < *height; y++) {
        u32 r = *height - 1 - y;
        u16* row = &out[y * *width];
        for(u32 x = 0; x < *width; x++) {
            const u8* px = &fb[(x * fbWidth + r) * 3];   // B, G, R
            row[x] = (u16) (((px[2] & 0xF8) << 8) | ((px[1] & 0xFC) << 3) | (px[0] >> 3));
        }
    }

    return true;
}
