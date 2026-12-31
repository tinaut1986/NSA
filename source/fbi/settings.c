#include <stdio.h>
#include <string.h>

#include <3ds.h>
#include <jansson.h>

#include "settings.h"
#include "../core/core.h"
#include "../core/backdrop.h"
#include "../core/bgmusic.h"
#include "datetime.h"
#include "brightness.h"
#include "ftpserver.h"

#define SETTINGS_PATH "sdmc:" APP_DATA_DIR "settings.json"

static settings_data settings = {
        .channel = UPDATE_CHANNEL_STABLE,
        .autoUpdate = true,
        .webServer = false,
        .linkServer = true,
        .ftpPort = 5021,
        .ftpServer = true,   // Serving files is on by default; driving the console needs sdmc:/nsa/remote.flag.
        .theme = 0,
        .accent = 0,
        .night = THEME_NIGHT_OFF,
        .sounds = SOUNDS_ALL,
        .soundVolume = 60,
        .music = BGMUSIC_SHOP,
        .musicVolume = 50,
        .brightnessLowest = 16,
        .brightnessHighest = 142,
        .language = LANGUAGE_SYSTEM,
        .titles = {.media = 7, .kinds = 0x3F, .regions = 0x1F, .group = true, .sort = 0, .grid = false, .tile = 1},
        .tickets = {.states = 3, .kinds = 0x3F, .media = 3, .group = true, .sort = 0, .grid = false, .tile = 1},
        .files = {.directories = true, .files = true, .cias = true, .tickets = true, .hidden = false, .sort = 0, .grid = false, .tile = 2},
        .extsave = {.sd = true, .nand = true, .byId = false, .grid = false, .tile = 1},
        .pending = {.sd = true, .nand = true},
        .mods = {.states = 3, .sort = 0, .grid = false, .tile = 1},
        .store = {.kinds = 3, .others = true, .categories = 0x1FFF, .sort = 0, .grid = false, .tile = 2, .shown = 0}
};

static const char* night_ids[] = {"off", "on", "auto"};

static u32 settings_find(const char** ids, u32 count, const char* id) {
    for(u32 i = 0; i < count; i++) {
        if(strcmp(ids[i], id) == 0) {
            return i;
        }
    }

    return 0;
}

static bool settings_get_bool(json_t* object, const char* key, bool fallback) {
    json_t* value = json_object_get(object, key);
    return json_is_boolean(value) ? json_is_true(value) : fallback;
}

static u32 settings_get_uint(json_t* object, const char* key, u32 fallback, u32 max) {
    json_t* value = json_object_get(object, key);
    if(!json_is_integer(value)) {
        return fallback;
    }

    json_int_t number = json_integer_value(value);
    return number >= 0 && number <= (json_int_t) max ? (u32) number : fallback;
}

// The main menu's layout. settings.json keeps it as
//   "menu_layout": {"shown": [{"id": "sd", "col": 0, "row": 0, "big": true}, ...], "hidden": ["advanced"]}
// and mainmenu.c works with the same thing as one line, "sd:00B,...|advanced" (settings_data.menu). NSA 0.16 and older
// kept that line as "menu", without places: it is still read.

// An id fit for the line: short, and none of its separators.
static bool settings_menu_id_ok(const char* id) {
    size_t len = strlen(id);
    return len > 0 && len < 16 && strpbrk(id, ",|:") == NULL;
}

static void settings_menu_from_json(json_t* layout) {
    char text[sizeof(settings.menu)];
    size_t len = 0;
    text[0] = '\0';

    json_t* shown = json_object_get(layout, "shown");
    size_t i;
    json_t* item;
    json_array_foreach(shown, i, item) {
        const char* id = json_string_value(json_object_get(item, "id"));
        if(id == NULL || !settings_menu_id_ok(id) || len + 24 >= sizeof(text)) {
            continue;
        }

        u32 col = settings_get_uint(item, "col", 99, 9);
        u32 row = settings_get_uint(item, "row", 99, 9);
        if(len > 0) {
            text[len++] = ',';
        }

        if(col <= 9 && row <= 9) {
            len += snprintf(text + len, sizeof(text) - len, "%s:%lu%lu%s", id, col, row, settings_get_bool(item, "big", false) ? "B" : "");
        } else {
            len += snprintf(text + len, sizeof(text) - len, "%s", id);
        }
    }

    text[len++] = '|';
    text[len] = '\0';
    json_t* hidden = json_object_get(layout, "hidden");
    bool first = true;
    json_array_foreach(hidden, i, item) {
        const char* id = json_string_value(item);
        if(id == NULL || !settings_menu_id_ok(id) || len + 18 >= sizeof(text)) {
            continue;
        }

        len += snprintf(text + len, sizeof(text) - len, "%s%s", first ? "" : ",", id);
        first = false;
    }

    string_copy(settings.menu, text, sizeof(settings.menu));
}

static json_t* settings_menu_to_json() {
    json_t* shown = json_array();
    json_t* hidden = json_array();
    bool inHidden = false;
    const char* c = settings.menu;
    while(*c != '\0') {
        if(*c == '|' || *c == ',') {
            inHidden |= *c == '|';
            c++;
            continue;
        }

        char id[16];
        size_t len = 0;
        while(*c != '\0' && *c != ',' && *c != '|' && *c != ':') {
            if(len < sizeof(id) - 1) {
                id[len++] = *c;
            }

            c++;
        }

        id[len] = '\0';
        json_t* entry = json_pack("{s:s}", "id", id);
        if(*c == ':') {
            c++;
            if(c[0] >= '0' && c[0] <= '9' && c[1] >= '0' && c[1] <= '9') {
                json_object_set_new(entry, "col", json_integer(c[0] - '0'));
                json_object_set_new(entry, "row", json_integer(c[1] - '0'));
                c += 2;
            }

            json_object_set_new(entry, "big", json_boolean(*c == 'B'));
            while(*c != '\0' && *c != ',' && *c != '|') {
                c++;
            }
        }

        if(inHidden) {
            json_array_append_new(hidden, json_string(id));
            json_decref(entry);
        } else {
            json_array_append_new(shown, entry);
        }
    }

    return json_pack("{s:o,s:o}", "shown", shown, "hidden", hidden);
}

// Remote install's layout. settings.json keeps it as
//   "remote_layout": {"tiles": ["3ds", "pc", "qr"], "hidden_tiles": ["url"], "bar": ["history", "ftp"],
//                     "hidden_bar": ["web"], "bar_row": 2}
// and remoteinstall.c works with it as one line, "3ds,pc,qr|url;history,ftp|web;2" (settings_data.remoteMenu).
// NSA 0.16 and older kept only the tiles' order as "remote_menu": it is still read.

// Appends the ids of `array` to `text`, comma separated.
static size_t settings_remote_ids(json_t* array, char* text, size_t len, size_t size) {
    size_t i;
    json_t* item;
    bool first = true;
    json_array_foreach(array, i, item) {
        const char* id = json_string_value(item);
        if(id == NULL || !settings_menu_id_ok(id) || strpbrk(id, ";") != NULL || len + 18 >= size) {
            continue;
        }

        len += snprintf(text + len, size - len, "%s%s", first ? "" : ",", id);
        first = false;
    }

    return len;
}

static void settings_remote_from_json(json_t* layout) {
    char text[sizeof(settings.remoteMenu)];
    size_t len = 0;
    text[0] = '\0';
    len = settings_remote_ids(json_object_get(layout, "tiles"), text, len, sizeof(text));
    len += snprintf(text + len, sizeof(text) - len, "|");
    len = settings_remote_ids(json_object_get(layout, "hidden_tiles"), text, len, sizeof(text));
    len += snprintf(text + len, sizeof(text) - len, ";");
    len = settings_remote_ids(json_object_get(layout, "bar"), text, len, sizeof(text));
    len += snprintf(text + len, sizeof(text) - len, "|");
    len = settings_remote_ids(json_object_get(layout, "hidden_bar"), text, len, sizeof(text));
    snprintf(text + len, sizeof(text) - len, ";%lu", settings_get_uint(layout, "bar_row", 2, 2));
    string_copy(settings.remoteMenu, text, sizeof(settings.remoteMenu));
}

// One section of the line ("a,b|c") as its shown and hidden arrays.
static void settings_remote_section(const char* c, const char* end, json_t* shown, json_t* hidden) {
    bool inHidden = false;
    while(c < end) {
        if(*c == ',' || *c == '|') {
            inHidden |= *c == '|';
            c++;
            continue;
        }

        char id[16];
        size_t len = 0;
        while(c < end && *c != ',' && *c != '|') {
            if(len < sizeof(id) - 1) {
                id[len++] = *c;
            }

            c++;
        }

        id[len] = '\0';
        json_array_append_new(inHidden ? hidden : shown, json_string(id));
    }
}

static json_t* settings_remote_to_json() {
    json_t* tiles = json_array();
    json_t* hiddenTiles = json_array();
    json_t* bar = json_array();
    json_t* hiddenBar = json_array();
    const char* text = settings.remoteMenu;
    const char* tilesEnd = strchr(text, ';');
    if(tilesEnd == NULL) {
        tilesEnd = text + strlen(text);
    }

    settings_remote_section(text, tilesEnd, tiles, hiddenTiles);
    int row = 2;
    if(*tilesEnd == ';') {
        const char* barEnd = strchr(tilesEnd + 1, ';');
        if(barEnd == NULL) {
            barEnd = tilesEnd + 1 + strlen(tilesEnd + 1);
        }

        settings_remote_section(tilesEnd + 1, barEnd, bar, hiddenBar);
        if(*barEnd == ';' && barEnd[1] >= '0' && barEnd[1] <= '2') {
            row = barEnd[1] - '0';
        }
    }

    return json_pack("{s:o,s:o,s:o,s:o,s:i}", "tiles", tiles, "hidden_tiles", hiddenTiles, "bar", bar, "hidden_bar", hiddenBar, "bar_row", row);
}

void settings_load() {
    // Off everywhere: with 5% of the system core during transfers (xferturn.h) the music costs an Old 3DS's FTP only 2-3%.
    settings.ftpPausesMusic = false;

    json_error_t err;
    json_t* json = json_load_file(SETTINGS_PATH, 0, &err);
    if(!json_is_object(json)) {
        json_decref(json);
        return;
    }

    json_t* channel = json_object_get(json, "channel");
    if(json_is_string(channel)) {
        settings.channel = strcmp(json_string_value(channel), "beta") == 0 ? UPDATE_CHANNEL_BETA : UPDATE_CHANNEL_STABLE;
    }

    json_t* autoUpdate = json_object_get(json, "auto_update");
    if(json_is_boolean(autoUpdate)) {
        settings.autoUpdate = json_is_true(autoUpdate);
    }

    json_t* ftpServer = json_object_get(json, "ftp_server");
    if(json_is_boolean(ftpServer)) {
        settings.ftpServer = json_is_true(ftpServer);
    }

    json_t* webServer = json_object_get(json, "web_server");
    if(json_is_boolean(webServer)) {
        settings.webServer = json_is_true(webServer);
    }

    json_t* linkServer = json_object_get(json, "link_server");
    if(json_is_boolean(linkServer)) {
        settings.linkServer = json_is_true(linkServer);
    }

    json_t* webPinMode = json_object_get(json, "web_pin_mode");
    if(json_is_string(webPinMode)) {
        const char* m = json_string_value(webPinMode);
        settings.webPinMode = strcmp(m, "fixed") == 0 ? WEB_PIN_FIXED : strcmp(m, "none") == 0 ? WEB_PIN_NONE : WEB_PIN_RANDOM;
    }

    json_t* webPin = json_object_get(json, "web_pin");
    if(json_is_string(webPin) && strlen(json_string_value(webPin)) == 6 && strspn(json_string_value(webPin), "0123456789") == 6) {
        strcpy(settings.webPin, json_string_value(webPin));
    }

    json_t* ftpPausesMusic = json_object_get(json, "ftp_pauses_music");
    if(json_is_boolean(ftpPausesMusic)) {
        settings.ftpPausesMusic = json_is_true(ftpPausesMusic);
    }

    settings.ftpMusicAsked = json_is_true(json_object_get(json, "ftp_music_asked"));
    settings.serversAwake = json_is_true(json_object_get(json, "servers_awake"));

    json_t* ftpPort = json_object_get(json, "ftp_port");
    if(json_is_integer(ftpPort) && ftpserver_port_valid((u32) json_integer_value(ftpPort))) {
        settings.ftpPort = (u32) json_integer_value(ftpPort);
    }

    // The themes on the SD card first: the one saved may be one of them ("sd:...").
    theme_load_custom();
    json_t* theme = json_object_get(json, "theme");
    if(json_is_string(theme)) {
        settings.theme = theme_find(json_string_value(theme));
    }

    json_t* accent = json_object_get(json, "accent");
    if(json_is_string(accent)) {
        settings.accent = theme_accent_find(json_string_value(accent));
    }

    settings.sounds = settings_get_uint(json, "sounds", settings.sounds, SOUNDS_ALL);
    settings.soundVolume = settings_get_uint(json, "sound_volume", settings.soundVolume, 100);
    settings.music = settings_get_uint(json, "music", settings.music, BGMUSIC_COUNT - 1);
    settings.musicVolume = settings_get_uint(json, "music_volume", settings.musicVolume, 100);
    settings.backdrop = settings_get_uint(json, "backdrop", settings.backdrop, BACKDROP_COUNT - 1);
    json_t* musicSong = json_object_get(json, "music_song");
    if(json_is_string(musicSong)) {
        string_copy(settings.musicSong, json_string_value(musicSong), sizeof(settings.musicSong));
    }
    settings.playerRepeat = settings_get_uint(json, "player_repeat", settings.playerRepeat, 2);
    json_t* brightnessCustom = json_object_get(json, "brightness_custom");
    if(json_is_boolean(brightnessCustom)) {
        settings.brightnessCustom = json_is_true(brightnessCustom);
    }

    settings.brightnessLowest = settings_get_uint(json, "brightness_lowest", settings.brightnessLowest, BRIGHTNESS_HIGHEST);
    settings.brightnessHighest = settings_get_uint(json, "brightness_highest", settings.brightnessHighest, BRIGHTNESS_HIGHEST);
    if(settings.brightnessLowest < BRIGHTNESS_LOWEST) {
        settings.brightnessLowest = BRIGHTNESS_LOWEST;
    }

    if(settings.brightnessHighest < settings.brightnessLowest) {
        settings.brightnessHighest = settings.brightnessLowest;
    }

    json_t* night = json_object_get(json, "night_mode");
    if(json_is_string(night)) {
        settings.night = (theme_night_mode) settings_find(night_ids, 3, json_string_value(night));
    }

    json_t* menuLayout = json_object_get(json, "menu_layout");
    json_t* menu = json_object_get(json, "menu");
    if(json_is_object(menuLayout)) {
        settings_menu_from_json(menuLayout);
    } else if(json_is_string(menu)) {
        string_copy(settings.menu, json_string_value(menu), sizeof(settings.menu));
    }

    json_t* remoteLayout = json_object_get(json, "remote_layout");
    json_t* remoteMenu = json_object_get(json, "remote_menu");
    if(json_is_object(remoteLayout)) {
        settings_remote_from_json(remoteLayout);
    } else if(json_is_string(remoteMenu)) {
        string_copy(settings.remoteMenu, json_string_value(remoteMenu), sizeof(settings.remoteMenu));
    }

    json_t* dateTime = json_object_get(json, "date_time");
    if(json_is_object(dateTime)) {
        settings.datetime.clock = settings_get_uint(dateTime, "clock", 0, 2);
        settings.datetime.order = settings_get_uint(dateTime, "order", 0, 2);
        settings.datetime.summer = settings_get_uint(dateTime, "summer", 0, 2);
        settings.datetime.syncOnStart = settings_get_bool(dateTime, "sync_on_start", false);
        json_t* zone = json_object_get(dateTime, "zone");
        if(json_is_string(zone)) {
            string_copy(settings.datetime.zone, json_string_value(zone), sizeof(settings.datetime.zone));
        }
    }

    json_t* guideSeen = json_object_get(json, "guide_seen");
    if(json_is_string(guideSeen)) {
        string_copy(settings.guideSeen, json_string_value(guideSeen), sizeof(settings.guideSeen));
    }

    // A console that ran NSA before the guide existed already knows what came before v0.8 (v0.7 is 0x0007 in
    // guide.c's GUIDE_VERSION); with no settings.json at all it stays 0: a first start.
    settings.guideKnown = settings_get_uint(json, "guide_known", 0x0007, 0xFFFF);

    json_t* language = json_object_get(json, "language");
    if(json_is_string(language)) {
        settings.language = i18n_language_from_code(json_string_value(language));
    }

    json_t* titles = json_object_get(json, "titles");
    if(json_is_object(titles)) {
        settings.titles.tile = settings_get_uint(titles, "tile", settings.titles.tile, 3);
        settings.titles.media = settings_get_uint(titles, "media", settings.titles.media, 7);
        settings.titles.kinds = settings_get_uint(titles, "kinds", settings.titles.kinds, 0x3F);
        settings.titles.regions = settings_get_uint(titles, "regions", settings.titles.regions, 0x1F);
        settings.titles.group = settings_get_bool(titles, "group", settings.titles.group);
        settings.titles.sort = settings_get_uint(titles, "sort", settings.titles.sort, 2);
        settings.titles.sortReverse = settings_get_bool(titles, "sortReverse", settings.titles.sortReverse);
        settings.titles.grid = settings_get_bool(titles, "grid", settings.titles.grid);
    }

    json_t* tickets = json_object_get(json, "tickets");
    if(json_is_object(tickets)) {
        settings.tickets.states = settings_get_uint(tickets, "states", settings.tickets.states, 3);
        settings.tickets.kinds = settings_get_uint(tickets, "kinds", settings.tickets.kinds, 0x3F);
        settings.tickets.media = settings_get_uint(tickets, "media", settings.tickets.media, 3);
        settings.tickets.group = settings_get_bool(tickets, "group", settings.tickets.group);
        settings.tickets.sort = settings_get_uint(tickets, "sort", settings.tickets.sort, 1);
        settings.tickets.sortReverse = settings_get_bool(tickets, "sortReverse", settings.tickets.sortReverse);
        settings.tickets.tile = settings_get_uint(tickets, "tile", settings.tickets.tile, 3);
        settings.tickets.grid = settings_get_bool(tickets, "grid", settings.tickets.grid);
    }

    json_t* files = json_object_get(json, "files");
    if(json_is_object(files)) {
        settings.files.directories = settings_get_bool(files, "directories", settings.files.directories);
        settings.files.files = settings_get_bool(files, "files", settings.files.files);
        settings.files.cias = settings_get_bool(files, "cias", settings.files.cias);
        settings.files.tickets = settings_get_bool(files, "tickets", settings.files.tickets);
        settings.files.hidden = settings_get_bool(files, "hidden", settings.files.hidden);
        settings.files.sort = settings_get_uint(files, "sort", settings.files.sort, 2);
        settings.files.sortReverse = settings_get_bool(files, "sortReverse", settings.files.sortReverse);
        settings.files.grid = settings_get_bool(files, "grid", settings.files.grid);
        settings.files.tile = settings_get_uint(files, "tile", settings.files.tile, 3);
    }

    json_t* extsave = json_object_get(json, "extsave");
    if(json_is_object(extsave)) {
        settings.extsave.sd = settings_get_bool(extsave, "sd", settings.extsave.sd);
        settings.extsave.nand = settings_get_bool(extsave, "nand", settings.extsave.nand);
        settings.extsave.byId = settings_get_bool(extsave, "by_id", settings.extsave.byId);
        settings.extsave.sortReverse = settings_get_bool(extsave, "sortReverse", settings.extsave.sortReverse);
        settings.extsave.tile = settings_get_uint(extsave, "tile", settings.extsave.tile, 3);
        settings.extsave.grid = settings_get_bool(extsave, "grid", settings.extsave.grid);
    }

    json_t* store = json_object_get(json, "store");
    if(json_is_object(store)) {
        settings.store.kinds = settings_get_uint(store, "kinds", settings.store.kinds, 3);
        settings.store.categories = settings_get_uint(store, "categories_shown", settings.store.categories, 0x1FFF);
        settings.store.sort = settings_get_uint(store, "sort", settings.store.sort, 3);
        settings.store.grid = settings_get_bool(store, "grid", settings.store.grid);
        settings.store.tile = settings_get_uint(store, "tile", settings.store.tile, 3);
        settings.store.shown = settings_get_uint(store, "shown", settings.store.shown, 2);
        settings.store.updated = settings_get_uint(store, "updated", settings.store.updated, 3);
        settings.store.sortReverse = settings_get_bool(store, "sortReverse", settings.store.sortReverse);
        settings.store.others = settings_get_bool(store, "others", settings.store.others);
    }

    json_t* pending = json_object_get(json, "pending");
    if(json_is_object(pending)) {
        settings.pending.sd = settings_get_bool(pending, "sd", settings.pending.sd);
        settings.pending.nand = settings_get_bool(pending, "nand", settings.pending.nand);
    }

    json_t* mods = json_object_get(json, "mods");
    if(json_is_object(mods)) {
        settings.mods.states = settings_get_uint(mods, "states", settings.mods.states, 7);
        settings.mods.sort = settings_get_uint(mods, "sort", settings.mods.sort, 2);
        settings.mods.sortReverse = settings_get_bool(mods, "sortReverse", settings.mods.sortReverse);
        settings.mods.tile = settings_get_uint(mods, "tile", settings.mods.tile, 3);
        settings.mods.grid = settings_get_bool(mods, "grid", settings.mods.grid);
    }

    json_decref(json);
}

void settings_apply() {
    theme_select(settings.theme, settings.accent, settings.night);
    i18n_set_language(settings.language);
    sound_set((sound_mode) settings.sounds, settings.soundVolume);
    bgmusic_set_song(settings.musicSong);
    backdrop_set((backdrop_style) settings.backdrop);
    bgmusic_set((bgmusic_style) settings.music, settings.musicVolume);
    datetime_apply();
}

Result settings_save() {
    Result res = 0;

    FS_Archive sdmcArchive = 0;
    if(R_SUCCEEDED(res = FSUSER_OpenArchive(&sdmcArchive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        res = fs_ensure_dir(sdmcArchive, APP_DATA_DIR);
        FSUSER_CloseArchive(sdmcArchive);
    }

    if(R_FAILED(res)) {
        return res;
    }

    json_t* json = json_pack("{s:s,s:b,s:b,s:b,s:b,s:s,s:s,s:b,s:b,s:b,s:i,s:s,s:s,s:s,s:s,s:i,s:i,s:i,s:i,s:s,s:i,s:{s:i,s:i,s:i,s:b,s:i,s:b},s:{s:i,s:i,s:i,s:b,s:i,s:b},s:{s:b,s:b,s:b,s:b,s:b,s:i},s:{s:b,s:b,s:b,s:b},s:{s:b,s:b}}",
                             "channel", settings.channel == UPDATE_CHANNEL_BETA ? "beta" : "stable",
                             "auto_update", settings.autoUpdate,
                             "ftp_server", settings.ftpServer,
                             "web_server", settings.webServer,
                             "link_server", settings.linkServer,
                             "web_pin_mode", settings.webPinMode == WEB_PIN_FIXED ? "fixed" : settings.webPinMode == WEB_PIN_NONE ? "none" : "random",
                             "web_pin", settings.webPin,
                             "ftp_pauses_music", settings.ftpPausesMusic,
                             "ftp_music_asked", settings.ftpMusicAsked,
                             "servers_awake", settings.serversAwake,
                             "ftp_port", (int) settings.ftpPort,
                             "theme", theme_get(settings.theme)->id,
                             "accent", theme_accent_get(settings.accent)->id,
                             "night_mode", night_ids[settings.night < 3 ? settings.night : 0],
                             "language", i18n_language_code(settings.language),
                             "sounds", (int) settings.sounds,
                             "sound_volume", (int) settings.soundVolume,
                             "music", (int) settings.music,
                             "music_volume", (int) settings.musicVolume,
                             "music_song", settings.musicSong,
                             "backdrop", (int) settings.backdrop,
                             "titles",
                             "media", (int) settings.titles.media,
                             "kinds", (int) settings.titles.kinds,
                             "regions", (int) settings.titles.regions,
                             "group", settings.titles.group,
                             "sort", (int) settings.titles.sort,
                             "grid", settings.titles.grid,
                             "tickets",
                             "states", (int) settings.tickets.states,
                             "kinds", (int) settings.tickets.kinds,
                             "media", (int) settings.tickets.media,
                             "group", settings.tickets.group,
                             "sort", (int) settings.tickets.sort,
                             "grid", settings.tickets.grid,
                             "files",
                             "directories", settings.files.directories,
                             "files", settings.files.files,
                             "cias", settings.files.cias,
                             "tickets", settings.files.tickets,
                             "hidden", settings.files.hidden,
                             "sort", (int) settings.files.sort,
                             "extsave",
                             "sd", settings.extsave.sd,
                             "nand", settings.extsave.nand,
                             "by_id", settings.extsave.byId,
                             "grid", settings.extsave.grid,
                             "pending",
                             "sd", settings.pending.sd,
                             "nand", settings.pending.nand);
    if(json == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    json_object_set_new(json, "store", json_pack("{s:i,s:b,s:i,s:i,s:b,s:i,s:i,s:i,s:b}", "kinds", (int) settings.store.kinds, "others", settings.store.others, "categories_shown", (int) settings.store.categories,
                                                  "sort", (int) settings.store.sort, "grid", settings.store.grid,
                                                  "tile", (int) settings.store.tile, "shown", (int) settings.store.shown,
                                                  "updated", (int) settings.store.updated, "sortReverse", settings.store.sortReverse));
    json_object_set_new(json_object_get(json, "titles"), "tile", json_integer(settings.titles.tile));
    json_object_set_new(json_object_get(json, "titles"), "sortReverse", json_boolean(settings.titles.sortReverse));
    json_object_set_new(json_object_get(json, "tickets"), "sortReverse", json_boolean(settings.tickets.sortReverse));
    json_object_set_new(json_object_get(json, "tickets"), "tile", json_integer(settings.tickets.tile));
    json_object_set_new(json_object_get(json, "files"), "sortReverse", json_boolean(settings.files.sortReverse));
    json_object_set_new(json_object_get(json, "files"), "grid", json_boolean(settings.files.grid));
    json_object_set_new(json_object_get(json, "files"), "tile", json_integer(settings.files.tile));
    json_object_set_new(json_object_get(json, "extsave"), "sortReverse", json_boolean(settings.extsave.sortReverse));
    json_object_set_new(json_object_get(json, "extsave"), "tile", json_integer(settings.extsave.tile));
    json_object_set_new(json, "mods", json_pack("{s:i,s:i,s:b,s:b}", "states", (int) settings.mods.states, "sort", (int) settings.mods.sort, "sortReverse", settings.mods.sortReverse, "grid", settings.mods.grid));
    json_object_set_new(json_object_get(json, "mods"), "tile", json_integer(settings.mods.tile));
    if(settings.menu[0] != '\0') {
        json_object_set_new(json, "menu_layout", settings_menu_to_json());
    }

    if(settings.remoteMenu[0] != '\0') {
        json_object_set_new(json, "remote_layout", settings_remote_to_json());
    }

    json_object_set_new(json, "guide_seen", json_string(settings.guideSeen));
    json_object_set_new(json, "guide_known", json_integer(settings.guideKnown));
    json_object_set_new(json, "player_repeat", json_integer(settings.playerRepeat));
    json_object_set_new(json, "brightness_custom", json_boolean(settings.brightnessCustom));
    json_object_set_new(json, "brightness_lowest", json_integer(settings.brightnessLowest));
    json_object_set_new(json, "brightness_highest", json_integer(settings.brightnessHighest));
    json_object_set_new(json, "date_time", json_pack("{s:i,s:i,s:s,s:i,s:b}", "clock", (int) settings.datetime.clock, "order", (int) settings.datetime.order,
                                                     "zone", settings.datetime.zone, "summer", (int) settings.datetime.summer,
                                                     "sync_on_start", settings.datetime.syncOnStart));

    if(json_dump_file(json, SETTINGS_PATH, JSON_INDENT(2)) != 0) {
        res = R_APP_IO_ERROR;
    }

    json_decref(json);
    return res;
}

settings_data* settings_get() {
    return &settings;
}
