#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>

#include "action.h"
#include "installlog.h"
#include "../resources.h"
#include "../task/uitask.h"
#include "../../core/core.h"
#include "../../core/data/titlematch.h"

// Another app installed with the title ID of the CIA to install (issue #78): installing goes over it without a word.
// Before an install, what the CIA says of itself (its icon data and product code) is compared with the installed title
// (core/data/titlematch.c); an update or a reinstall goes on as always, and what looks like another app is asked about.

typedef struct {
    meta_info installed;
    meta_info incoming;
    u16 installedVersion;
    u16 version;
    volatile u32 answer;
} install_conflict;

// Apps and demos: an update, a DLC or a system title belongs to its title ID.
static bool install_conflict_kind(u64 titleId) {
    u32 high = (u32) (titleId >> 32);
    return high == 0x00040000 || high == 0x00040002;
}

static bool install_conflict_is_smdh(const SMDH* smdh) {
    return memcmp(smdh->magic, "SMDH", 4) == 0;
}

// The installed title's SMDH (NULL: none), to free.
static SMDH* install_conflict_installed_smdh(FS_MediaType media, u64 titleId) {
    static const u32 filePath[5] = {0x00000000, 0x00000000, 0x00000002, 0x6E6F6369, 0x00000000};
    u32 archivePath[4] = {(u32) (titleId & 0xFFFFFFFF), (u32) (titleId >> 32), media, 0};
    Handle file = 0;
    if(R_FAILED(FSUSER_OpenFileDirectly(&file, ARCHIVE_SAVEDATA_AND_CONTENT, fs_make_path_binary(archivePath, sizeof(archivePath)),
                                        fs_make_path_binary(filePath, sizeof(filePath)), FS_OPEN_READ, 0))) {
        return NULL;
    }

    SMDH* smdh = (SMDH*) calloc(1, sizeof(SMDH));
    u32 got = 0;
    if(smdh != NULL && (R_FAILED(FSFILE_Read(file, &got, 0, smdh, sizeof(SMDH))) || got != sizeof(SMDH) || !install_conflict_is_smdh(smdh))) {
        free(smdh);
        smdh = NULL;
    }

    FSFILE_Close(file);
    return smdh;
}

// The installed title with this ID; false when there is none, or its kind is not looked at.
static bool install_conflict_installed(FS_MediaType dest, u64 titleId, title_identity* out, u16* version) {
    memset(out, 0, sizeof(*out));
    AM_TitleInfo info;
    if(!install_conflict_kind(titleId) || R_FAILED(AM_GetTitleInfo(dest, 1, &titleId, &info)) || info.titleID != titleId) {
        return false;
    }

    *version = info.version;
    if(R_FAILED(AM_GetTitleProductCode(dest, titleId, out->productCode))) {
        out->productCode[0] = '\0';
    }

    out->productCode[TITLE_PRODUCT_CODE_MAX - 1] = '\0';
    out->smdh = install_conflict_installed_smdh(dest, titleId);
    return true;
}

// Reads both sides (each SMDH to free); true when they look like two different apps.
static bool install_conflict_look(FS_MediaType dest, u64 titleId, const u8* head, u32 headSize, action_install_read_smdh readSmdh, void* data,
                                  title_identity* installed, title_identity* incoming, u16* installedVersion) {
    memset(incoming, 0, sizeof(*incoming));
    if(!install_conflict_installed(dest, titleId, installed, installedVersion)) {
        return false;
    }

    cia_get_product_code(incoming->productCode, sizeof(incoming->productCode), head, headSize);
    SMDH* smdh = (SMDH*) calloc(1, sizeof(SMDH));
    if(smdh != NULL && (!readSmdh(data, smdh) || !install_conflict_is_smdh(smdh))) {
        free(smdh);
        smdh = NULL;
    }

    incoming->smdh = smdh;
    bool other = title_is_other_app(titleId, installed, incoming);
    installlog_conflict(titleId, installed->productCode, incoming->productCode, smdh != NULL, other);
    return other;
}

static void install_conflict_meta(meta_info* meta, const title_identity* identity, u64 titleId, bool texture) {
    memset(meta, 0, sizeof(*meta));
    if(identity->smdh != NULL) {
        SMDH_title* title = smdh_select_title((SMDH*) identity->smdh);
        utf16_to_utf8((uint8_t*) meta->shortDescription, title->shortDescription, sizeof(meta->shortDescription) - 1);
        utf16_to_utf8((uint8_t*) meta->longDescription, title->longDescription, sizeof(meta->longDescription) - 1);
        utf16_to_utf8((uint8_t*) meta->publisher, title->publisher, sizeof(meta->publisher) - 1);
        if(texture) {
            meta->texture = screen_allocate_free_texture();
            screen_load_texture_tiled(meta->texture, (void*) identity->smdh->largeIcon, sizeof(identity->smdh->largeIcon), 48, 48, GPU_RGB565, false);
        }
    }

    // Without a name, its code; without either, the title ID.
    if(meta->shortDescription[0] == '\0') {
        if(identity->productCode[0] != '\0') {
            string_copy(meta->shortDescription, identity->productCode, sizeof(meta->shortDescription));
        } else {
            snprintf(meta->shortDescription, sizeof(meta->shortDescription), "%016llX", titleId);
        }
    }
}

static void install_conflict_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    install_conflict* conflict = (install_conflict*) data;
    task_draw_meta_pair(_("Installed"), &conflict->installed, conflict->installedVersion, _("To install"), &conflict->incoming, conflict->version,
                        x1, y1, x2, y2);
}

static void install_conflict_onresponse(ui_view* view, void* data, u32 response) {
    ((install_conflict*) data)->answer = response;
}

install_conflict_choice action_install_cia_conflict(FS_MediaType dest, u64 titleId, u16 version, const u8* head, u32 headSize,
                                                    action_install_read_smdh readSmdh, void* data, bool canSave) {
    title_identity installed;
    title_identity incoming;
    u16 installedVersion = 0;
    install_conflict_choice choice = INSTALL_CONFLICT_NONE;
    if(install_conflict_look(dest, titleId, head, headSize, readSmdh, data, &installed, &incoming, &installedVersion)) {
        install_conflict* conflict = (install_conflict*) calloc(1, sizeof(install_conflict));
        // Not asked is not a yes: nothing is replaced.
        choice = INSTALL_CONFLICT_CANCEL;
        if(conflict != NULL) {
            conflict->installedVersion = installedVersion;
            conflict->version = version;
            install_conflict_meta(&conflict->installed, &installed, titleId, true);
            install_conflict_meta(&conflict->incoming, &incoming, titleId, true);

            char text[512];
            snprintf(text, sizeof(text), _("Only one app can have each title ID.\nReplacing deletes %s. If it has save data, a copy is kept in /nsa/saves/."),
                     conflict->installed.shortDescription);

            const char* options[3];
            u32 buttons[3];
            install_conflict_choice choices[3];
            u32 count = 0;
            options[count] = _("Replace");
            buttons[count] = KEY_A;
            choices[count++] = INSTALL_CONFLICT_REPLACE;
            if(canSave) {
                options[count] = _("Save");
                buttons[count] = KEY_X;
                choices[count++] = INSTALL_CONFLICT_SAVE;
            }

            options[count] = _("Don't install");
            buttons[count] = KEY_B;
            choices[count++] = INSTALL_CONFLICT_CANCEL;

            conflict->answer = count - 1;
            ui_view* view = prompt_display_multi_choice(_("Title ID in use"), text, COLOR_TEXT, options, buttons, count, conflict,
                                                        install_conflict_draw_top, install_conflict_onresponse);
            if(view != NULL) {
                svcWaitSynchronization(view->active, U64_MAX);
            }

            choice = choices[conflict->answer < count ? conflict->answer : count - 1];
            if(conflict->installed.texture != 0) {
                screen_unload_texture(conflict->installed.texture);
            }

            if(conflict->incoming.texture != 0) {
                screen_unload_texture(conflict->incoming.texture);
            }

            free(conflict);
        }
    }

    free((void*) installed.smdh);
    free((void*) incoming.smdh);
    return choice;
}

bool action_install_cia_is_other(FS_MediaType dest, u64 titleId, const u8* head, u32 headSize, action_install_read_smdh readSmdh, void* data,
                                 char* name, size_t nameSize) {
    title_identity installed;
    title_identity incoming;
    u16 installedVersion = 0;
    bool other = install_conflict_look(dest, titleId, head, headSize, readSmdh, data, &installed, &incoming, &installedVersion);
    if(other && name != NULL) {
        meta_info* meta = (meta_info*) calloc(1, sizeof(meta_info));
        if(meta != NULL) {
            install_conflict_meta(meta, &installed, titleId, false);
            string_copy(name, meta->shortDescription, nameSize);
            free(meta);
        } else {
            string_copy(name, "?", nameSize);
        }
    }

    free((void*) installed.smdh);
    free((void*) incoming.smdh);
    return other;
}

bool action_install_name_is_other(FS_MediaType dest, u64 titleId, const char* name) {
    title_identity installed;
    u16 version = 0;
    bool other = install_conflict_installed(dest, titleId, &installed, &version) && installed.smdh != NULL && !title_name_in_smdh(name, installed.smdh);
    free((void*) installed.smdh);
    return other;
}

bool action_install_read_smdh_file(void* data, SMDH* smdh) {
    return R_SUCCEEDED(cia_file_get_smdh(smdh, *(Handle*) data));
}
