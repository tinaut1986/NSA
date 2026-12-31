#include <ctype.h>
#include <dirent.h>
#include <citro3d.h>
#include <tex3ds.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <3ds.h>
#include <jansson.h>

#include "resources.h"
#include "section.h"
#include "settings.h"
#include "storelist.h"
#include "storescript.h"
#include "thumbs.h"
#include "viewers.h"
#include "webserver.h"
#include "action/action.h"
#include "../core/core.h"
#include "../core/task/dataop.h"

// Store: the homebrew of a .unistore (the catalogue Universal-Updater reads: Universal-DB, db.universal-team.net, or one the
// user added, storelist.c), without leaving NSA. An app that publishes a CIA is downloaded and installed, one that publishes
// a .3dsx is downloaded into /3ds/.
//
// Opening it is quick because the list comes from a small copy kept on the SD card (STORE_FILE_CACHE, only the fields the
// list needs); meanwhile a thread asks the server for the catalogue's revision (a few hundred bytes, when the store has such
// a file; else the whole store tells) and only when it changed downloads the whole catalogue (about 2 MB), boils it down,
// saves the new copy and hands it to the screen, which swaps it in. The icons come in the store's sprite sheets: a second
// thread cuts them out once per revision and keeps them shrunk in one file (STORE_FILE_PACK).

// Universal-DB's sheets, for a copy saved before the copy kept their links.
#define STORE_SHEET_URL "https://db.universal-team.net/unistore/universal-db-%d.t3x"
#define STORE_SHEET_MAX (2 * 1024 * 1024)
#define STORE_OLD_CACHE_PATH "sdmc:" APP_DATA_DIR "store.unistore"
#define STORE_SHEETS_MAX 8
#define STORE_SHEET_URL_MAX 512
#define STORE_FULL_MAX (3 * 1024 * 1024)
#define STORE_INFO_MAX 8192
#define STORE_ICON_MAX (512 * 1024)
#define STORE_ICON_QUEUE 24
#define STORE_LOG_PATH "sdmc:" APP_DATA_DIR "store-log.txt"   // DEBUG builds: how long the Store takes to do things.
#define STORE_ICON_SIDE 48   // The icons are kept as textures this many pixels square, for as long as the Store is open.
#define STORE_PREFETCH_PAUSE 4000   // ms between the icons fetched in the background, when no row is waiting for one.
#define STORE_RECORDS_MAX 512
#define STORE_CACHE_FORMAT 11  // Raised when the copy on the SD card gains fields: the old one is downloaded again.

typedef enum {
    ICON_NONE,      // Not asked for yet.
    ICON_QUEUED,    // The icon thread has it.
    ICON_READY,     // On the SD card: `thumbs.c` makes the texture.
    ICON_FAILED     // No icon (no link, too big, unreachable): the generic one.
} icon_state;

// A download that is neither the app's CIA nor its .3dsx: files for another console, a mod, a skin, data...
#define STORE_OTHERS_MAX 12
// An app's pictures shown at most, and where the last app's are kept (one app's at a time).
#define STORE_SHOTS_MAX 8
#define STORE_SHOTS_DIR APP_DATA_DIR "store-shots/"

typedef struct {
    char name[64];     // As the store names it ("Download Celeste Classic GBA", "skin.7z").
    char size[16];
    char* script;      // Its steps (storescript.h), as JSON text.
} store_other;

typedef struct {
    char title[80];
    char author[48];
    char version[24];
    char categoryId[24];   // The first, as Universal-DB names it ("game", "utility"...).
    char description[300];
    char slug[64];
    char* ciaUrl;
    char ciaSize[16];
    char* dsxUrl;
    char dsxSize[16];
    // Universal-DB's steps for each (storescript.h, as JSON text): NULL for a plain CIA, which installs as it downloads.
    char* ciaScript;
    char* dsxScript;
    char dsxName[64];   // The .3dsx it leaves, without the extension, to look for it in /3ds/.
    char* files;        // Universal-DB's "installed_files": what it leaves on the card, one path per line (NULL: none).
    char* shots;        // Its pictures (the catalogue's "screenshots"), one URL per line (NULL: none); issue #38.
    char* iconUrl;      // Where the icon is: "sheet:index" in the catalogue's sprite sheets.
    char* preMessage;   // What the author asks to be read before installing (NULL: nothing).
    char console[16];   // The first console it is for, as the store says ("3DS", "NDS", "GBA"...).
    store_other* others;
    u32 otherCount;
    u32 stars;
    u32 uniqueId;       // The title's unique ID (a CIA's), or 0 when the catalogue has none.
    char updated[12];   // "2026-03-19".
    u32 categories;     // One bit per store_category_ids entry; the last one, none of them.
    u8 iconState;
    u32 iconFileSize;
    u32 texture;        // The icon, once made (kept until the Store closes, so scrolling never loses it); 0 until then.
} store_app;

typedef struct {
    char slug[64];
    char* url;
    bool decode;   // Not used any more: a job always ends with the icon's pixels.
    u64 requested; // When a row asked for it (ms).
} store_icon_job;

typedef struct {
    char slug[64];
    u8 state;
    u32 size;
    bool decoded;   // The answer to a job: `pixels` (NULL when it failed).
    u8* pixels;

    // How long each step took, for the log.
    u64 requested;
    u32 waitMs;
    u32 statMs;
    u32 downloadMs;
    u32 decodeMs;
    u32 fileSize;
    bool downloaded;
} store_icon_result;

// What the Store itself installed or downloaded, and which version of the catalogue it was. It only tells whether an
// app with no unique ID in the catalogue is installed: it cannot tell an update is waiting, as an app installed any
// other way, or updated by its own updater, leaves it behind (and the console's version number is not the catalogue's).
typedef struct {
    char slug[64];
    char cia[24];
    char dsx[24];
    char other[128];  // A file one of its other downloads left (an app with neither a CIA nor a .3dsx).
    u64 titleId;      // The title its CIA installed (an app without a unique ID; 0 when not known).
} store_record;

// What the background scan needs about an app (copied, so the scan never reads the apps that the screen owns).
typedef struct {
    char slug[64];
    u32 uniqueId;
    bool hasCia;
    bool hasDsx;
    char dsxName[96];
    char recCia[24];     // The Store installed its CIA (an app without a unique ID).
    u64 recTitleId;      // The title that CIA installed (store_record's `titleId`), 0 when not known.
    char files[160];     // store_app's `files` (whole lines only).
    char recOther[128];  // A file one of its other downloads left (store_record's `other`).
} store_scan_entry;

// Bits of an app's status.
#define STATUS_CIA 1           // The title is installed.
#define STATUS_DSX 2           // The .3dsx is in /3ds/.
#define STATUS_FILES 4         // Neither a CIA nor a .3dsx, and what it leaves is on the card (a Luma plugin, data...).
#define STATUS_ON (STATUS_CIA | STATUS_DSX | STATUS_FILES)

// An icon nobody has asked for yet: fetched slowly in the background so that scrolling finds it there.
typedef struct {
    char slug[64];
    char* url;
} store_prefetch_entry;

// What a store says about itself (its storeInfo): the revision and where its sprite sheets are.
typedef struct {
    int revision;
    u32 sheetCount;
    char sheets[STORE_SHEETS_MAX][STORE_SHEET_URL_MAX];
} store_meta;

typedef struct {
    store_source source;
    store_meta meta;   // Set by the loading thread before `revision`, which the icon thread watches.

    store_app* apps;
    u32 count;

    // From the loading thread to the screen: a catalogue ready to be swapped in.
    store_app* pending;
    u32 pendingCount;
    volatile int handoff;   // 1: `pending` is waiting for the screen, which sets it back to 0.
    volatile bool offline;  // The server could not be asked: what is shown is the copy on the SD card.
    volatile bool done;     // The loading thread has finished.
    Result res;
    bool noticeShown;

    // Who still uses this: the screen, the loading thread and the icon thread. The last one frees it.
    LightLock lock;
    int users;
    volatile bool cancelled;
    bool started;
    bool haveCatalogue;
    bool iconThread;

    FS_Archive archive;     // The SD card, for the previews.
    store_icon_job jobs[STORE_ICON_QUEUE];
    u32 jobCount;
    store_icon_result results[STORE_ICON_QUEUE];
    u32 resultCount;
    store_prefetch_entry* prefetch;
    u32 prefetchCount;
    u32 prefetchNext;

    // What is on the console, found slowly in the background (`status` goes with `apps`, one byte each).
    store_scan_entry* scan;
    u8* status;
    u32 scanCount;
    u32 scanNext;
    u32 generation;
    store_record records[STORE_RECORDS_MAX];
    u32 recordCount;
    // STORE_FILE_WRITTEN as read: {slug: ["+<size> <mtime> /path", ...]} (storescript_written's lines). Main thread only.
    json_t* written;

    ui_view* view;
    linked_list* items;

    // The log (DEBUG builds): lines wait here and the background thread writes them out.
    char logBuf[6144];
    u32 logLen;
    u64 opened;
    u32 outstanding;     // Icons asked for and not yet there.
    volatile int revision;        // The catalogue's revision now in use (the icons are made from the sheets of that one).
    volatile u32 lastRequestMs;   // When a row last asked for an icon (osGetTime, low 32 bits).
    u64 batchStart;
    u32 batchCount;

    // What shows and in which order (kept in settings.json).
    u32 kinds;        // Bits: 1 CIA, 2 3DSX.
    u32 categories;   // One bit per store_categories entry.
    u32 shown;        // 0 all, 1 what is on the console, 2 what is not.
    u32 updated;      // 0 any time, else an index of store_updated_days.
    char since[12];   // The first day that filter lets through ("2026-05-06"), worked out when it is chosen.
    u32 sort;
    bool sortReverse;   // Choosing the same sort again turns it round.
    bool resort;

    // An app just installed or downloaded: a script's CIA install goes on in its own screens after the script has
    // ended, so its status is looked at again, once a second while the Store is on top, until it shows (10 times at
    // most). -1 for none.
    s32 recheck;
    u32 recheckTries;
    u64 recheckAt;

    // A CIA the Store started to install for an app with no unique ID: the first CIA installed after `titleCount`
    // (action_install_cia_installed) is its title, noted in its record. "" for none.
    char pendingSlug[64];
    u32 titleCount;
} store_data;

// The Store on screen (NULL: closed), for store_exit. Main thread only.
static store_data* store_active = NULL;

static void store_logf(store_data* store, const char* format, ...) {
    if(!NSA_DEBUG) {
        return;
    }

    char line[256];
    int n = snprintf(line, sizeof(line), "[%7llu] ", (unsigned long long) (osGetTime() - store->opened));
    va_list args;
    va_start(args, format);
    vsnprintf(line + n, sizeof(line) - n, format, args);
    va_end(args);

    LightLock_Lock(&store->lock);
    size_t len = strlen(line);
    if(store->logLen + len + 1 < sizeof(store->logBuf)) {
        memcpy(store->logBuf + store->logLen, line, len);
        store->logBuf[store->logLen + len] = '\n';
        store->logLen += len + 1;
    }

    LightLock_Unlock(&store->lock);
}

// Writes the waiting lines to the file (never from the screen's thread while it draws: the SD card is slow).
static void store_log_flush(store_data* store) {
    if(!NSA_DEBUG) {
        return;
    }

    char text[sizeof(store->logBuf)];
    LightLock_Lock(&store->lock);
    u32 len = store->logLen;
    memcpy(text, store->logBuf, len);
    store->logLen = 0;
    LightLock_Unlock(&store->lock);

    if(len > 0) {
        FILE* file = fopen(STORE_LOG_PATH, "ab");
        if(file != NULL) {
            fwrite(text, 1, len, file);
            fclose(file);
        }
    }
}

static void store_free_apps(store_app* apps, u32 count) {
    if(apps == NULL) {
        return;
    }

    for(u32 i = 0; i < count; i++) {
        free(apps[i].ciaUrl);
        free(apps[i].dsxUrl);
        free(apps[i].ciaScript);
        free(apps[i].dsxScript);
        free(apps[i].iconUrl);
        free(apps[i].preMessage);
        free(apps[i].files);
        free(apps[i].shots);
        for(u32 j = 0; j < apps[i].otherCount; j++) {
            free(apps[i].others[j].script);
        }

        free(apps[i].others);
    }

    free(apps);
}

// An install keeps the Store's data until it ends, even if the Store is closed meanwhile (it may go on in the background,
// issue #41): store_release lets go of it.
static void store_retain(store_data* store) {
    LightLock_Lock(&store->lock);
    store->users++;
    LightLock_Unlock(&store->lock);
}

static void store_release(store_data* store) {
    LightLock_Lock(&store->lock);
    bool last = --store->users == 0;
    LightLock_Unlock(&store->lock);

    if(last) {
        store_free_apps(store->apps, store->count);
        store_free_apps(store->pending, store->pendingCount);
        for(u32 i = 0; i < store->jobCount; i++) {
            free(store->jobs[i].url);
        }

        for(u32 i = 0; i < store->prefetchCount; i++) {
            free(store->prefetch[i].url);
        }

        for(u32 i = 0; i < store->resultCount; i++) {
            free(store->results[i].pixels);
        }

        free(store->prefetch);
        free(store->scan);
        free(store->status);
        json_decref(store->written);

        if(store->archive != 0) {
            fs_close_archive(store->archive);
        }

        free(store);
    }
}

// ---- the catalogue: from the server's JSON, and from the copy on the SD card ----

static bool store_has_ext(const char* name, const char* ext) {
    size_t n = strlen(name);
    size_t e = strlen(ext);
    if(n < e) {
        return false;
    }

    for(size_t i = 0; i < e; i++) {
        if(tolower((unsigned char) name[n - e + i]) != ext[i]) {
            return false;
        }
    }

    return true;
}

static const char* store_str(json_t* object, const char* key) {
    json_t* value = json_object_get(object, key);
    return json_is_string(value) ? json_string_value(value) : "";
}

static int store_compare(const void* a, const void* b) {
    return strcasecmp(((const store_app*) a)->title, ((const store_app*) b)->title);
}

// The categories of Universal-DB, as the filter groups them: the ones it has (in this order) and "Other" for the rest.
#define STORE_CATEGORY_COUNT 13
static const char* const store_category_ids[STORE_CATEGORY_COUNT - 1] = {"game", "game-port", "emulator", "utility", "tool", "save-tool", "plugin",
                                                                         "media", "creative", "chat", "ai", "fun"};

// An app may be in several ("game" and "game-port"): it shows with any of them on.
static u32 store_category_bits(json_t* list) {
    u32 bits = 0;
    size_t i;
    json_t* value;
    json_array_foreach(list, i, value) {
        const char* id = json_is_string(value) ? json_string_value(value) : "";
        // What Universal-DB called "app" until 2026-12-31 (other stores may still).
        if(strcmp(id, "app") == 0) {
            id = "tool";
        }

        for(u32 j = 0; j < STORE_CATEGORY_COUNT - 1; j++) {
            if(strcmp(id, store_category_ids[j]) == 0) {
                bits |= 1u << j;
            }
        }
    }

    return bits != 0 ? bits : 1u << (STORE_CATEGORY_COUNT - 1);
}

static void store_make_slug(char* out, size_t size, const char* text) {
    size_t n = 0;
    for(; *text != '\0' && n < size - 1; text++) {
        out[n++] = isalnum((unsigned char) *text) || *text == '-' || *text == '_' ? *text : '-';
    }

    out[n] = '\0';
}

// A sheet's link: storeInfo's sheetURL, or its file name in "sheet" next to the store's own file.
static void store_add_sheet(store_meta* meta, const char* baseUrl, const char* link, bool relative) {
    if(meta->sheetCount >= STORE_SHEETS_MAX || link[0] == '\0') {
        return;
    }

    char* out = meta->sheets[meta->sheetCount];
    if(relative && strstr(link, "://") == NULL) {
        const char* slash = strrchr(baseUrl, '/');
        size_t base = slash != NULL ? (size_t) (slash - baseUrl) + 1 : 0;
        snprintf(out, STORE_SHEET_URL_MAX, "%.*s%s", (int) base, baseUrl, link);
    } else {
        string_copy(out, link, STORE_SHEET_URL_MAX);
    }

    meta->sheetCount++;
}

static void store_add_sheets(store_meta* meta, const char* baseUrl, json_t* value, bool relative) {
    if(json_is_string(value)) {
        store_add_sheet(meta, baseUrl, json_string_value(value), relative);
    }

    size_t index;
    json_t* item;
    json_array_foreach(value, index, item) {
        if(json_is_string(item)) {
            store_add_sheet(meta, baseUrl, json_string_value(item), relative);
        }
    }
}

// The revision and the sheets, from storeInfo. A store with no revision gets one made from its text, so a change still shows.
static void store_read_meta(json_t* root, const char* text, size_t size, const char* baseUrl, store_meta* meta) {
    memset(meta, 0, sizeof(*meta));
    json_t* info = json_object_get(root, "storeInfo");
    json_t* revision = json_object_get(info, "revision");
    if(json_is_integer(revision) && json_integer_value(revision) >= 0) {
        meta->revision = (int) json_integer_value(revision);
    } else {
        u32 hash = 2166136261u;
        for(size_t i = 0; i < size; i++) {
            hash = (hash ^ (u8) text[i]) * 16777619u;
        }

        meta->revision = (int) (hash & 0x7FFFFFFF);
    }

    store_add_sheets(meta, baseUrl, json_object_get(info, "sheetURL"), false);
    if(meta->sheetCount == 0) {
        store_add_sheets(meta, baseUrl, json_object_get(info, "sheet"), true);
    }
}

// Every app of the catalogue (a .unistore, the file Universal-Updater reads), as Universal-Updater lists them: even one
// with nothing to download.
static int store_parse_full(const char* text, size_t size, const char* baseUrl, store_app** out, store_meta* meta) {
    json_error_t error;
    json_t* root = json_loadb(text, size, 0, &error);
    json_t* content = root != NULL ? json_object_get(root, "storeContent") : NULL;
    if(!json_is_array(content)) {
        json_decref(root);
        return -1;
    }

    store_read_meta(root, text, size, baseUrl, meta);

    store_app* apps = (store_app*) calloc(json_array_size(content) + 1, sizeof(store_app));
    if(apps == NULL) {
        json_decref(root);
        return -1;
    }

    u32 count = 0;
    for(size_t i = 0; i < json_array_size(content); i++) {
        json_t* entry = json_array_get(content, i);
        json_t* info = json_is_object(entry) ? json_object_get(entry, "info") : NULL;
        if(!json_is_object(info)) {
            continue;
        }

        store_app* app = &apps[count];
        // The console: one name, or a list (the first).
        json_t* consoles = json_object_get(info, "console");
        json_t* console = json_is_array(consoles) ? json_array_get(consoles, 0) : consoles;
        string_copy(app->console, json_is_string(console) ? json_string_value(console) : "", sizeof(app->console));

        const char* key;
        json_t* file;
        json_object_foreach(entry, key, file) {
            // The steps come straight, or in "script" next to the file's size.
            json_t* script = json_is_array(file) ? file : json_is_object(file) ? json_object_get(file, "script") : NULL;
            if(strcmp(key, "info") == 0 || script == NULL) {
                continue;
            }

            // Only the steps NSA can follow (storescript.h).
            if(!storescript_supported(script)) {
                continue;
            }

            // A file found in a GitHub release has no link until it is fetched.
            const char* url = storescript_first_url(script);
            const char* size = json_is_object(file) ? store_str(file, "size") : "";
            if(store_has_ext(key, ".cia") && app->ciaUrl == NULL) {
                app->ciaUrl = strdup(url);
                string_copy(app->ciaSize, size, sizeof(app->ciaSize));
                if(!storescript_plain_cia(script)) {
                    app->ciaScript = json_dumps(script, JSON_COMPACT);
                }
            } else if(store_has_ext(key, ".3dsx") && app->dsxUrl == NULL) {
                app->dsxUrl = strdup(url);
                string_copy(app->dsxSize, size, sizeof(app->dsxSize));
                app->dsxScript = json_dumps(script, JSON_COMPACT);
                storescript_dsx_name(script, app->dsxName, sizeof(app->dsxName));
            } else if(app->otherCount < STORE_OTHERS_MAX) {
                if(app->others == NULL && (app->others = (store_other*) calloc(STORE_OTHERS_MAX, sizeof(store_other))) == NULL) {
                    continue;
                }

                store_other* other = &app->others[app->otherCount];
                string_copy(other->name, key, sizeof(other->name));
                string_copy(other->size, size, sizeof(other->size));
                if((other->script = json_dumps(script, JSON_COMPACT)) != NULL) {
                    app->otherCount++;
                }
            }
        }

        string_copy(app->title, store_str(info, "title"), sizeof(app->title));
        if(app->title[0] == '\0') {
            free(app->ciaUrl);
            free(app->dsxUrl);
            free(app->ciaScript);
            free(app->dsxScript);
            for(u32 j = 0; j < app->otherCount; j++) {
                free(app->others[j].script);
            }

            free(app->others);
            memset(app, 0, sizeof(*app));
            continue;
        }

        string_copy(app->author, store_str(info, "author"), sizeof(app->author));
        string_copy(app->version, store_str(info, "version"), sizeof(app->version));
        string_copy(app->description, store_str(info, "description"), sizeof(app->description));
        store_make_slug(app->slug, sizeof(app->slug), app->title);

        json_t* categories = json_object_get(info, "category");
        if(json_is_array(categories) && json_array_size(categories) > 0 && json_is_string(json_array_get(categories, 0))) {
            string_copy(app->categoryId, json_string_value(json_array_get(categories, 0)), sizeof(app->categoryId));
        }

        app->categories = store_category_bits(categories);
        json_t* stars = json_object_get(info, "stars");
        app->stars = json_is_integer(stars) && json_integer_value(stars) > 0 ? (u32) json_integer_value(stars) : 0;
        string_copy(app->updated, store_str(info, "last_updated"), 11);   // "2026-03-19 at 21:43 (UTC)".
        json_t* ids = json_object_get(info, "title_ids");
        if(json_is_array(ids) && json_array_size(ids) > 0 && json_is_integer(json_array_get(ids, 0))) {
            json_int_t id = json_integer_value(json_array_get(ids, 0));
            app->uniqueId = (u32) (id > 0xFFFFFF ? (id >> 8) & 0xFFFFFF : id);
        }

        json_t* sheet = json_object_get(info, "sheet_index");
        json_t* position = json_object_get(info, "icon_index");
        // A store with one sheet may leave its number out.
        int sheetIndex = json_is_integer(sheet) ? (int) json_integer_value(sheet) : 0;
        if(json_is_integer(position) && sheetIndex >= 0 && json_integer_value(position) >= 0) {
            char where[24];
            snprintf(where, sizeof(where), "%d:%d", sheetIndex, (int) json_integer_value(position));
            app->iconUrl = strdup(where);
        }

        const char* message = store_str(info, "preinstall_message");
        if(message[0] != '\0') {
            app->preMessage = strdup(message);
        }

        // Its pictures: [{"url": ..., "description": ...}] (plain strings are taken too), the first STORE_SHOTS_MAX.
        json_t* shots = json_object_get(info, "screenshots");
        if(json_is_array(shots)) {
            char joined[STORE_SHOTS_MAX * 256] = "";
            size_t used = 0;
            u32 taken = 0;
            size_t shotIndex;
            json_t* shot;
            json_array_foreach(shots, shotIndex, shot) {
                const char* url = json_is_string(shot) ? json_string_value(shot) : store_str(shot, "url");
                if(taken >= STORE_SHOTS_MAX || (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) || strlen(url) >= 256
                   || strchr(url, '\n') != NULL || used + strlen(url) + 2 > sizeof(joined)) {
                    continue;
                }

                used += snprintf(joined + used, sizeof(joined) - used, "%s%s", used > 0 ? "\n" : "", url);
                taken++;
            }

            if(used > 0) {
                app->shots = strdup(joined);
            }
        }

        // What it leaves on the card, as Universal-Updater looks for it.
        json_t* files = json_object_get(info, "installed_files");
        if(json_is_array(files)) {
            char joined[512] = "";
            size_t used = 0;
            size_t fileIndex;
            json_t* file;
            json_array_foreach(files, fileIndex, file) {
                char path[256];
                if(!json_is_string(file) || !storescript_resolve_path(json_string_value(file), path, sizeof(path))
                   || used + strlen(path) + 2 > sizeof(joined)) {
                    continue;
                }

                used += snprintf(joined + used, sizeof(joined) - used, "%s%s", used > 0 ? "\n" : "", path);
            }

            if(used > 0) {
                app->files = strdup(joined);
            }
        }

        count++;
    }

    json_decref(root);
    qsort(apps, count, sizeof(store_app), store_compare);
    *out = apps;
    return (int) count;
}

static json_t* store_app_to_json(const store_app* app) {
    json_t* object = json_object();
    json_object_set_new(object, "t", json_string(app->title));
    json_object_set_new(object, "a", json_string(app->author));
    json_object_set_new(object, "v", json_string(app->version));
    json_object_set_new(object, "c", json_string(app->categoryId));
    json_object_set_new(object, "cb", json_integer(app->categories));
    json_object_set_new(object, "st", json_integer(app->stars));
    json_object_set_new(object, "id", json_integer(app->uniqueId));
    json_object_set_new(object, "u", json_string(app->updated));
    json_object_set_new(object, "d", json_string(app->description));
    json_object_set_new(object, "s", json_string(app->slug));
    if(app->ciaUrl != NULL) {
        json_object_set_new(object, "cu", json_string(app->ciaUrl));
        json_object_set_new(object, "cs", json_string(app->ciaSize));
    }

    if(app->dsxUrl != NULL) {
        json_object_set_new(object, "du", json_string(app->dsxUrl));
        json_object_set_new(object, "ds", json_string(app->dsxSize));
        json_object_set_new(object, "dn", json_string(app->dsxName));
    }

    if(app->ciaScript != NULL) {
        json_object_set_new(object, "cx", json_string(app->ciaScript));
    }

    if(app->dsxScript != NULL) {
        json_object_set_new(object, "dx", json_string(app->dsxScript));
    }

    if(app->iconUrl != NULL) {
        json_object_set_new(object, "i", json_string(app->iconUrl));
    }

    if(app->preMessage != NULL) {
        json_object_set_new(object, "pm", json_string(app->preMessage));
    }

    if(app->files != NULL) {
        json_object_set_new(object, "f", json_string(app->files));
    }

    if(app->shots != NULL) {
        json_object_set_new(object, "ss", json_string(app->shots));
    }

    json_object_set_new(object, "co", json_string(app->console));
    if(app->otherCount > 0) {
        json_t* others = json_array();
        for(u32 i = 0; i < app->otherCount; i++) {
            json_array_append_new(others, json_pack("[s,s,s]", app->others[i].name, app->others[i].size, app->others[i].script));
        }

        json_object_set_new(object, "o", others);
    }

    return object;
}

static void store_path(const store_data* store, store_file which, char* out, size_t size) {
    store_source_file(&store->source, which, out, size);
}

static void store_write_cache(const store_data* store, const store_app* apps, u32 count, const store_meta* meta) {
    json_t* list = json_array();
    for(u32 i = 0; i < count; i++) {
        json_array_append_new(list, store_app_to_json(&apps[i]));
    }

    json_t* sheets = json_array();
    for(u32 i = 0; i < meta->sheetCount; i++) {
        json_array_append_new(sheets, json_string(meta->sheets[i]));
    }

    json_t* root = json_pack("{s:i,s:i,s:o,s:o}", "format", STORE_CACHE_FORMAT, "revision", meta->revision, "sheets", sheets, "apps", list);
    if(root != NULL) {
        char path[FILE_PATH_MAX];
        store_path(store, STORE_FILE_CACHE, path, sizeof(path));
        json_dump_file(root, path, JSON_COMPACT);
        json_decref(root);
    }
}

static bool store_app_from_json(json_t* entry, store_app* app);

// The copy on the SD card; -1 when there is none or it is not readable.
static int store_read_cache(const store_data* store, store_app** out, store_meta* meta) {
    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_CACHE, path, sizeof(path));
    memset(meta, 0, sizeof(*meta));
    json_error_t error;
    json_t* root = json_load_file(path, 0, &error);
    json_t* list = root != NULL ? json_object_get(root, "apps") : NULL;
    json_t* format = root != NULL ? json_object_get(root, "format") : NULL;
    if(!json_is_array(list) || !json_is_integer(format) || json_integer_value(format) != STORE_CACHE_FORMAT) {
        json_decref(root);
        return -1;
    }

    store_app* apps = (store_app*) calloc(json_array_size(list) + 1, sizeof(store_app));
    if(apps == NULL) {
        json_decref(root);
        return -1;
    }

    u32 count = 0;
    for(size_t i = 0; i < json_array_size(list); i++) {
        if(store_app_from_json(json_array_get(list, i), &apps[count])) {
            count++;
        }
    }

    json_t* rev = json_object_get(root, "revision");
    meta->revision = json_is_integer(rev) ? (int) json_integer_value(rev) : -1;
    store_add_sheets(meta, "", json_object_get(root, "sheets"), false);
    json_decref(root);
    *out = apps;
    return (int) count;
}

// One app of the copy on the SD card (store_app_to_json's object) into `app` (zeroed); false when it is not one.
static bool store_app_from_json(json_t* entry, store_app* app) {
    memset(app, 0, sizeof(*app));
    string_copy(app->title, store_str(entry, "t"), sizeof(app->title));
    if(!json_is_object(entry) || app->title[0] == '\0') {
        return false;
    }

    string_copy(app->author, store_str(entry, "a"), sizeof(app->author));
    string_copy(app->version, store_str(entry, "v"), sizeof(app->version));
    string_copy(app->categoryId, store_str(entry, "c"), sizeof(app->categoryId));
    json_t* bits = json_object_get(entry, "cb");
    app->categories = json_is_integer(bits) ? (u32) json_integer_value(bits) : 0;
    json_t* stars = json_object_get(entry, "st");
    app->stars = json_is_integer(stars) && json_integer_value(stars) > 0 ? (u32) json_integer_value(stars) : 0;
    string_copy(app->updated, store_str(entry, "u"), sizeof(app->updated));
    json_t* uniqueId = json_object_get(entry, "id");
    app->uniqueId = json_is_integer(uniqueId) && json_integer_value(uniqueId) > 0 ? (u32) json_integer_value(uniqueId) : 0;
    string_copy(app->description, store_str(entry, "d"), sizeof(app->description));
    string_copy(app->slug, store_str(entry, "s"), sizeof(app->slug));
    if(store_str(entry, "cu")[0] != '\0') {
        app->ciaUrl = strdup(store_str(entry, "cu"));
        string_copy(app->ciaSize, store_str(entry, "cs"), sizeof(app->ciaSize));
    }

    if(store_str(entry, "du")[0] != '\0') {
        app->dsxUrl = strdup(store_str(entry, "du"));
        string_copy(app->dsxSize, store_str(entry, "ds"), sizeof(app->dsxSize));
        string_copy(app->dsxName, store_str(entry, "dn"), sizeof(app->dsxName));
    }

    if(store_str(entry, "cx")[0] != '\0') {
        app->ciaScript = strdup(store_str(entry, "cx"));
    }

    if(store_str(entry, "dx")[0] != '\0') {
        app->dsxScript = strdup(store_str(entry, "dx"));
    }

    if(store_str(entry, "i")[0] != '\0') {
        app->iconUrl = strdup(store_str(entry, "i"));
    }

    if(store_str(entry, "pm")[0] != '\0') {
        app->preMessage = strdup(store_str(entry, "pm"));
    }

    if(store_str(entry, "f")[0] != '\0') {
        app->files = strdup(store_str(entry, "f"));
    }

    if(store_str(entry, "ss")[0] != '\0') {
        app->shots = strdup(store_str(entry, "ss"));
    }

    string_copy(app->console, store_str(entry, "co"), sizeof(app->console));
    json_t* others = json_object_get(entry, "o");
    if(json_is_array(others) && json_array_size(others) > 0) {
        app->others = (store_other*) calloc(STORE_OTHERS_MAX, sizeof(store_other));
        size_t index;
        json_t* other;
        json_array_foreach(others, index, other) {
            if(app->others == NULL || app->otherCount >= STORE_OTHERS_MAX || !json_is_string(json_array_get(other, 2))) {
                continue;
            }

            store_other* o = &app->others[app->otherCount];
            string_copy(o->name, json_is_string(json_array_get(other, 0)) ? json_string_value(json_array_get(other, 0)) : "", sizeof(o->name));
            string_copy(o->size, json_is_string(json_array_get(other, 1)) ? json_string_value(json_array_get(other, 1)) : "", sizeof(o->size));
            if((o->script = strdup(json_string_value(json_array_get(other, 2)))) != NULL) {
                app->otherCount++;
            }
        }
    }

    return true;
}

// ---- the loading thread ----

// Gives the screen a catalogue and waits for it to be taken (the one before may still be waiting).
static void store_hand_off(store_data* store, store_app* apps, u32 count) {
    while(store->handoff != 0 && !store->cancelled) {
        svcSleepThread(10 * 1000 * 1000LL);
    }

    if(store->cancelled) {
        store_free_apps(apps, count);
        return;
    }

    store->pending = apps;
    store->pendingCount = count;
    store->handoff = 1;
}

// The catalogue's revision from the store's small file, or -1.
static int store_server_revision(const store_data* store) {
    char* text = (char*) malloc(STORE_INFO_MAX);
    if(text == NULL) {
        return -1;
    }

    int revision = -1;
    u32 size = 0;
    if(R_SUCCEEDED(http_download_buffer(store->source.infoUrl, &size, text, STORE_INFO_MAX)) && size < STORE_INFO_MAX) {
        json_error_t error;
        json_t* root = json_loadb(text, size, 0, &error);
        json_t* rev = root != NULL ? json_object_get(root, "revision") : NULL;
        if(json_is_integer(rev)) {
            revision = (int) json_integer_value(rev);
        }

        json_decref(root);
    }

    free(text);
    return revision;
}

static void store_load_thread(void* arg) {
    store_data* store = (store_data*) arg;

    // The copy on the SD card first: the list can show at once.
    store_app* cached = NULL;
    // On the heap: two of them are 8 KB.
    store_meta* metas = (store_meta*) calloc(2, sizeof(store_meta));
    if(metas == NULL) {
        store->res = R_APP_OUT_OF_MEMORY;
        store->done = true;
        store_release(store);
        return;
    }

    store_meta* cachedMeta = &metas[0];
    store_meta* meta = &metas[1];
    u64 loadStart = osGetTime();
    int cachedCount = store_read_cache(store, &cached, cachedMeta);
    store_logf(store, "copy on the SD card: %d apps read in %u ms", cachedCount, (u32) (osGetTime() - loadStart));
    bool haveCache = cachedCount > 0;
    if(haveCache) {
        store->meta = *cachedMeta;
        store->revision = cachedMeta->revision;
        store_hand_off(store, cached, (u32) cachedCount);
    } else {
        store_free_apps(cached, cachedCount > 0 ? (u32) cachedCount : 0);
    }

    // Has the catalogue changed? A few hundred bytes tell, when the store has that small file; else the whole of it.
    bool small = store->source.infoUrl[0] != '\0';
    u64 revisionStart = osGetTime();
    int revision = store->cancelled || !small ? -1 : store_server_revision(store);
    store_logf(store, "revision %d (the copy has %d), asked in %u ms", revision, cachedMeta->revision, (u32) (osGetTime() - revisionStart));
    if(store->cancelled) {
        free(metas);
        store_release(store);
        return;
    }

    if(small && revision < 0) {
        // Not reachable: the copy has to do (and with none there is nothing to show).
        store->offline = true;
        store->res = haveCache ? 0 : R_APP_HTTP_ERROR_BASE;
    } else if(!small || !haveCache || revision != cachedMeta->revision) {
        char* text = (char*) malloc(STORE_FULL_MAX);
        if(text == NULL) {
            store->res = haveCache ? 0 : R_APP_OUT_OF_MEMORY;
        } else {
            u32 size = 0;
            Result res = http_download_buffer(store->source.url, &size, text, STORE_FULL_MAX);
            store_app* apps = NULL;
            int count = R_SUCCEEDED(res) && size < STORE_FULL_MAX ? store_parse_full(text, size, store->source.url, &apps, meta) : -1;
            free(text);

            store_logf(store, "catalogue: %d apps downloaded and read in %u ms", count, (u32) (osGetTime() - revisionStart));
            if(count >= 0 && !small && haveCache && meta->revision == cachedMeta->revision) {
                // The whole store came to tell nothing changed.
                store_free_apps(apps, (u32) count);
                store->res = 0;
            } else if(count >= 0) {
                if(small) {
                    meta->revision = revision;
                }

                store_write_cache(store, apps, (u32) count, meta);
                store->meta = *meta;
                store->revision = meta->revision;
                store_hand_off(store, apps, (u32) count);
                store->res = 0;
            } else {
                store->offline = true;
                store->res = haveCache ? 0 : (R_FAILED(res) ? res : R_APP_PARSE_FAILED);
            }
        }
    }

    free(metas);
    store->done = true;
    store_release(store);
}

// ---- what is on this console ----

static store_record* store_record_find(store_data* store, const char* slug) {
    for(u32 i = 0; i < store->recordCount; i++) {
        if(strcmp(store->records[i].slug, slug) == 0) {
            return &store->records[i];
        }
    }

    return NULL;
}

static void store_records_load(store_data* store) {
    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_INSTALLED, path, sizeof(path));
    json_error_t error;
    json_t* root = json_load_file(path, 0, &error);
    if(!json_is_object(root)) {
        json_decref(root);
        return;
    }

    const char* key;
    json_t* value;
    json_object_foreach(root, key, value) {
        if(store->recordCount < STORE_RECORDS_MAX && json_is_object(value)) {
            store_record* record = &store->records[store->recordCount++];
            string_copy(record->slug, key, sizeof(record->slug));
            string_copy(record->cia, store_str(value, "c"), sizeof(record->cia));
            string_copy(record->dsx, store_str(value, "d"), sizeof(record->dsx));
            string_copy(record->other, store_str(value, "o"), sizeof(record->other));
            record->titleId = strtoull(store_str(value, "t"), NULL, 16);
        }
    }

    json_decref(root);
}

static void store_records_save(store_data* store) {
    json_t* root = json_object();
    for(u32 i = 0; i < store->recordCount; i++) {
        json_t* entry = json_object();
        if(store->records[i].cia[0] != '\0') {
            json_object_set_new(entry, "c", json_string(store->records[i].cia));
        }

        if(store->records[i].dsx[0] != '\0') {
            json_object_set_new(entry, "d", json_string(store->records[i].dsx));
        }

        if(store->records[i].other[0] != '\0') {
            json_object_set_new(entry, "o", json_string(store->records[i].other));
        }

        if(store->records[i].titleId != 0) {
            char id[20];
            snprintf(id, sizeof(id), "%016llX", store->records[i].titleId);
            json_object_set_new(entry, "t", json_string(id));
        }

        json_object_set_new(root, store->records[i].slug, entry);
    }

    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_INSTALLED, path, sizeof(path));
    json_dump_file(root, path, JSON_COMPACT);
    json_decref(root);
}

// The name a .3dsx is saved under: the last part of its link, without the extension.
static void store_dsx_name(const char* url, char* out, size_t size) {
    const char* start = strrchr(url, '/');
    start = start != NULL ? start + 1 : url;
    size_t len = 0;
    while(start[len] != '\0' && start[len] != '?' && start[len] != '#' && len < size - 1) {
        out[len] = start[len];
        len++;
    }

    out[len] = '\0';
    if(len >= 5 && strcasecmp(out + len - 5, ".3dsx") == 0) {
        out[len - 5] = '\0';
    }
}

static bool store_title_id_installed(u64 titleId) {
    AM_TitleEntry info;
    return R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_SD, 1, &titleId, &info)) || R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_NAND, 1, &titleId, &info));
}

static bool store_file_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// What is on the console for one app.
static int store_compare_ids(const void* a, const void* b) {
    u64 x = *(const u64*) a;
    u64 y = *(const u64*) b;
    return x < y ? -1 : x > y ? 1 : 0;
}

// Every title installed (SD card and system memory), sorted: two calls to AM instead of one per app. NULL when it fails.
static u64* store_load_installed(u32* count) {
    u32 sd = 0;
    u32 nand = 0;
    AM_GetTitleCount(MEDIATYPE_SD, &sd);
    AM_GetTitleCount(MEDIATYPE_NAND, &nand);
    u64* ids = (u64*) malloc((sd + nand + 1) * sizeof(u64));
    if(ids == NULL) {
        return NULL;
    }

    u32 total = 0;
    u32 read = 0;
    if(sd > 0 && R_SUCCEEDED(AM_GetTitleList(&read, MEDIATYPE_SD, sd, ids))) {
        total += read;
    }

    if(nand > 0 && R_SUCCEEDED(AM_GetTitleList(&read, MEDIATYPE_NAND, nand, ids + total))) {
        total += read;
    }

    qsort(ids, total, sizeof(u64), store_compare_ids);
    *count = total;
    return ids;
}

// The names in /3ds/ (folders and files), sorted without case, read once for a whole scan. Asking the card about each app
// instead (two stat() calls each, ~185 ms apiece on the owner's New 3DS: 574 calls, 107 s) kept the SD card busy for
// everything else meanwhile: an install from the Store took 40 s instead of 6.
typedef struct {
    char** names;
    u32 count;
} store_dsx_dir;

static int store_compare_names(const void* a, const void* b) {
    return strcasecmp(*(char* const*) a, *(char* const*) b);
}

static void store_dsx_dir_free(store_dsx_dir* dir) {
    if(dir == NULL) {
        return;
    }

    for(u32 i = 0; i < dir->count; i++) {
        free(dir->names[i]);
    }

    free(dir->names);
    free(dir);
}

// NULL when /3ds/ could not be read: each app is then looked for on the card.
static store_dsx_dir* store_dsx_dir_load() {
    DIR* d = opendir("sdmc:/3ds/");
    if(d == NULL) {
        return NULL;
    }

    store_dsx_dir* dir = (store_dsx_dir*) calloc(1, sizeof(store_dsx_dir));
    u32 capacity = 0;
    bool ok = dir != NULL;
    struct dirent* e;
    while(ok && (e = readdir(d)) != NULL) {
        if(dir->count == capacity) {
            u32 more = capacity > 0 ? capacity * 2 : 64;
            char** names = (char**) realloc(dir->names, more * sizeof(char*));
            if(names == NULL) {
                ok = false;
                break;
            }

            dir->names = names;
            capacity = more;
        }

        char* name = strdup(e->d_name);
        if(name == NULL) {
            ok = false;
            break;
        }

        dir->names[dir->count++] = name;
    }

    closedir(d);
    if(!ok) {
        store_dsx_dir_free(dir);
        return NULL;
    }

    if(dir->count > 0) {
        qsort(dir->names, dir->count, sizeof(char*), store_compare_names);
    }

    return dir;
}

static bool store_dsx_dir_has(const store_dsx_dir* dir, const char* name) {
    return dir->count > 0 && bsearch(&name, dir->names, dir->count, sizeof(char*), store_compare_names) != NULL;
}

// `installed` is the sorted list of titles (NULL: ask AM about this one title); `dir` what /3ds/ holds (NULL: ask the card).
static u8 store_compute_status(const store_scan_entry* entry, const u64* installed, u32 installedCount, const store_dsx_dir* dir) {
    u8 bits = 0;
    if(entry->hasCia) {
        // Without a unique ID, the title the Store's CIA installed, or else that it installed it, is all there is to go by.
        u64 titleId = entry->uniqueId != 0 ? (0x00040000ULL << 32) | ((u64) entry->uniqueId << 8) : entry->recTitleId;
        bool installedHere = titleId != 0 ? (installed != NULL ? bsearch(&titleId, installed, installedCount, sizeof(u64), store_compare_ids) != NULL
                                                               : store_title_id_installed(titleId))
                                          : entry->recCia[0] != '\0';
        if(installedHere) {
            bits |= STATUS_CIA;
        }
    }

    if(entry->hasDsx && entry->dsxName[0] != '\0') {
        char path[FILE_PATH_MAX];
        bool present = false;
        if(dir != NULL) {
            // Only an app whose folder is there costs a call to the card.
            snprintf(path, sizeof(path), "%s.3dsx", entry->dsxName);
            present = store_dsx_dir_has(dir, path);
            if(!present && store_dsx_dir_has(dir, entry->dsxName)) {
                snprintf(path, sizeof(path), "sdmc:/3ds/%s/%s.3dsx", entry->dsxName, entry->dsxName);
                present = store_file_exists(path);
            }
        } else {
            snprintf(path, sizeof(path), "sdmc:/3ds/%s/%s.3dsx", entry->dsxName, entry->dsxName);
            present = store_file_exists(path);
            if(!present) {
                snprintf(path, sizeof(path), "sdmc:/3ds/%s.3dsx", entry->dsxName);
                present = store_file_exists(path);
            }
        }

        if(present) {
            bits |= STATUS_DSX;
        }
    }

    // Neither: what it leaves on the card (any of it, as the catalogue says), or a file the Store got for it (the
    // catalogue's list is missing or wrong, as Vapecord-ACHHD-Plugin's "/VapecordACHHD", which its zip does not hold).
    if(!entry->hasCia && !entry->hasDsx) {
        const char* p = entry->files;
        while(*p != '\0' && (bits & STATUS_FILES) == 0) {
            const char* end = strchr(p, '\n');
            int len = end != NULL ? (int) (end - p) : (int) strlen(p);
            char path[FILE_PATH_MAX];
            snprintf(path, sizeof(path), "sdmc:%.*s", len, p);
            if(store_file_exists(path)) {
                bits |= STATUS_FILES;
            }

            p += len;
            if(*p == '\n') {
                p++;
            }
        }

        if((bits & STATUS_FILES) == 0 && entry->recOther[0] != '\0') {
            char path[FILE_PATH_MAX];
            snprintf(path, sizeof(path), "sdmc:%s", entry->recOther);
            if(store_file_exists(path)) {
                bits |= STATUS_FILES;
            }
        }
    }

    return bits;
}

// A few apps' status, for the background thread to call now and then (`installed` is its list of titles).
static void store_scan_step(store_data* store, const u64* installed, u32 installedCount, const store_dsx_dir* dir) {
    for(int n = 0; n < 16; n++) {
        store_scan_entry entry;
        u32 index = 0;
        u32 generation = 0;
        LightLock_Lock(&store->lock);
        bool have = store->scanNext < store->scanCount;
        if(have) {
            index = store->scanNext++;
            entry = store->scan[index];
            generation = store->generation;
        }

        LightLock_Unlock(&store->lock);
        if(!have) {
            return;
        }

        u8 bits = store_compute_status(&entry, installed, installedCount, dir);
        LightLock_Lock(&store->lock);
        if(generation == store->generation && store->status != NULL && index < store->scanCount) {
            store->status[index] = bits | 0x80;
        }

        LightLock_Unlock(&store->lock);
    }
}

// ---- the icon thread ----

// The pixels of an icon (NULL when it could not be made) for the screen to turn into a texture, with how long it took.
static void store_push_pixels(store_data* store, const store_icon_result* info, u8* pixels) {
    LightLock_Lock(&store->lock);
    if(store->resultCount < STORE_ICON_QUEUE) {
        store_icon_result* r = &store->results[store->resultCount++];
        *r = *info;
        r->state = pixels != NULL ? ICON_READY : ICON_FAILED;
        r->decoded = true;
        r->pixels = pixels;
        pixels = NULL;
    }

    LightLock_Unlock(&store->lock);
    free(pixels);
}

// ---- the shrunk icons kept on the SD card ----

// All the shrunk icons in one file (a name of 64 bytes, then the pixels, for each): one read brings them all.
#define STORE_PACK_RECORD (64 + STORE_ICON_SIDE * STORE_ICON_SIDE * 4)

static u8* store_pack_load(const store_data* store, u32* count) {
    *count = 0;
    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_PACK, path, sizeof(path));
    FILE* file = fopen(path, "rb");
    if(file == NULL) {
        return NULL;
    }

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    u8* data = size >= STORE_PACK_RECORD ? (u8*) malloc((size_t) size) : NULL;
    if(data != NULL && fread(data, 1, (size_t) size, file) != (size_t) size) {
        free(data);
        data = NULL;
    }

    fclose(file);
    if(data != NULL) {
        *count = (u32) size / STORE_PACK_RECORD;
    }

    return data;
}

// A copy of an icon's pixels from the loaded pack, or NULL.
static u8* store_pack_get(const u8* pack, u32 count, const char* slug) {
    for(u32 i = 0; pack != NULL && i < count; i++) {
        const u8* record = pack + (size_t) i * STORE_PACK_RECORD;
        if(strncmp((const char*) record, slug, 64) == 0) {
            u8* pixels = (u8*) malloc(STORE_ICON_SIDE * STORE_ICON_SIDE * 4);
            if(pixels != NULL) {
                memcpy(pixels, record + 64, STORE_ICON_SIDE * STORE_ICON_SIDE * 4);
            }

            return pixels;
        }
    }

    return NULL;
}

// ---- the sprite sheets ----

typedef struct {
    char slug[64];
    int sheet;
    int index;
} store_sheet_icon;

static int store_read_marker(const store_data* store) {
    int revision = -1;
    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_MARK, path, sizeof(path));
    FILE* file = fopen(path, "r");
    if(file != NULL) {
        if(fscanf(file, "%d", &revision) != 1) {
            revision = -1;
        }

        fclose(file);
    }

    return revision;
}

static void store_write_marker(const store_data* store, int revision) {
    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_MARK, path, sizeof(path));
    FILE* file = fopen(path, "w");
    if(file != NULL) {
        fprintf(file, "%d\n", revision);
        fclose(file);
    }
}

// The offset of a pixel inside an 8x8 tile of a GPU texture (bits of x and y interleaved).
static u32 store_morton(u32 x, u32 y) {
    return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}

// One icon cut out of a sheet's texture, as STORE_ICON_SIDE square raw pixels (NULL when it cannot be).
static u8* store_cut_icon(const C3D_Tex* tex, const Tex3DS_SubTexture* sub) {
    if(tex->fmt != GPU_RGBA8 || Tex3DS_SubTextureRotated(sub) || sub->width == 0 || sub->height == 0) {
        return NULL;
    }

    int width = tex->width;
    int height = tex->height;
    int left = (int) (sub->left * width + 0.5f);
    int top = height - (int) (sub->top * height + 0.5f);   // The coordinates count up from the bottom; the memory's first row is the picture's top.
    u8* out = (u8*) malloc((size_t) STORE_ICON_SIDE * STORE_ICON_SIDE * 4);
    if(out == NULL) {
        return NULL;
    }

    const u8* data = (const u8*) tex->data;
    for(int dy = 0; dy < STORE_ICON_SIDE; dy++) {
        int y = top + dy * sub->height / STORE_ICON_SIDE;
        for(int dx = 0; dx < STORE_ICON_SIDE; dx++) {
            int x = left + dx * sub->width / STORE_ICON_SIDE;
            u8* dst = out + ((size_t) dy * STORE_ICON_SIDE + dx) * 4;
            if(x < 0 || y < 0 || x >= width || y >= height) {
                memset(dst, 0, 4);
                continue;
            }

            const u8* src = data + (((size_t) (y / 8) * (width / 8) + x / 8) * 64 + store_morton(x & 7, y & 7)) * 4;
            memcpy(dst, src, 4);
        }
    }

    return out;
}

// Downloads the catalogue's sheets and keeps every app's icon as its small raw copy on the SD card. False when a sheet failed.
static bool store_build_from_sheets(store_data* store, int revision) {
    LightLock_Lock(&store->lock);
    u32 total = store->prefetchCount;
    store_sheet_icon* icons = (store_sheet_icon*) calloc(total + 1, sizeof(store_sheet_icon));
    u32 listed = 0;
    int sheets = 0;
    for(u32 i = 0; icons != NULL && i < total; i++) {
        int sheet = 0;
        int index = 0;
        if(sscanf(store->prefetch[i].url, "%d:%d", &sheet, &index) == 2 && sheet >= 0) {
            string_copy(icons[listed].slug, store->prefetch[i].slug, sizeof(icons[listed].slug));
            icons[listed].sheet = sheet;
            icons[listed].index = index;
            listed++;
            if(sheet + 1 > sheets) {
                sheets = sheet + 1;
            }
        }
    }

    LightLock_Unlock(&store->lock);

    u8* data = (u8*) malloc(STORE_SHEET_MAX);
    u8* pack = (u8*) calloc(listed + 1, STORE_PACK_RECORD);
    bool ok = icons != NULL && data != NULL && pack != NULL && listed > 0;
    u32 made = 0;
    u32 made_total = 0;
    for(int sheet = 0; ok && sheet < sheets && !store->cancelled; sheet++) {
        char url[STORE_SHEET_URL_MAX];
        if((u32) sheet < store->meta.sheetCount) {
            string_copy(url, store->meta.sheets[sheet], sizeof(url));
        } else if(store->source.key[0] == '\0') {
            snprintf(url, sizeof(url), STORE_SHEET_URL, sheet);
        } else {
            ok = false;
            break;
        }

        u64 t = osGetTime();
        u32 size = 0;
        Result res = http_download_buffer(url, &size, data, STORE_SHEET_MAX);
        store_logf(store, "sheet %d: %u B downloaded in %u ms (%08lX)", sheet, size, (u32) (osGetTime() - t), res);
        if(R_FAILED(res) || size == 0 || size >= STORE_SHEET_MAX) {
            ok = false;
            break;
        }

        t = osGetTime();
        C3D_Tex tex;
        Tex3DS_Texture sheetInfo = Tex3DS_TextureImport(data, size, &tex, NULL, false);
        if(sheetInfo == NULL) {
            store_logf(store, "sheet %d: could not be read", sheet);
            ok = false;
            break;
        }

        store_logf(store, "sheet %d: %dx%d format %d read in %u ms", sheet, (int) tex.width, (int) tex.height, (int) tex.fmt, (u32) (osGetTime() - t));
        t = osGetTime();
        u32 cut = 0;
        u32 skipped = 0;
        for(u32 i = 0; i < listed; i++) {
            if(icons[i].sheet != sheet) {
                continue;
            }

            const Tex3DS_SubTexture* sub = icons[i].index < (int) Tex3DS_GetNumSubTextures(sheetInfo) ? Tex3DS_GetSubTexture(sheetInfo, icons[i].index) : NULL;
            u8* pixels = sub != NULL ? store_cut_icon(&tex, sub) : NULL;
            if(pixels != NULL) {
                u8* record = pack + (size_t) made_total * STORE_PACK_RECORD;
                string_copy((char*) record, icons[i].slug, 64);
                memcpy(record + 64, pixels, STORE_ICON_SIDE * STORE_ICON_SIDE * 4);
                made_total++;
                free(pixels);
                cut++;
            } else {
                skipped++;
            }
        }

        store_logf(store, "sheet %d: %u icons kept (%u skipped) in %u ms", sheet, cut, skipped, (u32) (osGetTime() - t));
        made += cut;
        Tex3DS_TextureFree(sheetInfo);
        C3D_TexDelete(&tex);
    }

    if(ok && made > 0) {
        u64 t = osGetTime();
        char path[FILE_PATH_MAX];
        store_path(store, STORE_FILE_PACK, path, sizeof(path));
        FILE* file = fopen(path, "wb");
        bool written = file != NULL && fwrite(pack, STORE_PACK_RECORD, made_total, file) == made_total;
        if(file != NULL) {
            fclose(file);
        }

        store_logf(store, "pack of %u icons written in %u ms (%s)", made_total, (u32) (osGetTime() - t), written ? "ok" : "FAILED");
        if(written) {
            store_write_marker(store, revision);
        } else {
            remove(path);
            ok = false;
        }
    }

    free(pack);
    free(data);
    free(icons);
    return ok;
}

// Fetches the icons that rows are waiting for: the small copy on the SD card (a few milliseconds) or, the first time, made from
// the PNG (downloaded if it is not there either). Nothing else runs here, so a download for later (the other thread's) never
// holds a row up.
static void store_icon_thread(void* arg) {
    store_data* store = (store_data*) arg;

    store_source_make_dir(&store->source);
    int sheetsChecked = -2;
    u8* pack = NULL;
    u32 packCount = 0;

    while(!store->cancelled) {
        // The newest request first: it is what the rows show now.
        store_icon_job job = {{0}, NULL, false, 0};
        LightLock_Lock(&store->lock);
        if(store->jobCount > 0) {
            job = store->jobs[--store->jobCount];
        }

        LightLock_Unlock(&store->lock);

        if(job.url == NULL) {
            svcSleepThread(10 * 1000 * 1000LL);
            continue;
        }

        store_icon_result info;
        memset(&info, 0, sizeof(info));
        string_copy(info.slug, job.slug, sizeof(info.slug));
        info.requested = job.requested;
        u64 t = osGetTime();
        info.waitMs = (u32) (t - job.requested);

        // The sheets' icons are made once per catalogue revision (downloadMs: that time, when it was this icon that waited for it).
        int revision = store->revision;
        if(revision >= 0 && sheetsChecked != revision) {
            sheetsChecked = revision;
            free(pack);
            pack = NULL;
            if(store_read_marker(store) != revision) {
                store_logf(store, "icons of revision %d are not on the SD card: building them from the sheets", revision);
                store_build_from_sheets(store, revision);
                info.downloadMs = (u32) (osGetTime() - t);
                info.downloaded = true;
                t = osGetTime();
            }

            u64 loadStart = osGetTime();
            pack = store_pack_load(store, &packCount);
            store_logf(store, "pack: %u icons read in %u ms", packCount, (u32) (osGetTime() - loadStart));
        }

        u8* pixels = store_pack_get(pack, packCount, job.slug);
        info.statMs = (u32) (osGetTime() - t);
        info.fileSize = pixels != NULL ? STORE_ICON_SIDE * STORE_ICON_SIDE * 4 : 0;

        store_push_pixels(store, &info, pixels);
        free(job.url);
    }

    free(pack);
    store_release(store);
}

// What is not urgent, at the lowest priority so the screen never waits for it: which apps are on the console, a few at a
// time, and now and then one of the icons' small copies (made from a PNG already there at a quick pace, downloaded slowly).
static void store_background_thread(void* arg) {
    store_data* store = (store_data*) arg;

    u64 nextFlush = osGetTime() + 500;
    u64* installed = NULL;
    u32 installedCount = 0;
    store_dsx_dir* dsxDir = NULL;
    u32 listGeneration = 0xFFFFFFFF;
    u32 loggedGeneration = 0xFFFFFFFF;
    u64 scanStart = 0;

    while(!store->cancelled) {
        // The list of installed titles is read again for each catalogue.
        LightLock_Lock(&store->lock);
        u32 generation = store->generation;
        bool scanning = store->scanNext < store->scanCount;
        u32 scanCount = store->scanCount;
        LightLock_Unlock(&store->lock);
        if(scanning && listGeneration != generation) {
            u64 t = osGetTime();
            free(installed);
            installed = store_load_installed(&installedCount);
            u64 dirStart = osGetTime();
            store_dsx_dir_free(dsxDir);
            dsxDir = store_dsx_dir_load();
            listGeneration = generation;
            scanStart = t;
            store_logf(store, "installed titles: %u read in %u ms; /3ds/: %d entries read in %u ms", installedCount,
                       (u32) (dirStart - t), dsxDir != NULL ? (int) dsxDir->count : -1, (u32) (osGetTime() - dirStart));
        }

        if(scanning) {
            store_scan_step(store, installed, installedCount, dsxDir);
        } else {
            if(listGeneration == generation && loggedGeneration != generation) {
                loggedGeneration = generation;
                store_logf(store, "status of %u apps found in %u ms", scanCount, (u32) (osGetTime() - scanStart));
            }
        }

        if(osGetTime() >= nextFlush) {
            store_log_flush(store);
            nextFlush = osGetTime() + 500;
        }

        svcSleepThread((scanning ? 5 : 50) * 1000 * 1000LL);
    }

    store_log_flush(store);
    free(installed);
    store_dsx_dir_free(dsxDir);
    store_release(store);
}

static bool store_start_icon_thread(store_data* store) {
    if(store->iconThread) {
        return true;
    }

    LightLock_Lock(&store->lock);
    store->users += 2;
    LightLock_Unlock(&store->lock);
    // Core 2 on a New 3DS (full speed, as the HTTP threads use); the system core (1) only gets a fraction of the time, which
    // made decoding several times slower. An Old 3DS has no such core: the default one.
    bool isNew = false;
    APT_CheckNew3DS(&isNew);
    int core = isNew ? 2 : -2;
    bool first = threadCreate(store_icon_thread, store, 0x10000, 0x18, core, true) != NULL;
    // The slow one runs under the screen's own priority (a higher number is a lower priority).
    bool second = threadCreate(store_background_thread, store, 0x10000, 0x3E, core, true) != NULL;
    if(!first || !second) {
        LightLock_Lock(&store->lock);
        store->users -= (first ? 0 : 1) + (second ? 0 : 1);
        LightLock_Unlock(&store->lock);
        if(!first) {
            return false;
        }
    }

    store->iconThread = true;
    return true;
}

// The texture of an app's icon, or 0 (the generic one is drawn): asks for the icon the first time. Main thread.
static u32 store_icon(store_data* store, store_app* app) {
    if(app->texture != 0) {
        return app->texture;
    }

    if(app->iconUrl == NULL) {
        return 0;
    }

    if(app->iconState == ICON_NONE) {
        if(!store_start_icon_thread(store)) {
            app->iconState = ICON_FAILED;
            return 0;
        }

        LightLock_Lock(&store->lock);
        if(store->jobCount < STORE_ICON_QUEUE) {
            store_icon_job* job = &store->jobs[store->jobCount++];
            string_copy(job->slug, app->slug, sizeof(job->slug));
            job->url = strdup(app->iconUrl);
            job->decode = false;
            job->requested = osGetTime();
            app->iconState = ICON_QUEUED;
            if(store->outstanding == 0) {
                store->batchStart = job->requested;
                store->batchCount = 0;
            }

            store->outstanding++;
            store->batchCount++;
            store->lastRequestMs = (u32) job->requested;
        }

        LightLock_Unlock(&store->lock);
        return 0;
    }

    // Asked for: its texture arrives when the thread has made it, and then stays.
    return 0;
}

// What the icon thread has found out, for the apps now listed.
static void store_apply_results(store_data* store) {
    LightLock_Lock(&store->lock);
    u32 n = store->resultCount;
    store_icon_result results[STORE_ICON_QUEUE];
    memcpy(results, store->results, n * sizeof(*results));
    store->resultCount = 0;
    LightLock_Unlock(&store->lock);

    for(u32 r = 0; r < n; r++) {
        bool found = false;
        u32 textureMs = 0;
        for(u32 i = 0; i < store->count; i++) {
            if(strcmp(store->apps[i].slug, results[r].slug) != 0) {
                continue;
            }

            found = true;
            store_app* app = &store->apps[i];
            if(results[r].pixels != NULL) {
                u64 t = osGetTime();
                u32 id = screen_allocate_free_texture();
                screen_load_texture_untiled(id, results[r].pixels, STORE_ICON_SIDE * STORE_ICON_SIDE * 4, STORE_ICON_SIDE, STORE_ICON_SIDE, GPU_RGBA8, true);
                app->texture = id;
                textureMs = (u32) (osGetTime() - t);
            } else {
                app->iconState = ICON_FAILED;
            }

            break;
        }

        store_icon_result* x = &results[r];
        if(store->outstanding > 0) {
            store->outstanding--;
        }

        store_logf(store, "icon %s: waited %u ms, stat %u ms, %s %u ms (file %u B), decode %u ms, texture %u ms, in all %u ms%s%s",
                   x->slug, x->waitMs, x->statMs, x->downloaded ? "download" : "on the SD card", x->downloadMs, x->fileSize, x->decodeMs, textureMs,
                   (u32) (osGetTime() - x->requested), x->pixels == NULL ? " FAILED" : "", found ? "" : " (app gone)");
        if(store->outstanding == 0) {
            store_logf(store, "-- %u icons asked for in a row, all there in %u ms", store->batchCount, (u32) (osGetTime() - store->batchStart));
        }

        free(x->pixels);
    }
}

// ---- drawing ----

static store_app* store_of(const list_item* item) {
    return (store_app*) item->data;
}

static u64 store_cia_title_id(store_data* store, const store_app* app);

// What is on the console for an app (0 until the background scan reaches it).
static u8 store_status(store_data* store, const store_app* app) {
    if(store->status == NULL) {
        return 0;
    }

    u32 index = (u32) (app - store->apps);
    return index < store->scanCount ? store->status[index] & STATUS_ON : 0;
}

// A small pill for a kind that is on the console. Drawn ending at `right`; returns where it starts.
static float store_draw_pill(const char* text, float right, float y, float height, bool selected) {
    const theme_current* t = theme();
    float textW = widget_text_width(text, WIDGET_SMALL_SCALE);
    float pillH = widget_text_height(WIDGET_SMALL_SCALE) + 4;
    float width = textW + 12;
    float x = right - width;
    float py = y + (height - pillH) / 2;
    u32 fill = selected ? THEME_ALPHA(t->onAccent, 0x40) : t->accentSoft;
    u32 ink = selected ? t->onAccent : t->accent;
    screen_fill_round_rect(x, py, width, pillH, pillH / 2, fill);
    screen_draw_text(text, x + 6, py + 2, WIDGET_SMALL_SCALE, ink);
    return x;
}

// A badge on the top card for a kind the app offers: soft while it is not on the console, filled with a check when it
// is. Returns where the next badge goes.
static float store_draw_kind_badge(float x, float y, const char* text, bool present) {
    const theme_current* t = theme();
    float textW = widget_text_width(text, WIDGET_SMALL_SCALE);
    float height = widget_text_height(WIDGET_SMALL_SCALE) + 2;
    float width = textW + 12 + (present ? 14 : 0);
    screen_fill_round_rect(x, y, width, height, 6, present ? t->accent : t->accentSoft);
    float tx = x + 6;
    if(present) {
        screen_draw_icon(ICON_CHECK, tx - 1, y + (height - 12) / 2, 12, t->onAccent);
        tx += 14;
    }

    screen_draw_text(text, tx, y + 1, WIDGET_SMALL_SCALE, present ? t->onAccent : t->accent);
    return x + width + 6;
}

// The icon of an app in a box, or the generic one while it is not there.
static void store_draw_app_icon(store_data* store, store_app* app, float x, float y, float size, bool selected) {
    const theme_current* t = theme();
    u32 texture = store_icon(store, app);
    if(texture != 0) {
        screen_draw_texture(texture, x, y, size, size);
        return;
    }

    u32 back = selected ? THEME_ALPHA(t->onAccent, 0x30) : t->accentSoft;
    screen_fill_round_rect(x, y, size, size, size / 6, back);
    int generic = app->ciaUrl != NULL ? ICON_PACKAGE : app->dsxUrl != NULL ? ICON_APPS : ICON_FILE_ZIP;
    screen_draw_icon(generic, x + size * 0.2f, y + size * 0.2f, size * 0.6f, selected ? t->onAccent : t->accent);
}

static void store_draw_row(void* data, list_item* item, float x, float y, float width, float height, bool selected) {
    store_data* store = (store_data*) data;
    store_app* app = store_of(item);

    u32 ink = 0;
    u32 muted = 0;
    widget_item_frame(x, y, width, height, selected, &ink, &muted);

    float icon = height - 8;
    store_draw_app_icon(store, app, x + 6, y + 4, icon, selected);

    float tx = x + 6 + icon + 8;
    float right = x + width - 9;

    // What it comes as, from the right: a plain label for a kind that is not on the console, a pill for one that is; for
    // the rest, the console it is for.
    u8 status = store_status(store, app);
    if(app->ciaUrl == NULL && app->dsxUrl == NULL) {
        const char* label = app->console[0] != '\0' ? app->console : _("Other");
        if(status & STATUS_FILES) {
            right = store_draw_pill(label, right, y, height, selected) - 5;
        } else {
            float labelW = widget_text_width(label, WIDGET_SMALL_SCALE);
            screen_draw_text(label, right - labelW, y + (height - widget_text_height(WIDGET_SMALL_SCALE)) / 2, WIDGET_SMALL_SCALE, muted);
            right -= labelW + 8;
        }
    }

    for(int kind = 1; kind >= 0; kind--) {
        bool offered = kind == 1 ? app->dsxUrl != NULL : app->ciaUrl != NULL;
        if(!offered) {
            continue;
        }

        const char* label = kind == 1 ? "3DSX" : "CIA";
        bool present = (status & (kind == 1 ? STATUS_DSX : STATUS_CIA)) != 0;
        if(present) {
            right = store_draw_pill(label, right, y, height, selected) - 5;
        } else {
            float labelW = widget_text_width(label, WIDGET_SMALL_SCALE);
            screen_draw_text(label, right - labelW, y + (height - widget_text_height(WIDGET_SMALL_SCALE)) / 2, WIDGET_SMALL_SCALE, muted);
            right -= labelW + 8;
        }
    }

    float lineH = widget_text_height(WIDGET_TEXT_SCALE);
    float smallH = widget_text_height(WIDGET_SMALL_SCALE);
    float top = y + (height - lineH - smallH - 1) / 2;
    widget_text_fit(app->title, tx, top, WIDGET_TEXT_SCALE, ink, right - tx);

    char sub[96];
    snprintf(sub, sizeof(sub), "%s%s%s", app->author, app->author[0] != '\0' && app->version[0] != '\0' ? "  -  " : "", app->version);
    // Sorted or filtered by date: the date leads the line.
    if((store->sort == 2 || store->updated != 0) && app->updated[0] != '\0') {
        char dated[96];
        snprintf(dated, sizeof(dated), "%s%s%s", app->updated, sub[0] != '\0' ? "  -  " : "", sub);
        string_copy(sub, dated, sizeof(sub));
    }
    widget_text_fit(sub, tx, top + lineH + 1, WIDGET_SMALL_SCALE, muted, right - tx);
}

// How many pictures the catalogue gives an app (the first STORE_SHOTS_MAX).
static u32 store_shot_count(const store_app* app) {
    if(app->shots == NULL) {
        return 0;
    }

    u32 count = 1;
    for(const char* c = app->shots; *c != '\0'; c++) {
        count += *c == '\n';
    }

    return count > STORE_SHOTS_MAX ? STORE_SHOTS_MAX : count;
}

static bool store_written_has(store_data* store, const store_app* app);

// What A does on an app: the choices its sheet has (0: nothing to download), and whether there is only one, which A then
// starts at once (the install question) instead of opening the sheet. store_open_app goes by it, and the top screen says it.
static u32 store_app_choices(store_data* store, const store_app* app, bool* direct) {
    u8 status = store_status(store, app);
    u32 downloads = (app->ciaUrl != NULL ? 1 : 0) + (app->dsxUrl != NULL ? 1 : 0) + app->otherCount;
    u32 extra = (app->ciaUrl != NULL && store_cia_title_id(store, app) != 0 && (status & STATUS_CIA) != 0 ? 1 : 0)   // Uninstall the CIA.
                + (app->dsxUrl != NULL && (status & STATUS_DSX) != 0 ? 1 : 0)                        // Delete the 3DSX.
                + (app->shots != NULL ? 1 : 0)                                                       // Pictures.
                + (store_written_has(store, app) ? 1 : 0);                                           // Remove what it wrote.
    *direct = downloads == 1 && extra == 0;
    return downloads == 0 ? 0 : downloads + extra;
}

// A small badge with an icon and a number (an app's pictures), ending at `right`; returns where it starts.
static float store_draw_count_badge(int icon, u32 number, float right, float y) {
    const theme_current* t = theme();
    char text[16];
    snprintf(text, sizeof(text), "%lu", number);
    float textW = widget_text_width(text, WIDGET_SMALL_SCALE);
    float height = widget_text_height(WIDGET_SMALL_SCALE) + 4;
    float width = 6 + 14 + 3 + textW + 7;
    float x = right - width;
    screen_fill_round_rect(x, y, width, height, height / 2, t->accentSoft);
    screen_draw_icon(icon, x + 6, y + (height - 14) / 2, 14, t->accent);
    screen_draw_text(text, x + 6 + 14 + 3, y + 2, WIDGET_SMALL_SCALE, t->accent);
    return x;
}

static void store_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2, list_item* selected) {
    store_data* store = (store_data*) data;
    const theme_current* t = theme();

    // Under the card, small: whose store this is (a credit Universal-Team was promised).
    float creditH = widget_text_height(WIDGET_SMALL_SCALE);
    char credit[160];
    if(store->source.author[0] != '\0') {
        snprintf(credit, sizeof(credit), _("%s, by %s"), store->source.title, store->source.author);
    } else {
        string_copy(credit, store->source.title, sizeof(credit));
    }

    float cardX = x1 + 12;
    float cardY = y1 + 10;
    float cardW = x2 - x1 - 24;
    float cardH = y2 - y1 - 20 - creditH - 4;
    widget_card(cardX, cardY, cardW, cardH);
    widget_text_centered(credit, x1, x2, cardY + cardH + 4, WIDGET_SMALL_SCALE, t->palette->textMuted);

    float textX = cardX + 16;
    float right = cardX + cardW - 14;

    if(selected == NULL) {
        const char* message = !store->done ? _("Downloading the catalogue...") : _("Nothing to show.");
        widget_text_fit(store->source.title, textX, cardY + 12, WIDGET_TITLE_SCALE, t->palette->text, right - textX);
        screen_draw_text_wrap(message, textX, cardY + 12 + widget_text_height(WIDGET_TITLE_SCALE) + 10, WIDGET_TEXT_SCALE, t->palette->textMuted, right);
        return;
    }

    store_app* app = store_of(selected);
    float icon = 48;
    store_draw_app_icon(store, app, textX, cardY + 12, icon, false);
    float titleX = textX + icon + 10;
    // Its pictures (issue #38): how many, at the top right.
    float titleRight = right;
    u32 shots = store_shot_count(app);
    if(shots > 0) {
        titleRight = store_draw_count_badge(ICON_PHOTO, shots, right, cardY + 14) - 8;
    }

    widget_text_fit(app->title, titleX, cardY + 12, WIDGET_TITLE_SCALE, t->palette->text, titleRight - titleX);

    char line[160];
    snprintf(line, sizeof(line), "%s%s%s", app->author, app->author[0] != '\0' && app->version[0] != '\0' ? "  -  " : "", app->version);
    float lineY = cardY + 12 + widget_text_height(WIDGET_TITLE_SCALE) + 4;
    widget_text_fit(line, titleX, lineY, WIDGET_SMALL_SCALE, t->palette->textMuted, right - titleX);
    if(app->updated[0] != '\0') {
        snprintf(line, sizeof(line), _("Updated %s"), app->updated);
        widget_text_fit(line, titleX, lineY + widget_text_height(WIDGET_SMALL_SCALE) + 2, WIDGET_SMALL_SCALE, t->palette->textMuted, right - titleX);
    }

    float y = cardY + 12 + icon + 8;
    screen_draw_text_wrap(app->description, textX, y, WIDGET_TEXT_SCALE, t->palette->text, right);

    // What is on the console, above the badges.
    u8 status = store_status(store, app);
    float smallH = widget_text_height(WIDGET_SMALL_SCALE);
    float by = cardY + cardH - smallH - 14;
    // What A does, at the right of the badges' line (above it if the badges reach that far): the install at once, or a
    // sheet of choices.
    char hint[64] = "";
    bool direct = false;
    u32 choices = store_app_choices(store, app, &direct);
    if(choices > 0) {
        if(direct) {
            string_copy(hint, app->ciaUrl != NULL ? _(" Install") : app->dsxUrl != NULL ? _(" Download") : _(" Get"), sizeof(hint));
        } else {
            snprintf(hint, sizeof(hint), _(" %lu options"), choices);
        }
    }

    float hintW = hint[0] != '\0' ? widget_text_width(hint, WIDGET_SMALL_SCALE) : 0;

    if(status & (STATUS_CIA | STATUS_DSX)) {
        char have[96] = "";
        size_t used = 0;
        for(int kind = 0; kind < 2; kind++) {
            u8 bit = kind == 0 ? STATUS_CIA : STATUS_DSX;
            if(!(status & bit)) {
                continue;
            }

            // No version: what the Store once installed may have been updated since, or installed another way.
            used += snprintf(have + used, sizeof(have) - used, "%s%s", used > 0 ? ", " : "", kind == 0 ? "CIA" : "3DSX");
        }

        char text[160];
        float ly = by - smallH - 8;
        snprintf(text, sizeof(text), _("On this console: %s"), have);
        widget_text_fit(text, textX, ly, WIDGET_SMALL_SCALE, t->palette->textMuted, right - textX);
    }

    // What it offers, at the bottom.
    float bx = textX;
    if(app->ciaUrl != NULL) {
        char text[40];
        snprintf(text, sizeof(text), "CIA %s", app->ciaSize);
        bx = store_draw_kind_badge(bx, by, text, (status & STATUS_CIA) != 0);
    }

    if(app->dsxUrl != NULL) {
        char text[40];
        snprintf(text, sizeof(text), "3DSX %s", app->dsxSize);
        bx = store_draw_kind_badge(bx, by, text, (status & STATUS_DSX) != 0);
    }

    // Neither: one badge with the console it is for (as in its row), with the check when it is on the console.
    bool neither = app->ciaUrl == NULL && app->dsxUrl == NULL;
    if(neither) {
        bx = store_draw_kind_badge(bx, by, app->console[0] != '\0' ? app->console : _("Other"), (status & STATUS_FILES) != 0);
    }

    // The console, when it is not the 3DS.
    if(!neither && app->console[0] != '\0' && strcasecmp(app->console, "3DS") != 0) {
        widget_badge(bx, by, app->console, t->palette->border, t->palette->text);
        bx += widget_text_width(app->console, WIDGET_SMALL_SCALE) + 18;
    }

    if(app->categoryId[0] != '\0') {
        widget_badge(bx, by, app->categoryId, t->palette->border, t->palette->text);
        bx += widget_text_width(app->categoryId, WIDGET_SMALL_SCALE) + 18;
    }

    if(hint[0] != '\0') {
        float hy = bx + 8 <= right - hintW ? by + 1 : by - smallH - 8;
        screen_draw_text(hint, right - hintW, hy, WIDGET_SMALL_SCALE, t->accent);
    }
}

// ---- what the Store's scripts wrote, to take it away again ----

static store_data* store_sheet_store;
static store_app* store_sheet_app;
static void store_status_again(store_data* store, const store_app* app);

static void store_written_load(store_data* store) {
    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_WRITTEN, path, sizeof(path));
    json_error_t error;
    json_t* root = json_load_file(path, 0, &error);
    json_decref(store->written);
    store->written = json_is_object(root) ? root : json_object();
    if(!json_is_object(root)) {
        json_decref(root);
    }
}

static void store_written_save(store_data* store) {
    char path[FILE_PATH_MAX];
    store_path(store, STORE_FILE_WRITTEN, path, sizeof(path));
    if(store->written == NULL || json_object_size(store->written) == 0) {
        remove(path);
        return;
    }

    json_dump_file(store->written, path, JSON_COMPACT);
}

// A line's path ("+12 345 /3ds/x" -> "/3ds/x").
static const char* store_written_path(const char* line) {
    const char* p = strchr(line, ' ');
    p = p != NULL ? strchr(p + 1, ' ') : NULL;
    return p != NULL ? p + 1 : "";
}

// A run's lines added to the app's: a file already there keeps its first mark (whether something was there before the
// app's first install), with the new size and time.
static void store_written_add(store_data* store, const char* slug, const char* written) {
    if(store->written == NULL || written == NULL || written[0] == '\0') {
        return;
    }

    json_t* list = json_object_get(store->written, slug);
    if(!json_is_array(list)) {
        list = json_array();
        json_object_set_new(store->written, slug, list);
    }

    for(const char* line = written; *line != '\0'; ) {
        const char* end = strchr(line, '\n');
        size_t len = end != NULL ? (size_t) (end - line) : strlen(line);
        char entry[FILE_PATH_MAX + 48];
        string_copy(entry, line, len + 1 < sizeof(entry) ? len + 1 : sizeof(entry));
        line += len + (end != NULL ? 1 : 0);

        const char* path = store_written_path(entry);
        if(path[0] != '/') {
            continue;
        }

        bool found = false;
        size_t index;
        json_t* value;
        json_array_foreach(list, index, value) {
            const char* old = json_string_value(value);
            if(old != NULL && strcasecmp(store_written_path(old), path) == 0) {
                entry[0] = old[0];
                json_array_set_new(list, index, json_string(entry));
                found = true;
                break;
            }
        }

        if(!found) {
            json_array_append_new(list, json_string(entry));
        }
    }

    store_written_save(store);
}

// Whether the app's scripts left a file (not only ones they took away again).
static bool store_written_has(store_data* store, const store_app* app) {
    json_t* list = store->written != NULL ? json_object_get(store->written, app->slug) : NULL;
    size_t index;
    json_t* value;
    json_array_foreach(list, index, value) {
        const char* line = json_string_value(value);
        if(line != NULL && line[0] != '-') {
            return true;
        }
    }

    return false;
}

// Folders that stay even when empty: the card's own and other apps' places.
static bool store_written_folder_kept(const char* dir) {
    static const char* const kept[] = {"/3ds", "/luma", "/luma/titles", "/luma/plugins", "/cias", "/Nintendo 3DS", "/nsa", "/gm9",
                                       "/_nds", "/roms", "/private", "/DCIM", "/title", "/config", "/retroarch"};
    for(u32 i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        if(strcasecmp(dir, kept[i]) == 0) {
            return true;
        }
    }

    return false;
}

// The folders above `path` that are left empty go (up to one that stays, or one with something else in it).
static void store_written_prune(const char* path) {
    char dir[FILE_PATH_MAX];
    string_copy(dir, path, sizeof(dir));
    while(true) {
        char* slash = strrchr(dir, '/');
        if(slash == NULL || slash == dir) {
            return;
        }

        *slash = '\0';
        if(store_written_folder_kept(dir)) {
            return;
        }

        char sd[FILE_PATH_MAX + 8];
        snprintf(sd, sizeof(sd), "sdmc:%s", dir);
        if(rmdir(sd) != 0) {
            return;
        }
    }
}

#define WRITTEN_NEW 0        // Put there by the app, as it was.
#define WRITTEN_REPLACED 1   // It replaced a file that was there before, as it was.
#define WRITTEN_CHANGED 2    // Changed since (another app, a later pack): left.
#define WRITTEN_GONE 3

typedef struct {
    store_data* store;
    store_app* app;
    u32 count;
    char** paths;
    u8* states;
    u32 news;
    u32 replaced;
    u32 changed;
    bool keepReplaced;
    u32 at;
    u32 deleted;
    u32 failed;
} store_remove_ctx;

static void store_remove_free(store_remove_ctx* ctx) {
    for(u32 i = 0; i < ctx->count; i++) {
        free(ctx->paths[i]);
    }

    free(ctx->paths);
    free(ctx->states);
    store_release(ctx->store);
    free(ctx);
}

// The app's notes are done with: its files went (or were left on purpose).
static void store_remove_forget(store_remove_ctx* ctx) {
    json_object_del(ctx->store->written, ctx->app->slug);
    store_written_save(ctx->store);

    // The file the Store looked for to say an app with neither a CIA nor a .3dsx is there.
    store_record* record = store_record_find(ctx->store, ctx->app->slug);
    if(record != NULL && record->other[0] != '\0') {
        char sd[FILE_PATH_MAX + 8];
        snprintf(sd, sizeof(sd), "sdmc:%s", record->other);
        struct stat st;
        if(stat(sd, &st) != 0) {
            record->other[0] = '\0';
            store_records_save(ctx->store);
            for(u32 i = 0; i < ctx->store->count; i++) {
                if(&ctx->store->apps[i] == ctx->app) {
                    LightLock_Lock(&ctx->store->lock);
                    if(ctx->store->scan != NULL && i < ctx->store->scanCount) {
                        ctx->store->scan[i].recOther[0] = '\0';
                    }

                    LightLock_Unlock(&ctx->store->lock);
                }
            }
        }
    }

    store_status_again(ctx->store, ctx->app);
}

static void store_remove_update(ui_view* view, void* data, float* progress, char* text) {
    store_remove_ctx* ctx = (store_remove_ctx*) data;

    // A few files a frame, so that the screen says how far it is.
    for(u32 n = 0; n < 16 && ctx->at < ctx->count; n++, ctx->at++) {
        u8 state = ctx->states[ctx->at];
        if(state == WRITTEN_NEW || (state == WRITTEN_REPLACED && !ctx->keepReplaced)) {
            char sd[FILE_PATH_MAX + 8];
            snprintf(sd, sizeof(sd), "sdmc:%s", ctx->paths[ctx->at]);
            if(remove(sd) == 0) {
                ctx->deleted++;
            } else {
                ctx->failed++;
            }
        }
    }

    *progress = ctx->count > 0 ? (float) ctx->at / (float) ctx->count : 1;
    snprintf(text, PROGRESS_TEXT_MAX, _("%lu of %lu files"), (unsigned long) ctx->at, (unsigned long) ctx->count);
    if(ctx->at < ctx->count) {
        return;
    }

    for(u32 i = 0; i < ctx->count; i++) {
        store_written_prune(ctx->paths[i]);
    }

    ui_pop();
    info_destroy(view);

    u32 left = ctx->changed + (ctx->keepReplaced ? ctx->replaced : 0) + ctx->failed;
    static char message[256];
    if(left == 0) {
        snprintf(message, sizeof(message), ctx->deleted == 1 ? _("Removed 1 file.") : _("Removed %lu files."), (unsigned long) ctx->deleted);
    } else {
        snprintf(message, sizeof(message), _("Removed %lu files. %lu were left: changed after the install, kept, or could not be deleted."),
                 (unsigned long) ctx->deleted, (unsigned long) left);
    }

    store_remove_forget(ctx);
    prompt_display_notify("Success", message, COLOR_TEXT, NULL, NULL, NULL);
    store_remove_free(ctx);
}

static void store_remove_start(store_remove_ctx* ctx) {
    info_display(_("Removing"), "", false, ctx, store_remove_update, NULL);
}

static void store_remove_answered(ui_view* view, void* data, u32 response) {
    store_remove_ctx* ctx = (store_remove_ctx*) data;
    if(response != PROMPT_YES) {
        store_remove_free(ctx);
        return;
    }

    store_remove_start(ctx);
}

// With files it replaced: 0 deletes them too, 1 keeps them, else nothing.
static void store_remove_chosen(ui_view* view, void* data, u32 response) {
    store_remove_ctx* ctx = (store_remove_ctx*) data;
    if(response != 0 && response != 1) {
        store_remove_free(ctx);
        return;
    }

    ctx->keepReplaced = response == 1;
    store_remove_start(ctx);
}

static void store_remove_written(void* data) {
    store_data* store = store_sheet_store;
    store_app* app = store_sheet_app;
    json_t* list = store->written != NULL ? json_object_get(store->written, app->slug) : NULL;
    u32 count = json_is_array(list) ? (u32) json_array_size(list) : 0;
    store_remove_ctx* ctx = (store_remove_ctx*) calloc(1, sizeof(store_remove_ctx));
    char** paths = count > 0 ? (char**) calloc(count, sizeof(char*)) : NULL;
    u8* states = count > 0 ? (u8*) calloc(count, 1) : NULL;
    if(ctx == NULL || paths == NULL || states == NULL) {
        free(ctx);
        free(paths);
        free(states);
        error_display_res(NULL, NULL, R_APP_OUT_OF_MEMORY, _("Failed to open the Store."));
        return;
    }

    ctx->store = store;
    store_retain(store);
    ctx->app = app;
    ctx->paths = paths;
    ctx->states = states;

    // Each file as it is now: as the app left it, changed since, or gone.
    const char* folder = NULL;
    for(u32 i = 0; i < count; i++) {
        const char* line = json_string_value(json_array_get(list, i));
        if(line == NULL) {
            continue;
        }

        unsigned long long size = 0;
        unsigned long long mtime = 0;
        sscanf(line + 1, "%llu %llu", &size, &mtime);
        const char* path = store_written_path(line);
        ctx->paths[ctx->count] = strdup(path);
        if(ctx->paths[ctx->count] == NULL) {
            continue;
        }

        char sd[FILE_PATH_MAX + 8];
        snprintf(sd, sizeof(sd), "sdmc:%s", path);
        struct stat st;
        u8 state = WRITTEN_GONE;
        if(stat(sd, &st) == 0 && S_ISREG(st.st_mode)) {
            if((unsigned long long) st.st_size != size || (unsigned long long) st.st_mtime != mtime) {
                state = WRITTEN_CHANGED;
                ctx->changed++;
            } else if(line[0] == '*') {
                state = WRITTEN_REPLACED;
                ctx->replaced++;
            } else {
                state = WRITTEN_NEW;
                ctx->news++;
            }

            if(folder == NULL && state != WRITTEN_CHANGED) {
                folder = ctx->paths[ctx->count];
            }
        }

        ctx->states[ctx->count++] = state;
    }

    static char text[768];
    if(ctx->news + ctx->replaced == 0) {
        // Nothing of it is left: forgotten, and the empty folders go.
        for(u32 i = 0; i < ctx->count; i++) {
            store_written_prune(ctx->paths[i]);
        }

        snprintf(text, sizeof(text), _("Nothing that the Store put on the SD card for %s is there any more."), app->title);
        store_remove_forget(ctx);
        store_remove_free(ctx);
        prompt_display_notify("Store", text, COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    // Where: the folder all of them are in, at most three levels deep ("/luma/titles/000400000017CA00").
    char where[FILE_PATH_MAX];
    string_copy(where, folder != NULL ? folder : "/", sizeof(where));
    char* slash = strrchr(where, '/');
    if(slash != NULL) {
        slash[1] = '\0';
    }

    for(u32 i = 0; i < ctx->count; i++) {
        if(ctx->states[i] != WRITTEN_NEW && ctx->states[i] != WRITTEN_REPLACED) {
            continue;
        }

        // Shortened to a folder that holds this one too.
        while(strncasecmp(ctx->paths[i], where, strlen(where)) != 0 && strlen(where) > 1) {
            where[strlen(where) - 1] = '\0';
            char* up = strrchr(where, '/');
            if(up != NULL) {
                up[1] = '\0';
            }
        }
    }

    u32 levels = 0;
    for(char* c = where + 1; *c != '\0'; c++) {
        if(*c == '/' && ++levels == 3) {
            c[1] = '\0';
            break;
        }
    }

    size_t whereLen = strlen(where);
    if(whereLen > 1 && where[whereLen - 1] == '/') {
        where[whereLen - 1] = '\0';
    }

    u32 files = ctx->news + ctx->replaced;
    if(files == 1) {
        snprintf(text, sizeof(text), _("Remove what the Store installed for %s?\n\nThe file it put on the SD card is deleted (in %s)."), app->title, where);
    } else {
        snprintf(text, sizeof(text), _("Remove what the Store installed for %s?\n\nThe %lu files it put on the SD card are deleted (in %s)."),
                 app->title, (unsigned long) files, where);
    }

    if(ctx->changed > 0) {
        size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, _("\n\n%lu files changed after the install: they are left as they are."), (unsigned long) ctx->changed);
    }

    if(ctx->replaced > 0) {
        size_t used = strlen(text);
        snprintf(text + used, sizeof(text) - used, _("\n\n%lu of them replaced files that were there before (another pack or app, or an earlier install). Deleting them does not bring those back."),
                 (unsigned long) ctx->replaced);
    }

    // Only some replaced: keeping those is a choice of its own. None, or all of them: yes or no.
    if(ctx->replaced == 0 || ctx->news == 0) {
        prompt_display_warning("Confirmation", text, COLOR_TEXT, ctx, NULL, store_remove_answered);
        return;
    }

    static const char* options[3];
    static u32 buttons[] = {KEY_A, KEY_X, KEY_B};
    options[0] = _("Delete all");
    options[1] = _("Keep those");
    options[2] = _("Cancel");
    prompt_display_multi_choice("Confirmation", text, COLOR_TEXT, options, buttons, 3, ctx, NULL, store_remove_chosen);
}

// ---- installing ----

// What an install or a download of an app needs to remember when it ends well.
typedef struct {
    store_data* store;
    char slug[64];
    char version[24];
    bool cia;
    bool other;   // Neither the CIA nor the .3dsx: nothing to note or look for on the console.
    bool script;  // Ran a script: what it wrote is noted (STORE_FILE_WRITTEN).
    bool ok;
} store_install_ctx;

static void store_install_finished_url(void* data, u32 index) {
    ((store_install_ctx*) data)->ok = true;
}

// See store_data's `pendingSlug`: once a CIA has been installed since, it is noted as that app's title. A script's install
// ends after the script, so this is tried again while the status is (store_recheck_step).
static void store_take_title(store_data* store) {
    u64 titleId = 0;
    if(store->pendingSlug[0] == '\0' || action_install_cia_installed(&titleId) == store->titleCount || titleId == 0) {
        return;
    }

    store_record* record = store_record_find(store, store->pendingSlug);
    if(record == NULL && store->recordCount < STORE_RECORDS_MAX) {
        record = &store->records[store->recordCount++];
        memset(record, 0, sizeof(*record));
        string_copy(record->slug, store->pendingSlug, sizeof(record->slug));
    }

    if(record != NULL) {
        record->titleId = titleId;
        store_records_save(store);
        store_logf(store, "%s installed %016llX", store->pendingSlug, titleId);
        for(u32 i = 0; i < store->count; i++) {
            if(strcmp(store->apps[i].slug, store->pendingSlug) == 0) {
                LightLock_Lock(&store->lock);
                if(store->scan != NULL && i < store->scanCount) {
                    store->scan[i].recTitleId = titleId;
                }

                LightLock_Unlock(&store->lock);
                break;
            }
        }
    }

    store->pendingSlug[0] = '\0';
}

// The Store notes which version it put on the console, and the app's status is looked at again.
static void store_install_finished_all(void* data) {
    store_install_ctx* ctx = (store_install_ctx*) data;
    store_data* store = ctx->store;
    if(ctx->cia) {
        store_take_title(store);
    }

    // What a script wrote (storescript_written is valid only now, inside its `done`).
    if(ctx->ok && ctx->script) {
        store_written_add(store, ctx->slug, storescript_written());
    }

    if(ctx->ok) {
        store_record* record = store_record_find(store, ctx->slug);
        if(record == NULL && store->recordCount < STORE_RECORDS_MAX) {
            record = &store->records[store->recordCount++];
            memset(record, 0, sizeof(*record));
            string_copy(record->slug, ctx->slug, sizeof(record->slug));
        }

        if(record != NULL) {
            if(ctx->other) {
                // Kept when the run left nothing (a CIA it installed): the older one may still be there.
                if(storescript_kept_file()[0] != '\0') {
                    string_copy(record->other, storescript_kept_file(), sizeof(record->other));
                }
            } else {
                string_copy(ctx->cia ? record->cia : record->dsx, ctx->version, sizeof(record->cia));
            }

            store_records_save(store);

            for(u32 i = 0; i < store->count; i++) {
                if(strcmp(store->apps[i].slug, ctx->slug) != 0) {
                    continue;
                }

                LightLock_Lock(&store->lock);
                if(store->scan != NULL && i < store->scanCount) {
                    string_copy(store->scan[i].recCia, record->cia, sizeof(store->scan[i].recCia));
                    string_copy(store->scan[i].recOther, record->other, sizeof(store->scan[i].recOther));
                    store->scan[i].recTitleId = record->titleId;
                }

                store_scan_entry entry = store->scan != NULL && i < store->scanCount ? store->scan[i] : (store_scan_entry) {{0}};
                LightLock_Unlock(&store->lock);

                u8 bits = store_compute_status(&entry, NULL, 0, NULL);
                LightLock_Lock(&store->lock);
                if(store->status != NULL && i < store->scanCount) {
                    store->status[i] = bits | 0x80;
                }

                LightLock_Unlock(&store->lock);
                store->recheck = (s32) i;
                store->recheckTries = 0;
                store->recheckAt = 0;
                break;
            }
        }
    }

    store_release(store);
    free(ctx);
}

static store_data* store_sheet_store;
static store_app* store_sheet_app;

// See store_data's `recheck`: runs in the Store's update, so only while it is on top.
static void store_recheck_step(store_data* store) {
    if(store->recheck < 0 || osGetTime() < store->recheckAt) {
        return;
    }

    store_take_title(store);
    u32 i = (u32) store->recheck;
    LightLock_Lock(&store->lock);
    bool known = store->scan != NULL && store->status != NULL && i < store->scanCount;
    store_scan_entry entry = known ? store->scan[i] : (store_scan_entry) {{0}};
    LightLock_Unlock(&store->lock);
    if(!known) {
        store->recheck = -1;
        return;
    }

    u8 bits = store_compute_status(&entry, NULL, 0, NULL);
    LightLock_Lock(&store->lock);
    if(store->status != NULL && i < store->scanCount) {
        store->status[i] = bits | 0x80;
    }

    LightLock_Unlock(&store->lock);

    bool wanted = (entry.hasCia && (bits & STATUS_CIA)) || (entry.hasDsx && (bits & STATUS_DSX)) || (bits & STATUS_FILES);
    if(wanted || ++store->recheckTries >= 10) {
        store->recheck = -1;
    } else {
        store->recheckAt = osGetTime() + 1000;
    }
}

static void store_script_done(void* data, bool ok) {
    store_install_ctx* ctx = (store_install_ctx*) data;
    ctx->ok = ok;
    ctx->script = true;
    store_install_finished_all(data);
}

static void store_start(store_data* store, store_app* app, bool cia, const char* what) {
    store_install_ctx* ctx = (store_install_ctx*) calloc(1, sizeof(store_install_ctx));
    if(ctx == NULL) {
        error_display_res(NULL, NULL, R_APP_OUT_OF_MEMORY, _("Failed to open the Store."));
        return;
    }

    ctx->store = store;
    store_retain(store);
    ctx->cia = cia;
    string_copy(ctx->slug, app->slug, sizeof(ctx->slug));
    string_copy(ctx->version, app->version, sizeof(ctx->version));
    if(cia && app->uniqueId == 0) {
        u64 last = 0;
        string_copy(store->pendingSlug, app->slug, sizeof(store->pendingSlug));
        store->titleCount = action_install_cia_installed(&last);
    }

    // A plain CIA installs as it downloads (the usual choice of how); the rest follow Universal-DB's steps.
    const char* script = cia ? app->ciaScript : app->dsxScript;
    if(script == NULL) {
        action_install_url(what, cia ? app->ciaUrl : app->dsxUrl, NULL, ctx, store_install_finished_url, store_install_finished_all, NULL);
        return;
    }

    storescript_run(script, what, app->title, ctx, store_script_done);
}

// The question (about `name`), followed by what the author asks to be read first (if anything).
static void store_ask_text(char* out, size_t size, const store_app* app, const char* question, const char* name) {
    snprintf(out, size, question, name);
    if(app->preMessage != NULL) {
        size_t used = strlen(out);
        snprintf(out + used, size - used, "\n\n%.300s%s", app->preMessage, strlen(app->preMessage) > 300 ? "..." : "");

        // Authors break their lines for Universal-Updater's screen: a lone line break joins the words again (a blank line
        // between paragraphs stays).
        for(char* c = out + used + 2; *c != '\0'; c++) {
            if(*c == '\n' && c[1] != '\n' && c[-1] != '\n') {
                *c = ' ';
            }
        }
    }
}

static void store_install_cia(void* data) {
    char message[700];
    store_ask_text(message, sizeof(message), store_sheet_app, _("Download and install %s?"), store_sheet_app->title);
    store_start(store_sheet_store, store_sheet_app, true, message);
}

static void store_download_dsx(void* data) {
    char message[700];
    store_ask_text(message, sizeof(message), store_sheet_app, _("Download %s into /3ds/?"), store_sheet_app->title);
    store_start(store_sheet_store, store_sheet_app, false, message);
}

// One of the other downloads: its steps, as the store wrote them.
static void store_get_other(u32 index) {
    store_app* app = store_sheet_app;
    if(index >= app->otherCount) {
        return;
    }

    store_install_ctx* ctx = (store_install_ctx*) calloc(1, sizeof(store_install_ctx));
    if(ctx == NULL) {
        error_display_res(NULL, NULL, R_APP_OUT_OF_MEMORY, _("Failed to open the Store."));
        return;
    }

    ctx->store = store_sheet_store;
    store_retain(ctx->store);
    ctx->other = true;
    string_copy(ctx->slug, app->slug, sizeof(ctx->slug));
    string_copy(ctx->version, app->version, sizeof(ctx->version));
    char message[700];
    store_ask_text(message, sizeof(message), app, _("Get \"%s\"?"), app->others[index].name);
    char name[160];
    snprintf(name, sizeof(name), "%s: %s", app->title, app->others[index].name);
    storescript_run(app->others[index].script, message, name, ctx, store_script_done);
}

// A sheet's action knows only its data: one function for each place in the list.
#define STORE_OTHER_RUN(n) static void store_get_other_##n(void* data) { store_get_other(n); }
STORE_OTHER_RUN(0) STORE_OTHER_RUN(1) STORE_OTHER_RUN(2) STORE_OTHER_RUN(3) STORE_OTHER_RUN(4) STORE_OTHER_RUN(5)
STORE_OTHER_RUN(6) STORE_OTHER_RUN(7) STORE_OTHER_RUN(8) STORE_OTHER_RUN(9) STORE_OTHER_RUN(10) STORE_OTHER_RUN(11)
static void (* const store_other_runs[STORE_OTHERS_MAX])(void* data) = {
        store_get_other_0, store_get_other_1, store_get_other_2, store_get_other_3, store_get_other_4, store_get_other_5,
        store_get_other_6, store_get_other_7, store_get_other_8, store_get_other_9, store_get_other_10, store_get_other_11
};

// ---- pictures (issue #38): the catalogue's screenshots, downloaded to STORE_SHOTS_DIR and shown in the picture viewer ----

typedef struct {
    char paths[STORE_SHOTS_MAX][FILE_PATH_MAX];
    u32 count;
} store_shots_ctx;

static FS_Archive store_sd_archive() {
    static FS_Archive archive = 0;
    if(archive == 0) {
        FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""));
    }

    return archive;
}

// The pictures that are on the card (a download may have failed), in the viewer: L and R go through them.
static void store_shots_show(store_shots_ctx* ctx) {
    const char* paths[STORE_SHOTS_MAX];
    u32 count = 0;
    for(u32 i = 0; i < ctx->count; i++) {
        char local[FILE_PATH_MAX + 8];
        snprintf(local, sizeof(local), "sdmc:%s", ctx->paths[i]);
        if(store_file_exists(local)) {
            paths[count++] = ctx->paths[i];
        }
    }

    if(count > 0) {
        imageview_open(store_sd_archive(), paths, count, 0);
    }
}

static void store_shots_downloaded(void* data) {
    store_shots_ctx* ctx = (store_shots_ctx*) data;
    store_shots_show(ctx);
    free(ctx);
}

// "<slug>-<n>.<png|jpg|...>": the extension from the URL, so the viewer knows the kind.
static void store_shot_path(char* out, size_t size, const char* slug, u32 n, const char* url, size_t urlLen) {
    const char* ext = "png";
    char found[8] = "";   // What the URL ends in, if the viewer knows it as a picture.
    const char* end = url + urlLen;
    const char* q = memchr(url, '?', urlLen);
    if(q != NULL) {
        end = q;
    }

    for(const char* c = end; c > url && c[-1] != '/'; c--) {
        if(c[-1] == '.') {
            size_t len = (size_t) (end - c);
            if(len > 0 && len < sizeof(found)) {
                memcpy(found, c, len);
                found[len] = '\0';
            }

            break;
        }
    }

    char probe[16];
    snprintf(probe, sizeof(probe), "x.%s", found);
    if(found[0] != '\0' && viewers_kind_of(probe) == VIEWER_IMAGE) {
        ext = found;
    }

    snprintf(out, size, STORE_SHOTS_DIR "%s-%lu.%s", slug, n, ext);
}

static void store_view_shots(void* data) {
    store_app* app = store_sheet_app;
    if(app->shots == NULL) {
        return;
    }

    store_shots_ctx* ctx = (store_shots_ctx*) calloc(1, sizeof(store_shots_ctx));
    if(ctx == NULL) {
        error_display_res(NULL, NULL, R_APP_OUT_OF_MEMORY, _("Failed to open the Store."));
        return;
    }

    // Only one app's pictures are kept: the others' go.
    mkdir("sdmc:" APP_DATA_DIR, 0777);
    mkdir("sdmc:" STORE_SHOTS_DIR, 0777);
    char prefix[80];
    snprintf(prefix, sizeof(prefix), "%s-", app->slug);
    DIR* dir = opendir("sdmc:" STORE_SHOTS_DIR);
    if(dir != NULL) {
        struct dirent* e;
        while((e = readdir(dir)) != NULL) {
            if(strncmp(e->d_name, prefix, strlen(prefix)) != 0 && e->d_name[0] != '.') {
                char old[FILE_PATH_MAX + 8];
                snprintf(old, sizeof(old), "sdmc:" STORE_SHOTS_DIR "%s", e->d_name);
                remove(old);
            }
        }

        closedir(dir);
    }

    // What is not on the card yet is downloaded, then all are shown.
    char* urls = (char*) calloc(1, strlen(app->shots) + 2);
    char* paths = (char*) calloc(STORE_SHOTS_MAX, FILE_PATH_MAX + 1);
    size_t urlsUsed = 0;
    size_t pathsUsed = 0;
    const char* p = app->shots;
    while(*p != '\0' && ctx->count < STORE_SHOTS_MAX) {
        const char* end = strchr(p, '\n');
        size_t len = end != NULL ? (size_t) (end - p) : strlen(p);
        store_shot_path(ctx->paths[ctx->count], FILE_PATH_MAX, app->slug, ctx->count + 1, p, len);
        char local[FILE_PATH_MAX + 8];
        snprintf(local, sizeof(local), "sdmc:%s", ctx->paths[ctx->count]);
        if(urls != NULL && paths != NULL && !store_file_exists(local)) {
            urlsUsed += (size_t) snprintf(urls + urlsUsed, strlen(app->shots) + 2 - urlsUsed, "%s%.*s", urlsUsed > 0 ? "\n" : "", (int) len, p);
            pathsUsed += (size_t) snprintf(paths + pathsUsed, STORE_SHOTS_MAX * (FILE_PATH_MAX + 1) - pathsUsed, "%s%s", pathsUsed > 0 ? "\n" : "",
                                           ctx->paths[ctx->count]);
        }

        ctx->count++;
        p += len;
        if(*p == '\n') {
            p++;
        }
    }

    if(urls != NULL && urlsUsed > 0) {
        action_download_urls_to(urls, paths, ctx, NULL, store_shots_downloaded);
    } else {
        store_shots_downloaded(ctx);
    }

    free(urls);
    free(paths);
}

// ---- uninstall (issue #40): only what is plainly the app's, a CIA's title and a .3dsx ----
// Scripts and archives are left out on purpose: what they leave on the card is only known from the catalogue's list,
// which can be wrong, name whole folders, files another app shares, or what the console starts from (boot.firm).

// The app's status worked out again now (after an uninstall), as store_install_finished_all does after an install.
static void store_status_again(store_data* store, const store_app* app) {
    u32 i = (u32) (app - store->apps);
    LightLock_Lock(&store->lock);
    bool known = store->scan != NULL && i < store->scanCount;
    store_scan_entry entry = known ? store->scan[i] : (store_scan_entry) {{0}};
    LightLock_Unlock(&store->lock);
    if(!known) {
        return;
    }

    u8 bits = store_compute_status(&entry, NULL, 0, NULL);
    LightLock_Lock(&store->lock);
    if(store->status != NULL && i < store->scanCount) {
        store->status[i] = bits | 0x80;
    }

    LightLock_Unlock(&store->lock);
}

// The title the app's CIA installs: by the catalogue's unique ID, or else the one the Store saw it install (0: unknown).
static u64 store_cia_title_id(store_data* store, const store_app* app) {
    if(app->uniqueId != 0) {
        return (0x00040000ULL << 32) | ((u64) app->uniqueId << 8);
    }

    store_record* record = store_record_find(store, app->slug);
    return record != NULL ? record->titleId : 0;
}

// Where the app's CIA is installed (false when its title is not known or not installed).
static bool store_cia_title(store_data* store, const store_app* app, u64* titleId, FS_MediaType* media, u16* version) {
    *titleId = store_cia_title_id(store, app);
    if(*titleId == 0) {
        return false;
    }

    AM_TitleEntry info;
    if(R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_SD, 1, titleId, &info))) {
        *media = MEDIATYPE_SD;
    } else if(R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_NAND, 1, titleId, &info))) {
        *media = MEDIATYPE_NAND;
    } else {
        return false;
    }

    *version = info.version;
    return true;
}

// Where the app's .3dsx is, as store_compute_status looks for it ("" when it is not there). `folder` tells whether it
// is in a folder of its own (/3ds/<name>/<name>.3dsx).
static bool store_dsx_path(const store_app* app, char* path, size_t size, bool* folder) {
    if(app->dsxName[0] == '\0') {
        return false;
    }

    snprintf(path, size, "sdmc:/3ds/%s/%s.3dsx", app->dsxName, app->dsxName);
    if(store_file_exists(path)) {
        *folder = true;
        return true;
    }

    snprintf(path, size, "sdmc:/3ds/%s.3dsx", app->dsxName);
    if(store_file_exists(path)) {
        *folder = false;
        return true;
    }

    path[0] = '\0';
    return false;
}

typedef struct {
    store_data* store;
    store_app* app;
    u64 titleId;
    FS_MediaType media;
    u16 version;
} store_uninstall_ctx;

static void store_uninstall_cia_update(ui_view* view, void* data, float* progress, char* text) {
    store_uninstall_ctx* ctx = (store_uninstall_ctx*) data;
    char dir[FILE_PATH_MAX] = "";
    // The save first: if it cannot be copied, nothing is deleted.
    Result res = action_save_backup(ctx->titleId, ctx->media, ctx->version, "before-uninstall", dir, sizeof(dir));
    bool backedUp = R_SUCCEEDED(res);
    if(backedUp) {
        res = AM_DeleteTitle(ctx->media, ctx->titleId);
    }

    ui_pop();
    info_destroy(view);

    if(!backedUp) {
        error_display_res(NULL, NULL, res, _("Failed to back up the save. Nothing was deleted."));
    } else if(R_FAILED(res)) {
        error_display_res(NULL, NULL, res, _("Failed to uninstall the title."));
    } else {
        store_status_again(ctx->store, ctx->app);
        if(dir[0] != '\0') {
            static char done[FILE_PATH_MAX + 128];
            snprintf(done, sizeof(done), _("Uninstalled. Its save is kept in %s"), dir);
            prompt_display_notify("Success", done, COLOR_TEXT, NULL, NULL, NULL);
        } else {
            prompt_display_notify("Success", _("Uninstalled."), COLOR_TEXT, NULL, NULL, NULL);
        }
    }

    free(ctx);
}

static void store_uninstall_cia_answered(ui_view* view, void* data, u32 response) {
    if(response != PROMPT_YES) {
        free(data);
        return;
    }

    info_display(_("Uninstalling"), "", false, data, store_uninstall_cia_update, NULL);
}

static void store_uninstall_cia(void* data) {
    store_uninstall_ctx* ctx = (store_uninstall_ctx*) calloc(1, sizeof(store_uninstall_ctx));
    if(ctx == NULL) {
        error_display_res(NULL, NULL, R_APP_OUT_OF_MEMORY, _("Failed to uninstall the title."));
        return;
    }

    ctx->store = store_sheet_store;
    ctx->app = store_sheet_app;
    if(!store_cia_title(ctx->store, ctx->app, &ctx->titleId, &ctx->media, &ctx->version)) {
        free(ctx);
        prompt_display_notify("Store", _("The title is no longer installed."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    static char text[512];
    snprintf(text, sizeof(text), _("Uninstall %s?\n\nThe title is deleted from the console. Its save is copied first to /nsa/saves/."), ctx->app->title);
    prompt_display_warning("Confirmation", text, COLOR_TEXT, ctx, NULL, store_uninstall_cia_answered);
}

static void store_delete_dsx_answered(ui_view* view, void* data, u32 response) {
    store_uninstall_ctx* ctx = (store_uninstall_ctx*) data;
    if(response != PROMPT_YES) {
        free(ctx);
        return;
    }

    char path[FILE_PATH_MAX];
    bool folder = false;
    bool deleted = store_dsx_path(ctx->app, path, sizeof(path), &folder) && remove(path) == 0;
    if(deleted && folder) {
        // Its folder goes only when nothing else is left in it (its settings and data stay); rmdir refuses otherwise.
        char* slash = strrchr(path, '/');
        if(slash != NULL) {
            *slash = '\0';
            rmdir(path);
        }
    }

    if(!deleted) {
        error_display(NULL, NULL, _("Failed to delete the 3DSX."));
    } else {
        store_status_again(ctx->store, ctx->app);
        prompt_display_notify("Success", _("3DSX deleted."), COLOR_TEXT, NULL, NULL, NULL);
    }

    free(ctx);
}

static void store_delete_dsx(void* data) {
    store_uninstall_ctx* ctx = (store_uninstall_ctx*) calloc(1, sizeof(store_uninstall_ctx));
    if(ctx == NULL) {
        error_display(NULL, NULL, _("Failed to delete the 3DSX."));
        return;
    }

    ctx->store = store_sheet_store;
    ctx->app = store_sheet_app;
    char path[FILE_PATH_MAX];
    bool folder = false;
    if(!store_dsx_path(ctx->app, path, sizeof(path), &folder)) {
        free(ctx);
        prompt_display_notify("Store", _("The 3DSX is no longer in /3ds/."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    static char text[512];
    snprintf(text, sizeof(text), folder ? _("Delete %s?\n\nIts folder goes too if nothing else is left in it.") : _("Delete %s?"), path + 5);
    prompt_display_warning("Confirmation", text, COLOR_TEXT, ctx, NULL, store_delete_dsx_answered);
}

static void store_open_app(store_data* store, store_app* app) {
    store_sheet_store = store;
    store_sheet_app = app;

    // Only one thing to get: nothing to choose.
    u32 total = (app->ciaUrl != NULL ? 1 : 0) + (app->dsxUrl != NULL ? 1 : 0) + app->otherCount;
    if(total == 0) {
        // Listed by the store with no file at all (Universal-Updater shows it the same way).
        static char text[256];
        snprintf(text, sizeof(text), _("The store has nothing to download for %s: it lists the app, but no files."), app->title);
        prompt_display_notify("Store", text, COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    u8 status = store_status(store, app);
    bool uninstallCia = app->ciaUrl != NULL && store_cia_title_id(store, app) != 0 && (status & STATUS_CIA) != 0;
    bool deleteDsx = app->dsxUrl != NULL && (status & STATUS_DSX) != 0;
    bool direct = false;
    store_app_choices(store, app, &direct);
    if(direct) {
        if(app->ciaUrl != NULL) {
            store_install_cia(app);
        } else if(app->dsxUrl != NULL) {
            store_download_dsx(app);
        } else {
            store_get_other(0);
        }

        return;
    }

    sheet_action actions[6 + STORE_OTHERS_MAX];
    u32 count = 0;
    if(app->shots != NULL) {
        static char shotsLabel[64];
        snprintf(shotsLabel, sizeof(shotsLabel), _("Pictures (%lu)"), store_shot_count(app));
        actions[count++] = (sheet_action) {ICON_PHOTO, shotsLabel, false, store_view_shots, false, NULL};
    }

    if(app->ciaUrl != NULL) {
        const char* installLabel = (status & STATUS_CIA) ? _("Reinstall the CIA") : _("Install the CIA");
        actions[count++] = (sheet_action) {ICON_DOWNLOAD, installLabel, false, store_install_cia, false, _("Installs it as a title on the console.")};
    }

    if(app->dsxUrl != NULL) {
        const char* dsxLabel = (status & STATUS_DSX) ? _("Download the 3DSX again") : _("Download the 3DSX");
        actions[count++] = (sheet_action) {ICON_WORLD_DOWNLOAD, dsxLabel, false, store_download_dsx, false, _("Saves it in /3ds/ to run from the Homebrew Launcher.")};
    }

    for(u32 i = 0; i < app->otherCount; i++) {
        actions[count++] = (sheet_action) {ICON_FILE_ZIP, app->others[i].name, false, store_other_runs[i], false, app->others[i].size[0] != '\0' ? app->others[i].size : NULL};
    }

    if(uninstallCia) {
        actions[count++] = (sheet_action) {ICON_TRASH, _("Uninstall the CIA"), true, store_uninstall_cia, false, _("Deletes the title; its save is copied to /nsa/saves/ first.")};
    }

    if(deleteDsx) {
        actions[count++] = (sheet_action) {ICON_TRASH, _("Delete the 3DSX"), true, store_delete_dsx, false, _("Removes it from /3ds/; its settings and data stay.")};
    }

    if(store_written_has(store, app)) {
        actions[count++] = (sheet_action) {ICON_TRASH, _("Remove what the Store installed"), true, store_remove_written, false,
                                           _("Deletes the files its downloads put on the SD card.")};
    }

    sheet_display_list(app->title, 0, actions, count, app);
}

// ---- tools: view, filter and sort ----

static void store_save(store_data* store) {
    store_settings* saved = &settings_get()->store;
    saved->kinds = store->kinds & 3;
    saved->others = (store->kinds & 4) != 0;
    saved->categories = store->categories;
    saved->shown = store->shown;
    saved->updated = store->updated;
    saved->sort = store->sort;
    saved->sortReverse = store->sortReverse;
    saved->grid = store->view != NULL && list_get_mode(store->view) == LIST_MODE_GRID;
    settings_save();
}

// The grid / rows mode is kept in the settings.
static void store_view_changed(void* data) {
    store_save((store_data*) data);
}

static bool store_visible(void* data, list_item* item) {
    store_data* store = (store_data*) data;
    store_app* app = store_of(item);
    // An app with nothing to download goes with the "others".
    bool nothing = app->ciaUrl == NULL && app->dsxUrl == NULL && app->otherCount == 0;
    bool kind = ((store->kinds & 1) != 0 && app->ciaUrl != NULL) || ((store->kinds & 2) != 0 && app->dsxUrl != NULL)
                || ((store->kinds & 4) != 0 && (app->otherCount > 0 || nothing));
    if(!kind || (store->categories & app->categories) == 0) {
        return false;
    }

    // Dates are "YYYY-MM-DD", so they compare as text; an app with no date is left out.
    if(store->updated != 0 && (app->updated[0] == '\0' || strcmp(app->updated, store->since) < 0)) {
        return false;
    }

    if(store->shown != 0) {
        bool onConsole = (store_status(store, app) & STATUS_ON) != 0;
        return onConsole == (store->shown == 1);
    }

    return true;
}

// The "Updated" filter: how far back each choice goes, in days (the first one is "any time").
static const u32 store_updated_days[] = {0, 31, 183, 366};

// The first day the chosen filter lets through, from the console's clock.
static void store_set_since(store_data* store) {
    store->since[0] = '\0';
    if(store->updated >= sizeof(store_updated_days) / sizeof(store_updated_days[0])) {
        store->updated = 0;
    }

    if(store->updated == 0) {
        return;
    }

    time_t since = time(NULL) - (time_t) store_updated_days[store->updated] * 24 * 60 * 60;
    struct tm* day = gmtime(&since);
    if(day == NULL || strftime(store->since, sizeof(store->since), "%Y-%m-%d", day) == 0) {
        store->since[0] = '\0';
    }
}

static bool store_filter_active(ui_view* view, void* data) {
    store_data* store = (store_data*) data;
    return store->shown != 0 || store->updated != 0 || store->kinds != 7 || store->categories != (1u << STORE_CATEGORY_COUNT) - 1;
}

// Popover groups: type, category, show, updated, sort.
static bool store_popover_is_on(void* data, u32 group, u32 option) {
    store_data* store = (store_data*) data;
    switch(group) {
        case 0: return (store->kinds >> option) & 1;
        case 1: return (store->categories >> option) & 1;
        case 2: return store->shown == option;
        case 3: return store->updated == option;
        default: return store->sort == option;
    }
}

static void store_popover_select(void* data, u32 group, u32 option) {
    store_data* store = (store_data*) data;
    switch(group) {
        case 0: store->kinds ^= 1u << option; break;
        case 1: store->categories ^= 1u << option; break;
        case 2: store->shown = option; break;
        case 3:
            store->updated = option;
            store_set_since(store);
            break;
        default:
            // The same sort again turns it round; another starts the usual way.
            store->sortReverse = store->sort == option ? !store->sortReverse : false;
            store->sort = option;
            store->resort = true;
            break;
    }

    store_save(store);
}

static bool store_popover_is_reversed(void* data, u32 group, u32 option) {
    store_data* store = (store_data*) data;
    return group == 4 && store->sort == option && store->sortReverse;
}

static void store_filter_open(ui_view* view, void* data) {
    popover_def def = {
            .groupCount = 5,
            .groups = {
                    {_("Type"), true, 3, {"CIA", "3DSX", _("Other")}, {ICON_PACKAGE, ICON_APP_WINDOW, ICON_DOTS}},
                    // Icons with the name in a tooltip, as Show and Sort by: the names would take five lines.
                    {_("Category"), true, STORE_CATEGORY_COUNT, {_("Games"), _("Game ports"), _("Emulators"), _("Utilities"), _("Tools"), _("Save tools"), _("Plugins"),
                                                                 _("Media"), _("Creative"), _("Chat"), _("AI"), _("Just for fun"), _("Other")},
                     {ICON_DEVICE_GAMEPAD_2, ICON_DEVICE_GAMEPAD, ICON_DEVICE_NINTENDO, ICON_SETTINGS, ICON_TOOL, ICON_DEVICE_FLOPPY, ICON_FILE_CODE,
                      ICON_MOVIE, ICON_PALETTE, ICON_MESSAGE, ICON_ROBOT, ICON_MOOD_SMILE, ICON_DOTS}, true},
                    {_("Show"), false, 3, {_("All"), _("Installed / downloaded"), _("Not installed / downloaded")}, {ICON_APPS, ICON_CHECK, ICON_X}, true},
                    {_("Updated"), false, 4, {_("All"), _("1 month"), _("6 months"), _("1 year")}, {ICON_INFINITY, ICON_HOURGLASS_LOW, ICON_HOURGLASS, ICON_HOURGLASS_HIGH}},
                    // Icons with the name in a tooltip: four names this long do not fit in one line.
                    {_("Sort by"), false, 4, {_("Name"), _("Author"), _("Newest"), _("Stars")}, {ICON_ABC, ICON_USER, ICON_CLOCK, ICON_STAR}, true, true}
            },
            .isOn = store_popover_is_on,
            .select = store_popover_select,
            .isReversed = store_popover_is_reversed
    };

    popover_display(&def, data);
}

// Name, author, newest first, most stars first; the name breaks ties. Turned round, the sort goes the other way (the
// name still breaks ties A to Z, unless the name is the sort).
static int store_compare_items(void* data, const void* p1, const void* p2) {
    store_data* store = (store_data*) data;
    const store_app* a = store_of((const list_item*) p1);
    const store_app* b = store_of((const list_item*) p2);
    int result = 0;
    switch(store->sort) {
        case 1: result = strcasecmp(a->author, b->author); break;
        case 2: result = strcmp(b->updated, a->updated); break;
        case 3: result = a->stars < b->stars ? 1 : a->stars > b->stars ? -1 : 0; break;
        default: break;
    }

    if(store->sortReverse) {
        result = -result;
    }

    if(result != 0) {
        return result;
    }

    result = strcasecmp(a->title, b->title);
    return store->sortReverse && store->sort == 0 ? -result : result;
}

// A tile: the icon over the whole of it (the name is on the top screen).
static void store_draw_tile(void* data, list_item* item, float x, float y, float size, bool selected) {
    store_data* store = (store_data*) data;
    const theme_current* t = theme();
    widget_tile_frame(x, y, size, selected);

    store_app* app = store_of(item);
    store_draw_app_icon(store, app, x + 4, y + 4, size - 8, false);

    // A mark in the corner when something of it is on the console.
    u8 status = store_status(store, app);
    if(status & STATUS_ON) {
        float r = size >= 64 ? 20 : 16;
        float mx = x + size - r - 1;
        float my = y + size - r - 1;
        screen_fill_round_rect(mx - 1, my - 1, r + 2, r + 2, (r + 2) / 2, t->palette->surface);
        screen_fill_round_rect(mx, my, r, r, r / 2, t->accent);
        screen_draw_icon(ICON_CHECK, mx + (r - 12) / 2, my + (r - 12) / 2, 12, t->onAccent);
    }
}

// ---- search ----

// ---- the screen ----

static void store_clear_items(linked_list* items) {
    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        free(linked_list_iter_next(&iter));
        linked_list_iter_remove(&iter);
    }
}

// The icons' textures go back (main thread: the textures belong to it).
static void store_unload_textures(store_app* apps, u32 count) {
    for(u32 i = 0; i < count; i++) {
        if(apps[i].texture != 0) {
            screen_unload_texture(apps[i].texture);
            apps[i].texture = 0;
        }
    }
}

static void store_close(ui_view* view, store_data* store, linked_list* items) {
    ui_pop();
    store_clear_items(items);
    list_destroy(view);
    store_unload_textures(store->apps, store->count);
    store_logf(store, "Store closed");
    store_log_flush(store);

    // The threads may still be running: each lets go of the data when it ends, and the last one frees it.
    store_active = NULL;
    store->cancelled = true;
    store_release(store);
}

void store_exit() {
    store_data* store = store_active;
    if(store == NULL) {
        return;
    }

    // Only the screen's share is left once every thread has ended; a thread busy past 3 s (a download) is not waited for.
    store->cancelled = true;
    for(int i = 0; i < 300; i++) {
        LightLock_Lock(&store->lock);
        int users = store->users;
        LightLock_Unlock(&store->lock);
        if(users <= 1) {
            break;
        }

        svcSleepThread(10 * 1000 * 1000LL);
    }
}

// Lists the apps of `store->apps`, keeping the selection on the same app (by title) when there was one.
static void store_fill(store_data* store, ui_view* view, linked_list* items, const char* keep) {
    list_item* select = NULL;
    for(u32 i = 0; i < store->count; i++) {
        list_item* item = (list_item*) calloc(1, sizeof(list_item));
        if(item != NULL) {
            string_copy(item->name, store->apps[i].title, sizeof(item->name));
            item->color = COLOR_TEXT;
            item->data = &store->apps[i];
            linked_list_add(items, item);
            if(keep != NULL && keep[0] != '\0' && strcmp(keep, store->apps[i].title) == 0) {
                select = item;
            }
        }
    }

    if(select != NULL) {
        list_select(view, select);
    }
}

// A catalogue from the loading thread: the first one (the copy on the SD card) or a newer one from the server.
static void store_take(store_data* store, ui_view* view, linked_list* items, list_item* selected) {
    char keep[80] = "";
    // Only an app the user chose: an untouched selection stays at the top of the new catalogue.
    if(selected != NULL && list_selection_chosen(view)) {
        string_copy(keep, store_of(selected)->title, sizeof(keep));
    }

    // The rows point into the old apps: they go first. The icons of apps still there are handed to the new ones.
    store_clear_items(items);
    for(u32 j = 0; j < store->pendingCount; j++) {
        for(u32 i = 0; i < store->count; i++) {
            if(strcmp(store->apps[i].slug, store->pending[j].slug) == 0) {
                store->pending[j].texture = store->apps[i].texture;
                store->pending[j].iconState = store->apps[i].iconState;
                store->pending[j].iconFileSize = store->apps[i].iconFileSize;
                store->apps[i].texture = 0;
                break;
            }
        }
    }

    store_unload_textures(store->apps, store->count);
    store_free_apps(store->apps, store->count);
    store->apps = store->pending;
    store->count = store->pendingCount;
    store->pending = NULL;
    store->pendingCount = 0;
    store->haveCatalogue = true;
    store->handoff = 0;

    // What is on the console, to find out slowly in the background.
    store_scan_entry* scan = (store_scan_entry*) calloc(store->count + 1, sizeof(store_scan_entry));
    u8* status = (u8*) calloc(store->count + 1, 1);
    if(scan != NULL && status != NULL) {
        for(u32 i = 0; i < store->count; i++) {
            const store_app* app = &store->apps[i];
            string_copy(scan[i].slug, app->slug, sizeof(scan[i].slug));
            scan[i].uniqueId = app->uniqueId;
            scan[i].hasCia = app->ciaUrl != NULL;
            scan[i].hasDsx = app->dsxUrl != NULL;
            if(app->dsxName[0] != '\0') {
                string_copy(scan[i].dsxName, app->dsxName, sizeof(scan[i].dsxName));
            } else if(app->dsxUrl != NULL) {
                store_dsx_name(app->dsxUrl, scan[i].dsxName, sizeof(scan[i].dsxName));
            }

            if(app->files != NULL) {
                // Whole lines only: a path cut short would never be found.
                string_copy(scan[i].files, app->files, sizeof(scan[i].files));
                if(strlen(app->files) >= sizeof(scan[i].files)) {
                    char* cut = strrchr(scan[i].files, '\n');
                    *(cut != NULL ? cut : scan[i].files) = '\0';
                }
            }

            store_record* record = store_record_find(store, app->slug);
            if(record != NULL) {
                string_copy(scan[i].recCia, record->cia, sizeof(scan[i].recCia));
                string_copy(scan[i].recOther, record->other, sizeof(scan[i].recOther));
                scan[i].recTitleId = record->titleId;
            }
        }
    }

    LightLock_Lock(&store->lock);
    free(store->scan);
    free(store->status);
    store->scan = scan != NULL && status != NULL ? scan : NULL;
    store->status = scan != NULL && status != NULL ? status : NULL;
    store->scanCount = scan != NULL && status != NULL ? store->count : 0;
    store->scanNext = 0;
    store->generation++;
    LightLock_Unlock(&store->lock);
    if(scan == NULL || status == NULL) {
        free(scan);
        free(status);
    }

    // The icons to fetch slowly in the background, in the order of the list.
    store_prefetch_entry* list = (store_prefetch_entry*) calloc(store->count + 1, sizeof(store_prefetch_entry));
    u32 listed = 0;
    for(u32 i = 0; list != NULL && i < store->count; i++) {
        if(store->apps[i].iconUrl != NULL && store->apps[i].slug[0] != '\0') {
            string_copy(list[listed].slug, store->apps[i].slug, sizeof(list[listed].slug));
            list[listed].url = strdup(store->apps[i].iconUrl);
            listed++;
        }
    }

    LightLock_Lock(&store->lock);
    for(u32 i = 0; i < store->prefetchCount; i++) {
        free(store->prefetch[i].url);
    }

    free(store->prefetch);
    store->prefetch = list;
    store->prefetchCount = list != NULL ? listed : 0;
    store->prefetchNext = 0;
    LightLock_Unlock(&store->lock);
    store_start_icon_thread(store);

    u64 fillStart = osGetTime();
    store_fill(store, view, items, keep);
    store->resort = true;
    store_logf(store, "catalogue of %u apps taken by the screen (list filled in %u ms)", store->count, (u32) (osGetTime() - fillStart));
}

static void store_update(ui_view* view, void* data, linked_list* items, list_item* selected, bool selectedTouched) {
    store_data* store = (store_data*) data;

    view->name = store->source.title;
    view->info = _(" get    search    back");

    if(!store->started) {
        store->started = true;
        // The first version kept the catalogue in another file.
        if(store->source.key[0] == '\0') {
            remove(STORE_OLD_CACHE_PATH);
        }

        store_source_make_dir(&store->source);
        store_records_load(store);
        store_written_load(store);
        if(NSA_DEBUG) {
            remove(STORE_LOG_PATH);
        }

        store_logf(store, "Store opened");

        if(R_FAILED(fs_open_archive(&store->archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
            store->archive = 0;
        }

        if(threadCreate(store_load_thread, store, 0x10000, 0x18, 1, true) == NULL) {
            error_display_res(NULL, NULL, R_APP_THREAD_CREATE_FAILED, _("Failed to open the Store."));
            store_release(store);   // The loading thread's share: it never started.
            store_close(view, store, items);
            return;
        }
    }

    // Until the first catalogue is here (the copy on the SD card, or the server's when there is none), a wheel turns.
    list_set_busy(view, store->haveCatalogue || store->done ? NULL : "Loading the catalogue...");

    store_recheck_step(store);

    if(hidKeysDown() & KEY_B) {
        if(list_clear_search(view)) {
            return;
        }

        store_close(view, store, items);
        return;
    }

    store->items = items;
    store_apply_results(store);

    if(store->resort) {
        linked_list_sort(items, store, store_compare_items);
        store->resort = false;
    }

    if(store->handoff == 1) {
        store_take(store, view, items, selected);
        return;
    }

    if(store->done && !store->haveCatalogue && !store->noticeShown) {
        store->noticeShown = true;
        error_display_res(NULL, NULL, store->res != 0 ? store->res : R_APP_BAD_DATA, _("Failed to download the Store's catalogue."));
        store_close(view, store, items);
        return;
    }

    if(store->done && store->offline && store->haveCatalogue && !store->noticeShown) {
        store->noticeShown = true;
        prompt_display_notify(_("Store"), _("No connection: this is the catalogue saved from last time."), COLOR_TEXT, NULL, NULL, NULL);
    }

    if(selected != NULL && (selectedTouched || (hidKeysDown() & KEY_A))) {
        store_open_app(store, store_of(selected));
    }

    if(hidKeysDown() & KEY_SELECT) {
        list_next_tile_size(view);
    }

    if(hidKeysDown() & KEY_Y) {
        list_toggle_mode(view);
    }

    if(hidKeysDown() & KEY_L) {
        store_filter_open(view, store);
        return;
    }

    if(hidKeysDown() & KEY_R) {
        list_open_search(view);
    }
}

void store_open_source(const store_source* source) {
    store_data* store = (store_data*) calloc(1, sizeof(store_data));
    if(store == NULL) {
        error_display_res(NULL, NULL, R_APP_OUT_OF_MEMORY, _("Failed to open the Store."));
        return;
    }

    store->source = *source;
    store->recheck = -1;

    LightLock_Init(&store->lock);
    store->users = 2;   // The screen and the loading thread.
    store->opened = osGetTime();
    store_active = store;

    store->kinds = (settings_get()->store.kinds & 3) | (settings_get()->store.others ? 4 : 0);
    store->categories = settings_get()->store.categories;
    store->shown = settings_get()->store.shown;
    store->updated = settings_get()->store.updated;
    store_set_since(store);
    store->sort = settings_get()->store.sort;
    store->sortReverse = settings_get()->store.sortReverse;

    ui_view* view = list_display(store->source.title, _(" get    search    back"), store, store_update, store_draw_top);
    if(view == NULL) {
        free(store);
        return;
    }

    store->view = view;
    if(settings_get()->store.grid) {
        list_set_mode(view, LIST_MODE_GRID);
    }

    list_style style = {
            .rowHeight = 36,
            .drawRow = store_draw_row,
            .tileSize = list_tile_size_of(settings_get()->store.tile),
            .drawTile = store_draw_tile
    };
    list_set_style(view, &style);
    list_set_filter(view, store_visible);
    list_show_title_bar(view);

    // Right to left.
    list_add_search_tool(view, _("Search the Store"));
    list_add_tool(view, ICON_FILTER, store_filter_active, store_filter_open);
    list_add_tile_tool(view, &settings_get()->store.tile);
    list_add_view_tools(view, store_view_changed);
}

// ---- the web page (webserver.c) ----
//
// The page reads a store's copy on the SD card (store_web_entry, on the server's thread) and asks for an app's CIA, .3dsx
// or other download: the same as its sheet here, on a Store with no screen (or the one on screen, when it is that store),
// so what is installed is noted as the Store notes it.

char* store_web_entry(const store_source* source, const char* slug) {
    char path[FILE_PATH_MAX];
    store_source_file(source, STORE_FILE_CACHE, path, sizeof(path));
    json_error_t error;
    json_t* root = json_load_file(path, 0, &error);
    json_t* list = root != NULL ? json_object_get(root, "apps") : NULL;
    char* text = NULL;
    size_t index;
    json_t* entry;
    json_array_foreach(list, index, entry) {
        if(strcmp(store_str(entry, "s"), slug) == 0) {
            text = json_dumps(entry, JSON_COMPACT);
            break;
        }
    }

    json_decref(root);
    return text;
}

static store_data* store_web_data(const store_source* source) {
    if(store_active != NULL && strcmp(store_active->source.url, source->url) == 0) {
        return store_active;
    }

    static store_data* web = NULL;
    if(web != NULL && strcmp(web->source.url, source->url) != 0) {
        store_release(web);   // the page's hold; an install still running keeps it until it ends
        web = NULL;
    }

    if(web == NULL) {
        web = (store_data*) calloc(1, sizeof(store_data));
        if(web == NULL) {
            return NULL;
        }

        web->source = *source;
        web->recheck = -1;
        LightLock_Init(&web->lock);
        web->users = 1;
    }

    // What the Store noted may have changed (its screen, another install): read again.
    web->recordCount = 0;
    store_records_load(web);
    store_written_load(web);
    return web;
}

json_t* store_web(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status) {
    *status = 200;
    if(strcmp(command, "install") != 0) {
        *status = 404;
        string_copy(error, "unknown request", errorSize);
        return NULL;
    }

    char key[16] = "";
    char what[8] = "";
    char index[8] = "";
    webserver_query(query, "source", key, sizeof(key));
    webserver_query(query, "what", what, sizeof(what));
    webserver_query(query, "index", index, sizeof(index));

    store_source source;
    json_error_t jsonError;
    json_t* entry = json_loads(body, 0, &jsonError);
    store_app* app = (store_app*) calloc(1, sizeof(store_app));
    store_data* store = NULL;
    bool ok = storelist_find(key, &source) && app != NULL && store_app_from_json(entry, app) && (store = store_web_data(&source)) != NULL;
    json_decref(entry);
    if(!ok) {
        store_free_apps(app, app != NULL ? 1 : 0);
        *status = 400;
        string_copy(error, "no such app in that store", errorSize);
        return NULL;
    }

    char message[700];
    u32 other = (u32) strtoul(index, NULL, 10);
    if(strcmp(what, "cia") == 0 && app->ciaUrl != NULL) {
        store_ask_text(message, sizeof(message), app, _("Download and install %s?"), app->title);
        store_start(store, app, true, message);
    } else if(strcmp(what, "3dsx") == 0 && app->dsxUrl != NULL) {
        store_ask_text(message, sizeof(message), app, _("Download %s into /3ds/?"), app->title);
        store_start(store, app, false, message);
    } else if(strcmp(what, "other") == 0 && other < app->otherCount) {
        store_sheet_store = store;
        store_sheet_app = app;
        store_get_other(other);
        store_sheet_store = NULL;
        store_sheet_app = NULL;
    } else {
        store_free_apps(app, 1);
        *status = 400;
        string_copy(error, "what: cia, 3dsx or other (with index), as the app has", errorSize);
        return NULL;
    }

    // What the Store's install needs was copied (its question, the links, the script).
    store_free_apps(app, 1);
    return json_pack("{s:b}", "asked", true);
}
