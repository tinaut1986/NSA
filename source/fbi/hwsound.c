#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>

#include "resources.h"
#include "section.h"
#include "viewers.h"
#include "../core/bgmusic.h"
#include "../core/core.h"

// System -> Hardware tests -> Microphone and speakers: what the microphone hears, live, a short recording to listen to,
// and a tone on each speaker. NSA keeps quiet meanwhile (hwsound_quiet), or the microphone would hear NSA.

#define MIC_RING_SIZE 0x10000       // The service writes here, round and round: 2 s.
#define MIC_RATE 16364              // Hz, MICU_SAMPLE_RATE_16360.
#define MIC_COLUMN (MIC_RATE / 60)  // Samples in a column of the graph: a frame.
#define MIC_COLUMNS 180             // 3 s.
#define MIC_RECORD_SECONDS 5
#define MIC_RECORD_MAX (MIC_RATE * MIC_RECORD_SECONDS)
#define MIC_GAIN_MAX 119
#define MIC_GAIN_STEP 5
#define MIC_CLIP 32000              // A sample this far out is cut by the converter.
#define MIC_CLIP_SHOWN 1500         // ms the warning stays.
#define MIC_HEARD_LEVEL 250.0f      // RMS of a sound that counts, at least, and over what is heard in silence.
#define MIC_HEARD_RATIO 4.0f
#define MIC_HEARD_COLUMNS 8         // In a row: a click, such as a button's, is not enough.
#define MIC_WARM_UP 500             // ms: the first samples jump.
#define MIC_FADE_MAX 3000           // ms the music may take to go.
#define MIC_DEAF_AFTER 8000         // ms with nothing heard: it says so.

#define TONE_FRAMES (MIC_RATE * 8 / 10)
#define TONE_HZ 660.0f
#define SOUND_TEST_CHANNEL 12       // 0 is the audio player's, 8 to 11 the interface sounds', 14 and 15 the music's.

typedef enum {
    MIC_LISTENING,
    MIC_RECORDING,
    MIC_PLAYING,
    MIC_TONE_LEFT,
    MIC_TONE_RIGHT
} mic_state;

enum {
    MIC_BUTTON_RECORD,
    MIC_BUTTON_LISTEN,
    MIC_BUTTON_SPEAKERS,
    MIC_BUTTON_COUNT
};

typedef struct {
    u8* ring;
    u32 ringSize;
    u32 ringAt;
    bool ready;             // The service took the buffer.
    bool sampling;
    u8 gain;
    u8 gainBefore;
    bool gainKnown;
    bool powerBefore;
    bool powerKnown;

    float dc;               // The converter's own offset, taken away.
    s16 low[MIC_COLUMNS];
    s16 high[MIC_COLUMNS];
    u32 next;
    u32 count;
    s16 columnLow;
    s16 columnHigh;
    float columnSum;
    u32 columnCount;
    float level;            // RMS of the last column, and the highest a moment ago.
    float peak;
    float floor;            // What it hears in silence.
    float usual;            // What it hears of late.
    u32 loud;               // Columns in a row well over the silence, or well under the usual.
    bool heard;
    u64 opened;
    u64 listening;          // Since when what it hears counts (0: not yet).
    u64 clipped;

    mic_state state;
    s16* record;
    u32 recorded;
    s16* tone;
    ndspWaveBuf wave;
    bool noSound;           // The DSP's firmware is missing.
    bool playerPaused;      // The audio player was playing in the background.
    bool oneSpeaker;

    int pressed;            // The button under the finger (widget_button_row_hold), or -1.
    aptHookCookie cookie;
} mic_data;

static mic_data* mic_now = NULL;

bool hwsound_quiet() {
    return mic_now != NULL;
}

// ---- the microphone ----

static void mic_start(mic_data* d) {
    if(d->ready && !d->sampling) {
        d->ringAt = 0;
        d->sampling = R_SUCCEEDED(MICU_StartSampling(MICU_ENCODING_PCM16_SIGNED, MICU_SAMPLE_RATE_16360, 0, d->ringSize, true));
    }
}

static void mic_stop(mic_data* d) {
    if(d->sampling) {
        MICU_StopSampling();
        d->sampling = false;
    }
}

static bool mic_making_sound(const mic_data* d) {
    return d->state == MIC_PLAYING || d->state == MIC_TONE_LEFT || d->state == MIC_TONE_RIGHT;
}

static void mic_column(mic_data* d) {
    d->low[d->next] = d->columnLow;
    d->high[d->next] = d->columnHigh;
    d->next = (d->next + 1) % MIC_COLUMNS;
    if(d->count < MIC_COLUMNS) {
        d->count++;
    }

    d->level = sqrtf(d->columnSum / (float) d->columnCount);
    d->peak = d->level > d->peak ? d->level : d->peak * 0.985f;
    d->columnLow = 0;
    d->columnHigh = 0;
    d->columnSum = 0;
    d->columnCount = 0;

    // What NSA plays itself does not count.
    if(d->listening == 0 || mic_making_sound(d)) {
        d->loud = 0;
        return;
    }

    // The quietest so far, letting go little by little, so talking from the start does not become the silence.
    d->floor = d->floor <= 0 || d->level < d->floor ? d->level : d->floor * 1.002f;
    float enough = d->floor * MIC_HEARD_RATIO > MIC_HEARD_LEVEL ? d->floor * MIC_HEARD_RATIO : MIC_HEARD_LEVEL;
    // A noise that was there from the start and stops tells as much.
    bool stopped = d->usual >= MIC_HEARD_LEVEL && d->level * MIC_HEARD_RATIO <= d->usual;
    d->usual = d->usual <= 0 ? d->level : d->usual + (d->level - d->usual) * 0.02f;
    d->loud = d->level >= enough || stopped ? d->loud + 1 : 0;
    if(d->loud >= MIC_HEARD_COLUMNS) {
        d->heard = true;
    }
}

static void mic_sample(mic_data* d, s16 raw, u64 now) {
    if(raw >= MIC_CLIP || raw <= -MIC_CLIP) {
        d->clipped = now;
    }

    d->dc += ((float) raw - d->dc) * 0.002f;
    float v = (float) raw - d->dc;
    s16 sample = v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (s16) v;

    if(sample < d->columnLow) {
        d->columnLow = sample;
    }

    if(sample > d->columnHigh) {
        d->columnHigh = sample;
    }

    d->columnSum += v * v;
    if(++d->columnCount >= MIC_COLUMN) {
        mic_column(d);
    }

    if(d->state == MIC_RECORDING && d->recorded < MIC_RECORD_MAX) {
        d->record[d->recorded++] = sample;
    }
}

static void mic_read(mic_data* d) {
    if(!d->sampling) {
        return;
    }

    u32 end = micGetLastSampleOffset() & ~1u;
    if(end >= d->ringSize) {
        return;
    }

    u64 now = osGetTime();
    while(d->ringAt != end) {
        s16 raw = *(volatile s16*) (d->ring + d->ringAt);
        d->ringAt += 2;
        if(d->ringAt >= d->ringSize) {
            d->ringAt = 0;
        }

        // The first ones jump: only their offset is learnt.
        if(now - d->opened < MIC_WARM_UP) {
            d->dc += ((float) raw - d->dc) * 0.01f;
        } else {
            mic_sample(d, raw, now);
        }
    }
}

static void mic_set_gain(mic_data* d, int gain) {
    gain = gain < 0 ? 0 : gain > MIC_GAIN_MAX ? MIC_GAIN_MAX : gain;
    if(d->ready && R_SUCCEEDED(MICU_SetGain((u8) gain))) {
        d->gain = (u8) gain;
        // The silence sounds different now.
        d->floor = 0;
        d->usual = 0;
        d->loud = 0;
    }
}

// ---- the speakers ----

static bool mic_play(mic_data* d, s16* data, u32 frames, float left, float right) {
    d->noSound = !sound_dsp_start();
    if(d->noSound || data == NULL || frames == 0) {
        return false;
    }

    ndspChnReset(SOUND_TEST_CHANNEL);
    ndspChnSetInterp(SOUND_TEST_CHANNEL, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(SOUND_TEST_CHANNEL, NDSP_FORMAT_MONO_PCM16);
    ndspChnSetRate(SOUND_TEST_CHANNEL, (float) MIC_RATE);
    float mix[12] = {left, right};
    ndspChnSetMix(SOUND_TEST_CHANNEL, mix);

    DSP_FlushDataCache(data, frames * sizeof(s16));
    memset(&d->wave, 0, sizeof(d->wave));
    d->wave.data_vaddr = data;
    d->wave.nsamples = frames;
    ndspChnWaveBufAdd(SOUND_TEST_CHANNEL, &d->wave);
    return true;
}

static void mic_silence(mic_data* d) {
    if(mic_making_sound(d)) {
        ndspChnWaveBufClear(SOUND_TEST_CHANNEL);
    }

    d->state = MIC_LISTENING;
}

static void mic_make_tone(s16* out) {
    for(u32 i = 0; i < TONE_FRAMES; i++) {
        // A short rise and fall, so the ends do not click.
        u32 edge = i < TONE_FRAMES - 1 - i ? i : TONE_FRAMES - 1 - i;
        float envelope = edge < 400 ? (float) edge / 400.0f : 1.0f;
        out[i] = (s16) (sinf(2.0f * 3.14159265f * TONE_HZ * (float) i / MIC_RATE) * envelope * 14000.0f);
    }
}

static void mic_press(mic_data* d, int button) {
    mic_state was = d->state;
    mic_silence(d);

    switch(button) {
        case MIC_BUTTON_RECORD:
            if(was != MIC_RECORDING && d->sampling && d->record != NULL) {
                d->recorded = 0;
                d->state = MIC_RECORDING;
            }

            break;
        case MIC_BUTTON_LISTEN:
            if(was != MIC_PLAYING && mic_play(d, d->record, d->recorded, 1.0f, 1.0f)) {
                d->state = MIC_PLAYING;
            }

            break;
        case MIC_BUTTON_SPEAKERS:
            if(was != MIC_TONE_LEFT && was != MIC_TONE_RIGHT && mic_play(d, d->tone, TONE_FRAMES, 1.0f, 0.0f)) {
                d->state = MIC_TONE_LEFT;
            }

            break;
        default:
            break;
    }
}

// ---- the screen ----

static float mic_decibels(float level) {
    return level < 1.0f ? -90.0f : 20.0f * log10f(level / 32768.0f);
}

static float mic_fraction(float level) {
    float f = (mic_decibels(level) + 66.0f) / 60.0f;
    return f < 0 ? 0 : f > 1 ? 1 : f;
}

static void mic_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    mic_data* d = (mic_data*) data;
    const theme_current* t = theme();
    u64 now = osGetTime();

    float x = x1 + 8;
    float y = y1 + 8;
    float w = x2 - x1 - 16;
    float h = y2 - y1 - 16;
    widget_card(x, y, w, h);

    // Whether it works, first.
    const char* status = _("Speak or blow near the microphone.");
    u32 color = t->palette->text;
    int icon = ICON_MICROPHONE;
    if(!d->sampling) {
        status = _("The microphone could not be started.");
        color = t->palette->danger;
        icon = ICON_CIRCLE_X;
    } else if(d->heard) {
        status = _("The microphone works.");
        color = t->palette->success;
        icon = ICON_CIRCLE_CHECK;
    } else if(d->listening != 0 && now - d->listening > MIC_DEAF_AFTER) {
        status = d->floor >= MIC_HEARD_LEVEL ? _("Only a steady noise so far. If nothing around makes it, the microphone may be broken.")
                                             : _("Nothing heard yet. Raise the sensitivity and speak closer: if it stays so, the microphone may be broken.");
        color = t->palette->warning;
        icon = ICON_ALERT_TRIANGLE;
    }

    float lineH = widget_text_height(WIDGET_TEXT_SCALE);
    screen_draw_icon(icon, x + 10, y + 8, 16, color);
    screen_draw_text_wrap(status, x + 32, y + 8, WIDGET_TEXT_SCALE, color, x + w - 10);

    // The last seconds. The root of each value: a voice at arm's length would be a flat line otherwise.
    float gx = x + 10;
    float gw = w - 20;
    float gy = y + 8 + 3 * lineH + 4;
    float gh = h - (gy - y) - 40;
    screen_fill_round_rect(gx, gy, gw, gh, 4, THEME_ALPHA(t->palette->border, 0x30));
    float cy = gy + gh / 2;
    screen_fill_rect(gx, cy, gw, 1, THEME_ALPHA(t->palette->border, 0xA0));
    float step = gw / MIC_COLUMNS;
    u32 ink = d->state == MIC_RECORDING ? t->palette->danger : t->accent;
    for(u32 n = 0; n < d->count; n++) {
        u32 index = (d->next + MIC_COLUMNS - d->count + n) % MIC_COLUMNS;
        float up = sqrtf((float) d->high[index] / 32768.0f) * (gh / 2 - 2);
        float down = sqrtf(-(float) d->low[index] / 32768.0f) * (gh / 2 - 2);
        screen_fill_rect(gx + (float) (MIC_COLUMNS - d->count + n) * step, cy - up, step, up + down + 1, ink);
    }

    // How loud, now and at most a moment ago.
    char value[24];
    snprintf(value, sizeof(value), "%d dB", (int) mic_decibels(d->level));
    float by = y + h - 28;
    float bw = gw - 60;
    bool clipped = d->clipped != 0 && now - d->clipped < MIC_CLIP_SHOWN;
    widget_progress(gx, by, bw, 8, mic_fraction(d->level));
    screen_fill_rect(gx + bw * mic_fraction(d->peak) - 1, by - 2, 2, 12, clipped ? t->palette->danger : t->palette->text);
    screen_draw_text(value, gx + gw - widget_text_width(value, WIDGET_SMALL_SCALE), by - 2, WIDGET_SMALL_SCALE, t->palette->text);
    if(clipped) {
        widget_text_fit(_("Too loud: lower the sensitivity."), gx, by + 11, WIDGET_SMALL_SCALE, t->palette->danger, gw);
    }
}

#define GAIN_BUTTON 32

static float mic_gain_y(float y1) {
    return y1 + 84;
}

static void mic_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    mic_data* d = (mic_data*) data;
    const theme_current* t = theme();

    // What goes on.
    float x = x1 + 8;
    float w = x2 - x1 - 16;
    widget_card(x, y1 + 8, w, 66);
    float ty = y1 + 16;
    char line[64];
    if(d->state == MIC_RECORDING || d->state == MIC_PLAYING) {
        u32 total = d->state == MIC_RECORDING ? MIC_RECORD_MAX : d->recorded;
        u32 at = d->state == MIC_RECORDING ? d->recorded : ndspChnGetSamplePos(SOUND_TEST_CHANNEL);
        snprintf(line, sizeof(line), "%.1f / %.1f s", (double) at / MIC_RATE, (double) total / MIC_RATE);
        widget_text_centered(d->state == MIC_RECORDING ? _("Recording: speak now") : _("Playing what was recorded"), x + 8, x + w - 8, ty, WIDGET_TEXT_SCALE,
                             d->state == MIC_RECORDING ? t->palette->danger : t->accent);
        widget_text_centered(line, x + 8, x + w - 8, ty + 18, WIDGET_SMALL_SCALE, t->palette->textMuted);
        widget_progress(x + 20, ty + 38, w - 40, 6, total > 0 ? (float) at / (float) total : 0);
    } else if(d->state == MIC_TONE_LEFT || d->state == MIC_TONE_RIGHT) {
        bool left = d->state == MIC_TONE_LEFT;
        float half = (w - 24) / 2;
        widget_button_centered(x + 8, ty, half, 26, _("Left"), left);
        widget_button_centered(x + 16 + half, ty, half, 26, _("Right"), !left);
        if(d->oneSpeaker) {
            widget_text_fit(_("A 2DS has one speaker: use headphones."), x + 10, ty + 34, WIDGET_SMALL_SCALE, t->palette->textMuted, w - 20);
        }
    } else if(d->noSound) {
        screen_draw_text_wrap_centered(_("There is no sound without the DSP firmware: see Utilities."), x + 8, ty, WIDGET_SMALL_SCALE, t->palette->danger, x + w - 8);
    } else {
        screen_draw_text_wrap_centered(d->recorded > 0 ? _("Listen to what was recorded: it should sound clear. It is deleted when you leave.")
                                                       : _("Record up to 5 seconds and listen to them, or play a tone on the left speaker and then on the right one."),
                                       x + 8, ty, WIDGET_SMALL_SCALE, t->palette->textMuted, x + w - 8);
    }

    // The sensitivity.
    float gy = mic_gain_y(y1);
    widget_button_centered(x, gy, GAIN_BUTTON, 28, "-", false);
    widget_button_centered(x + w - GAIN_BUTTON, gy, GAIN_BUTTON, 28, "+", false);
    snprintf(line, sizeof(line), "%d", d->gain);
    float sx = x + GAIN_BUTTON + 10;
    float sw = w - 2 * (GAIN_BUTTON + 10);
    float valueW = widget_text_width(line, WIDGET_SMALL_SCALE);
    widget_text_fit(_("Sensitivity"), sx, gy, WIDGET_SMALL_SCALE, t->palette->textMuted, sw - valueW - 6);
    screen_draw_text(line, sx + sw - valueW, gy, WIDGET_SMALL_SCALE, t->palette->text);
    widget_progress(sx, gy + 18, sw, 6, (float) d->gain / MIC_GAIN_MAX);
    coach_anchor("mic.gain", x, gy, w, 28, true);

    bool recording = d->state == MIC_RECORDING;
    bool playing = d->state == MIC_PLAYING;
    bool tones = d->state == MIC_TONE_LEFT || d->state == MIC_TONE_RIGHT;
    widget_row_button(MIC_BUTTON_RECORD, MIC_BUTTON_COUNT, recording ? ICON_PLAYER_PAUSE : ICON_MICROPHONE, recording ? _("Stop") : _("Record"),
                      d->pressed == MIC_BUTTON_RECORD, !d->sampling, true);
    widget_row_button(MIC_BUTTON_LISTEN, MIC_BUTTON_COUNT, playing ? ICON_PLAYER_PAUSE : ICON_PLAYER_PLAY, playing ? _("Stop") : _("Listen"),
                      d->pressed == MIC_BUTTON_LISTEN, d->recorded == 0, false);
    widget_row_button(MIC_BUTTON_SPEAKERS, MIC_BUTTON_COUNT, tones ? ICON_PLAYER_PAUSE : ICON_VOLUME, tones ? _("Stop") : _("Tones"),
                      d->pressed == MIC_BUTTON_SPEAKERS, false, false);
}

// ---- opening and leaving ----

// The HOME menu and sleep: the microphone is let go meanwhile.
static void mic_apt_hook(APT_HookType hook, void* param) {
    mic_data* d = (mic_data*) param;
    switch(hook) {
        case APTHOOK_ONSUSPEND:
        case APTHOOK_ONSLEEP:
            mic_silence(d);
            mic_stop(d);
            break;
        case APTHOOK_ONRESTORE:
        case APTHOOK_ONWAKEUP:
            mic_start(d);
            break;
        default:
            break;
    }
}

static void mic_free(mic_data* d) {
    mic_silence(d);
    mic_stop(d);
    if(d->ready) {
        // As the console had it: other games use the microphone too.
        if(d->gainKnown) {
            MICU_SetGain(d->gainBefore);
        }

        if(d->powerKnown) {
            MICU_SetPower(d->powerBefore);
        }

        micExit();
    }

    if(d->playerPaused) {
        ndspChnSetPaused(0, false);
    }

    free(d->ring);
    if(d->record != NULL) {
        linearFree(d->record);
    }

    if(d->tone != NULL) {
        linearFree(d->tone);
    }

    mic_now = NULL;
    free(d);
}

void hwsound_exit() {
    if(mic_now != NULL) {
        aptUnhook(&mic_now->cookie);
        mic_free(mic_now);
    }
}

static void mic_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    mic_data* d = (mic_data*) data;
    u32 down = hidKeysDown();

    if(down & KEY_B) {
        ui_pop();
        ui_destroy(view);
        aptUnhook(&d->cookie);
        mic_free(d);
        return;
    }

    u64 now = osGetTime();
    if(d->listening == 0 && now - d->opened >= MIC_WARM_UP) {
        // Once the music has faded out.
        bgmusic_status music;
        bgmusic_get_status(&music);
        if(!music.playing || now - d->opened >= MIC_FADE_MAX) {
            d->listening = now;
        }
    }

    mic_read(d);

    if(d->state == MIC_RECORDING && d->recorded >= MIC_RECORD_MAX) {
        d->state = MIC_LISTENING;
    } else if(mic_making_sound(d) && d->wave.status == NDSP_WBUF_DONE) {
        bool left = d->state == MIC_TONE_LEFT;
        d->state = left && mic_play(d, d->tone, TONE_FRAMES, 0.0f, 1.0f) ? MIC_TONE_RIGHT : MIC_LISTENING;
    }

    int button = -1;
    if(down & KEY_A) {
        button = MIC_BUTTON_RECORD;
    } else if(down & KEY_X) {
        button = MIC_BUTTON_LISTEN;
    } else if(down & KEY_Y) {
        button = MIC_BUTTON_SPEAKERS;
    } else if(down & KEY_LEFT) {
        mic_set_gain(d, d->gain - MIC_GAIN_STEP);
    } else if(down & KEY_RIGHT) {
        mic_set_gain(d, d->gain + MIC_GAIN_STEP);
    }

    touchPosition pos;
    hidTouchRead(&pos);
    if(down & KEY_TOUCH) {
        d->pressed = widget_button_row_hit(&pos, MIC_BUTTON_COUNT);
        float gy = mic_gain_y(by1);
        if(widget_touched(&pos, bx1, gy - 4, GAIN_BUTTON + 16, 36)) {
            mic_set_gain(d, d->gain - MIC_GAIN_STEP);
        } else if(widget_touched(&pos, bx2 - GAIN_BUTTON - 16, gy - 4, GAIN_BUTTON + 16, 36)) {
            mic_set_gain(d, d->gain + MIC_GAIN_STEP);
        }
    } else if(hidKeysHeld() & KEY_TOUCH) {
        widget_button_row_hold(&d->pressed, &pos, MIC_BUTTON_COUNT);
    } else {
        if(d->pressed >= 0) {
            button = d->pressed;
        }

        d->pressed = -1;
    }

    if(button >= 0) {
        mic_press(d, button);
    }

    // The graph moves every frame.
    ui_wake();
}

void hwtest_sound_open() {
    mic_data* d = (mic_data*) calloc(1, sizeof(mic_data));
    if(d != NULL) {
        d->ring = (u8*) memalign(0x1000, MIC_RING_SIZE);
        d->record = (s16*) linearAlloc(MIC_RECORD_MAX * sizeof(s16));
        d->tone = (s16*) linearAlloc(TONE_FRAMES * sizeof(s16));
    }

    if(d == NULL || d->ring == NULL || d->record == NULL || d->tone == NULL) {
        if(d != NULL) {
            mic_free(d);
        }

        error_display(NULL, NULL, _("Failed to allocate microphone test data."));
        return;
    }

    memset(d->ring, 0, MIC_RING_SIZE);
    mic_make_tone(d->tone);
    d->pressed = -1;
    d->opened = osGetTime();

    u8 model = CFG_MODEL_3DS;
    CFGU_GetSystemModel(&model);
    d->oneSpeaker = model == CFG_MODEL_2DS;

    char name[8];
    if(audioview_background(name, sizeof(name))) {
        ndspChnSetPaused(0, true);
        d->playerPaused = true;
    }

    d->ready = R_SUCCEEDED(micInit(d->ring, MIC_RING_SIZE));
    if(d->ready) {
        d->ringSize = micGetSampleDataSize() & ~1u;
        d->gainKnown = R_SUCCEEDED(MICU_GetGain(&d->gainBefore));
        d->gain = d->gainBefore;
        d->powerKnown = R_SUCCEEDED(MICU_GetPower(&d->powerBefore));
        MICU_SetPower(true);
        mic_start(d);
    }

    mic_now = d;
    aptHook(&d->cookie, mic_apt_hook, d);

    ui_view* view = ui_create();
    view->name = _("Microphone and speakers");
    view->id = "Microphone and speakers";
    view->info = _("\uE000 record   \uE002 listen   \uE003 tones   \uE001 back");
    view->data = d;
    view->update = mic_update;
    view->drawTop = mic_draw_top;
    view->drawBottom = mic_draw_bottom;
    view->backArrow = true;
    ui_push(view);
}
