#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>

#include "../core/netpoll.h"
#include "ftpserver.h"
#include "guide.h"
#include "webserver.h"
#include "linkserver.h"
#include "../core/qrencode.h"
#include "section.h"
#include "settings.h"
#include "../core/backdrop.h"
#include "../core/bgmusic.h"
#include "update.h"
#include "pinpad.h"
#include "themeedit.h"
#include "../core/core.h"

// Settings: one list. Options change in place with Left/Right (or A, or a
// tap on a selected row); the top screen explains and previews the selection.

typedef enum {
    OPTION_THEME,
    OPTION_THEME_EDIT,     // The theme editor (themeedit.c).
    OPTION_ACCENT,
    OPTION_NIGHT,
    OPTION_BACKDROP,        // The top screen's animated background (core/backdrop.h).
    OPTION_LANGUAGE,
    OPTION_SOUNDS,
    OPTION_MUSIC,
    OPTION_FTP,
    OPTION_FTP_PORT,        // 5021, 5000 or 21 (ftpserver_port_choice).
    OPTION_FTP_MUSIC,
    OPTION_WEB,
    OPTION_WEB_PIN,
    OPTION_WEB_FIXED_PIN,   // Only with a fixed PIN: opens the keypad.
    OPTION_LINKS,           // Links sent from web pages (linkserver.h).
    OPTION_SERVERS_AWAKE,   // No sleep mode while the FTP or web server is on (core/awake.h).
    OPTION_CHANNEL,
    OPTION_AUTO_UPDATE,
    OPTION_CHECK_UPDATES,
    OPTION_CHANGELOG,
    OPTION_GUIDE,
    OPTION_COUNT
} settings_option;

#define ROW_PITCH (WIDGET_ROW_HEIGHT + WIDGET_ROW_GAP)
#define PAD 8
#define VOLUME_STEP 5
#define HEADER_HEIGHT 18   // A group's name above its first row: smaller than a row, never selected.

// Sounds and Music carry a volume slider under their selector, in the same box.
static u32* settingsmenu_slider_value(settings_option option) {
    settings_data* settings = settings_get();
    return option == OPTION_SOUNDS ? &settings->soundVolume : option == OPTION_MUSIC ? &settings->musicVolume : NULL;
}

// The fixed PIN's row shows only while the PIN is fixed.
static bool settingsmenu_visible(u32 index) {
    return index != OPTION_WEB_FIXED_PIN || settings_get()->webPinMode == WEB_PIN_FIXED;
}

static float settingsmenu_row_height(u32 index) {
    if(!settingsmenu_visible(index)) {
        return 0;
    }

    return settingsmenu_slider_value((settings_option) index) != NULL ? widget_row_slider_height() : WIDGET_ROW_HEIGHT;
}

// The next visible row in a direction (1 or -1), wrapping.
static u32 settingsmenu_next_visible(u32 from, int direction) {
    u32 i = from;
    do {
        i = (i + OPTION_COUNT + (direction < 0 ? OPTION_COUNT - 1 : 1)) % OPTION_COUNT;
    } while(!settingsmenu_visible(i) && i != from);

    return i;
}

// The name of the group that starts at this row, or NULL: the rows go in groups of related options.
static const char* settingsmenu_group(u32 index) {
    switch(index) {
        case OPTION_THEME: return _("Appearance");
        case OPTION_SOUNDS: return _("Sound");
        case OPTION_FTP: return _("Servers");
        case OPTION_CHANNEL: return _("Updates");
        case OPTION_GUIDE: return _("Help");
        default: return NULL;
    }
}

// Where a row starts, from the top of the list (below its group's name, if it is the group's first row).
static float settingsmenu_row_top(u32 index) {
    float top = 0;
    for(u32 i = 0; i < index; i++) {
        if(settingsmenu_group(i) != NULL) {
            top += HEADER_HEIGHT;
        }

        if(settingsmenu_visible(i)) {
            top += settingsmenu_row_height(i) + WIDGET_ROW_GAP;
        }
    }

    if(index < OPTION_COUNT && settingsmenu_group(index) != NULL) {
        top += HEADER_HEIGHT;
    }

    return top;
}

// Where a row's block starts: its group's name above it, when it has one, is shown with it.
static float settingsmenu_block_top(u32 index) {
    return settingsmenu_row_top(index) - (settingsmenu_group(index) != NULL ? HEADER_HEIGHT : 0);
}

// How wide a song's name may be in the Background music row.
#define SETTINGSMENU_SONG_WIDTH 90

// Background music's choices: Off and the made styles, then (with songs in /nsa/music/) all of them and each one.
static u32 settingsmenu_music_choices() {
    u32 songs = bgmusic_song_count();
    return BGMUSIC_SONGS + (songs > 0 ? 1 + songs : 0);
}

// The choice the settings say, among those. A song that is not in the folder any more counts as all of them.
static u32 settingsmenu_music_choice(settings_data* settings) {
    if(settings->music != BGMUSIC_SONGS) {
        return settings->music < BGMUSIC_SONGS ? settings->music : BGMUSIC_OFF;
    }

    if(settings->musicSong[0] != '\0') {
        char name[BGMUSIC_SONG_NAME_MAX];
        for(u32 i = 0; i < bgmusic_song_count(); i++) {
            bgmusic_song_name(i, name, sizeof(name));
            if(strcmp(name, settings->musicSong) == 0) {
                return BGMUSIC_SONGS + 1 + i;
            }
        }
    }

    return BGMUSIC_SONGS;
}

static void settingsmenu_music_pick(settings_data* settings, u32 choice) {
    if(choice < BGMUSIC_SONGS) {
        settings->music = choice;
        settings->musicSong[0] = '\0';
    } else {
        settings->music = BGMUSIC_SONGS;
        settings->musicSong[0] = '\0';
        if(choice > BGMUSIC_SONGS) {
            bgmusic_song_name(choice - BGMUSIC_SONGS - 1, settings->musicSong, sizeof(settings->musicSong));
        }
    }

    bgmusic_set_song(settings->musicSong);
    bgmusic_set((bgmusic_style) settings->music, settings->musicVolume);
}

// A song's name as the row shows it: the file name without its extension.
static void settingsmenu_song_title(const char* file, char* out, size_t size) {
    snprintf(out, size, "%s", file);
    char* dot = strrchr(out, '.');
    if(dot != NULL && dot != out) {
        *dot = '\0';
    }
}

// The volume applies as it moves; saving waits for the finger to lift.
static void settingsmenu_apply_volumes() {
    settings_data* settings = settings_get();
    sound_set((sound_mode) settings->sounds, settings->soundVolume);
    bgmusic_set((bgmusic_style) settings->music, settings->musicVolume);
}

typedef struct {
    u32 selected;
    float scroll;
    u64 nextMove;

    bool touching;
    bool dragged;
    int sliding;         // The row whose slider a finger is on, or -1.
    bool barDrag;        // A finger holds the scrollbar.
    widget_press press;
    u16 touchStartY;
    u16 lastTouchY;
    widget_scroller scroller;   // A flick's coasting, and the arrows to the top and the end.
} settingsmenu_data;

static icon_id settingsmenu_icon(settings_option option) {
    static const icon_id icons[OPTION_COUNT] = {
            ICON_PALETTE, ICON_PENCIL, ICON_COLOR_SWATCH, ICON_MOON, ICON_STAR, ICON_LANGUAGE, ICON_VOLUME, ICON_MUSIC, ICON_SERVER,
            ICON_SERVER, ICON_PLAYER_PAUSE, ICON_DEVICE_DESKTOP, ICON_SHIELD_LOCK, ICON_KEY, ICON_WORLD, ICON_MOON, ICON_GIT_BRANCH, ICON_REFRESH, ICON_WORLD_DOWNLOAD, ICON_LIST_DETAILS, ICON_INFO_CIRCLE
    };

    return icons[option];
}

static const char* settingsmenu_label(settings_option option) {
    switch(option) {
        case OPTION_THEME: return _("Theme");
        case OPTION_THEME_EDIT: return _("Edit the theme");
        case OPTION_ACCENT: return _("Accent colour");
        case OPTION_NIGHT: return _("Night mode");
        case OPTION_BACKDROP: return _("Animated background");
        case OPTION_LANGUAGE: return _("Language");
        case OPTION_SOUNDS: return _("Sounds");
        case OPTION_MUSIC: return _("Background music");
        case OPTION_CHANNEL: return _("Update channel");
        case OPTION_AUTO_UPDATE: return _("Check at start");
        case OPTION_FTP: return _("FTP server");
        case OPTION_FTP_PORT: return _("FTP port");
        case OPTION_FTP_MUSIC: return _("Pause music for FTP");
        case OPTION_WEB: return _("Web server");
        case OPTION_WEB_PIN: return _("Web PIN");
        case OPTION_WEB_FIXED_PIN: return _("Fixed PIN");
        case OPTION_LINKS: return _("Links from web pages");
        case OPTION_SERVERS_AWAKE: return _("Servers with the lid closed");
        case OPTION_CHECK_UPDATES: return _("Check for updates");
        case OPTION_CHANGELOG: return _("Changelog");
        case OPTION_GUIDE: return _("Guide");
        default: return "";
    }
}

static const char* settingsmenu_on_off(bool on) {
    return on ? _("On") : _("Off");
}

// The value shown between ‹ ›, or NULL for an action.
static const char* settingsmenu_value(settings_option option) {
    settings_data* settings = settings_get();
    switch(option) {
        // A theme from the SD card has the name its file gives: by content, never cached by address.
        case OPTION_THEME: return i18n_translate_text(theme_get(settings->theme)->name);
        case OPTION_ACCENT: return _(theme_accent_get(settings->accent)->name);
        case OPTION_NIGHT:
            return settings->night == THEME_NIGHT_ON ? _("On") : settings->night == THEME_NIGHT_AUTO ? _("Automatic") : _("Off");
        case OPTION_BACKDROP:
            return settings->backdrop == BACKDROP_BUBBLES ? _("Bubbles") : settings->backdrop == BACKDROP_SNOW ? _("Snow")
                   : settings->backdrop == BACKDROP_STARS ? _("Starry sky") : settings->backdrop == BACKDROP_FIREFLIES ? _("Fireflies")
                   : settings->backdrop == BACKDROP_FOREST ? _("Enchanted forest") : settings->backdrop == BACKDROP_THREADS ? _("Threads of light")
                   : settings->backdrop == BACKDROP_ENERGY ? _("Energy") : _("Off");
        case OPTION_LANGUAGE: return i18n_language_name(settings->language);
        case OPTION_SOUNDS: return settings->sounds == SOUNDS_ALL ? _("All") : settings->sounds == SOUNDS_ALERTS ? _("Alerts") : _("Off");
        case OPTION_MUSIC: {
            if(settings->music == BGMUSIC_SONGS) {
                // A song by its name (by content: never cached by address), or all of them.
                static char title[BGMUSIC_SONG_NAME_MAX + 4];
                if(settings->musicSong[0] == '\0') {
                    return _("My songs");
                }

                // Short enough for the row (the top screen says it whole).
                settingsmenu_song_title(settings->musicSong, title, sizeof(title));
                if(widget_text_width(title, WIDGET_SMALL_SCALE) > SETTINGSMENU_SONG_WIDTH) {
                    size_t len = strlen(title);
                    do {
                        // One character less (back to the start of a UTF-8 sequence), and "..." after it.
                        do {
                            len--;
                        } while(len > 0 && ((u8) title[len] & 0xC0) == 0x80);

                        snprintf(title + len, sizeof(title) - len, "...");
                    } while(len > 1 && widget_text_width(title, WIDGET_SMALL_SCALE) > SETTINGSMENU_SONG_WIDTH);
                }

                return title;
            }

            return settings->music == BGMUSIC_LIFT ? _("Lift") : settings->music == BGMUSIC_CALM ? _("Calm") : settings->music == BGMUSIC_SHOP ? _("Shop") : _("Off");
        }
        case OPTION_CHANNEL: return settings->channel == UPDATE_CHANNEL_BETA ? _("Beta") : _("Stable");
        case OPTION_AUTO_UPDATE: return settingsmenu_on_off(settings->autoUpdate);
        case OPTION_FTP: return ftpserver_running() && net_stuck() ? _("Not responding") : ftpserver_running() ? _("On") : ftpserver_waiting() ? _("Waiting for Wi-Fi") : settingsmenu_on_off(false);
        case OPTION_FTP_PORT: {
            static char port[8];
            snprintf(port, sizeof(port), "%u", ftpserver_port_valid(settings->ftpPort) ? (unsigned) settings->ftpPort : FTP_SERVER_PORT);
            return port;
        }
        case OPTION_FTP_MUSIC: return settingsmenu_on_off(settings->ftpPausesMusic);
        case OPTION_WEB: return webserver_running() && net_stuck() ? _("Not responding") : webserver_running() ? _("On") : webserver_waiting() ? _("Waiting for Wi-Fi") : settingsmenu_on_off(false);
        case OPTION_WEB_PIN: return settings->webPinMode == WEB_PIN_FIXED ? _("Fixed") : settings->webPinMode == WEB_PIN_NONE ? _("None") : _("Random");
        case OPTION_WEB_FIXED_PIN: return settings->webPin;
        case OPTION_LINKS: return linkserver_running() ? _("On") : linkserver_waiting() ? _("Waiting for Wi-Fi") : settingsmenu_on_off(false);
        case OPTION_SERVERS_AWAKE: return settingsmenu_on_off(settings->serversAwake);
        default: return NULL;
    }
}

static u32 settingsmenu_step(u32 value, u32 count, int direction) {
    return (value + count + (direction < 0 ? count - 1 : 1)) % count;
}

static void settingsmenu_save() {
    Result res = settings_save();
    if(R_FAILED(res)) {
        error_display_res(NULL, NULL, res, _("Failed to save settings."));
    }
}

// The fixed PIN typed on the numeric keypad: six digits.
static void settingsmenu_pin_typed(ui_view* view, void* data, SwkbdButton button, const char* response) {
    if(button != SWKBD_BUTTON_CONFIRM) {
        return;
    }

    settings_data* settings = settings_get();
    snprintf(settings->webPin, sizeof(settings->webPin), "%s", response);
    settings->webPinMode = WEB_PIN_FIXED;
    settingsmenu_save();
    webserver_apply_pin();
}

// Changes an option by one step, or runs an action (direction 0: A or a tap).
static void settingsmenu_change(settings_option option, int direction) {
    settings_data* settings = settings_get();
    int step = direction != 0 ? direction : 1;

    switch(option) {
        case OPTION_THEME:
            settings->theme = settingsmenu_step(settings->theme, theme_count(), step);
            break;
        case OPTION_THEME_EDIT:
            if(direction == 0) {
                themeedit_open();
            }
            return;
        case OPTION_ACCENT:
            settings->accent = settingsmenu_step(settings->accent, theme_accent_count(), step);
            break;
        case OPTION_NIGHT:
            settings->night = (theme_night_mode) settingsmenu_step(settings->night, 3, step);
            break;
        case OPTION_BACKDROP:
            settings->backdrop = settingsmenu_step(settings->backdrop, BACKDROP_COUNT, step);
            backdrop_set((backdrop_style) settings->backdrop);
            break;
        case OPTION_LANGUAGE:
            // Too many to step through: a list.
            if(direction == 0) {
                languagemenu_open();
            }
            return;
        case OPTION_SOUNDS:
            settings->sounds = settingsmenu_step(settings->sounds, 3, step);
            break;
        case OPTION_MUSIC:
            settingsmenu_music_pick(settings, settingsmenu_step(settingsmenu_music_choice(settings), settingsmenu_music_choices(), step));
            break;
        case OPTION_CHANNEL:
            settings->channel = settings->channel == UPDATE_CHANNEL_BETA ? UPDATE_CHANNEL_STABLE : UPDATE_CHANNEL_BETA;
            break;
        case OPTION_AUTO_UPDATE:
            settings->autoUpdate = !settings->autoUpdate;
            break;
        case OPTION_FTP:
            // On, or waiting for the Wi-Fi to start: off. Off: on now, or once there is Wi-Fi.
            if(ftpserver_running() || ftpserver_waiting()) {
                ftpserver_stop();
                settings->ftpServer = false;
            } else {
                ftpserver_start_when_online();
                settings->ftpServer = true;
            }
            break;
        case OPTION_FTP_PORT: {
            u32 index = 0;
            while(index < FTP_PORT_CHOICES && ftpserver_port_choice(index) != settings->ftpPort) {
                index++;
            }

            settings->ftpPort = ftpserver_port_choice(settingsmenu_step(index < FTP_PORT_CHOICES ? index : 0, FTP_PORT_CHOICES, step));
            // A running server moves to the new port now (clients connected on the old one are dropped).
            if(ftpserver_running() || ftpserver_waiting()) {
                ftpserver_stop();
                ftpserver_start_when_online();
            }

            break;
        }
        case OPTION_FTP_MUSIC:
            settings->ftpPausesMusic = !settings->ftpPausesMusic;
            break;
        case OPTION_WEB:
            if(webserver_running() || webserver_waiting()) {
                webserver_stop();
                settings->webServer = false;
            } else {
                webserver_start_when_online();
                settings->webServer = true;
            }
            break;
        case OPTION_WEB_PIN:
            settings->webPinMode = settingsmenu_step(settings->webPinMode, WEB_PIN_MODES, step);
            if(settings->webPinMode == WEB_PIN_FIXED && strlen(settings->webPin) != 6) {
                webserver_random_pin(settings->webPin, sizeof(settings->webPin));
            }

            settingsmenu_save();
            webserver_apply_pin();
            return;
        case OPTION_WEB_FIXED_PIN:
            // The keypad: type six digits, or the turning arrows for a random one.
            if(direction == 0) {
                pinpad_display(_("Web PIN (6 digits)"), settings->webPin, NULL, settingsmenu_pin_typed);
            }
            return;
        case OPTION_LINKS:
            if(linkserver_running() || linkserver_waiting()) {
                linkserver_stop();
                settings->linkServer = false;
            } else {
                linkserver_start_when_online();
                settings->linkServer = true;
            }
            break;
        case OPTION_SERVERS_AWAKE:
            settings->serversAwake = !settings->serversAwake;
            break;
        case OPTION_CHECK_UPDATES:
            if(direction == 0) {
                update_check_start(false);
            }
            return;
        case OPTION_CHANGELOG:
            if(direction == 0) {
                update_show_history();
            }
            return;
        case OPTION_GUIDE:
            if(direction == 0) {
                guide_open();
            }
            return;
        default:
            return;
    }

    settings_apply();
    settingsmenu_save();
}

static float settingsmenu_total_height() {
    return settingsmenu_row_top(OPTION_COUNT) - WIDGET_ROW_GAP;
}

static void settingsmenu_clamp_scroll(settingsmenu_data* menu, float viewHeight) {
    float max = settingsmenu_total_height() - viewHeight;
    if(menu->scroll > max) {
        menu->scroll = max;
    }

    if(menu->scroll < 0) {
        menu->scroll = 0;
    }
}

static void settingsmenu_reveal(settingsmenu_data* menu, float viewHeight) {
    float top = settingsmenu_row_top(menu->selected);
    float height = settingsmenu_row_height(menu->selected);
    if(settingsmenu_block_top(menu->selected) < menu->scroll) {
        menu->scroll = settingsmenu_block_top(menu->selected);
    } else if(top + height > menu->scroll + viewHeight) {
        menu->scroll = top + height - viewHeight;
    }

    settingsmenu_clamp_scroll(menu, viewHeight);
}

static float settingsmenu_max_scroll(float viewHeight) {
    return settingsmenu_total_height() - viewHeight;
}

// The right and bottom edges of the rows' area, where the jump arrows float.
static float settingsmenu_rows_right(float x2) {
    return x2 - PAD - WIDGET_SCROLLBAR_WIDTH - 4;
}

static bool settingsmenu_repeat(settingsmenu_data* menu, u32 key) {
    if(hidKeysDown() & key) {
        menu->nextMove = osGetTime() + 400;
        return true;
    }

    if((hidKeysHeld() & key) && osGetTime() >= menu->nextMove) {
        menu->nextMove = osGetTime() + 120;
        return true;
    }

    return false;
}

static void settingsmenu_update(ui_view* view, void* data, float bx1, float by1, float bx2, float by2) {
    settingsmenu_data* menu = (settingsmenu_data*) data;
    float viewHeight = by2 - by1 - 2 * PAD;

    view->name = _("Settings");
    view->backArrow = true;
    if(settings_get()->music != BGMUSIC_OFF) {
        bgmusic_status music;
        bgmusic_get_status(&music);
        if(music.generating || music.playing) {
            ui_wake();
        }
    }

    view->info = settingsmenu_slider_value((settings_option) menu->selected) != NULL ? _("\uE000 change   \uE002 \uE003 volume   \uE001 back") : _(" change    back");

    if(hidKeysDown() & KEY_B) {
        ui_pop();
        free(menu);
        ui_destroy(view);
        return;
    }

    widget_scroller_step(&menu->scroller, &menu->scroll, settingsmenu_max_scroll(viewHeight), menu->touching && menu->dragged);

    u32 last = menu->selected;
    if(hidKeysDown() & KEY_ZL) {
        // ZL and ZR (a New 3DS) go to the first and the last row, as the floating arrows do.
        menu->selected = 0;
    } else if(hidKeysDown() & KEY_ZR) {
        menu->selected = OPTION_COUNT - 1;
    } else if(settingsmenu_repeat(menu, KEY_DOWN)) {
        menu->selected = settingsmenu_next_visible(menu->selected, 1);
    } else if(settingsmenu_repeat(menu, KEY_UP)) {
        menu->selected = settingsmenu_next_visible(menu->selected, -1);
    } else if(hidKeysDown() & (KEY_R | KEY_L)) {
        // Left and Right change the option, so L and R turn a page: the first row
        // that was not shown (or the one a page above) becomes the top one.
        u32 page = (u32) ((viewHeight - WIDGET_ROW_HEIGHT) / ROW_PITCH) + 1;
        u32 first = 0;
        while(first + 1 < OPTION_COUNT && settingsmenu_row_top(first) < menu->scroll) {
            first++;
        }
        if(hidKeysDown() & KEY_R) {
            menu->selected = first + page < OPTION_COUNT ? first + page : OPTION_COUNT - 1;
        } else {
            menu->selected = first > page ? first - page : 0;
        }

        if(!settingsmenu_visible(menu->selected)) {
            menu->selected = settingsmenu_next_visible(menu->selected, -1);
        }

        menu->scroll = settingsmenu_block_top(menu->selected);
        settingsmenu_clamp_scroll(menu, viewHeight);
    } else if(settingsmenu_slider_value((settings_option) menu->selected) != NULL && (settingsmenu_repeat(menu, KEY_X) || settingsmenu_repeat(menu, KEY_Y))) {
        u32* volume = settingsmenu_slider_value((settings_option) menu->selected);
        if(hidKeysDown() & KEY_X || hidKeysHeld() & KEY_X) {
            *volume = *volume + VOLUME_STEP > 100 ? 100 : *volume + VOLUME_STEP;
        } else {
            *volume = *volume < VOLUME_STEP ? 0 : *volume - VOLUME_STEP;
        }

        settingsmenu_apply_volumes();
        settings_apply();
        settingsmenu_save();
    } else if(hidKeysDown() & KEY_RIGHT) {
        settingsmenu_change((settings_option) menu->selected, 1);
    } else if(hidKeysDown() & KEY_LEFT) {
        settingsmenu_change((settings_option) menu->selected, -1);
    } else if(hidKeysDown() & KEY_A) {
        settingsmenu_change((settings_option) menu->selected, 0);
        return;
    }

    if(menu->selected != last) {
        widget_scroller_stop(&menu->scroller);
        settingsmenu_reveal(menu, viewHeight);
    }

    // Touch: a tap selects a row, a tap on the selected row changes it; a drag scrolls.
    touchPosition pos;
    hidTouchRead(&pos);
    float rowsRight = settingsmenu_rows_right(bx2);
    float rowsBottom = by2 - PAD;
    if((hidKeysDown() & KEY_TOUCH) && widget_scroller_jump_down(&menu->scroller, menu->scroll, settingsmenu_max_scroll(viewHeight), rowsRight, rowsBottom, &pos)) {
        menu->touching = false;
    } else if(hidKeysDown() & KEY_TOUCH) {
        widget_scroller_stop(&menu->scroller);
        menu->touching = true;
        menu->dragged = false;
        menu->touchStartY = menu->lastTouchY = pos.py;
        widget_press_end(&menu->press);
        menu->sliding = -1;
        menu->barDrag = widget_scrollbar_touched(&pos, bx2 - PAD - WIDGET_SCROLLBAR_WIDTH, by1 + PAD, viewHeight, viewHeight, settingsmenu_total_height());
        if(menu->barDrag) {
            menu->scroll = widget_scrollbar_offset(by1 + PAD, viewHeight, viewHeight, settingsmenu_total_height(), pos.py);
            settingsmenu_clamp_scroll(menu, viewHeight);
        } else if(pos.py >= by1 + PAD && pos.py < by2 - PAD) {
            float offset = pos.py - by1 - PAD + menu->scroll;
            for(u32 index = 0; index < OPTION_COUNT; index++) {
                float top = settingsmenu_row_top(index);
                if(offset < top || offset >= top + settingsmenu_row_height(index)) {
                    continue;
                }

                if(settingsmenu_slider_value((settings_option) index) != NULL && offset - top >= WIDGET_ROW_HEIGHT - 2) {
                    // A finger on a slider takes it, wherever along the bar.
                    menu->sliding = (int) index;
                    menu->selected = index;
                } else if(offset - top < WIDGET_ROW_HEIGHT) {
                    widget_press_begin(&menu->press, (int) index, true, pos.px, pos.py);
                }

                break;
            }
        }
    }

    if(menu->scroller.jumpTouch != WIDGET_JUMP_NONE) {
        int which = widget_scroller_jump_track(&menu->scroller, menu->scroll, settingsmenu_max_scroll(viewHeight), rowsRight, rowsBottom, &pos);
        if(which != WIDGET_JUMP_NONE) {
            menu->selected = which == WIDGET_JUMP_TOP ? 0 : OPTION_COUNT - 1;
            settingsmenu_reveal(menu, viewHeight);
        }
    } else if(menu->touching && menu->barDrag && (hidKeysHeld() & KEY_TOUCH)) {
        menu->scroll = widget_scrollbar_offset(by1 + PAD, viewHeight, viewHeight, settingsmenu_total_height(), pos.py);
        settingsmenu_clamp_scroll(menu, viewHeight);
    } else if(menu->touching && menu->sliding >= 0 && (hidKeysHeld() & KEY_TOUCH)) {
        float trackX, trackWidth, centerY;
        widget_row_slider_track(bx1 + PAD, 0, bx2 - bx1 - 2 * PAD - WIDGET_SCROLLBAR_WIDTH - 4, &trackX, &trackWidth, &centerY);
        float fraction = ((float) pos.px - trackX) / trackWidth;
        fraction = fraction < 0 ? 0 : fraction > 1 ? 1 : fraction;
        *settingsmenu_slider_value((settings_option) menu->sliding) = ((u32) (fraction * 100 / VOLUME_STEP + 0.5f)) * VOLUME_STEP;
        settingsmenu_apply_volumes();
    } else if(menu->touching && (hidKeysHeld() & KEY_TOUCH) && !(hidKeysDown() & KEY_TOUCH)) {
        if(abs((int) pos.py - (int) menu->touchStartY) > 6) {
            menu->dragged = true;
            menu->press.cancelled = true;
        }

        if(menu->dragged) {
            int dy = (int) pos.py - (int) menu->lastTouchY;
            menu->scroll -= dy;
            widget_scroller_drag(&menu->scroller, dy);
            settingsmenu_clamp_scroll(menu, viewHeight);
        }

        menu->lastTouchY = pos.py;
    } else if(menu->touching && (hidKeysUp() & KEY_TOUCH)) {
        menu->touching = false;
        if(menu->barDrag) {
            menu->barDrag = false;
            return;
        }

        if(menu->sliding >= 0) {
            menu->sliding = -1;
            settings_apply();
            settingsmenu_save();
            sound_play(SOUND_TICK);
            return;
        }

        int index = menu->press.index;
        bool released = widget_press_on(&menu->press, index);
        widget_press_end(&menu->press);
        if(released) {
            if((u32) index == menu->selected) {
                settingsmenu_change((settings_option) menu->selected, 0);
            } else {
                menu->selected = (u32) index;
            }
        }
    }
}

static const char* settingsmenu_help(settings_option option) {
    settings_data* settings = settings_get();
    switch(option) {
        case OPTION_THEME: return _("How the menus look. Your own themes are .json files in /nsa/themes/ on the SD card: they are listed after the others.");
        case OPTION_THEME_EDIT: return _("Change the theme in use value by value, its colours with a finger, and see it at once. A built-in theme is saved as a new one of your own.");
        case OPTION_ACCENT: return _("The colour of buttons, selections and bars.");
        case OPTION_NIGHT: return _("Dark colours. Automatic: from 20:00 to 8:00.");
        case OPTION_BACKDROP:
            return settings->backdrop == BACKDROP_OFF ? _("Off: the top screen's plain background. An animation keeps the screen drawing all the time, which uses a little more battery.")
                   : settings->backdrop <= BACKDROP_FIREFLIES ? _("Moves behind the top screen in the accent colour, at different depths: with the 3D slider up it floats behind the screen. It stops while a transfer runs.")
                                                               : _("Moves behind the top screen in colours of its own, at different depths: with the 3D slider up it floats behind the screen. It stops while a transfer runs.");
        case OPTION_LANGUAGE: return _("Pick NSA's language from a list. System: the console's language when NSA has it, else English.");
        case OPTION_SOUNDS:
            return settings->sounds == SOUNDS_ALL ? _("All: a tick for buttons and touches, and a tune when something ends or fails.")
                   : settings->sounds == SOUNDS_ALERTS ? _("Alerts: only when something ends well or fails (a transfer, an install).")
                                                       : _("Off: no sounds. They need the DSP firmware (dspfirm.cdc).");
        case OPTION_MUSIC:
            if(settings->music == BGMUSIC_SONGS) {
                return settings->musicSong[0] == '\0' ? _("All my songs: the files in /nsa/music/ (MP3, WAV, FLAC or Ogg), one after another in a random order.")
                                                      : _("One of your songs, from /nsa/music/, over and over.");
            }

            return settings->music == BGMUSIC_LIFT ? _("Lift: soft lift music, made by the console as it plays, in a loop of half a minute.")
                   : settings->music == BGMUSIC_CALM ? _("Calm: slower and sparser, in a loop of about forty seconds.")
                   : settings->music == BGMUSIC_SHOP ? _("Shop: a soft bossa with marimba, electric piano and bass, in a loop of about forty seconds.")
                   : bgmusic_song_count() == 0 ? _("Off: no music. It needs the DSP firmware (dspfirm.cdc). Your own songs: put MP3, WAV, FLAC or Ogg files in /nsa/music/ and they show up here.")
                                               : _("Off: no music. It needs the DSP firmware (dspfirm.cdc). Your songs in /nsa/music/ come after the made ones.");
        case OPTION_CHANNEL:
            return settings->channel == UPDATE_CHANNEL_BETA
                   ? _("Beta: the newest release, beta or stable. The changelog lists every release since yours.")
                   : _("Stable: stable releases only. The changelog lists everything since yours, betas included.");
        case OPTION_AUTO_UPDATE:
            return settings->autoUpdate ? _("On: look for an update when NSA starts and ask before installing it.")
                                        : _("Off: only look for updates from this screen.");
        case OPTION_FTP: return _("Only the SD card, no password. Driving the console and SITE INSTALL need the file sdmc:/nsa/remote.flag.");
        case OPTION_FTP_MUSIC:
            return settings->ftpPausesMusic ? _("On: the music stops while a file goes through the FTP server and comes back after. Transfers go a little faster: 2-3% on an Old 3DS, 3-6% on a New 3DS.")
                                            : _("Off: the music goes on during FTP transfers, which go a little slower (2-3% on an Old 3DS, 3-6% on a New 3DS). Off by default.");
        case OPTION_FTP_PORT:
            return settings->ftpPort == 5000 ? _("5000: the port ftpd uses, so a client's saved connection works as it is. \"Receive from a computer\" needs it too: the FTP server pauses while that screen is open.")
                   : settings->ftpPort == 21 ? _("21: FTP's own port, the one a client tries when none is given.")
                                             : _("5021: NSA's own port, free of \"Receive from a computer\" (5000). The default.");
        case OPTION_WEB: return _("A page to manage the console from a computer's browser: titles, saves, files, installing, the screen, button remapping, settings. It asks for the PIN shown here. Plain HTTP, only on your Wi-Fi.");
        case OPTION_WEB_PIN:
            return settings->webPinMode == WEB_PIN_FIXED ? _("Fixed: the PIN stays the same between launches. Change it in the row below.")
                   : settings->webPinMode == WEB_PIN_NONE ? _("None: the page opens without a PIN. Plain HTTP: anyone on your Wi-Fi can then install and delete things. Only for a network you trust.")
                                                          : _("Random: a new PIN each time the server starts. When a browser asks for it, the console shows it on the bottom screen.");
        case OPTION_WEB_FIXED_PIN: return _("Type the PIN on the keypad, or press the turning arrows there for a random one. Pages already open have to type it again.");
        case OPTION_LINKS: return _("A store's \"Send to 3DS\" button (as for 3dsDL) or a phone on your Wi-Fi can send links to this console at http://3ds.local/. The console asks before it downloads anything.");
        case OPTION_SERVERS_AWAKE:
            return settings->serversAwake ? _("On: while the FTP or web server is on, the console does not go to sleep. Closing the lid turns the screens off and the servers go on working. The battery runs down as if the console were open.")
                                          : _("Off: closing the lid puts the console to sleep, and the FTP and web servers stop until it is opened again. Off by default.");
        case OPTION_CHECK_UPDATES: return _("Look for a newer release in your channel now.");
        case OPTION_CHANGELOG: return _("Every release up to yours, betas and stables, newest first.");
        case OPTION_GUIDE: return _("How NSA works, in short chapters. When an update adds something, NSA offers only the new chapters.");
        default: return "";
    }
}

// A few bars that rise and fall: quick while a song is being made, slow while one plays.
static void settingsmenu_draw_equalizer(float x, float y, float width, float maxHeight, u32 bars, bool busy, u32 color) {
    float time = (float) (osGetTime() % 100000) / 1000.0f;
    float speed = busy ? 9.0f : 3.0f;
    float step = width / bars;
    for(u32 i = 0; i < bars; i++) {
        float h = 0.25f + 0.75f * (0.5f + 0.5f * sinf(time * speed + i * 1.7f) * sinf(time * speed * 0.37f + i * 0.9f + 1.0f));
        float height = maxHeight * h;
        screen_fill_rect(x + i * step, y + maxHeight - height, step > 3 ? step - 2 : step, height, color);
    }
}

static void settingsmenu_draw_preview(settings_option option, float x, float y, float width) {
    const theme_current* t = theme();
    settings_data* settings = settings_get();

    if(option == OPTION_ACCENT) {
        u32 count = theme_accent_count();
        float step = width / count;
        float r = 12;
        for(u32 i = 0; i < count; i++) {
            const theme_accent* accent = theme_accent_get(i);
            float cx = x + step * i + step / 2;
            float cy = y + r + 2;
            if(i == settings->accent) {
                screen_fill_circle(cx, cy, r + 3, t->palette->text);
                screen_fill_circle(cx, cy, r + 1.5f, t->palette->surface);
            }

            screen_fill_circle(cx, cy, r, t->night ? accent->night : accent->day);
            widget_text_centered(_(accent->name), cx - step / 2, cx + step / 2, cy + r + 4, WIDGET_SMALL_SCALE, t->palette->textMuted);
        }

        return;
    }

    if(option == OPTION_MUSIC) {
        bgmusic_status music;
        bgmusic_get_status(&music);
        char status[96 + BGMUSIC_SONG_NAME_MAX] = "";
        if(settings->music == BGMUSIC_OFF) {
            return;
        } else if(settings->music == BGMUSIC_SONGS) {
            if(music.noSongs) {
                snprintf(status, sizeof(status), "%s", settings->musicSong[0] != '\0' ? _("That song is not in /nsa/music/ any more, or it cannot be played.")
                                                                                     : _("No songs it can play in /nsa/music/."));
                screen_draw_text_wrap(status, x, y - 2, WIDGET_SMALL_SCALE, t->palette->warning, x + width);
                return;
            }

            if(music.song[0] != '\0') {
                char title[BGMUSIC_SONG_NAME_MAX];
                settingsmenu_song_title(music.song, title, sizeof(title));
                snprintf(status, sizeof(status), _("Playing: %s"), title);
            }
        } else if(music.generating && music.playing) {
            snprintf(status, sizeof(status), _("Playing the last song; a new one is being made: %lu%%"), music.progress);
        } else if(music.generating) {
            snprintf(status, sizeof(status), _("Making a song: %lu%%"), music.progress);
        } else if(music.playing) {
            snprintf(status, sizeof(status), "%s", _("Playing"));
        }

        widget_text_fit(status, x, y - 2, WIDGET_SMALL_SCALE, t->palette->textMuted, width);
        if(music.generating) {
            widget_progress(x, y + 14, width, 4, (float) music.progress / 100.0f);
        }

        settingsmenu_draw_equalizer(x, y + 24, width, 28, 28, music.generating, t->accent);
        return;
    }

    char line[128];
    if(option == OPTION_FTP) {
        char address[64];
        ftpserver_address(address, sizeof(address));
        snprintf(line, sizeof(line), "FTP: %s", address);
    } else if(option == OPTION_FTP_PORT) {
        char address[64];
        ftpserver_address(address, sizeof(address));
        snprintf(line, sizeof(line), "FTP: %s", address);
    } else if(option == OPTION_WEB) {
        char address[64];
        char pin[16];
        webserver_address(address, sizeof(address));
        webserver_pin(pin, sizeof(pin));
        snprintf(line, sizeof(line), pin[0] != '\0' ? "%s  PIN %s" : "%s", address, pin);
    } else if(option == OPTION_LINKS) {
        char address[96];
        linkserver_address(address, sizeof(address));
        snprintf(line, sizeof(line), "%s", address);
    } else if(option == OPTION_WEB_PIN || option == OPTION_WEB_FIXED_PIN) {
        char pin[16];
        webserver_pin(pin, sizeof(pin));
        snprintf(line, sizeof(line), "PIN %s", pin[0] != '\0' ? pin : webserver_running() ? _("none") : "-");
    } else if(option == OPTION_FTP_MUSIC) {
        snprintf(line, sizeof(line), "%s", settings->music == BGMUSIC_OFF ? _("The background music is off.")
                                           : settings->ftpPausesMusic && ftpserver_holding_music() ? _("Now: paused for an FTP transfer")
                                                                                                   : _("Now: playing"));
    } else if(option == OPTION_SERVERS_AWAKE) {
        snprintf(line, sizeof(line), "%s", awake_held() ? _("Now: the console stays awake") : _("Now: the console can sleep"));
    } else if(option == OPTION_NIGHT) {
        snprintf(line, sizeof(line), "%s %s", _("Now:"), t->night ? _("night") : _("day"));
    } else if(option == OPTION_GUIDE) {
        u32 seen, total;
        guide_progress(&seen, &total);
        snprintf(line, sizeof(line), _("%lu of %lu chapters seen"), seen, total);
    } else if(option == OPTION_CHANNEL || option == OPTION_AUTO_UPDATE || option == OPTION_CHECK_UPDATES || option == OPTION_CHANGELOG) {
        snprintf(line, sizeof(line), "%s %s", _("Installed:"), VERSION_STRING);
    } else {
        // Theme and language: a sample of the widgets in the current look.
        widget_button(x, y, 120, 28, ICON_CHECK, _("Button"), true);
        widget_progress(x + 132, y + 10, width - 132, 8, 0.64f);
        if(option == OPTION_THEME) {
            // Over the sample: whether the theme is one of the SD card's, and the first file in /nsa/themes/ that could
            // not be read, with why (in English: it is about the file's contents).
            const char* errors = theme_custom_errors();
            bool custom = theme_is_custom(settings->theme);
            float ly = y - (custom && errors[0] != '\0' ? 30 : 16);
            if(custom) {
                screen_draw_text(_("From the SD card"), x, ly, WIDGET_SMALL_SCALE, t->palette->textMuted);
                ly += 14;
            }

            if(errors[0] != '\0') {
                char first[160];
                snprintf(first, sizeof(first), "%s %.*s", _("Not read:"), (int) strcspn(errors, "\n"), errors);
                widget_text_fit(first, x, ly, WIDGET_SMALL_SCALE, t->palette->danger, width);
            }
        }

        return;
    }

    screen_draw_text(line, x, y + 6, WIDGET_TEXT_SCALE, t->palette->text);
}

// The web page's address and PIN as a QR code, to open it from a phone's camera: dark modules on a white square with
// a quiet zone of 4 modules. Made again only when the address changes.
void settingsmenu_draw_web_qr(float x, float y, float side) {
    static qr_code qr;
    static char encoded[96] = "";

    char address[64];
    char pin[16];
    webserver_address(address, sizeof(address));
    webserver_pin(pin, sizeof(pin));

    char url[96];
    snprintf(url, sizeof(url), pin[0] != '\0' ? "%s/?pin=%s" : "%s/", address, pin);
    if(strcmp(url, encoded) != 0) {
        if(!qr_encode(url, &qr)) {
            encoded[0] = '\0';
            return;
        }

        string_copy(encoded, url, sizeof(encoded));
    }

    widget_qr_code(&qr, x, y, side);
}

static void settingsmenu_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    settingsmenu_data* menu = (settingsmenu_data*) data;
    const theme_current* t = theme();
    settings_option option = (settings_option) menu->selected;

    float cardX = x1 + 12;
    float cardY = y1 + 14;
    float cardW = x2 - x1 - 24;
    float cardH = y2 - y1 - 28;
    widget_card(cardX, cardY, cardW, cardH);

    float x = cardX + 16;
    float y = cardY + 14;
    screen_draw_icon(settingsmenu_icon(option), x, y, 22, t->accent);
    screen_draw_text(settingsmenu_label(option), x + 30, y + 1, WIDGET_TITLE_SCALE, t->palette->text);

    y += 32;

    // The web server running: its QR code on the right, the help beside it.
    float qrSide = 0;
    if((option == OPTION_WEB || option == OPTION_WEB_PIN || option == OPTION_WEB_FIXED_PIN) && webserver_running()) {
        qrSide = cardH - 70;
        if(qrSide > 132) {
            qrSide = 132;
        }

        settingsmenu_draw_web_qr(cardX + cardW - 12 - qrSide, cardY + 12, qrSide);
        qrSide += 12;
    }

    // Beside the QR code there is room for less: a shorter text, which ends above the address.
    float helpHeight = 0;
    const char* help = qrSide > 0 ? _("Open this address in a browser and type the PIN, or scan the code with a phone: the page opens already signed in.")
                                  : settingsmenu_help(option);
    screen_get_string_size_wrap(NULL, &helpHeight, help, WIDGET_TEXT_SCALE, WIDGET_TEXT_SCALE, cardW - 32 - qrSide);
    screen_draw_text_wrap(help, x, y, WIDGET_TEXT_SCALE, t->palette->textMuted, cardX + cardW - 16 - qrSide);

    settingsmenu_draw_preview(option, x, cardY + cardH - 56, cardW - 32);
}

static void settingsmenu_draw_bottom(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    settingsmenu_data* menu = (settingsmenu_data*) data;
    float viewHeight = y2 - y1 - 2 * PAD;
    settingsmenu_clamp_scroll(menu, viewHeight);

    float rowX = x1 + PAD;
    float rowW = x2 - x1 - 2 * PAD - WIDGET_SCROLLBAR_WIDTH - 4;

    screen_set_clip(x1, y1 + PAD / 2, x2 - x1, y2 - y1 - PAD);
    for(u32 i = 0; i < OPTION_COUNT; i++) {
        float y = y1 + PAD + settingsmenu_row_top(i) - menu->scroll;
        const char* group = settingsmenu_group(i);
        if(y + settingsmenu_row_height(i) < y1 || y - (group != NULL ? HEADER_HEIGHT : 0) > y2) {
            continue;
        }

        if(group != NULL) {
            float textH = widget_text_height(WIDGET_SMALL_SCALE);
            screen_draw_text(group, rowX + 6, y - HEADER_HEIGHT + (HEADER_HEIGHT - textH) / 2 - 1, WIDGET_SMALL_SCALE, theme()->palette->textMuted);
        }

        if(!settingsmenu_visible(i)) {
            continue;
        }

        settings_option option = (settings_option) i;
        u32* volume = settingsmenu_slider_value(option);

        // Where a guided tour finds it (coach.h).
        static const char* const anchors[OPTION_COUNT] = {
                "settings.theme", "settings.theme_edit", "settings.accent", "settings.night", "settings.backdrop", "settings.language", "settings.sounds", "settings.music",
                "settings.ftp", "settings.ftp_port", "settings.ftp_music", "settings.web", "settings.web_pin", "settings.web_fixed_pin", "settings.links", "settings.servers_awake", "settings.channel", "settings.auto_update",
                "settings.check_updates", "settings.changelog", "settings.guide"
        };
        coach_anchor(anchors[i], rowX, y, rowW, settingsmenu_row_height(i), i == menu->selected);
        if(volume != NULL) {
            char percent[8];
            snprintf(percent, sizeof(percent), "%lu%%", *volume);
            widget_row_with_slider(rowX, y, rowW, settingsmenu_icon(option), settingsmenu_label(option), theme()->palette->text, settingsmenu_value(option), i == menu->selected, (float) *volume / 100.0f, percent);
            if(option == OPTION_MUSIC && settings_get()->music != BGMUSIC_OFF) {
                bgmusic_status music;
                bgmusic_get_status(&music);
                // Left of the selector's value: its arrows and text take about this much. A long value (a song's
                // name) leaves no room beside the label: the top screen has the big one.
                float valueBlock = widget_text_width(settingsmenu_value(option), WIDGET_SMALL_SCALE) + 2 * 12 + 4 * 2 + 8;
                if((music.generating || music.playing) && valueBlock <= 100) {
                    settingsmenu_draw_equalizer(rowX + rowW - valueBlock - 28, y + 7, 20, 12, 5, music.generating, i == menu->selected ? theme()->onAccent : theme()->accent);
                }
            }
        } else {
            // Language opens a list: its name and a chevron, not the arrows of a value that steps.
            bool opens = option == OPTION_LANGUAGE || option == OPTION_WEB_FIXED_PIN;
            bool chevron = opens || option == OPTION_CHANGELOG || option == OPTION_GUIDE;
            widget_row(rowX, y, rowW, WIDGET_ROW_HEIGHT, settingsmenu_icon(option), settingsmenu_label(option), theme()->palette->text, opens ? NULL : settingsmenu_value(option), i == menu->selected);
            if(chevron) {
                float right = widget_row_chevron(rowX + rowW - 8, y, WIDGET_ROW_HEIGHT, i == menu->selected);
                if(opens) {
                    const char* name = settingsmenu_value(option);
                    float nameW = widget_text_width(name, WIDGET_SMALL_SCALE);
                    screen_draw_text(name, right - nameW, y + (WIDGET_ROW_HEIGHT - widget_text_height(WIDGET_SMALL_SCALE)) / 2, WIDGET_SMALL_SCALE, i == menu->selected ? theme()->onAccent : theme()->palette->textMuted);
                }
            }
        }

        widget_press_draw(&menu->press, (int) i, rowX, y, rowW, WIDGET_ROW_HEIGHT, theme()->def->radiusSmall, i == menu->selected ? theme()->onAccent : theme()->palette->text, false);
    }
    screen_clear_clip();

    widget_scrollbar(x2 - PAD - WIDGET_SCROLLBAR_WIDTH, y1 + PAD, viewHeight, menu->scroll, viewHeight, settingsmenu_total_height());
    widget_scroller_draw(&menu->scroller, menu->scroll, settingsmenu_max_scroll(viewHeight), settingsmenu_rows_right(x2), y2 - PAD);
}

void settingsmenu_open() {
    settingsmenu_data* data = (settingsmenu_data*) calloc(1, sizeof(settingsmenu_data));
    if(data == NULL) {
        error_display(NULL, NULL, "Failed to allocate settings data.");
        return;
    }

    data->press.index = -1;
    data->sliding = -1;
    // Themes copied to the SD card since NSA started show up, and songs put in /nsa/music/.
    settings_get()->theme = theme_reload_custom(settings_get()->theme);
    bgmusic_scan_songs();

    ui_view* view = ui_create();
    view->name = _("Settings");
    view->info = _(" change    back");
    view->data = data;
    view->update = settingsmenu_update;
    view->drawTop = settingsmenu_draw_top;
    view->drawBottom = settingsmenu_draw_bottom;
    ui_push(view);
}
