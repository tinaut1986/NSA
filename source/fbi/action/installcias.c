#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "action.h"
#include "installlog.h"
#include "../resources.h"
#include "../task/uitask.h"
#include "../udslink.h"
#include "../../core/core.h"

typedef struct {
    linked_list* items;

    list_item* targetItem;
    file_info* target;

    linked_list contents;

    bool delete;
    char* queue;   // CIAs to install after this one (action_install_cia_paths_now), one path a line.

    volatile bool n3dsContinue;
    u32 skipped;   // Not installed on the user's word.
    Handle src;    // The CIA being read.
    cia_seed_watch seedWatch;

    data_op_data installInfo;
} install_cias_data;

static void action_install_cias_n3ds_onresponse(ui_view* view, void* data, u32 response) {
    ((install_cias_data*) data)->n3dsContinue = response == PROMPT_YES;
}

static void action_install_cias_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    install_cias_data* installData = (install_cias_data*) data;

    u32 curr = installData->installInfo.processed;
    if(curr < installData->installInfo.total) {
        task_draw_file_info(view, ((list_item*) linked_list_get(&installData->contents, curr))->data, x1, y1, x2, y2);
    } else {
        task_draw_file_info(view, installData->target, x1, y1, x2, y2);
    }
}

static Result action_install_cias_is_src_directory(void* data, u32 index, bool* isDirectory) {
    *isDirectory = false;
    return 0;
}

static Result action_install_cias_make_dst_directory(void* data, u32 index) {
    return 0;
}

static Result action_install_cias_open_src(void* data, u32 index, u32* handle) {
    install_cias_data* installData = (install_cias_data*) data;

    file_info* info = (file_info*) ((list_item*) linked_list_get(&installData->contents, index))->data;

    Result res = 0;

    FS_Path* fsPath = fs_make_path_utf8(info->path);
    if(fsPath != NULL) {
        res = FSUSER_OpenFile(handle, info->archive, *fsPath, FS_OPEN_READ, 0);
        installData->src = R_SUCCEEDED(res) ? *handle : 0;

        fs_free_path_utf8(fsPath);
    } else {
        res = R_APP_OUT_OF_MEMORY;
    }

    return res;
}

static Result action_install_cias_close_src(void* data, u32 index, bool succeeded, u32 handle) {
    install_cias_data* installData = (install_cias_data*) data;

    file_info* info = (file_info*) ((list_item*) linked_list_get(&installData->contents, index))->data;

    Result res = 0;

    if(R_SUCCEEDED(res = FSFILE_Close(handle)) && installData->delete && succeeded) {
        FS_Path* fsPath = fs_make_path_utf8(info->path);
        if(fsPath != NULL) {
            if(R_SUCCEEDED(FSUSER_DeleteFile(info->archive, *fsPath))) {
                linked_list_iter iter;
                linked_list_iterate(installData->items, &iter);

                while(linked_list_iter_has_next(&iter)) {
                    list_item* item = (list_item*) linked_list_iter_next(&iter);
                    file_info* currInfo = (file_info*) item->data;

                    if(strncmp(currInfo->path, info->path, FILE_PATH_MAX) == 0) {
                        linked_list_iter_remove(&iter);
                        task_free_file(item);
                    }
                }
            }

            fs_free_path_utf8(fsPath);
        } else {
            res = R_APP_OUT_OF_MEMORY;
        }
    }

    return res;
}

static Result action_install_cias_get_src_size(void* data, u32 handle, u64* size) {
    return FSFILE_GetSize(handle, size);
}

static Result action_install_cias_read_src(void* data, u32 handle, u32* bytesRead, void* buffer, u64 offset, u32 size) {
    return FSFILE_Read(handle, bytesRead, offset, buffer, size);
}

static Result action_install_cias_open_dst(void* data, u32 index, void* initialReadBlock, u64 size, u32* handle) {
    install_cias_data* installData = (install_cias_data*) data;

    installData->n3dsContinue = false;
    cia_seed_watch_start(&installData->seedWatch, (u8*) initialReadBlock, installData->installInfo.bufferSize);

    file_info* info = (file_info*) ((list_item*) linked_list_get(&installData->contents, index))->data;

    FS_MediaType dest = fs_get_title_destination(info->ciaInfo.titleId);

    bool n3ds = false;
    if(R_SUCCEEDED(APT_CheckNew3DS(&n3ds)) && !n3ds && ((info->ciaInfo.titleId >> 28) & 0xF) == 2) {
        ui_view* view = prompt_display_yes_no("Confirmation", "Title is intended for New 3DS systems.\nContinue?", COLOR_TEXT, data, action_install_cias_draw_top, action_install_cias_n3ds_onresponse);
        if(view != NULL) {
            svcWaitSynchronization(view->active, U64_MAX);
        }

        if(!installData->n3dsContinue) {
            installData->skipped++;
            return R_APP_SKIPPED;
        }
    }

    installlog_cia((const u8*) initialReadBlock, installData->installInfo.bufferSize);

    // It is on the SD card already: not installing it keeps it there.
    install_conflict_choice choice = action_install_cia_conflict(dest, info->ciaInfo.titleId, info->ciaInfo.version, (const u8*) initialReadBlock,
                                                                 installData->installInfo.bufferSize, action_install_read_smdh_file, &installData->src, false);
    Result res = choice == INSTALL_CONFLICT_CANCEL ? R_APP_SKIPPED
                 : action_install_cia_start(dest, info->ciaInfo.titleId, info->ciaInfo.version, choice == INSTALL_CONFLICT_REPLACE, handle);
    if(res == R_APP_SKIPPED) {
        installData->skipped++;
    }

    return res;
}

Result action_install_cia_start(FS_MediaType dest, u64 titleId, u16 version, bool replace, Handle* handle) {
    // Installed already, and this is the same version or a higher one: over it, as an update goes. Nothing is
    // deleted first, and the save data stays; AM keeps the installed contents until AM_FinishCiaInstall, so a
    // failure or a cancel halfway leaves the title as it was (issue #27).
    installlog_installed(dest, titleId);
    AM_TitleInfo installed;
    bool clean = false;
    if(replace && R_SUCCEEDED(AM_GetTitleInfo(dest, 1, &titleId, &installed))) {
        // Over it, the other app's save would pass to this one (tried on a 2DS): a copy is kept and the app is deleted
        // first, save and all. Nothing is touched when the copy can not be made.
        char dir[FILE_PATH_MAX];
        Result kept = action_save_backup(titleId, dest, installed.version, "before-replace", dir, sizeof(dir));
        installlog_step(titleId, dir[0] != '\0' ? "save of the app to replace copied" : "app to replace has no save", kept);
        if(R_FAILED(kept)) {
            return kept;
        }

        clean = dir[0] != '\0';
        if(clean) {
            action_install_cia_replaces(titleId, dest, dir);
        }
    }

    if(!clean && R_SUCCEEDED(AM_GetTitleInfo(dest, 1, &titleId, &installed)) && installed.titleID == titleId && version >= installed.version) {
        Result started = AM_StartCiaInstallOverwrite(handle, dest);
        installlog_step(titleId, "start over the installed one", started);
        return started;
    }

    // Not installed, or a lower version (AM would refuse it over the installed one): deleted first, as FBI does.
    // Deleting NSA before it reinstalls itself causes issues.
    u64 currTitleId = 0;
    FS_MediaType currMediaType = MEDIATYPE_NAND;

    if(envIsHomebrew() || R_FAILED(APT_GetAppletInfo((NS_APPID) envGetAptAppId(), &currTitleId, (u8*) &currMediaType, NULL, NULL, NULL)) || titleId != currTitleId || dest != currMediaType) {
        // A lower version: asked first, its save backed up (installsave.c), and put back once it is installed.
        Result res = 0;
        if(!replace && R_SUCCEEDED(AM_GetTitleInfo(dest, 1, &titleId, &installed)) && installed.titleID == titleId
           && R_FAILED(res = action_install_cia_lower(dest, titleId, version, installed.version))) {
            return res;
        }

        AM_DeleteTitle(dest, titleId);
        AM_DeleteTicket(titleId);

        if(dest == MEDIATYPE_SD) {
            AM_QueryAvailableExternalTitleDatabase(NULL);
        }
    }

    Result res = AM_StartCiaInstall(dest, handle);
    installlog_step(titleId, "start as a new title", res);
    if(R_FAILED(res)) {
        action_install_cia_ended(titleId, false);
    }

    return res;
}

static Result action_install_cias_close_dst(void* data, u32 index, bool succeeded, u32 handle) {
    if(succeeded) {
        install_cias_data* installData = (install_cias_data*) data;

        file_info* info = (file_info*) ((list_item*) linked_list_get(&installData->contents, index))->data;

        Result res = 0;
        if(R_SUCCEEDED(res = installlog_finish(info->ciaInfo.titleId, handle))) {
            installlog_data(&installData->seedWatch);
            if(cia_seed_watch_needed(&installData->seedWatch)) {
                http_download_seed(info->ciaInfo.titleId);
            }

            if((info->ciaInfo.titleId & 0xFFFFFFF) == 0x0000002) {
                res = AM_InstallFirm(info->ciaInfo.titleId);
            }
        }

        action_install_cia_ended(info->ciaInfo.titleId, R_SUCCEEDED(res));
        return res;
    } else {
        install_cias_data* installData = (install_cias_data*) data;
        file_info* info = (file_info*) ((list_item*) linked_list_get(&installData->contents, index))->data;
        Result res = AM_CancelCIAInstall(handle);
        action_install_cia_ended(info->ciaInfo.titleId, false);
        return res;
    }
}

static Result action_install_cias_write_dst(void* data, u32 handle, u32* bytesWritten, void* buffer, u64 offset, u32 size) {
    cia_seed_watch_feed(&((install_cias_data*) data)->seedWatch, buffer, offset, size);
    return FSFILE_Write(handle, bytesWritten, offset, buffer, size, 0);
}

bool action_install_cias_error(void* data, u32 index, Result res, ui_view** errorView) {
    udslink_log("install: from the SD card, failed: %08lX\n", res);
    installlog_data(&((install_cias_data*) data)->seedWatch);
    led_blink(false);
    *errorView = error_display_res(data, action_install_cias_draw_top, res, "Failed to install CIA file.");
    return true;
}

static void action_install_cias_free_data(install_cias_data* data) {
    task_clear_files(&data->contents);
    linked_list_destroy(&data->contents);

    if(data->targetItem != NULL) {
        task_free_file(data->targetItem);
        data->targetItem = NULL;
        data->target = NULL;
    }

    free(data->queue);
    free(data);
}

static void action_install_cias_update(ui_view* view, void* data, float* progress, char* text) {
    install_cias_data* installData = (install_cias_data*) data;

    if(installData->installInfo.finished) {
        if(installData->delete) {
            FSUSER_ControlArchive(installData->target->archive, ARCHIVE_ACTION_COMMIT_SAVE_DATA, NULL, 0, NULL, 0);
        }

        ui_pop();
        info_destroy(view);

        // The next of a queue, unless this one was cancelled: "Install finished." once, after the last.
        char* queue = installData->queue;
        installData->queue = NULL;
        bool next = queue != NULL && queue[0] != '\0' && installData->installInfo.result != R_APP_CANCELLED;
        bool nothing = installData->skipped > 0 && installData->skipped >= installData->installInfo.total;
        if(R_SUCCEEDED(installData->installInfo.result) && !next && !nothing) {
            led_blink(true);
            prompt_display_notify("Success", "Install finished.", COLOR_TEXT, NULL, NULL, NULL);
        }

        bool delete = installData->delete;
        action_install_cias_free_data(installData);

        if(next) {
            action_install_cia_paths_now(queue, delete);
        }

        free(queue);
        return;
    }

    if((hidKeysDown() & KEY_B) && !installData->installInfo.finished) {
        svcSignalEvent(installData->installInfo.cancelEvent);
    }

    data_op_progress_bytes(&installData->installInfo, progress, text, true);
}

static void action_install_cias_onresponse(ui_view* view, void* data, u32 response) {
    install_cias_data* installData = (install_cias_data*) data;

    if(response == PROMPT_YES) {
        Result res = task_data_op(&installData->installInfo);
        if(R_SUCCEEDED(res)) {
            info_display("Installing CIA(s)", "Press B to cancel.", true, data, action_install_cias_update, action_install_cias_draw_top);
        } else {
            error_display_res(NULL, NULL, res, "Failed to initiate CIA installation.");

            action_install_cias_free_data(installData);
        }
    } else {
        action_install_cias_free_data(installData);
    }
}

typedef struct {
    install_cias_data* installData;

    const char* message;

    fs_filter_data filterData;
    populate_files_data popData;
} install_cias_loading_data;

static void action_install_cias_loading_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    action_install_cias_draw_top(view, ((install_cias_loading_data*) data)->installData, x1, y1, x2, y2);
}

static void action_install_cias_loading_update(ui_view* view, void* data, float* progress, char* text)  {
    install_cias_loading_data* loadingData = (install_cias_loading_data*) data;

    if(info_task_finished(view, &loadingData->popData.finished, loadingData->popData.cancelEvent)) {
        if(loadingData->popData.cancelled) {
            // B while reading: nothing to ask about, the list is not whole.
            action_install_cias_free_data(loadingData->installData);
        } else if(R_SUCCEEDED(loadingData->popData.result)) {
            loadingData->installData->installInfo.total = linked_list_size(&loadingData->installData->contents);
            loadingData->installData->installInfo.processed = loadingData->installData->installInfo.total;

            if(loadingData->message == NULL) {
                // Already asked (the receiver chose to install): no second question.
                action_install_cias_onresponse(NULL, loadingData->installData, PROMPT_YES);
            } else {
                prompt_display_yes_no("Confirmation", loadingData->message, COLOR_TEXT, loadingData->installData, action_install_cias_draw_top, action_install_cias_onresponse);
            }
        } else {
            error_display_res(NULL, NULL, loadingData->popData.result, "Failed to populate CIA list.");

            action_install_cias_free_data(loadingData->installData);
        }

        free(loadingData);
        return;
    }

    snprintf(text, PROGRESS_TEXT_MAX, _("Fetching CIA list..."));
}

// `queue` (taken: freed here) is what action_install_cia_paths_now installs after this one.
static void action_install_cias_internal(linked_list* items, list_item* selected, bool (*filter)(void* data, const char* name, u32 attributes), void* filterData, const char* message, bool delete, char* queue) {
    install_cias_data* data = (install_cias_data*) calloc(1, sizeof(install_cias_data));
    if(data == NULL) {
        error_display(NULL, NULL, "Failed to allocate install CIAs data.");

        free(queue);
        return;
    }

    data->queue = queue;

    data->items = items;

    file_info* targetInfo = (file_info*) selected->data;
    Result targetCreateRes = task_create_file_item(&data->targetItem, targetInfo->archive, targetInfo->path, targetInfo->attributes, true);
    if(R_FAILED(targetCreateRes)) {
        error_display_res(NULL, NULL, targetCreateRes, "Failed to create target file item.");

        action_install_cias_free_data(data);
        return;
    }

    data->target = (file_info*) data->targetItem->data;

    data->delete = delete;

    data->n3dsContinue = false;

    data->installInfo.data = data;

    data->installInfo.op = DATAOP_COPY;

    data->installInfo.bufferSize = INSTALL_CIA_BUFFER;
    data->installInfo.copyEmpty = false;

    data->installInfo.isSrcDirectory = action_install_cias_is_src_directory;
    data->installInfo.makeDstDirectory = action_install_cias_make_dst_directory;

    data->installInfo.openSrc = action_install_cias_open_src;
    data->installInfo.closeSrc = action_install_cias_close_src;
    data->installInfo.getSrcSize = action_install_cias_get_src_size;
    data->installInfo.readSrc = action_install_cias_read_src;

    data->installInfo.openDst = action_install_cias_open_dst;
    data->installInfo.closeDst = action_install_cias_close_dst;
    data->installInfo.writeDst = action_install_cias_write_dst;

    data->installInfo.error = action_install_cias_error;

    data->installInfo.finished = true;

    linked_list_init(&data->contents);

    install_cias_loading_data* loadingData = (install_cias_loading_data*) calloc(1, sizeof(install_cias_loading_data));
    if(loadingData == NULL) {
        error_display(NULL, NULL, "Failed to allocate loading data.");

        action_install_cias_free_data(data);
        return;
    }

    loadingData->installData = data;
    loadingData->message = message;

    loadingData->filterData.parentFilter = filter;
    loadingData->filterData.parentFilterData = filterData;

    loadingData->popData.items = &data->contents;
    loadingData->popData.archive = data->target->archive;
    string_copy(loadingData->popData.path, data->target->path, FILE_PATH_MAX);
    loadingData->popData.recursive = false;
    loadingData->popData.includeBase = !(data->target->attributes & FS_ATTRIBUTE_DIRECTORY);
    loadingData->popData.meta = true;
    loadingData->popData.filter = fs_filter_cias;
    loadingData->popData.filterData = &loadingData->filterData;

    Result listRes = task_populate_files(&loadingData->popData);
    if(R_FAILED(listRes)) {
        error_display_res(NULL, NULL, listRes, "Failed to initiate CIA list population.");

        free(loadingData);
        action_install_cias_free_data(data);
        return;
    }

    info_display("Loading", "Press B to cancel.", false, loadingData, action_install_cias_loading_update, action_install_cias_loading_draw_top);
}

void action_install_cia(linked_list* items, list_item* selected) {
    action_install_cias_internal(items, selected, NULL, NULL, "Install the selected CIA?", false, NULL);
}

// Installs and deletes with no question: the caller has asked already.
void action_install_cia_delete_now(linked_list* items, list_item* selected) {
    action_install_cias_internal(items, selected, NULL, NULL, NULL, true, NULL);
}

void action_install_cia_delete(linked_list* items, list_item* selected) {
    action_install_cias_internal(items, selected, NULL, NULL, "Install and delete the selected CIA?", true, NULL);
}

void action_install_cias(linked_list* items, list_item* selected, bool (*filter)(void* data, const char* name, u32 attributes), void* filterData) {
    action_install_cias_internal(items, selected, filter, filterData, "Install all CIAs in the current directory?", false, NULL);
}

void action_install_cias_delete(linked_list* items, list_item* selected, bool (*filter)(void* data, const char* name, u32 attributes), void* filterData) {
    action_install_cias_internal(items, selected, filter, filterData, "Install and delete all CIAs in the current directory?", true, NULL);
}

void action_install_cias_selected(linked_list* items, list_item* selected, bool (*filter)(void* data, const char* name, u32 attributes), void* filterData, bool delete) {
    action_install_cias_internal(items, selected, filter, filterData, delete ? "Install and delete the selected CIAs?" : "Install the selected CIAs?", delete, NULL);
}

#define INSTALL_QUIET_BLOCK INSTALL_CIA_BUFFER

bool action_install_cia_quietly(const char* path, volatile u64* done, volatile u64* total, const char** reason, Result* result) {
    Handle input = 0;
    Handle output = 0;
    bool started = false;
    bool ok = false;
    u64 size = 0;
    u8* buffer = NULL;
    AM_TitleInfo info;
    cia_seed_watch seed;
    memset(&seed, 0, sizeof(seed));
    Result res = 0;

    *reason = NULL;
    *result = 0;

    FS_Path* fsPath = fs_make_path_utf8(path);
    if(fsPath == NULL) {
        *reason = "Out of memory.";
        *result = R_APP_OUT_OF_MEMORY;
        return false;
    }

    res = FSUSER_OpenFileDirectly(&input, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), *fsPath, FS_OPEN_READ, 0);
    fs_free_path_utf8(fsPath);
    if(R_FAILED(res) || R_FAILED(res = FSFILE_GetSize(input, &size))) {
        *reason = "Could not open the CIA.";
        goto out;
    }

    if(R_FAILED(res = AM_GetCiaFileInfo(MEDIATYPE_SD, &info, input))) {
        *reason = "Not a CIA.";
        goto out;
    }

    FS_MediaType dest = fs_get_title_destination(info.titleID);
    if(dest != MEDIATYPE_SD) {
        *reason = "It installs to the NAND: install it from Files.";
        goto out;
    }

    // Never over a newer version: AM would refuse it, and deleting that one first would take its save with it.
    AM_TitleInfo installed;
    u64 titleId = info.titleID;
    bool isInstalled = R_SUCCEEDED(AM_GetTitleInfo(dest, 1, &titleId, &installed)) && installed.titleID == titleId;
    if(isInstalled && info.version < installed.version) {
        *reason = "A newer version is installed.";
        goto out;
    }

    if((buffer = (u8*) malloc(INSTALL_QUIET_BLOCK)) == NULL) {
        *reason = "Out of memory.";
        goto out;
    }

    // Nor over another app that has its title ID (issue #78): that is asked about where there is a screen for it.
    u32 headSize = 0;
    if(isInstalled && R_SUCCEEDED(FSFILE_Read(input, &headSize, 0, buffer, INSTALL_QUIET_BLOCK))
       && action_install_cia_is_other(dest, titleId, buffer, headSize, action_install_read_smdh_file, &input, NULL, 0)) {
        *reason = "Another app has its title ID: install it from Files.";
        goto out;
    }

    // Over the installed one (the same version or a higher one) as an update goes, keeping its save; a new one the usual way.
    installlog_installed(dest, titleId);
    res = isInstalled ? AM_StartCiaInstallOverwrite(&output, dest) : AM_StartCiaInstall(dest, &output);
    installlog_step(titleId, isInstalled ? "start over the installed one" : "start as a new title", res);
    if(R_FAILED(res)) {
        *reason = "The install could not start.";
        goto out;
    }

    started = true;
    if(total != NULL) {
        *total = size;
    }

    for(u64 offset = 0; offset < size;) {
        u32 want = size - offset > INSTALL_QUIET_BLOCK ? INSTALL_QUIET_BLOCK : (u32) (size - offset);
        u32 bytesRead = 0;
        u32 bytesWritten = 0;
        if(R_FAILED(res = FSFILE_Read(input, &bytesRead, offset, buffer, want)) || bytesRead != want) {
            *reason = "Could not read the CIA.";
            goto out;
        }

        if(offset == 0) {
            installlog_cia(buffer, bytesRead);
            cia_seed_watch_start(&seed, buffer, bytesRead);
        }

        cia_seed_watch_feed(&seed, buffer, offset, bytesRead);

        if(R_FAILED(res = FSFILE_Write(output, &bytesWritten, offset, buffer, bytesRead, 0)) || bytesWritten != bytesRead) {
            *reason = "The install failed.";
            goto out;
        }

        offset += bytesRead;
        if(done != NULL) {
            *done = offset;
        }
    }

    started = false;
    if(R_FAILED(res = installlog_finish(titleId, output))) {
        *reason = "The install failed.";
        goto out;
    }

    ok = true;
    if(cia_seed_watch_needed(&seed)) {
        http_download_seed(info.titleID);
    }

out:
    *result = res;
    udslink_log("install: from the SD card without a dialog: %s (%08lX)\n", ok ? "done" : *reason, res);
    if(seed.bytes > 0) {
        installlog_data(&seed);
    }

    if(started) {
        AM_CancelCIAInstall(output);
    }

    if(input != 0) {
        FSFILE_Close(input);
    }

    free(buffer);
    return ok;
}

// The SD card, open for as long as the app runs: the install reads its CIAs from it after the caller is gone.
static FS_Archive action_install_cias_sd_archive() {
    static FS_Archive archive = 0;
    if(archive == 0) {
        FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""));
    }

    return archive;
}

void action_install_cia_paths_now(const char* paths, bool delete) {
    static linked_list noItems;
    static bool noItemsReady = false;
    if(!noItemsReady) {
        linked_list_init(&noItems);
        noItemsReady = true;
    }

    // The first path now; the others once it is done.
    const char* end = strchr(paths, '\n');
    size_t len = end != NULL ? (size_t) (end - paths) : strlen(paths);
    if(len == 0 || len >= FILE_PATH_MAX) {
        return;
    }

    char* queue = end != NULL && end[1] != '\0' ? strdup(end + 1) : NULL;

    file_info info;
    memset(&info, 0, sizeof(info));
    info.archive = action_install_cias_sd_archive();
    memcpy(info.path, paths, len);
    info.path[len] = '\0';
    string_get_path_file(info.name, info.path, sizeof(info.name));

    list_item item;
    memset(&item, 0, sizeof(item));
    string_copy(item.name, info.name, sizeof(item.name));
    item.data = &info;

    action_install_cias_internal(&noItems, &item, NULL, NULL, NULL, delete, queue);
}
