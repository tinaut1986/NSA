#pragma once

// User settings, kept in sdmc:/nsa/settings.json.

#include "../core/i18n.h"
#include "../core/theme.h"

typedef enum {
    UPDATE_CHANNEL_STABLE,
    UPDATE_CHANNEL_BETA
} update_channel;

// What each screen showed last time (filters, sort, view), restored when it
// opens again.
typedef struct {
    u32 media;       // Bits: 1 SD, 2 NAND, 4 game card.
    u32 kinds;       // One bit per title_kind.
    u32 regions;     // One bit per region.
    bool group;
    u32 sort;
    bool sortReverse;   // The sort turned round.
    bool grid;
    u32 tile;        // Size of the tiles of the grid: a level of list_tile_size_of.
} titles_settings;

typedef struct {
    u32 states;      // Bits: 1 in use, 2 not in use.
    u32 kinds;       // One bit per title_kind.
    u32 media;       // Bits: 1 SD, 2 NAND.
    bool group;
    u32 sort;
    bool sortReverse;
    bool grid;
    u32 tile;        // Size of the tiles of the grid: a level of list_tile_size_of.
} tickets_settings;

typedef struct {
    bool directories;
    bool files;
    bool cias;
    bool tickets;
    bool hidden;
    u32 sort;
    bool sortReverse;
    bool grid;
    u32 tile;        // Size of the tiles of the grid: a level of list_tile_size_of.
} files_settings;

typedef struct {
    bool sd;
    bool nand;
    bool byId;
    bool sortReverse;
    bool grid;
    u32 tile;        // Size of the tiles of the grid: a level of list_tile_size_of.
} extsave_settings;

typedef struct {
    bool sd;
    bool nand;
} pending_settings;

typedef struct {
    u32 states;      // Bits: 1 the game is on the console (installed, its card or its update), 2 it is not, 4 empty folders.
    u32 sort;        // 0 name, 1 size, 2 ID.
    bool sortReverse;
    bool grid;
    u32 tile;        // Size of the tiles of the grid: a level of list_tile_size_of.
} mods_settings;

typedef struct {
    u32 kinds;        // Bits: 1 CIA, 2 3DSX.
    bool others;      // What is neither (files for other consoles, mods, skins...) shows too.
    u32 categories;   // One bit per category the Store knows (the last one is "other"). Kept as "categories_shown": "categories" was the list of v1.1.16 and before.
    u32 sort;
    bool sortReverse; // The sort turned round (choosing the same sort again).
    bool grid;
    u32 tile;
    u32 shown;        // 0 all, 1 what is on the console (installed or downloaded), 2 what is not.
    u32 updated;      // 0 any time, else updated in the last month, 6 months or year (store.c's store_updated_days).
} store_settings;

// Date and time (datetime.c).
typedef struct {
    u32 clock;         // 0 by region, 1 24 hours, 2 12 hours.
    u32 order;         // 0 by region, 1 day/month, 2 month/day.
    char zone[24];     // A zone's id; "" the country's.
    u32 summer;        // 0 by the zone's dates, 1 never, 2 always.
    bool syncOnStart;  // The clock is set from the Internet when NSA opens.
} datetime_settings;

typedef enum {
    WEB_PIN_RANDOM = 0,
    WEB_PIN_FIXED = 1,
    WEB_PIN_NONE = 2,
    WEB_PIN_MODES
} web_pin_mode;

typedef struct {
    update_channel channel;
    bool autoUpdate;
    bool ftpServer;
    bool webServer;   // The web page for a computer's browser: off until the owner turns it on.
    bool linkServer;  // Links sent from web pages (linkserver.h: http://3ds.local/send): on by default.
    // The web page's PIN: a new random one each time the server starts, a fixed one (webPin) that stays between launches,
    // or none (the owner trusts the Wi-Fi). A web_pin_mode.
    u32 webPinMode;
    char webPin[8];   // The fixed PIN: 6 digits, "" before one is made.
    // The background music stops while a file goes through the FTP server: 2-3% faster on an Old
    // 3DS since transfers keep only 5% of the system core (10-25% before), 3-6% on a New 3DS. Off by default.
    bool ftpPausesMusic;
    // An Old 3DS that had ftpPausesMusic on (its old default) was asked once whether to let the music play.
    bool ftpMusicAsked;
    // While the FTP or web server is on, the console does not go to sleep: closing the lid only turns the screens off,
    // and the servers go on answering (as ftpd does). Off by default: a closed console then uses the battery.
    bool serversAwake;
    // The FTP server's port: 5021 (the default), 5000 (ftpd's) or 21 (ftpserver_port_choice).
    u32 ftpPort;

    // Appearance: indices into theme.h's tables and i18n.h's languages.
    u32 theme;
    u32 accent;
    theme_night_mode night;
    language_id language;

    // Interface sounds: a sound_mode and a volume in percent.
    u32 sounds;
    u32 soundVolume;
    // Background music: a bgmusic_style and a volume in percent.
    u32 music;
    u32 musicVolume;
    // The top screen's animated background: a backdrop_style (core/backdrop.h), off by default.
    u32 backdrop;
    // With BGMUSIC_SONGS: the file of /nsa/music/ to play, or "" for all of them, shuffled.
    char musicSong[128];
    // The console's brightness range (brightness.h) last chosen, kept for when "Custom" is picked again: the
    // console's own table says whether it is in use.
    bool brightnessCustom;   // "Custom" was picked (the range may still equal the console's own).
    u32 brightnessLowest;
    u32 brightnessHighest;
    // The audio player at the end of a track: 0 the next one (the last stops), 1 the list again, 2 the same track.
    u32 playerRepeat;

    // The main menu's layout as one line: the entries shown, in order, each with its cell and size ("sd:00B"), then "|"
    // and the hidden ones; "" for the default. settings.json keeps it as "menu_layout" (settings.c).
    char menu[512];
    // Remote install's layout as one line: its tiles (shown, "|", hidden), ";", the bar's parts (the same), ";", the
    // bar's row: "3ds,pc,qr|url;history,ftp|web;2"; "" for the default. settings.json keeps it as "remote_layout".
    char remoteMenu[96];

    // The guide (guide.h): the ids of the chapters seen ("basics,titles"), and the newest chapter version this
    // console was offered (0 on a first start; consoles that ran NSA before the guide start at v0.7).
    char guideSeen[256];
    u32 guideKnown;

    titles_settings titles;
    tickets_settings tickets;
    files_settings files;
    extsave_settings extsave;
    pending_settings pending;
    mods_settings mods;
    store_settings store;
    datetime_settings datetime;
} settings_data;

// Pushes the appearance settings to the theme and the translation layer.
void settings_apply();

void settings_load();
Result settings_save();
settings_data* settings_get();
