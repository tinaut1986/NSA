#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "action.h"
#include "../resources.h"
#include "../task/uitask.h"
#include "../../core/core.h"

#define DELETE_PATH_SHOWN 200   // Bytes of the folder's path in the question.

typedef struct {
    linked_list* items;

    list_item* targetItem;
    file_info* target;

    linked_list contents;

    data_op_data deleteInfo;
    bool wholeFolders;   // Listed to the top level: a folder is deleted with all it holds.
} delete_data;

static void action_delete_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    delete_data* deleteData = (delete_data*) data;

    u32 curr = deleteData->deleteInfo.processed;
    if(curr < deleteData->deleteInfo.total) {
        task_draw_file_info(view, ((list_item*) linked_list_get(&deleteData->contents, linked_list_size(&deleteData->contents) - curr - 1))->data, x1, y1, x2, y2);
    } else {
        task_draw_file_info(view, deleteData->target, x1, y1, x2, y2);
    }
}

static Result action_delete_delete(void* data, u32 index) {
    delete_data* deleteData = (delete_data*) data;

    Result res = 0;

    file_info* info = (file_info*) ((list_item*) linked_list_get(&deleteData->contents, linked_list_size(&deleteData->contents) - index - 1))->data;

    // The listing says what is a folder. Listed to the top level only, a folder goes with all it holds in one call.
    if((info->attributes & FS_ATTRIBUTE_DIRECTORY) && deleteData->wholeFolders) {
        res = fs_delete_dir_recursively(deleteData->target->archive, info->path);
    } else {
        FS_Path* fsPath = fs_make_path_utf8(info->path);
        if(fsPath != NULL) {
            if(info->attributes & FS_ATTRIBUTE_DIRECTORY) {
                res = FSUSER_DeleteDirectory(deleteData->target->archive, *fsPath);
            } else {
                res = FSUSER_DeleteFile(deleteData->target->archive, *fsPath);
            }

            fs_free_path_utf8(fsPath);
        } else {
            res = R_APP_OUT_OF_MEMORY;
        }
    }

    if(R_SUCCEEDED(res)) {
        linked_list_iter iter;
        linked_list_iterate(deleteData->items, &iter);

        while(linked_list_iter_has_next(&iter)) {
            list_item* item = (list_item*) linked_list_iter_next(&iter);
            file_info* currInfo = (file_info*) item->data;

            if(strncmp(currInfo->path, info->path, FILE_PATH_MAX) == 0) {
                linked_list_iter_remove(&iter);
                task_free_file(item);
            }
        }
    }

    return res;
}

static bool action_delete_error(void* data, u32 index, Result res, ui_view** errorView) {
    *errorView = error_display_res(data, action_delete_draw_top, res, "Failed to delete content.");
    return true;
}

static void action_delete_free_data(delete_data* data) {
    task_clear_files(&data->contents);
    linked_list_destroy(&data->contents);

    if(data->targetItem != NULL) {
        task_free_file(data->targetItem);
        data->targetItem = NULL;
        data->target = NULL;
    }

    free(data);
}

static void action_delete_update(ui_view* view, void* data, float* progress, char* text) {
    delete_data* deleteData = (delete_data*) data;

    if(deleteData->deleteInfo.finished) {
        FSUSER_ControlArchive(deleteData->target->archive, ARCHIVE_ACTION_COMMIT_SAVE_DATA, NULL, 0, NULL, 0);

        ui_pop();
        info_destroy(view);

        if(R_SUCCEEDED(deleteData->deleteInfo.result)) {
            prompt_display_notify("Success", "Deleted.", COLOR_TEXT, NULL, NULL, NULL);
        }

        action_delete_free_data(deleteData);

        return;
    }

    if((hidKeysDown() & KEY_B) && !deleteData->deleteInfo.finished) {
        svcSignalEvent(deleteData->deleteInfo.cancelEvent);
    }

    data_op_progress_items(&deleteData->deleteInfo, progress, text);
    // A big file takes the SD card seconds to delete, with no progress to show: the console must stay on meanwhile.
    size_t used = strlen(text);
    snprintf(text + used, PROGRESS_TEXT_MAX - used, "\n%s", _("Don't turn the console off until it ends."));
}

static void action_delete_onresponse(ui_view* view, void* data, u32 response) {
    delete_data* deleteData = (delete_data*) data;

    if(response == PROMPT_YES) {
        Result res = task_data_op(&deleteData->deleteInfo);
        if(R_SUCCEEDED(res)) {
            info_display("Deleting", "Press B to cancel.", true, data, action_delete_update, action_delete_draw_top);
        } else {
            error_display_res(NULL, NULL, res, "Failed to initiate delete operation.");

            action_delete_free_data(deleteData);
        }
    } else {
        action_delete_free_data(deleteData);
    }
}

typedef struct {
    delete_data* deleteData;

    const char* message;

    populate_files_data popData;
} delete_loading_data;

static void action_delete_loading_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    action_delete_draw_top(view, ((delete_loading_data*) data)->deleteData, x1, y1, x2, y2);
}

static void action_delete_loading_update(ui_view* view, void* data, float* progress, char* text)  {
    delete_loading_data* loadingData = (delete_loading_data*) data;

    if(info_task_finished(view, &loadingData->popData.finished, loadingData->popData.cancelEvent)) {
        if(loadingData->popData.cancelled) {
            // B while reading: nothing to ask about, the list is not whole.
            action_delete_free_data(loadingData->deleteData);
        } else if(R_SUCCEEDED(loadingData->popData.result)) {
            loadingData->deleteData->deleteInfo.total = linked_list_size(&loadingData->deleteData->contents);
            loadingData->deleteData->deleteInfo.processed = loadingData->deleteData->deleteInfo.total;

            // A folder: which one, by its whole path, and how much is in it. "This folder" alone was taken for another (#82).
            char text[FILE_PATH_MAX + 160];
            const char* message = loadingData->message;
            if(loadingData->deleteData->wholeFolders && !loadingData->popData.filterTopOnly) {
                u32 inside = loadingData->deleteData->deleteInfo.total - (loadingData->popData.includeBase ? 1 : 0);
                // A long path keeps its end, which says the folder: the dialog holds 512 bytes and the count comes after it.
                const char* path = loadingData->deleteData->target->path;
                size_t length = strlen(path);
                bool cut = length > DELETE_PATH_SHOWN;
                if(cut) {
                    path += length - DELETE_PATH_SHOWN;
                    while((*path & 0xC0) == 0x80) {   // Not from the middle of a character.
                        path++;
                    }
                }

                snprintf(text, sizeof(text), "%s\n%s%s\n\n", i18n_translate_text(message), cut ? "..." : "", path);
                size_t used = strlen(text);
                snprintf(text + used, sizeof(text) - used, _("Files and folders in it: %lu"), inside);
                message = text;
            }

            prompt_display_warning("Confirmation", message, COLOR_TEXT, loadingData->deleteData, action_delete_draw_top, action_delete_onresponse);
        } else {
            error_display_res(NULL, NULL, loadingData->popData.result, "Failed to populate content list.");

            action_delete_free_data(loadingData->deleteData);
        }

        free(loadingData);
        return;
    }

    snprintf(text, PROGRESS_TEXT_MAX, _("Fetching content list..."));
}

static void action_delete_internal(linked_list* items, list_item* selected, const char* message, bool recursive, bool includeBase, bool ciasOnly, bool ticketsOnly,
                                   bool (*topFilter)(void* data, const char* name, u32 attributes), void* topFilterData) {
    delete_data* data = (delete_data*) calloc(1, sizeof(delete_data));
    if(data == NULL) {
        error_display(NULL, NULL, "Failed to allocate delete data.");

        return;
    }

    data->items = items;

    file_info* targetInfo = (file_info*) selected->data;
    Result targetCreateRes = task_create_file_item(&data->targetItem, targetInfo->archive, targetInfo->path, targetInfo->attributes, false);
    if(R_FAILED(targetCreateRes)) {
        error_display_res(NULL, NULL, targetCreateRes, "Failed to create target file item.");

        action_delete_free_data(data);
        return;
    }

    data->target = (file_info*) data->targetItem->data;

    data->deleteInfo.data = data;

    data->deleteInfo.op = DATAOP_DELETE;

    data->deleteInfo.delete = action_delete_delete;

    data->deleteInfo.error = action_delete_error;

    data->deleteInfo.finished = false;

    linked_list_init(&data->contents);

    delete_loading_data* loadingData = (delete_loading_data*) calloc(1, sizeof(delete_loading_data));
    if(loadingData == NULL) {
        error_display(NULL, NULL, "Failed to allocate loading data.");

        action_delete_free_data(data);
        return;
    }

    loadingData->deleteData = data;
    loadingData->message = message;

    loadingData->popData.items = &data->contents;
    loadingData->popData.archive = data->target->archive;
    string_copy(loadingData->popData.path, data->target->path, FILE_PATH_MAX);
    // Without a filter on CIAs or tickets, the top level is enough: each folder goes with all it holds.
    data->wholeFolders = recursive && !ciasOnly && !ticketsOnly;
    loadingData->popData.recursive = recursive && !data->wholeFolders;
    loadingData->popData.includeBase = includeBase;
    loadingData->popData.meta = false;
    if(topFilter != NULL) {
        // Some of the folder's own items (a selection), folders with all they hold.
        loadingData->popData.filter = topFilter;
        loadingData->popData.filterData = topFilterData;
        loadingData->popData.filterTopOnly = true;
    } else {
        loadingData->popData.filter = ciasOnly ? fs_filter_cias : ticketsOnly ? fs_filter_tickets : NULL;
        loadingData->popData.filterData = NULL;
    }

    Result listRes = task_populate_files(&loadingData->popData);
    if(R_FAILED(listRes)) {
        error_display_res(NULL, NULL, listRes, "Failed to initiate content list population.");

        free(loadingData);
        action_delete_free_data(data);
        return;
    }

    info_display("Loading", "Press B to cancel.", false, loadingData, action_delete_loading_update, action_delete_loading_draw_top);
}

void action_delete_file(linked_list* items, list_item* selected) {
    action_delete_internal(items, selected, "Delete the selected file?", false, true, false, false, NULL, NULL);
}

void action_delete_dir(linked_list* items, list_item* selected) {
    action_delete_internal(items, selected, "Delete this folder and everything in it?", true, true, false, false, NULL, NULL);
}

void action_delete_dir_contents(linked_list* items, list_item* selected) {
    action_delete_internal(items, selected, "Delete everything in this folder?", true, false, false, false, NULL, NULL);
}

void action_delete_dir_cias(linked_list* items, list_item* selected) {
    action_delete_internal(items, selected, "Delete all CIAs in the current directory?", false, false, true, false, NULL, NULL);
}

void action_delete_dir_tickets(linked_list* items, list_item* selected) {
    action_delete_internal(items, selected, "Delete all tickets in the current directory?", false, false, false, true, NULL, NULL);
}
void action_delete_selected(linked_list* items, list_item* selected, bool (*filter)(void* data, const char* name, u32 attributes), void* filterData) {
    action_delete_internal(items, selected, "Delete the selected items? Folders are deleted with everything in them.", true, false, false, false, filter, filterData);
}
