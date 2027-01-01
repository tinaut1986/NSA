#include <malloc.h>
#include <stdio.h>

#include <3ds.h>

#include "action.h"
#include "../resources.h"
#include "../task/uitask.h"
#include "../../core/core.h"

typedef struct {
    linked_list* items;
    bool unused;
    bool asking;   // One ticket, not answered yet: it is still there to be shown.

    linked_list contents;

    data_op_data deleteInfo;
} delete_tickets_data;

static void action_delete_tickets_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    delete_tickets_data* deleteData = (delete_tickets_data*) data;

    // While asking, `processed` is already the total (the progress bar starts full).
    u32 curr = deleteData->asking ? 0 : deleteData->deleteInfo.processed;
    if(curr < deleteData->deleteInfo.total) {
        task_draw_ticket_info(view, ((list_item*) linked_list_get(&deleteData->contents, curr))->data, x1, y1, x2, y2);
    }
}

static Result action_delete_tickets_delete(void* data, u32 index) {
    delete_tickets_data* deleteData = (delete_tickets_data*) data;

    Result res = 0;

    u64 titleId = ((ticket_info*) ((list_item*) linked_list_get(&deleteData->contents, index))->data)->titleId;
    if(R_SUCCEEDED(res = AM_DeleteTicket(titleId))) {
        linked_list_iter iter;
        linked_list_iterate(deleteData->items, &iter);

        while(linked_list_iter_has_next(&iter)) {
            list_item* item = (list_item*) linked_list_iter_next(&iter);
            ticket_info* currInfo = (ticket_info*) item->data;

            if(currInfo->titleId == titleId) {
                linked_list_iter_remove(&iter);
                task_free_ticket(item);
            }
        }
    }

    return res;
}

static bool action_delete_tickets_error(void* data, u32 index, Result res, ui_view** errorView) {
    *errorView = error_display_res(data, action_delete_tickets_draw_top, res, "Failed to delete ticket(s).");
    return true;
}

static void action_delete_tickets_free_data(delete_tickets_data* data) {
    if(data->unused) {
        task_clear_tickets(&data->contents);
    }

    linked_list_destroy(&data->contents);
    free(data);
}

static void action_delete_tickets_update(ui_view* view, void* data, float* progress, char* text) {
    delete_tickets_data* deleteData = (delete_tickets_data*) data;

    if(info_task_finished(view, &deleteData->deleteInfo.finished, deleteData->deleteInfo.cancelEvent)) {
        if(R_SUCCEEDED(deleteData->deleteInfo.result)) {
            prompt_display_notify("Success", "Ticket(s) deleted.", COLOR_TEXT, NULL, NULL, NULL);
        }

        action_delete_tickets_free_data(deleteData);

        return;
    }

    data_op_progress_items(&deleteData->deleteInfo, progress, text);
}

static void action_delete_tickets_onresponse(ui_view* view, void* data, u32 response) {
    delete_tickets_data* deleteData = (delete_tickets_data*) data;

    deleteData->asking = false;
    if(response == PROMPT_YES) {
        Result res = task_data_op(&deleteData->deleteInfo);
        if(R_SUCCEEDED(res)) {
            info_display("Deleting", "Press B to cancel.", true, data, action_delete_tickets_update, action_delete_tickets_draw_top);
        } else {
            error_display_res(NULL, NULL, res, "Failed to initiate delete operation.");

            action_delete_tickets_free_data(deleteData);
        }
    } else {
        action_delete_tickets_free_data(deleteData);
    }
}

// The second question about a system title's ticket: A cancels, so that two presses of A can't delete it (as
// deletetitle.c does with the title).
static void action_delete_tickets_system_answer(ui_view* view, void* data, u32 response) {
    action_delete_tickets_onresponse(view, data, response == 1 ? PROMPT_YES : PROMPT_NO);
}

static void action_delete_tickets_system_onresponse(ui_view* view, void* data, u32 response) {
    if(response != PROMPT_YES) {
        action_delete_tickets_onresponse(view, data, response);
        return;
    }

    static const char* options[2];
    static u32 buttons[] = {KEY_A, KEY_X};
    options[0] = _("Cancel");
    options[1] = _("Delete anyway");
    prompt_display_multi_choice("Confirmation", _("Delete it anyway? It can't be undone, and the console may not start without it."),
                                COLOR_TEXT, options, buttons, 2, data, action_delete_tickets_draw_top, action_delete_tickets_system_answer);
}

typedef struct {
    delete_tickets_data* deleteData;

    populate_tickets_data popData;
} delete_tickets_loading_data;

static void action_delete_tickets_loading_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    action_delete_tickets_draw_top(view, ((delete_tickets_loading_data*) data)->deleteData, x1, y1, x2, y2);
}

static void action_delete_tickets_loading_update(ui_view* view, void* data, float* progress, char* text)  {
    delete_tickets_loading_data* loadingData = (delete_tickets_loading_data*) data;

    if(info_task_finished(view, &loadingData->popData.finished, loadingData->popData.cancelEvent)) {
        if(R_SUCCEEDED(loadingData->popData.result)) {
            // The list comes sorted by ID, and can name a title more than once: the question counts each title once.
            u32 titles = 0;
            u64 last = 0;
            linked_list_iter iter;
            linked_list_iterate(&loadingData->deleteData->contents, &iter);
            while(linked_list_iter_has_next(&iter)) {
                list_item* item = (list_item*) linked_list_iter_next(&iter);
                ticket_info* info = (ticket_info*) item->data;

                if(info->inUse) {
                    linked_list_iter_remove(&iter);
                    task_free_ticket(item);
                } else if(titles == 0 || info->titleId != last) {
                    titles++;
                    last = info->titleId;
                }
            }

            loadingData->deleteData->deleteInfo.total = linked_list_size(&loadingData->deleteData->contents);
            loadingData->deleteData->deleteInfo.processed = loadingData->deleteData->deleteInfo.total;

            if(loadingData->deleteData->deleteInfo.total == 0) {
                prompt_display_notify("Delete unused tickets", "There are no unused tickets.", COLOR_TEXT, NULL, NULL, NULL);
                action_delete_tickets_free_data(loadingData->deleteData);
            } else {
                char message[512];
                snprintf(message, sizeof(message), _("Delete all unused tickets (%lu)? Games you bought but have not downloaded, and the ones on another SD card, count as unused too."),
                         (unsigned long) titles);
                prompt_display_warning("Confirmation", message, COLOR_TEXT, loadingData->deleteData, action_delete_tickets_draw_top, action_delete_tickets_onresponse);
            }
        } else {
            error_display_res(NULL, NULL, loadingData->popData.result, "Failed to populate ticket list.");

            action_delete_tickets_free_data(loadingData->deleteData);
        }

        free(loadingData);
        return;
    }

    snprintf(text, PROGRESS_TEXT_MAX, _("Fetching ticket list..."));
}

// Asks about one ticket: which one it is, and what is lost with it.
static void action_delete_tickets_ask(delete_tickets_data* data, ticket_info* info) {
    task_ticket_lookup(info);

    char id[17];
    snprintf(id, sizeof(id), "%016llX", info->titleId);
    char name[256];
    snprintf(name, sizeof(name), "%s (%s)", info->hasMeta && !string_is_empty(info->meta.shortDescription) ? info->meta.shortDescription : id,
             task_kind_name(info->titleId));

    bool system = title_is_system(info->titleId);
    const char* format = system ? _("This ticket belongs to the console's own software, not to a game or app you installed. Deleting it can stop the console from starting, or break one of its features. Delete it only if you know exactly what it is.\n\nDelete the ticket of %s?")
                       : info->inUse ? _("Its title is installed, and this ticket is its licence: without it, the title can disappear from the HOME Menu or stop working until you install it again. Its save data is not deleted.\n\nDelete the ticket of %s?")
                       : _("No installed title uses this ticket.\n\nDelete the ticket of %s?");
    char message[1024];
    snprintf(message, sizeof(message), format, name);

    data->asking = true;
    prompt_display_warning("Confirmation", message, COLOR_TEXT, data, action_delete_tickets_draw_top,
                           system ? action_delete_tickets_system_onresponse : action_delete_tickets_onresponse);
}

static void action_delete_tickets_internal(linked_list* items, list_item* selected, bool unused) {
    delete_tickets_data* data = (delete_tickets_data*) calloc(1, sizeof(delete_tickets_data));
    if(data == NULL) {
        error_display(NULL, NULL, "Failed to allocate delete data.");

        return;
    }

    data->items = items;
    data->unused = unused;

    data->deleteInfo.data = data;

    data->deleteInfo.op = DATAOP_DELETE;

    data->deleteInfo.delete = action_delete_tickets_delete;

    data->deleteInfo.error = action_delete_tickets_error;

    data->deleteInfo.finished = false;

    linked_list_init(&data->contents);

    if(unused) {
        delete_tickets_loading_data* loadingData = (delete_tickets_loading_data*) calloc(1, sizeof(delete_tickets_loading_data));
        if(loadingData == NULL) {
            error_display(NULL, NULL, "Failed to allocate loading data.");

            action_delete_tickets_free_data(data);
            return;
        }

        loadingData->deleteData = data;

        loadingData->popData.items = &data->contents;

        Result listRes = task_populate_tickets(&loadingData->popData);
        if(R_FAILED(listRes)) {
            error_display_res(NULL, NULL, listRes, "Failed to initiate ticket list population.");

            free(loadingData);
            action_delete_tickets_free_data(data);
            return;
        }

        info_display("Loading", "Press B to cancel.", false, loadingData, action_delete_tickets_loading_update, action_delete_tickets_loading_draw_top);
    } else {
        linked_list_add(&data->contents, selected);

        data->deleteInfo.total = 1;
        data->deleteInfo.processed = data->deleteInfo.total;

        action_delete_tickets_ask(data, (ticket_info*) selected->data);
    }
}

void action_delete_ticket(linked_list* items, list_item* selected) {
    action_delete_tickets_internal(items, selected, false);
}

void action_delete_tickets_unused(linked_list* items, list_item* selected) {
    action_delete_tickets_internal(items, selected, true);
}
