#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>
#include <jansson.h>

#include "datetime.h"
#include "resources.h"
#include "section.h"
#include "settings.h"
#include "transfer.h"
#include "webserver.h"
#include "websystem.h"
#include "wifislots.h"
#include "action/action.h"
#include "task/uitask.h"
#include "brightness.h"
#include "../core/core.h"
#include "../core/datefmt.h"

static json_t* ws_fail(int code, const char* text, char* error, size_t errorSize, int* status) {
    *status = code;
    string_copy(error, text, errorSize);
    return NULL;
}

static bool ws_number(const char* query, const char* key, u32* out) {
    char text[16] = "";
    if(!webserver_query(query, key, text, sizeof(text)) || text[0] == '\0') {
        return false;
    }

    char* end = NULL;
    *out = (u32) strtoul(text, &end, 10);
    return *end == '\0';
}

// ---- brightness (brightnessview.c's) ----

static json_t* ws_brightness() {
    settings_data* s = settings_get();
    bool supported = brightness_supported();
    return json_pack("{s:b,s:b,s:i,s:i,s:i,s:i,s:i}", "supported", supported, "custom", supported && brightness_custom(), "lowest", (int) s->brightnessLowest,
                     "highest", (int) s->brightnessHighest, "now", (int) brightness_now(), "min", BRIGHTNESS_LOWEST, "max", BRIGHTNESS_HIGHEST);
}

static json_t* ws_brightness_set(const char* query, char* error, size_t errorSize, int* status) {
    if(!brightness_supported()) {
        return ws_fail(409, "this console's brightness table is not one NSA knows", error, errorSize, status);
    }

    settings_data* s = settings_get();
    u32 custom = 1, lowest = s->brightnessLowest, highest = s->brightnessHighest, save = 1;
    ws_number(query, "custom", &custom);
    ws_number(query, "lowest", &lowest);
    ws_number(query, "highest", &highest);
    ws_number(query, "save", &save);
    if(lowest < BRIGHTNESS_LOWEST || highest > BRIGHTNESS_HIGHEST || lowest > highest) {
        return ws_fail(400, "lowest <= highest, both within min..max", error, errorSize, status);
    }

    Result res = custom ? brightness_set(lowest, highest, save != 0) : brightness_restore();
    if(R_FAILED(res)) {
        return ws_fail(500, "failed to set the brightness", error, errorSize, status);
    }

    if(custom) {
        s->brightnessLowest = lowest;
        s->brightnessHighest = highest;
    }

    if(save || !custom) {
        s->brightnessCustom = custom != 0;
        settings_save();
    }

    return ws_brightness();
}

// ---- date and time ----

static json_t* ws_datetime() {
    settings_data* s = settings_get();
    json_t* zones = json_array();
    for(u32 i = 0; i < datetime_zone_count(); i++) {
        const datetime_zone* z = datetime_zone_at(i);
        json_array_append_new(zones, json_pack("{s:s,s:i,s:s}", "id", z->id, "offset", (int) z->offset, "places", z->places));
    }

    const datetime_zone* current = datetime_zone_current();
    return json_pack("{s:s,s:s?,s:o,s:i,s:b,s:b,s:b}", "zone", s->datetime.zone, "zoneAuto", current != NULL ? current->id : NULL, "zones", zones,
                     "summer", (int) s->datetime.summer, "syncOnStart", s->datetime.syncOnStart, "clock24", datefmt_clock24(), "monthFirst", datefmt_month_first());
}

// ---- Wi-Fi connections (wificonnections.c's) ----

static void ws_ip(char* out, size_t size, const u8* ip) {
    snprintf(out, size, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

// The copy's file name within WIFISLOTS_BACKUP_DIR (the page names a copy by it).
static const char* ws_file_name(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

static json_t* ws_wifi() {
    json_t* slots = json_array();
    for(u32 i = 0; i < WIFISLOTS_COUNT; i++) {
        wifislots_slot* slot = (wifislots_slot*) calloc(1, sizeof(wifislots_slot));
        if(slot == NULL) {
            continue;
        }

        bool read = R_SUCCEEDED(wifislots_read(i, slot));
        bool empty = !read || wifislots_empty(slot);
        char name[64] = "";
        char ip[20] = "";
        const char* security = "";
        if(!empty) {
            wifislots_name(slot, name, sizeof(name));
            const wifislots_network* n = wifislots_network_of(slot);
            security = wifislots_security_name(n != NULL ? n->security : 0);
            if(!slot->settings.dhcp) {
                ws_ip(ip, sizeof(ip), slot->settings.ip);
            }
        }

        json_array_append_new(slots, json_pack("{s:i,s:b,s:s,s:s,s:b,s:b,s:s}", "index", (int) i, "empty", empty, "name", name, "security", security,
                                               "inUse", !empty && wifislots_in_use(i), "dhcp", empty || slot->settings.dhcp != 0, "ip", ip));
        free(slot);
    }

    json_t* backups = json_array();
    wifislots_backup* list = NULL;
    u32 count = wifislots_list_backups(&list);
    for(u32 i = 0; i < count; i++) {
        char name[64] = "";
        wifislots_name(&list[i].slot, name, sizeof(name));
        const wifislots_network* n = wifislots_network_of(&list[i].slot);
        json_array_append_new(backups, json_pack("{s:s,s:s,s:I,s:s,s:s}", "file", ws_file_name(list[i].path), "alias", list[i].alias,
                                                 "saved", (json_int_t) list[i].saved, "name", name, "security", wifislots_security_name(n != NULL ? n->security : 0)));
    }

    free(list);
    return json_pack("{s:o,s:o}", "slots", slots, "backups", backups);
}

// A copy by its file name: true and `out` filled when there is one.
static bool ws_backup_find(const char* query, wifislots_backup* out) {
    char file[128] = "";
    if(!webserver_query(query, "file", file, sizeof(file)) || file[0] == '\0' || strchr(file, '/') != NULL) {
        return false;
    }

    wifislots_backup* list = NULL;
    u32 count = wifislots_list_backups(&list);
    bool found = false;
    for(u32 i = 0; i < count && !found; i++) {
        if(strcmp(ws_file_name(list[i].path), file) == 0) {
            *out = list[i];
            found = true;
        }
    }

    free(list);
    return found;
}

typedef struct {
    wifislots_backup backup;
    u32 slot;
} ws_wifi_job;

static void ws_wifi_restore_answer(ui_view* view, void* data, u32 response) {
    ws_wifi_job* job = (ws_wifi_job*) data;
    if(response == PROMPT_YES) {
        const char* step = NULL;
        Result res = wifislots_write(job->slot, &job->backup.slot, &step);
        if(R_SUCCEEDED(res)) {
            prompt_display_notify(_("Success"), _("Connection written."), COLOR_TEXT, NULL, NULL, NULL);
        } else {
            error_display_res(NULL, NULL, res, _("Failed to write the connection."));
        }
    }

    free(job);
}

static void ws_wifi_delete_answer(ui_view* view, void* data, u32 response) {
    ws_wifi_job* job = (ws_wifi_job*) data;
    if(response == PROMPT_YES) {
        Result res = wifislots_delete_backup(&job->backup);
        if(R_FAILED(res)) {
            error_display_res(NULL, NULL, res, _("Failed to delete the copy."));
        }
    }

    free(job);
}

static void ws_wifi_remove_answer(ui_view* view, void* data, u32 response) {
    ws_wifi_job* job = (ws_wifi_job*) data;
    if(response == PROMPT_YES) {
        bool inUse = wifislots_in_use(job->slot);
        Result res = wifislots_remove(job->slot);
        if(R_SUCCEEDED(res)) {
            char message[400];
            int used = snprintf(message, sizeof(message), _("Connection %lu deleted."), (unsigned long) job->slot + 1);
            if(inUse && used > 0 && (size_t) used < sizeof(message)) {
                snprintf(message + used, sizeof(message) - (size_t) used, "\n\n%s",
                         _("The console stays on the network it is connected to until it connects again: put it in sleep mode and wake it, or restart it."));
            }

            prompt_display_notify(_("Success"), message, COLOR_TEXT, NULL, NULL, NULL);
        } else {
            error_display_res(NULL, NULL, res, _("Failed to delete the connection."));
        }
    }

    free(job);
}

// ---- several titles (Titles' marked ones) ----

// The body's "<16 hex> <sd|nand|card>" lines as title copies (malloc'd), as Titles' picking makes them.
static title_info* ws_titles(const char* body, u32* count) {
    *count = 0;
    u32 lines = 1;
    for(const char* c = body; *c != '\0'; c++) {
        lines += *c == '\n';
    }

    title_info* titles = (title_info*) calloc(lines, sizeof(title_info));
    if(titles == NULL) {
        return NULL;
    }

    const char* p = body;
    while(*p != '\0' && *count < lines) {
        char id[24] = "";
        char media[8] = "";
        int used = 0;
        if(sscanf(p, "%17s %7s%n", id, media, &used) == 2) {
            FS_MediaType type = strcmp(media, "nand") == 0 ? MEDIATYPE_NAND : strcmp(media, "card") == 0 ? MEDIATYPE_GAME_CARD : MEDIATYPE_SD;
            // AM is only asked about a card that is there and is a 3DS one.
            bool there = type != MEDIATYPE_GAME_CARD || task_titles_card_state() == TASK_CARD_CTR;
            list_item* item = there ? task_title_item(type, strtoull(id, NULL, 16)) : NULL;
            if(item != NULL) {
                title_info* info = (title_info*) item->data;
                titles[*count] = *info;
                titles[*count].meta.texture = 0;   // The item keeps (and frees) the icon.
                (*count)++;
                task_free_title(item);
            }

            p += used;
        }

        const char* next = strchr(p, '\n');
        if(next == NULL) {
            break;
        }

        p = next + 1;
    }

    if(*count == 0) {
        free(titles);
        return NULL;
    }

    return titles;
}

typedef struct {
    title_info* titles;
    u32 count;
    bool ticket;
} ws_delete_job;

static void ws_titles_delete_answer(ui_view* view, void* data, u32 response) {
    ws_delete_job* job = (ws_delete_job*) data;
    if(response == PROMPT_YES) {
        u32 deleted = 0;
        Result last = 0;
        for(u32 i = 0; i < job->count; i++) {
            const title_info* t = &job->titles[i];
            Result res = AM_DeleteTitle(t->mediaType, t->titleId);
            if(R_SUCCEEDED(res) && job->ticket) {
                AM_DeleteTicket(t->titleId);
            }

            if(R_SUCCEEDED(res)) {
                webserver_title_deleted(t->titleId, t->mediaType);
                deleted++;
            } else {
                last = res;
            }
        }

        char message[160];
        if(deleted == job->count) {
            snprintf(message, sizeof(message), deleted == 1 ? _("Title deleted.") : _("Deleted %lu titles."), (unsigned long) deleted);
        } else {
            snprintf(message, sizeof(message), _("Deleted %lu of %lu titles. The others could not be deleted (%08lX)."), (unsigned long) deleted,
                     (unsigned long) job->count, last);
        }

        prompt_display_notify(deleted == job->count ? "Success" : "Failure", message, COLOR_TEXT, NULL, NULL, NULL);
    }

    free(job->titles);
    free(job);
}

json_t* websystem_main(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status) {
    *status = 200;
    if(strcmp(command, "brightness") == 0) {
        return ws_brightness();
    }

    if(strcmp(command, "brightness/set") == 0) {
        return ws_brightness_set(query, error, errorSize, status);
    }

    if(strcmp(command, "datetime") == 0) {
        return ws_datetime();
    }

    if(strcmp(command, "datetime/zone") == 0) {
        char id[32] = "";
        webserver_query(query, "id", id, sizeof(id));
        if(!datetime_set_zone(id)) {
            return ws_fail(400, "id: one of the zones, or empty for the country's", error, errorSize, status);
        }

        return ws_datetime();
    }

    if(strcmp(command, "wifi") == 0) {
        return ws_wifi();
    }

    if(strcmp(command, "wifi/backup") == 0) {
        u32 index = WIFISLOTS_COUNT;
        wifislots_slot* slot = (wifislots_slot*) calloc(1, sizeof(wifislots_slot));
        if(slot == NULL) {
            return ws_fail(500, "out of memory", error, errorSize, status);
        }

        bool ok = ws_number(query, "slot", &index) && index < WIFISLOTS_COUNT && R_SUCCEEDED(wifislots_read(index, slot)) && !wifislots_empty(slot);
        Result res = ok ? wifislots_save_backup(slot, "", NULL, 0) : 0;
        free(slot);
        if(!ok) {
            return ws_fail(400, "slot: a connection that is set (0-2)", error, errorSize, status);
        }

        if(R_FAILED(res)) {
            return ws_fail(500, "failed to save the copy", error, errorSize, status);
        }

        return ws_wifi();
    }

    if(strcmp(command, "wifi/remove") == 0) {
        ws_wifi_job* job = (ws_wifi_job*) calloc(1, sizeof(ws_wifi_job));
        wifislots_slot* slot = (wifislots_slot*) calloc(1, sizeof(wifislots_slot));
        bool ok = job != NULL && slot != NULL && ws_number(query, "slot", &job->slot) && job->slot < WIFISLOTS_COUNT &&
                  R_SUCCEEDED(wifislots_read(job->slot, slot)) && !wifislots_empty(slot);
        char name[64] = "";
        if(ok) {
            wifislots_name(slot, name, sizeof(name));
        }

        free(slot);
        if(!ok) {
            free(job);
            return ws_fail(400, "slot: a connection that is set (0-2)", error, errorSize, status);
        }

        char text[256];
        snprintf(text, sizeof(text), i18n_translate_text("Delete connection %lu (%s)? A copy saved before can bring it back."), (unsigned long) job->slot + 1, name);
        prompt_display_warning(_("Confirmation"), text, COLOR_TEXT, job, NULL, ws_wifi_remove_answer);
        return json_pack("{s:b}", "asked", true);
    }

    if(strcmp(command, "wifi/restore") == 0 || strcmp(command, "wifi/delete-backup") == 0) {
        ws_wifi_job* job = (ws_wifi_job*) calloc(1, sizeof(ws_wifi_job));
        if(job == NULL) {
            return ws_fail(500, "out of memory", error, errorSize, status);
        }

        bool restore = strcmp(command, "wifi/restore") == 0;
        if(!ws_backup_find(query, &job->backup) || (restore && (!ws_number(query, "slot", &job->slot) || job->slot >= WIFISLOTS_COUNT))) {
            free(job);
            return ws_fail(400, restore ? "file: a copy's file name; slot: 0-2" : "file: a copy's file name", error, errorSize, status);
        }

        char name[64] = "";
        wifislots_name(&job->backup.slot, name, sizeof(name));
        char text[256];
        if(restore) {
            snprintf(text, sizeof(text), i18n_translate_text("Write the copy of \"%s\" into connection %lu? What that connection has now is replaced."),
                     job->backup.alias[0] != '\0' ? job->backup.alias : name, (unsigned long) job->slot + 1);
            prompt_display_warning(_("Confirmation"), text, COLOR_TEXT, job, NULL, ws_wifi_restore_answer);
        } else {
            snprintf(text, sizeof(text), i18n_translate_text("Delete the copy of %s? It cannot be undone."), job->backup.alias[0] != '\0' ? job->backup.alias : name);
            prompt_display_warning(_("Confirmation"), text, COLOR_TEXT, job, NULL, ws_wifi_delete_answer);
        }

        return json_pack("{s:b}", "asked", true);
    }

    if(strncmp(command, "titles/", 7) == 0) {
        const char* what = command + 7;
        u32 count = 0;
        title_info* titles = ws_titles(body, &count);
        if(titles == NULL) {
            return ws_fail(400, "the body: one \"<title ID> <sd|nand|card>\" a line, of installed titles", error, errorSize, status);
        }

        if(strcmp(what, "send") == 0) {
            transfer_send_titles(titles, count);
        } else if(strcmp(what, "export") == 0) {
            action_export_cias(titles, count);
        } else if(strcmp(what, "delete") == 0 || strcmp(what, "delete-ticket") == 0) {
            // The console's own software only one by one (title/delete): there the console warns and asks twice.
            for(u32 i = 0; i < count; i++) {
                if(title_is_system(titles[i].titleId)) {
                    free(titles);
                    return ws_fail(403, "system titles can only be deleted one by one (title/delete)", error, errorSize, status);
                }
            }

            ws_delete_job* job = (ws_delete_job*) calloc(1, sizeof(ws_delete_job));
            if(job == NULL) {
                free(titles);
                return ws_fail(500, "out of memory", error, errorSize, status);
            }

            job->titles = titles;
            job->count = count;
            job->ticket = strcmp(what, "delete-ticket") == 0;
            char text[200];
            if(count == 1) {
                snprintf(text, sizeof(text), "%s", job->ticket ? _("Delete the marked title and its ticket? Its save data goes with it.")
                                                              : _("Delete the marked title? Its save data goes with it."));
            } else {
                snprintf(text, sizeof(text), job->ticket ? _("Delete the %lu marked titles and their tickets? Their save data goes with them.")
                                                         : _("Delete the %lu marked titles? Their save data goes with them."), (unsigned long) count);
            }

            prompt_display_warning("Confirmation", text, COLOR_TEXT, job, NULL, ws_titles_delete_answer);
        } else {
            free(titles);
            return ws_fail(404, "unknown request", error, errorSize, status);
        }

        return json_pack("{s:b,s:i}", "asked", true, "count", (int) count);
    }

    return ws_fail(404, "unknown request", error, errorSize, status);
}
