#include <dirent.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <3ds.h>
#include <jansson.h>

#include "luma.h"
#include "resources.h"
#include "section.h"
#include "webmanage.h"
#include "webserver.h"
#include "action/action.h"
#include "task/uitask.h"
#include "../core/core.h"

static json_t* wm_fail(int code, const char* text, char* error, size_t errorSize, int* status) {
    *status = code;
    string_copy(error, text, errorSize);
    return NULL;
}

static bool wm_title(const char* query, u64* titleId) {
    char text[24] = "";
    if(!webserver_query(query, "id", text, sizeof(text))) {
        return false;
    }

    char* end = NULL;
    *titleId = strtoull(text, &end, 16);
    return end != text && *end == '\0' && *titleId != 0;
}

static bool wm_media(const char* query, FS_MediaType* media) {
    char text[8] = "";
    webserver_query(query, "media", text, sizeof(text));
    if(strcmp(text, "sd") == 0) {
        *media = MEDIATYPE_SD;
    } else if(strcmp(text, "nand") == 0) {
        *media = MEDIATYPE_NAND;
    } else {
        return false;
    }

    return true;
}

// An item the way the screens' lists hold one. The actions take it into the list they are given (and free it when the
// thing is gone); one left after a "No" stays in that list, small, until the same thing is deleted later.
static list_item* wm_item(void* info) {
    list_item* item = (list_item*) calloc(1, sizeof(list_item));
    if(item == NULL) {
        free(info);
        return NULL;
    }

    item->data = info;
    item->color = COLOR_TEXT;
    return item;
}

static linked_list* wm_list(linked_list* list, bool* ready) {
    if(!*ready) {
        linked_list_init(list);
        *ready = true;
    }

    return list;
}

// ---- mods ----

typedef struct {
    u64 titleId;
} wm_mods_data;

static void wm_mods_answer(ui_view* view, void* data, u32 response) {
    wm_mods_data* d = (wm_mods_data*) data;
    if(response == PROMPT_YES) {
        Result res = task_mods_delete(d->titleId);
        if(R_SUCCEEDED(res)) {
            prompt_display_notify(_("Success"), _("Mods deleted."), COLOR_TEXT, NULL, NULL, NULL);
        } else {
            error_display_res(NULL, NULL, res, _("Failed to delete the mods."));
        }
    }

    free(d);
}

json_t* webmanage_main(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status) {
    *status = 200;
    u64 titleId = 0;
    FS_MediaType media = MEDIATYPE_SD;

    if(strcmp(command, "ticket/delete") == 0) {
        if(!wm_title(query, &titleId)) {
            return wm_fail(400, "id: the ticket's title ID (16 hex digits)", error, errorSize, status);
        }

        ticket_info* info = (ticket_info*) calloc(1, sizeof(ticket_info));
        list_item* item = info != NULL ? wm_item(info) : NULL;
        if(item == NULL) {
            return wm_fail(500, "out of memory", error, errorSize, status);
        }

        info->loaded = true;
        info->titleId = titleId;
        snprintf(item->name, LIST_ITEM_NAME_MAX, "%016llX", titleId);
        static linked_list tickets;
        static bool ready = false;
        linked_list_add(wm_list(&tickets, &ready), item);
        action_delete_ticket(&tickets, item);
    } else if(strcmp(command, "tickets/unused") == 0) {
        static linked_list none;
        static bool ready = false;
        action_delete_tickets_unused(wm_list(&none, &ready), NULL);
    } else if(strcmp(command, "extdata/delete") == 0) {
        if(!wm_title(query, &titleId) || !wm_media(query, &media)) {
            return wm_fail(400, "id: the extra data's ID (16 hex digits), media: sd or nand", error, errorSize, status);
        }

        ext_save_data_info* info = (ext_save_data_info*) calloc(1, sizeof(ext_save_data_info));
        list_item* item = info != NULL ? wm_item(info) : NULL;
        if(item == NULL) {
            return wm_fail(500, "out of memory", error, errorSize, status);
        }

        info->mediaType = media;
        info->extSaveDataId = titleId;
        info->shared = media == MEDIATYPE_NAND;
        snprintf(item->name, LIST_ITEM_NAME_MAX, "%016llX", titleId);
        action_delete_ext_save_data(NULL, item);   // NULL: the action frees its copy
    } else if(strcmp(command, "pending/delete") == 0) {
        if(!wm_title(query, &titleId) || !wm_media(query, &media)) {
            return wm_fail(400, "id: the title ID (16 hex digits), media: sd or nand", error, errorSize, status);
        }

        pending_title_info* info = (pending_title_info*) calloc(1, sizeof(pending_title_info));
        list_item* item = info != NULL ? wm_item(info) : NULL;
        if(item == NULL) {
            return wm_fail(500, "out of memory", error, errorSize, status);
        }

        info->mediaType = media;
        info->titleId = titleId;
        snprintf(item->name, LIST_ITEM_NAME_MAX, "%016llX", titleId);
        static linked_list pending;
        static bool ready = false;
        linked_list_add(wm_list(&pending, &ready), item);
        action_delete_pending_title(&pending, item);
    } else if(strcmp(command, "pending/all") == 0) {
        static linked_list none;
        static bool ready = false;
        action_delete_all_pending_titles(wm_list(&none, &ready), NULL);
    } else if(strcmp(command, "utilities") == 0) {
        // What Utilities shows: read here, on the main thread, as the screen does.
        return json_pack("{s:s,s:s,s:s}", "dsp", utilities_dsp_value(), "luma", utilities_luma_value(), "lumaVersion", luma_update_value());
    } else if(strncmp(command, "utilities/", 10) == 0) {
        const char* what = command + 10;
        if(strcmp(what, "dsp-dump") == 0) {
            utilities_dsp_do(0);
        } else if(strcmp(what, "dsp-opendsp") == 0) {
            utilities_dsp_do(1);
        } else if(strcmp(what, "dsp-delete") == 0) {
            utilities_dsp_do(2);
        } else if(strcmp(what, "luma") == 0) {
            utilities_luma_toggle();
        } else if(strcmp(what, "luma-update") == 0) {
            luma_update_open();
        } else if(strcmp(what, "restart") == 0) {
            utilities_restart_open();
        } else if(strcmp(what, "poweroff") == 0) {
            utilities_power_off_open();
        } else {
            return wm_fail(404, "unknown utility", error, errorSize, status);
        }
    } else if(strcmp(command, "mods/delete") == 0) {
        if(!wm_title(query, &titleId)) {
            return wm_fail(400, "id: the title ID (16 hex digits)", error, errorSize, status);
        }

        if(!task_mods_exist(titleId)) {
            return wm_fail(404, "no mods for that title", error, errorSize, status);
        }

        wm_mods_data* d = (wm_mods_data*) calloc(1, sizeof(wm_mods_data));
        if(d == NULL) {
            return wm_fail(500, "out of memory", error, errorSize, status);
        }

        d->titleId = titleId;
        char text[160];
        snprintf(text, sizeof(text), i18n_translate_text("Delete the mods of %016llX (/luma/titles)? The game plays as it came."), titleId);
        prompt_display_warning(_("Confirmation"), text, COLOR_TEXT, d, NULL, wm_mods_answer);
    } else {
        return wm_fail(404, "unknown request", error, errorSize, status);
    }

    // The console asks: the page follows the question in /api/prompt.
    return json_pack("{s:b}", "asked", true);
}

// ---- lists ----

json_t* webmanage_pending_json() {
    json_t* list = json_array();
    static const FS_MediaType medias[] = {MEDIATYPE_SD, MEDIATYPE_NAND};
    for(u32 m = 0; m < 2; m++) {
        u32 count = 0;
        if(R_FAILED(AM_GetNumImportTitleContexts(&count, medias[m], AM_PENDING_NON_SYSTEM | AM_PENDING_SYSTEM)) || count == 0) {
            continue;
        }

        u64* ids = (u64*) calloc(count, sizeof(u64));
        AM_PendingTitleEntry* infos = (AM_PendingTitleEntry*) calloc(count, sizeof(AM_PendingTitleEntry));
        if(ids != NULL && infos != NULL && R_SUCCEEDED(AM_GetImportTitleContextList(&count, count, medias[m], AM_PENDING_NON_SYSTEM | AM_PENDING_SYSTEM, ids))
           && R_SUCCEEDED(AM_GetPendingTitleInfo(count, medias[m], ids, infos))) {
            for(u32 i = 0; i < count; i++) {
                char id[17];
                snprintf(id, sizeof(id), "%016llX", ids[i]);
                json_array_append_new(list, json_pack("{s:s,s:s,s:i}", "id", id, "media", m == 0 ? "sd" : "nand", "version", infos[i].version));
            }
        }

        free(ids);
        free(infos);
    }

    return list;
}

static bool wm_installed(u64 titleId, FS_MediaType* media) {
    static const FS_MediaType medias[] = {MEDIATYPE_SD, MEDIATYPE_NAND};
    for(u32 i = 0; i < 2; i++) {
        AM_TitleEntry entry;
        if(R_SUCCEEDED(AM_GetTitleInfo(medias[i], 1, &titleId, &entry))) {
            *media = medias[i];
            return true;
        }
    }

    return false;
}

// Files and bytes under `path`, at most a few levels down (a mods folder is small).
static void wm_walk(const char* path, u32 depth, u32* files, u64* size) {
    DIR* dir = opendir(path);
    if(dir == NULL) {
        return;
    }

    struct dirent* e = NULL;
    while((e = readdir(dir)) != NULL) {
        if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }

        char child[512];
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if(e->d_type == DT_DIR) {
            if(depth < 12) {
                wm_walk(child, depth + 1, files, size);
            }
        } else {
            struct stat st;
            (*files)++;
            if(stat(child, &st) == 0) {
                *size += (u64) st.st_size;
            }
        }
    }

    closedir(dir);
}

json_t* webmanage_mods_json() {
    json_t* list = json_array();
    DIR* dir = opendir("sdmc:/luma/titles");
    if(dir == NULL) {
        return list;
    }

    struct dirent* e = NULL;
    while((e = readdir(dir)) != NULL) {
        char* end = NULL;
        u64 titleId = strtoull(e->d_name, &end, 16);
        if(e->d_type != DT_DIR || strlen(e->d_name) != 16 || end == NULL || *end != '\0') {
            continue;
        }

        char path[64];
        snprintf(path, sizeof(path), "sdmc:/luma/titles/%s", e->d_name);
        u32 files = 0;
        u64 size = 0;
        wm_walk(path, 0, &files, &size);

        json_t* contents = json_array();
        DIR* top = opendir(path);
        if(top != NULL) {
            bool seen[5] = {false};
            struct dirent* f = NULL;
            while((f = readdir(top)) != NULL) {
                const char* n = f->d_name;
                int kind = strcasecmp(n, "romfs") == 0 ? 0
                           : strcasecmp(n, "code.ips") == 0 || strcasecmp(n, "code.bps") == 0 || strcasecmp(n, "code.bin") == 0 ? 1
                           : strcasecmp(n, "exheader.bin") == 0 ? 2
                           : strcasecmp(n, "locale.txt") == 0 ? 3
                           : strcmp(n, ".") == 0 || strcmp(n, "..") == 0 ? -1 : 4;
                if(kind >= 0 && !seen[kind]) {
                    static const char* names[] = {"romfs", "code", "exheader", "locale", "other"};
                    seen[kind] = true;
                    json_array_append_new(contents, json_string(names[kind]));
                }
            }

            closedir(top);
        }

        // Installed, or its update or DLC is (most likely a game card's), or none.
        FS_MediaType media = MEDIATYPE_SD;
        const char* state = "none";
        if(wm_installed(titleId, &media)) {
            state = "installed";
        } else {
            u64 low = titleId & 0xFFFFFFFFULL;
            u64 update = 0x0004000E00000000ULL | low;
            u64 dlc = 0x0004008C00000000ULL | low;
            if(wm_installed(update, &media) || wm_installed(dlc, &media)) {
                state = "related";
            }
        }

        json_array_append_new(list, json_pack("{s:s,s:s,s:s?,s:i,s:I,s:o}", "id", e->d_name, "state", state,
                                              "media", strcmp(state, "none") == 0 ? NULL : media == MEDIATYPE_NAND ? "nand" : "sd",
                                              "files", (int) files, "size", (json_int_t) size, "contents", contents));
    }

    closedir(dir);
    return list;
}
