#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <3ds.h>

#include "resources.h"
#include "section.h"
#include "action/action.h"
#include "task/uitask.h"
#include "../core/uiprof.h"
#include "../core/core.h"
#include "launch3dsx.h"
#include "thumbs.h"
#include "viewers.h"
#include "../core/data/smdh.h"
#include "settings.h"
#include "transfer.h"
#include "foldersize.h"

// Files: rows or a grid, with an icon by kind (a CIA shows its title's icon), the path in
// the title bar and tools for the view, the clipboard, filter and sort, search and the
// current folder's actions. A folder opens; a file opens a sheet of actions.

typedef enum {
    SORT_NAME,
    SORT_SIZE,
    SORT_KIND
} files_sort;

#define FILES_DIR_FRAMES 30

typedef struct {
    populate_files_data populateData;
    ui_view* view;

    bool populated;

    FS_ArchiveID archiveId;
    FS_Path archivePath;
    FS_Archive archive;

    bool showHidden;
    bool showDirectories;
    bool showFiles;
    bool showCias;
    bool showTickets;
    files_sort sort;
    bool sortReverse;   // The sort turned round (choosing the same sort again).

    // When the list was last sorted (the populate task adds items as it goes).
    u32 sortedCount;
    bool sortedFinished;

    char currDir[FILE_PATH_MAX];
    char title[64];

    // The folder just left by going up: selected once the parent is listed.
    char reselect[FILE_PATH_MAX];

    // What the action sheet is for.
    linked_list* actionItems;
    list_item* actionSelected;
    // The folder's actions are open: the top screen shows the folder.
    bool folderSheet;

    // Selection mode (Y or the check tool): A or a tap ticks items (file_info.marked), X acts on all the ticked ones.
    bool selecting;
    char selectTitle[64];
    // The names an action on the selection works on, taken when it starts (the action lists the folder on a thread
    // of its own, after the marks are gone): `selectCount` strings one after another, each ended by '\0'.
    char* selectNames;
    u32 selectCount;

    // Picking a picture for another screen (files_pick_picture): A on a picture hands its path to `pick` and closes.
    void (*pick)(void* data, const char* path);
    void* pickData;
    u32 dirFrame;   // Updates since the folder was last seen to be there.
    bool pickClose;   // Picked: closes on the next update (the list is not touched while it handles a press).
} files_data;

#define ROW_HEIGHT 34
#define BASE_NAME "<current directory>"

static bool files_is_base(list_item* item) {
    return strncmp(item->name, BASE_NAME, LIST_ITEM_NAME_MAX) == 0 || strncmp(item->name, "<current file>", LIST_ITEM_NAME_MAX) == 0;
}

static bool files_is_dir(file_info* info) {
    return (info->attributes & FS_ATTRIBUTE_DIRECTORY) != 0;
}

static bool files_filter(void* data, const char* name, u32 attributes) {
    files_data* listData = (files_data*) data;

    if((attributes & FS_ATTRIBUTE_HIDDEN) != 0 && !listData->showHidden) {
        return false;
    }

    if((attributes & FS_ATTRIBUTE_DIRECTORY) != 0) {
        return listData->showDirectories;
    } else {
        if((fs_filter_cias(NULL, name, attributes) && !listData->showCias) || (fs_filter_tickets(NULL, name, attributes) && !listData->showTickets)) {
            return false;
        }

        return listData->showFiles;
    }
}

// The current folder's item stays first in the list for its actions, but is not shown.
static bool files_visible(void* data, list_item* item) {
    return !files_is_base(item);
}

static list_item* files_base(linked_list* items) {
    list_item* first = (list_item*) linked_list_get(items, 0);
    return first != NULL && files_is_base(first) ? first : NULL;
}

static const char* files_archive_name(FS_ArchiveID id) {
    switch(id) {
        case ARCHIVE_SDMC: return "SD";
        case ARCHIVE_NAND_CTR_FS: return "CTR NAND";
        case ARCHIVE_NAND_TWL_FS: return "TWL NAND";
        case ARCHIVE_TWL_PHOTO: return "TWL Photo";
        case ARCHIVE_TWL_SOUND: return "TWL Sound";
        case ARCHIVE_USER_SAVEDATA:
        case ARCHIVE_SYSTEM_SAVEDATA: return _("Save data");
        default: return _("Extra data");
    }
}

// "SD /3ds/NSA/", or only the last folder when the whole path does not fit.
static void files_update_title(files_data* data) {
    const char* archive = files_archive_name(data->archiveId);
    snprintf(data->title, sizeof(data->title), "%s %s", archive, data->currDir);
    if(widget_text_width(data->title, WIDGET_TEXT_SCALE) <= 170) {
        return;
    }

    char name[FILE_NAME_MAX] = {'\0'};
    char dir[FILE_PATH_MAX];
    string_copy(dir, data->currDir, sizeof(dir));
    size_t len = strlen(dir);
    if(len > 1 && dir[len - 1] == '/') {
        dir[len - 1] = '\0';
    }

    string_get_path_file(name, dir, sizeof(name));
    snprintf(data->title, sizeof(data->title), "%s .../%s/", archive, name);
}

static void files_navigate(files_data* listData, linked_list* items, const char* path);
static void files_select_from_sheet(void* data);

// ---- items ----

typedef enum {
    KIND_DIR,
    KIND_CIA,
    KIND_TICKET,
    KIND_FILE
} files_kind;

static files_kind files_kind_of(file_info* info) {
    return files_is_dir(info) ? KIND_DIR : info->isCia ? KIND_CIA : info->isTicket ? KIND_TICKET : KIND_FILE;
}


// What a file is by its extension: its icon and the name shown for its type.
typedef enum {
    TYPE_GENERIC,
    TYPE_TEXT,
    TYPE_CODE,
    TYPE_DATA,
    TYPE_IMAGE,
    TYPE_AUDIO,
    TYPE_VIDEO,
    TYPE_ARCHIVE,
    TYPE_PROGRAM,
    TYPE_ROM,
    TYPE_SAVE,
    TYPE_BINARY,
    TYPE_PDF
} files_type;

static files_type files_type_of(file_info* info) {
    const char* n = info->name;
    if(viewers_has_ext(n, "png jpg jpeg bmp gif tga mpo psd webp")) return TYPE_IMAGE;
    if(viewers_has_ext(n, "mp3 wav flac ogg oga bcstm bcwav bfstm m4a aac opus wma mid midi")) return TYPE_AUDIO;
    if(viewers_has_ext(n, "mp4 avi mkv mov wmv webm")) return TYPE_VIDEO;
    if(viewers_has_ext(n, "zip 7z rar gz tar bz2 xz")) return TYPE_ARCHIVE;
    if(viewers_has_ext(n, "3dsx elf")) return TYPE_PROGRAM;
    if(viewers_has_ext(n, "nds dsi gba gb gbc nes sfc smc gen md pce n64 z64 v64 3ds cci")) return TYPE_ROM;
    if(viewers_has_ext(n, "sav srm dsv eep fla mpk")) return TYPE_SAVE;
    if(viewers_has_ext(n, "pdf")) return TYPE_PDF;
    if(viewers_has_ext(n, "c h cpp hpp py lua sh js css html htm xml bat cmake")) return TYPE_CODE;
    if(viewers_has_ext(n, "ini cfg conf json yml yaml toml properties inf csv tsv")) return TYPE_DATA;
    if(viewers_has_ext(n, "txt md log nfo rtf srt") || viewers_kind_of(n) == VIEWER_TEXT) return TYPE_TEXT;
    if(viewers_has_ext(n, "firm bin cdc dat img nand")) return TYPE_BINARY;
    return TYPE_GENERIC;
}

static u32 files_type_icon(files_type type) {
    switch(type) {
        case TYPE_TEXT: return ICON_FILE_TEXT;
        case TYPE_CODE: return ICON_FILE_CODE;
        case TYPE_DATA: return ICON_FILE_SETTINGS;
        case TYPE_IMAGE: return ICON_PHOTO;
        case TYPE_AUDIO: return ICON_MUSIC;
        case TYPE_VIDEO: return ICON_MOVIE;
        case TYPE_ARCHIVE: return ICON_FILE_ZIP;
        case TYPE_PROGRAM: return ICON_APPS;
        case TYPE_ROM: return ICON_DEVICE_GAMEPAD_2;
        case TYPE_SAVE: return ICON_DEVICE_FLOPPY;
        case TYPE_BINARY: return ICON_CPU;
        case TYPE_PDF: return ICON_FILE_TYPE_PDF;
        default: return ICON_FILE;
    }
}

static const char* files_type_label(files_type type) {
    switch(type) {
        case TYPE_TEXT: return _("Text");
        case TYPE_CODE: return _("Code");
        case TYPE_DATA: return _("Data");
        case TYPE_IMAGE: return _("Picture");
        case TYPE_AUDIO: return _("Sound");
        case TYPE_VIDEO: return _("Video");
        case TYPE_ARCHIVE: return _("Compressed");
        case TYPE_PROGRAM: return _("Program");
        case TYPE_ROM: return _("Game ROM");
        case TYPE_SAVE: return _("Save file");
        case TYPE_BINARY: return _("Binary");
        case TYPE_PDF: return _("PDF");
        default: return _("File");
    }
}

// Folders the console and its tools make: their own icon.
static u32 files_folder_icon(const char* name) {
    static const struct { const char* names; u32 icon; } table[] = {
            {"3ds", ICON_APPS},
            {"nsa|fbi", ICON_3DS},
            {"cias", ICON_PACKAGE},
            {"roms|_nds|_gba|retroarch", ICON_DEVICE_GAMEPAD_2},
            {"dcim|photos", ICON_PHOTO},
            {"music", ICON_MUSIC},
            {"luma|boot9strap|gm9", ICON_CPU},
            {"saves", ICON_DEVICE_FLOPPY},
            {"themes|splashes", ICON_PALETTE},
            {"config", ICON_SETTINGS},
            {"nintendo 3ds|private", ICON_SHIELD_LOCK}
    };

    size_t len = strlen(name);
    for(u32 i = 0; i < sizeof(table) / sizeof(*table); i++) {
        const char* p = table[i].names;
        while(*p != '\0') {
            size_t n = strcspn(p, "|");
            if(n == len && strncasecmp(p, name, n) == 0) {
                return table[i].icon;
            }

            p += n;
            if(*p == '|') {
                p++;
            }
        }
    }

    return ICON_FOLDER;
}

// The item's own picture (a CIA's icon, a picture's or a .3dsx's preview), or 0 when it has none (yet).
static u32 files_texture(file_info* info) {
    files_kind kind = files_kind_of(info);
    if(kind == KIND_CIA && info->ciaInfo.loaded && info->ciaInfo.hasMeta && info->ciaInfo.meta.texture != 0) {
        return info->ciaInfo.meta.texture;
    }

    if(kind == KIND_FILE && (viewers_kind_of(info->name) == VIEWER_IMAGE || files_type_of(info) == TYPE_PROGRAM)) {
        return thumbs_get(info->archive, info->path, info->size, NULL);
    }

    return 0;
}

static u32 files_kind_icon(file_info* info) {
    switch(files_kind_of(info)) {
        case KIND_DIR: return files_folder_icon(info->name);
        case KIND_CIA: return ICON_PACKAGE;
        case KIND_TICKET: return ICON_TICKET;
        default: return files_type_icon(files_type_of(info));
    }
}

static void files_draw_icon(file_info* info, float x, float y, float size) {
    const theme_current* t = theme();
    u32 texture = files_texture(info);
    if(texture != 0) {
        screen_draw_texture(texture, x, y, size, size);
        return;
    }

    bool file = files_kind_of(info) == KIND_FILE;
    u32 back = file ? t->palette->background : t->accentSoft;
    u32 ink = file ? t->palette->textMuted : t->accent;
    screen_fill_round_rect(x, y, size, size, size / 6, back);
    screen_draw_icon(files_kind_icon(info), x + size * 0.2f, y + size * 0.2f, size * 0.6f, ink);
}

// The row's second line: what it is and how big (a folder, once it was counted: Calculate size).
static void files_subtitle(char* out, size_t size, file_info* info, u32 archiveId) {
    char bytes[32];
    ui_format_size(bytes, sizeof(bytes), info->size);
    u64 folderBytes = 0;
    u32 folderFiles = 0;
    switch(files_kind_of(info)) {
        case KIND_DIR:
            if(foldersize_cached(archiveId, info->path, &folderBytes, &folderFiles, NULL)) {
                ui_format_size(bytes, sizeof(bytes), folderBytes);
                char files[48];
                snprintf(files, sizeof(files), folderFiles == 1 ? _("%lu file") : _("%lu files"), folderFiles);
                snprintf(out, size, "%s   %s   %s", _("Folder"), bytes, files);
            } else {
                snprintf(out, size, "%s", _("Folder"));
            }
            break;
        case KIND_CIA:
            if(info->ciaInfo.loaded && info->ciaInfo.hasMeta) {
                snprintf(out, size, "%s   %s", info->ciaInfo.meta.shortDescription, bytes);
            } else {
                snprintf(out, size, "CIA   %s", bytes);
            }
            break;
        case KIND_TICKET:
            snprintf(out, size, "%s   %s", _("Ticket"), bytes);
            break;
        default:
            snprintf(out, size, "%s   %s", files_type_label(files_type_of(info)), bytes);
            break;
    }
}

// Selection mode's box at the end of a row: ticked (filled, with a check) or empty.
static void files_draw_checkbox(float x, float y, float size, bool marked, bool selected) {
    const theme_current* t = theme();
    if(marked) {
        screen_fill_round_rect(x, y, size, size, size / 4, selected ? t->onAccent : t->accent);
        screen_draw_icon(ICON_CHECK, x + 2, y + 2, size - 4, selected ? t->accent : t->onAccent);
    } else {
        screen_frame_round_rect(x, y, size, size, size / 4, 1.5f, selected ? t->onAccent : t->palette->textMuted, selected ? t->accent : t->palette->surface);
    }
}

static void files_draw_row(void* data, list_item* item, float x, float y, float width, float height, bool selected) {
    const theme_current* t = theme();
    file_info* info = (file_info*) item->data;
    bool selecting = data != NULL && ((files_data*) data)->selecting;
    // The folder's own actions are open: no item is what they are for.
    if(data != NULL && ((files_data*) data)->folderSheet && ui_top() != ((files_data*) data)->view) {
        selected = false;
    }

    // A ticked row keeps a soft wash of the accent when the focus is elsewhere.
    u32 fill = selected ? t->accent : selecting && info->marked ? t->accentSoft : t->palette->surface;
    u32 edge = selected ? t->accent : selecting && info->marked ? t->accent : t->palette->border;
    u32 ink = selected ? t->onAccent : t->palette->text;
    u32 muted = selected ? THEME_ALPHA(t->onAccent, 0xC0) : t->palette->textMuted;
    screen_frame_round_rect(x, y, width, height, t->def->radiusSmall, t->def->border, edge, fill);

    float icon = height - 8;
    files_draw_icon(info, x + 4, y + 4, icon);

    float tx = x + 4 + icon + 8;
    float right = x + width - 8;
    if(selecting) {
        files_draw_checkbox(right - 16, y + (height - 16) / 2, 16, info->marked, selected);
        right -= 22;
    } else if(files_is_dir(info)) {
        screen_draw_icon(ICON_CHEVRON_RIGHT, right - 14, y + (height - 14) / 2, 14, muted);
        right -= 18;
    }

    widget_text_fit(item->name, tx, y + 3, WIDGET_TEXT_SCALE, ink, right - tx);

    char subtitle[LIST_ITEM_NAME_MAX];
    files_subtitle(subtitle, sizeof(subtitle), info, data != NULL ? ((files_data*) data)->archiveId : ARCHIVE_SDMC);
    widget_text_fit(subtitle, tx, y + height - 3 - widget_text_height(WIDGET_SMALL_SCALE), WIDGET_SMALL_SCALE, muted, right - tx);
}

// `text` up to `len` bytes, back to the start of a UTF-8 character.
static size_t files_utf8_cut(const char* text, size_t len) {
    while(len > 0 && (text[len] & 0xC0) == 0x80) {
        len--;
    }

    return len;
}

// A tile's name, centred in `width` on one or two lines; what does not fit ends in "...".
static void files_draw_tile_name(const char* name, float x, float y, float width, u32 lines, u32 color) {
    // Never more than fits by far: measuring a long name for each letter taken off is slow, with a screen full of them.
    char text[64];
    size_t max = (size_t) (width * lines / 2);
    if(max > sizeof(text) - 1) {
        max = sizeof(text) - 1;
    }

    size_t len = strlen(name);
    if(len > max) {
        len = files_utf8_cut(name, max);
    }

    memcpy(text, name, len);
    text[len] = '\0';

    const char* rest = text;
    if(lines > 1 && widget_text_width(text, WIDGET_SMALL_SCALE) > width) {
        // The first line takes as many whole characters as fit.
        char line[64];
        size_t cut = len;
        do {
            cut = files_utf8_cut(text, cut - 1);
            memcpy(line, text, cut);
            line[cut] = '\0';
        } while(cut > 1 && widget_text_width(line, WIDGET_SMALL_SCALE) > width);

        widget_text_centered(line, x, x + width, y, WIDGET_SMALL_SCALE, color);
        rest = text + cut;
        y += widget_text_height(WIDGET_SMALL_SCALE);
    }

    float w = widget_text_width(rest, WIDGET_SMALL_SCALE);
    widget_text_fit(rest, w < width ? x + (width - w) / 2 : x, y, WIDGET_SMALL_SCALE, color, width);
}

// A tile: the item's picture or its kind's icon, and its name under it (none in the smallest tiles, two lines in the
// largest). The top screen has the whole name of the selected one.
static void files_draw_tile(void* data, list_item* item, float x, float y, float size, bool selected) {
    const theme_current* t = theme();
    files_data* listData = (files_data*) data;
    file_info* info = (file_info*) item->data;
    bool selecting = listData != NULL && listData->selecting;
    // The folder's own actions are open: no item is what they are for.
    if(listData != NULL && listData->folderSheet && ui_top() != listData->view) {
        selected = false;
    }

    // On whole pixels: icons and previews are textures.
    x = floorf(x + 0.5f);
    y = floorf(y + 0.5f);
    size = floorf(size + 0.5f);

    widget_tile_frame(x, y, size, selected);
    if(selecting && info->marked && !selected) {
        screen_frame_round_rect(x, y, size, size, t->def->radius, t->def->border, t->accent, t->accentSoft);
    }

    u32 lines = size < 50 ? 0 : size < 80 ? 1 : 2;
    float nameH = lines * widget_text_height(WIDGET_SMALL_SCALE);
    float room = floorf(size - nameH - (lines > 0 ? 5 : 6));   // For the picture, 3 px from the top.
    u32 texture = files_texture(info);
    if(texture != 0) {
        screen_draw_texture(texture, x + floorf((size - room) / 2), y + 3, room, room);
    } else {
        // At 32 px (its own size), sharp.
        u32 ink = files_kind_of(info) == KIND_FILE ? t->palette->textMuted : t->accent;
        screen_draw_icon(files_kind_icon(info), x + floorf((size - 32) / 2), y + 3 + floorf((room - 32) / 2), 32, ink);
    }

    if(lines > 0) {
        files_draw_tile_name(item->name, x + 3, y + size - nameH - 1, size - 6, lines, t->palette->text);
    }

    if(selecting) {
        files_draw_checkbox(x + size - 17, y + 3, 14, info->marked, false);
    }
}

// ---- top screen: the selected file, or the current folder ----

// The card on top: icon, name, two muted lines and a badge.
static void files_draw_card(file_info* info, const char* name, const char* line1, const char* line2, const char* badge,
                            float x, float y, float w, float h) {
    const theme_current* t = theme();
    widget_card(x, y, w, h);

    // In 3D the icon stands a little in front of its card.
    float icon = 56;
    float cardDepth = screen_get_depth();
    screen_set_depth(cardDepth + 1);
    files_draw_icon(info, x + 10, y + (h - icon) / 2, icon);
    screen_set_depth(cardDepth);

    float badgeW = widget_text_width(badge, WIDGET_SMALL_SCALE) + 12;
    widget_badge(x + w - 10 - badgeW, y + 10, badge, t->accentSoft, t->accent);

    float tx = x + 10 + icon + 12;
    float right = x + w - 10;
    widget_text_fit(name, tx, y + 10, WIDGET_TITLE_SCALE, t->palette->text, right - badgeW - 8 - tx);
    float lineY = y + 14 + widget_text_height(WIDGET_TITLE_SCALE);
    widget_text_fit(line1, tx, lineY, WIDGET_TEXT_SCALE, t->palette->textMuted, right - tx);
    widget_text_fit(line2, tx, lineY + widget_text_height(WIDGET_TEXT_SCALE), WIDGET_SMALL_SCALE, t->palette->textMuted, right - tx);
}

static void files_draw_folder(files_data* data, linked_list* items, list_item* base, float x, float y, float w, float h) {
    u32 counts[4] = {0, 0, 0, 0};
    u32 hidden = 0;

    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        if(files_is_base(item)) {
            continue;
        }

        file_info* info = (file_info*) item->data;
        counts[files_kind_of(info)]++;
        if(info->attributes & FS_ATTRIBUTE_HIDDEN) {
            hidden++;
        }
    }

    file_info* info = (file_info*) base->data;
    char name[FILE_NAME_MAX];
    if(strcmp(data->currDir, "/") == 0) {
        snprintf(name, sizeof(name), "%s", files_archive_name(data->archiveId));
    } else {
        snprintf(name, sizeof(name), "%s", info->name);
    }

    char clipboard[FILE_NAME_MAX] = {'\0'};
    if(clipboard_has_contents() && clipboard_get_name_count() > 1) {
        snprintf(clipboard, sizeof(clipboard), i18n_translate_text("%lu items"), clipboard_get_name_count());
    } else if(clipboard_has_contents() && clipboard_get_name_count() == 1) {
        string_copy(clipboard, clipboard_get_name(0), sizeof(clipboard));
    } else if(clipboard_has_contents()) {
        string_get_path_file(clipboard, clipboard_get_path(), sizeof(clipboard));
    }

    files_draw_card(info, name, data->currDir, "", _("Folder"), x, y, w, 76);

    char values[6][FILE_NAME_MAX];
    snprintf(values[0], sizeof(values[0]), "%lu", counts[KIND_DIR]);
    snprintf(values[1], sizeof(values[1]), "%lu", counts[KIND_FILE]);
    snprintf(values[2], sizeof(values[2]), "%lu", counts[KIND_CIA]);
    snprintf(values[3], sizeof(values[3]), "%lu", counts[KIND_TICKET]);
    snprintf(values[4], sizeof(values[4]), "%lu", hidden);
    snprintf(values[5], sizeof(values[5]), "%s", clipboard[0] != '\0' ? clipboard : _("Empty"));
    const char* labels[6] = {_("Folders"), _("Files"), "CIA", _("Tickets"), _("Hidden"), _("Clipboard")};

    float gap = 6;
    float cellW = (w - 2 * gap) / 3;
    for(u32 i = 0; i < 6; i++) {
        widget_cell(x + (i % 3) * (cellW + gap), y + 76 + 8 + (i / 3) * (34 + gap), cellW, labels[i], values[i]);
    }
}

// When the file on the SD card was last changed ("28/10/26 21:40"), or "" when it is not known:
// the file system keeps it, libctru reads it through the sdmc: device. Remembered for the file shown.
static void files_modified_text(file_info* info, bool onSd, char* out, size_t size) {
    static char cachedPath[FILE_PATH_MAX];
    static u64 cachedTime = 0;
    static bool cachedKnown = false;

    out[0] = '\0';
    if(!onSd) {
        return;
    }

    if(strncmp(cachedPath, info->path, FILE_PATH_MAX) != 0) {
        char full[FILE_PATH_MAX + 8];
        snprintf(full, sizeof(full), "sdmc:%s", info->path);
        cachedTime = 0;
        cachedKnown = R_SUCCEEDED(archive_getmtime(full, &cachedTime)) && cachedTime > 0;
        string_copy(cachedPath, info->path, FILE_PATH_MAX);
    }

    if(cachedKnown) {
        time_t when = (time_t) cachedTime;
        struct tm* t = gmtime(&when);
        datefmt_date_time(out, size, t);
    }
}

static void files_draw_file(file_info* info, const char* name, float x, float y, float w, float h, bool onSd) {
    char modified[32];
    files_modified_text(info, onSd, modified, sizeof(modified));
    char size[32];
    ui_format_size(size, sizeof(size), info->size);

    float gap = 6;
    float cellW = (w - 2 * gap) / 3;
    float row1 = y + 76 + 8;
    float row2 = row1 + 34 + gap;

    if(files_kind_of(info) == KIND_CIA && info->ciaInfo.loaded) {
        cia_info* cia = &info->ciaInfo;
        const char* title = cia->hasMeta ? cia->meta.shortDescription : name;
        const char* publisher = cia->hasMeta ? cia->meta.publisher : "";
        files_draw_card(info, title, name, publisher, "CIA", x, y, w, 76);

        char id[32];
        char version[32];
        char installed[32];
        char region[64];
        snprintf(id, sizeof(id), "%016llX", cia->titleId);
        snprintf(version, sizeof(version), "%d.%d.%d (%hu)", (cia->version >> 10) & 0x3F, (cia->version >> 4) & 0x3F, cia->version & 0xF, cia->version);
        ui_format_size(installed, sizeof(installed), cia->installedSize);
        if(cia->hasMeta) {
            smdh_region_to_string(region, cia->meta.region, sizeof(region));
        } else {
            snprintf(region, sizeof(region), "%s", _("Unknown"));
        }

        float idW = cellW * 1.4f;
        float smallW = (w - idW - 2 * gap) / 2;
        widget_cell(x, row1, idW, _("Title ID"), id);
        widget_cell(x + idW + gap, row1, smallW, _("Version"), version);
        widget_cell(x + idW + gap + smallW + gap, row1, smallW, _("Region"), region);
        // File size and what it takes once installed, in one cell.
        char sizes[80];
        snprintf(sizes, sizeof(sizes), "%s / %s", size, installed);
        widget_cell(x, row2, 2 * cellW + gap, _("File / installed size"), sizes);
        widget_cell(x + 2 * (cellW + gap), row2, cellW, modified[0] != '\0' ? _("Modified") : _("Type"), modified[0] != '\0' ? modified : "CIA");
        return;
    }

    bool ticket = files_kind_of(info) == KIND_TICKET;
    const char* typeName = ticket ? _("Ticket") : files_type_label(files_type_of(info));
    thumbs_info program = {{0}, {0}};
    if(files_type_of(info) == TYPE_PROGRAM && thumbs_get(info->archive, info->path, info->size, &program) != 0 && program.title[0] != '\0') {
        files_draw_card(info, program.title, name, program.publisher, typeName, x, y, w, 76);
    } else {
        files_draw_card(info, name, info->path, "", typeName, x, y, w, 76);
    }

    widget_cell(x, row1, cellW, _("Size"), size);
    widget_cell(x + cellW + gap, row1, cellW, _("Type"), typeName);
    widget_cell(x + 2 * (cellW + gap), row1, cellW, _("Hidden file"), (info->attributes & FS_ATTRIBUTE_HIDDEN) ? _("Yes") : _("No"));
    float modifiedX = x;
    if(ticket && info->ticketInfo.loaded) {
        char id[32];
        snprintf(id, sizeof(id), "%016llX", info->ticketInfo.titleId);
        widget_cell(x, row2, cellW * 1.4f, _("Title ID"), id);
        modifiedX = x + cellW * 1.4f + gap;
    }

    if(modified[0] != '\0') {
        widget_cell(modifiedX, row2, ticket && info->ticketInfo.loaded ? w - (modifiedX - x) : cellW * 1.4f, _("Modified"), modified);
    }
}

// The medium the archive lives on, or false for save and extra data.
static bool files_storage_media(FS_ArchiveID id, FS_SystemMediaType* media) {
    switch(id) {
        case ARCHIVE_SDMC: *media = SYSTEM_MEDIATYPE_SD; return true;
        case ARCHIVE_NAND_CTR_FS: *media = SYSTEM_MEDIATYPE_CTR_NAND; return true;
        case ARCHIVE_NAND_TWL_FS: *media = SYSTEM_MEDIATYPE_TWL_NAND; return true;
        case ARCHIVE_TWL_PHOTO: *media = SYSTEM_MEDIATYPE_TWL_PHOTO; return true;
        default: return false;
    }
}

// A bar along the bottom of the top screen: how full the medium is.
static void files_draw_storage(files_data* data, float x, float y, float w) {
    FS_SystemMediaType media;
    if(files_storage_media(data->archiveId, &media)) {
        widget_storage(media, x, y, w);
    }
}

// How many items are ticked, how many of them are folders, and the size of the ticked files.
static u32 files_marked_count(linked_list* items, u32* dirs, u64* bytes) {
    u32 count = 0;
    if(dirs != NULL) {
        *dirs = 0;
    }

    if(bytes != NULL) {
        *bytes = 0;
    }

    if(items == NULL) {
        return 0;
    }

    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        file_info* info = (file_info*) item->data;
        if(files_is_base(item) || info == NULL || !info->marked) {
            continue;
        }

        count++;
        if(files_is_dir(info)) {
            if(dirs != NULL) {
                (*dirs)++;
            }
        } else if(bytes != NULL) {
            *bytes += info->size;
        }
    }

    return count;
}

// Selection mode: what is ticked, instead of the item with the focus.
static void files_draw_selection(files_data* data, float x, float y, float w) {
    const theme_current* t = theme();
    u32 dirs = 0;
    u64 bytes = 0;
    u32 count = files_marked_count(data->actionItems, &dirs, &bytes);

    widget_card(x, y, w, 76);
    float icon = 56;
    screen_fill_round_rect(x + 10, y + 10, icon, icon, t->def->radius, t->accentSoft);
    screen_draw_icon(ICON_SQUARE_CHECK, x + 24, y + 24, 28, t->accent);

    char title[64];
    snprintf(title, sizeof(title), i18n_translate_text("%lu selected"), count);
    float tx = x + 10 + icon + 12;
    widget_text_fit(title, tx, y + 10, WIDGET_TITLE_SCALE, t->palette->text, x + w - 10 - tx);
    widget_text_fit(data->currDir, tx, y + 14 + widget_text_height(WIDGET_TITLE_SCALE), WIDGET_TEXT_SCALE, t->palette->textMuted, x + w - 10 - tx);

    char values[3][32];
    snprintf(values[0], sizeof(values[0]), "%lu", dirs);
    snprintf(values[1], sizeof(values[1]), "%lu", count - dirs);
    ui_format_size(values[2], sizeof(values[2]), bytes);
    const char* labels[3] = {_("Folders"), _("Files"), _("Size")};

    float gap = 6;
    float cellW = (w - 2 * gap) / 3;
    for(u32 i = 0; i < 3; i++) {
        widget_cell(x + i * (cellW + gap), y + 76 + 8, cellW, labels[i], values[i]);
    }

    screen_draw_text_wrap(_(" ticks or unticks an item,  ticks all or none,  acts on the ticked ones and  leaves. A ticked folder counts with everything in it."),
                          x + 2, y + 76 + 8 + 34 + 12, WIDGET_SMALL_SCALE + 0.04f, t->palette->textMuted, x + w - 2);
}

static void files_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2, list_item* selected) {
    files_data* listData = (files_data*) data;
    files_draw_storage(listData, x1 + 12, y2 - 26, x2 - x1 - 24);

    float x = x1 + 10;
    float y = y1 + 10;
    float w = x2 - x1 - 20;
    float h = y2 - y1 - 20;

    if(listData->selecting) {
        files_draw_selection(listData, x, y, w);
        return;
    }

    // With nothing selected (an empty folder) or the folder's actions open, the folder itself.
    bool folder = listData->folderSheet && ui_top() != listData->view;
    if(folder || selected == NULL || selected->data == NULL) {
        list_item* base = listData->actionItems != NULL ? files_base(listData->actionItems) : NULL;
        if(base != NULL) {
            files_draw_folder(listData, listData->actionItems, base, x, y, w, h);
        }

        return;
    }

    file_info* info = (file_info*) selected->data;
    if(files_is_dir(info)) {
        files_draw_card(info, selected->name, info->path, "", _("Folder"), x, y, w, 76);
    } else {
        files_draw_file(info, selected->name, x, y, w, h, listData->archiveId == ARCHIVE_SDMC);
    }
}

// ---- actions ----

static void files_run(files_data* data, void (*action)(linked_list*, list_item*)) {
    action(data->actionItems, data->actionSelected);
}

static void files_run_filtered(files_data* data, void (*action)(linked_list*, list_item*, bool (*)(void*, const char*, u32), void*)) {
    action(data->actionItems, data->actionSelected, files_filter, data);
}

static void files_copy_item(files_data* data, bool contentsOnly) {
    file_info* info = (file_info*) data->actionSelected->data;

    Result res = 0;
    if(R_SUCCEEDED(res = clipboard_set_contents(data->archive, info->path, contentsOnly))) {
        prompt_display_notify(_("Copied"), contentsOnly ? _("The folder's contents are in the clipboard.") : files_is_dir(info) ? _("The folder is in the clipboard.") : _("The file is in the clipboard."),
                              COLOR_TEXT, info, task_draw_file_info, NULL);
    } else {
        error_display_res(info, task_draw_file_info, res, "Failed to copy to clipboard.");
    }
}

static void files_install_cia(void* data) { files_run(data, action_install_cia); }
static void files_install_cia_delete(void* data) { files_run(data, action_install_cia_delete); }
static void files_install_ticket(void* data) { files_run(data, action_install_ticket); }
static void files_install_ticket_delete(void* data) { files_run(data, action_install_ticket_delete); }
static void files_delete_file(void* data) { files_run(data, action_delete_file); }
static void files_rename(void* data) { files_run(data, action_rename); }
static void files_paste(void* data) {
    files_data* listData = (files_data*) data;
    action_paste_contents_in(listData->actionItems, listData->actionSelected, listData->archiveId);
}

static void files_new_folder(void* data) { files_run(data, action_new_folder); }
static void files_delete_dir(void* data) { files_run(data, action_delete_dir); }
static void files_delete_contents(void* data) { files_run(data, action_delete_dir_contents); }
static void files_delete_cias(void* data) { files_run(data, action_delete_dir_cias); }
static void files_delete_tickets(void* data) { files_run(data, action_delete_dir_tickets); }
static void files_install_cias(void* data) { files_run_filtered(data, action_install_cias); }
static void files_install_cias_delete(void* data) { files_run_filtered(data, action_install_cias_delete); }
static void files_install_tickets(void* data) { files_run_filtered(data, action_install_tickets); }
static void files_install_tickets_delete(void* data) { files_run_filtered(data, action_install_tickets_delete); }
static void files_cut(void* data) {
    files_data* listData = (files_data*) data;
    file_info* info = (file_info*) listData->actionSelected->data;

    Result res = 0;
    if(R_SUCCEEDED(res = clipboard_set_cut(listData->archive, listData->archiveId, info->path))) {
        prompt_display_notify(_("Cut"), files_is_dir(info) ? _("The folder will be moved when you paste it.") : _("The file will be moved when you paste it."),
                              COLOR_TEXT, info, task_draw_file_info, NULL);
    } else {
        error_display_res(info, task_draw_file_info, res, "Failed to copy to clipboard.");
    }
}

static void files_copy(void* data) { files_copy_item(data, false); }
static void files_copy_contents(void* data) { files_copy_item(data, true); }
static void files_send(void* data) {
    file_info* info = (file_info*) ((files_data*) data)->actionSelected->data;
    transfer_send_file(info->archive, info->path, info->name, info->size, ((files_data*) data)->archiveId == ARCHIVE_SDMC ? info->path : NULL);
}

static void files_send_dir(void* data) {
    file_info* info = (file_info*) ((files_data*) data)->actionSelected->data;
    transfer_send_folder(info->archive, info->path, info->name, ((files_data*) data)->archiveId == ARCHIVE_SDMC ? info->path : NULL);
}

static void files_open_text(void* data) {
    file_info* info = (file_info*) ((files_data*) data)->actionSelected->data;
    textview_open(info->archive, info->path, info->name, false);
}

// The pictures of the folder (in the list's order) with `selected` among them; opens the viewer.
static void files_open_media_in(files_data* data, linked_list* items, list_item* selected, viewer_kind kind) {
    u32 total = linked_list_size(items);
    const char** paths = (const char**) calloc(total > 0 ? total : 1, sizeof(char*));
    if(paths == NULL) {
        error_display(NULL, NULL, "Failed to allocate picture viewer data.");
        return;
    }

    u32 count = 0;
    u32 index = 0;
    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        if(files_is_base(item) || item->data == NULL) {
            continue;
        }

        file_info* info = (file_info*) item->data;
        if(!files_is_dir(info) && viewers_kind_of(info->name) == kind) {
            if(item == selected) {
                index = count;
            }

            paths[count++] = info->path;
        }
    }

    if(kind == VIEWER_AUDIO) {
        audioview_open(((file_info*) selected->data)->archive, paths, count, index);
    } else {
        imageview_open(((file_info*) selected->data)->archive, paths, count, index);
    }

    free(paths);
}

static void files_open_image(void* data) {
    files_data* listData = (files_data*) data;
    files_open_media_in(listData, listData->actionItems, listData->actionSelected, VIEWER_IMAGE);
}

static void files_open_audio(void* data) {
    files_data* listData = (files_data*) data;
    files_open_media_in(listData, listData->actionItems, listData->actionSelected, VIEWER_AUDIO);
}

static void files_launch_response(ui_view* view, void* data, u32 response) {
    char* path = (char*) data;
    if(response == PROMPT_YES) {
        Result res = launch3dsx_start(path);
        if(R_FAILED(res)) {
            error_display_res(NULL, NULL, res, "Failed to start the program.");
        }
    }

    free(path);
}

// Starts the selected .3dsx (its own confirmation first: NSA closes).
static void files_launch(void* data) {
    files_data* listData = (files_data*) data;
    file_info* info = (file_info*) listData->actionSelected->data;

    char why[200];
    if(!launch3dsx_available(why, sizeof(why))) {
        prompt_display_notify("Failure", why, COLOR_TEXT, info, task_draw_file_info, NULL);
        return;
    }

    char* path = strdup(info->path);
    if(path == NULL) {
        error_display(NULL, NULL, "Failed to allocate program data.");
        return;
    }

    prompt_display_yes_no("Confirmation", "Start this program? NSA closes first.", COLOR_TEXT, path, NULL, files_launch_response);
}

// The selected .3dsx as a title of its own in the HOME Menu (homeiconview.c).
static void files_home_icon(void* data) {
    files_data* listData = (files_data*) data;
    homeicon_open(((file_info*) listData->actionSelected->data)->path);
}

// The selected .nds as an icon in the HOME Menu that starts it with nds-bootstrap (ndsfwdview.c).
static void files_nds_home(void* data) {
    files_data* listData = (files_data*) data;
    ndsfwd_open(((file_info*) listData->actionSelected->data)->path);
}

static void files_refresh(void* data) {
    foldersize_forget_all();
    ((files_data*) data)->populated = false;
}

static void files_extract(files_data* data, bool intoFolder) {
    file_info* info = (file_info*) data->actionSelected->data;
    action_extract_archive(info->path, intoFolder, files_refresh, data);
}

static void files_extract_folder(void* data) { files_extract((files_data*) data, true); }
static void files_view_archive(void* data) {
    files_data* listData = (files_data*) data;
    archiveview_open(((file_info*) listData->actionSelected->data)->path, files_refresh, listData);
}
static void files_extract_here(void* data) { files_extract((files_data*) data, false); }
static void files_player(void* data) { audioview_resume(); }

// The last part of a folder's path ("/3ds/NSA/" -> "NSA"), or "/" for the root.
static void files_dir_name(const char* path, char* out, size_t size) {
    size_t len = strlen(path);
    while(len > 1 && path[len - 1] == '/') {
        len--;
    }

    size_t start = len;
    while(start > 0 && path[start - 1] != '/') {
        start--;
    }

    if(len <= 1 || start >= len) {
        string_copy(out, "/", size);
        return;
    }

    size_t n = len - start < size - 1 ? len - start : size - 1;
    memcpy(out, path + start, n);
    out[n] = 0;
}

// Counts what the folder holds (the one the sheet is for: an item of the list, or the folder shown).
static void files_folder_size(void* data) {
    files_data* listData = (files_data*) data;
    file_info* info = (file_info*) listData->actionSelected->data;
    char name[FILE_NAME_MAX];
    files_dir_name(info->path, name, sizeof(name));
    if(strcmp(name, "/") == 0) {
        string_copy(name, files_archive_name(listData->archiveId), sizeof(name));
    }

    foldersize_open(info->archive, listData->archiveId, info->path, name);
}

static void files_file_actions_open(files_data* data, linked_list* items, list_item* selected) {
    file_info* info = (file_info*) selected->data;
    data->actionItems = items;
    data->actionSelected = selected;

    sheet_action actions[SHEET_ACTIONS_MAX];
    u32 count = 0;

    if(files_type_of(info) == TYPE_PROGRAM && data->archiveId == ARCHIVE_SDMC && viewers_has_ext(info->name, "3dsx")) {
        actions[count++] = (sheet_action) {ICON_PLAYER_PLAY, _("Run program"), false, files_launch};
        actions[count++] = (sheet_action) {ICON_APPS, _("Install in the HOME Menu"), false, files_home_icon};
    }

    if(data->archiveId == ARCHIVE_SDMC && viewers_has_ext(info->name, "nds")) {
        actions[count++] = (sheet_action) {ICON_APPS, _("Install in the HOME Menu"), false, files_nds_home};
    }

    viewer_kind viewer = viewers_kind_of(info->name);
    if(viewer == VIEWER_IMAGE) {
        actions[count++] = (sheet_action) {ICON_PHOTO, _("View picture"), false, files_open_image};
    }

    if(viewer == VIEWER_AUDIO) {
        actions[count++] = (sheet_action) {ICON_MUSIC, _("Play"), false, files_open_audio};
    }

    if(viewer == VIEWER_TEXT) {
        actions[count++] = (sheet_action) {ICON_FILE_TEXT, _("Open text"), false, files_open_text};
    } else if(viewer == VIEWER_NONE && files_type_of(info) == TYPE_GENERIC && !info->isCia && !info->isTicket) {
        // Only for what could still be text (no known extension, like README): never on pictures,
        // programs, ROMs, archives and the rest.
        actions[count++] = (sheet_action) {ICON_FILE_TEXT, _("Open as text"), false, files_open_text};
    }

    if(info->isCia) {
        actions[count++] = (sheet_action) {ICON_DOWNLOAD, _("Install"), false, files_install_cia};
        actions[count++] = (sheet_action) {ICON_DOWNLOAD, _("Install and delete"), false, files_install_cia_delete};
    }

    if(data->archiveId == ARCHIVE_SDMC && viewers_has_ext(info->name, "zip 7z")) {
        actions[count++] = (sheet_action) {ICON_FILE_ZIP, _("View contents"), false, files_view_archive};
        actions[count++] = (sheet_action) {ICON_FILE_ZIP, _("Extract to a folder"), false, files_extract_folder};
        actions[count++] = (sheet_action) {ICON_FILE_ZIP, _("Extract here"), false, files_extract_here};
    }

    if(info->isTicket) {
        actions[count++] = (sheet_action) {ICON_TICKET, _("Install ticket"), false, files_install_ticket};
        actions[count++] = (sheet_action) {ICON_TICKET, _("Install and delete ticket"), false, files_install_ticket_delete};
    }

    actions[count++] = (sheet_action) {ICON_3DS, _("Send to another 3DS"), false, files_send};
    actions[count++] = (sheet_action) {ICON_COPY, _("Copy"), false, files_copy};
    actions[count++] = (sheet_action) {ICON_SCISSORS, _("Cut (move)"), false, files_cut};
    actions[count++] = (sheet_action) {ICON_PENCIL, _("Rename"), false, files_rename};
    actions[count++] = (sheet_action) {ICON_SQUARE_CHECK, _("Select several"), false, files_select_from_sheet};
    actions[count++] = (sheet_action) {ICON_TRASH, _("Delete"), true, files_delete_file};

    u32 icon = info->isCia ? ICON_PACKAGE : info->isTicket ? ICON_TICKET : files_type_icon(files_type_of(info));
    sheet_display_list_for(_("File"), info->name, icon, actions, count, data);
}

static void files_open_dir(void* data) {
    files_data* listData = (files_data*) data;
    files_navigate(listData, listData->actionItems, ((file_info*) listData->actionSelected->data)->path);
}

// A folder in the list (not the current one): what can be done without
// listing it. Its contents' actions are in its own ⋯ once opened.
static void files_dir_actions_open(files_data* data, linked_list* items, list_item* selected) {
    data->actionItems = items;
    data->actionSelected = selected;

    sheet_action actions[] = {
            {ICON_FOLDER, _("Open"), false, files_open_dir},
            {ICON_3DS, _("Send to another 3DS"), false, files_send_dir},
            {ICON_COPY, _("Copy folder"), false, files_copy},
            {ICON_COPY, _("Copy contents"), false, files_copy_contents},
            {ICON_SCISSORS, _("Cut folder (move)"), false, files_cut},
            {ICON_PENCIL, _("Rename folder"), false, files_rename},
            {ICON_DATABASE, _("Calculate size"), false, files_folder_size},
            {ICON_SQUARE_CHECK, _("Select several"), false, files_select_from_sheet},
            {ICON_TRASH, _("Delete contents"), true, files_delete_contents},
            {ICON_TRASH_X, _("Delete folder"), true, files_delete_dir}
    };

    const char* name = ((file_info*) selected->data)->name;
    sheet_display_list_for(_("Folder"), name, files_folder_icon(name), actions, sizeof(actions) / sizeof(*actions), data);
}

static void files_folder_actions_open(files_data* data, linked_list* items) {
    list_item* base = files_base(items);
    if(base == NULL) {
        return;
    }

    data->actionItems = items;
    data->actionSelected = base;
    data->folderSheet = true;

    bool cias = false;
    bool tickets = false;
    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        file_info* info = (file_info*) ((list_item*) linked_list_iter_next(&iter))->data;
        cias = cias || info->isCia;
        tickets = tickets || info->isTicket;
    }

    bool root = strcmp(data->currDir, "/") == 0;

    sheet_action actions[SHEET_ACTIONS_MAX];
    u32 count = 0;

    // The audio player, left playing in the background.
    if(audioview_background(NULL, 0)) {
        actions[count++] = (sheet_action) {ICON_PLAYER_PLAY, _("Back to the player"), false, files_player};
    }

    if(cias) {
        actions[count++] = (sheet_action) {ICON_DOWNLOAD, _("Install all CIAs"), false, files_install_cias};
        actions[count++] = (sheet_action) {ICON_DOWNLOAD, _("Install and delete all CIAs"), false, files_install_cias_delete};
    }

    if(tickets) {
        actions[count++] = (sheet_action) {ICON_TICKET, _("Install all tickets"), false, files_install_tickets};
        actions[count++] = (sheet_action) {ICON_TICKET, _("Install and delete all tickets"), false, files_install_tickets_delete};
    }

    actions[count++] = (sheet_action) {ICON_FOLDER_PLUS, _("New folder"), false, files_new_folder};
    if(clipboard_has_contents()) {
        actions[count++] = (sheet_action) {ICON_CLIPBOARD, _("Paste here"), false, files_paste};
    }

    actions[count++] = (sheet_action) {ICON_COPY, _("Copy contents"), false, files_copy_contents};
    if(!root) {
        actions[count++] = (sheet_action) {ICON_3DS, _("Send to another 3DS"), false, files_send_dir};
        actions[count++] = (sheet_action) {ICON_COPY, _("Copy folder"), false, files_copy};
        actions[count++] = (sheet_action) {ICON_SCISSORS, _("Cut folder (move)"), false, files_cut};
        actions[count++] = (sheet_action) {ICON_PENCIL, _("Rename folder"), false, files_rename};
    }

    actions[count++] = (sheet_action) {ICON_DATABASE, _("Calculate size"), false, files_folder_size};
    actions[count++] = (sheet_action) {ICON_REFRESH, _("Refresh"), false, files_refresh};

    if(cias) {
        actions[count++] = (sheet_action) {ICON_TRASH, _("Delete all CIAs"), true, files_delete_cias};
    }

    if(tickets) {
        actions[count++] = (sheet_action) {ICON_TRASH, _("Delete all tickets"), true, files_delete_tickets};
    }

    // No "Delete folder" or "Delete contents" here: people pressed X for the folder with the focus and lost the one they were
    // in (#82). Both are in a folder's own sheet (a hold on it), in the folder that holds it.

    // Not an item of the list but the folder it shows: the header says so, with the folder's whole path, in a colour of
    // its own (an item's sheet has a plain header), and the list behind it shows no item selected.
    char name[FILE_PATH_MAX];
    string_copy(name, data->currDir, sizeof(name));
    size_t len = strlen(name);
    if(len > 1 && name[len - 1] == '/') {
        name[len - 1] = '\0';
    }

    if(root) {
        string_copy(name, data->archiveId == ARCHIVE_SDMC ? _("Root of the SD card") : _("Root"), sizeof(name));
    }

    sheet_display_list_for(_("The folder you are in"), name, ICON_FOLDER_OPEN, actions, count, data);
    sheet_set_tinted();
}

// ---- selection mode: tick several items, then copy, cut, install or delete them together ----

static void files_mark_all(linked_list* items, bool marked) {
    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        if(!files_is_base(item) && item->data != NULL) {
            ((file_info*) item->data)->marked = marked;
        }
    }
}

static void files_select_start(files_data* data, list_item* mark) {
    data->selecting = true;
    if(mark != NULL && mark->data != NULL && !files_is_base(mark)) {
        ((file_info*) mark->data)->marked = true;
    }
}

static void files_select_end(files_data* data) {
    data->selecting = false;
    if(data->actionItems != NULL) {
        files_mark_all(data->actionItems, false);
    }
}

// The ticked items' names, for an action that lists the folder afterwards (files_names_filter).
static bool files_take_names(files_data* data) {
    free(data->selectNames);
    data->selectNames = NULL;
    data->selectCount = 0;

    size_t size = 0;
    linked_list_iter iter;
    linked_list_iterate(data->actionItems, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        file_info* info = (file_info*) item->data;
        if(!files_is_base(item) && info != NULL && info->marked) {
            size += strlen(info->name) + 1;
        }
    }

    if(size == 0 || (data->selectNames = (char*) malloc(size)) == NULL) {
        return false;
    }

    char* p = data->selectNames;
    linked_list_iterate(data->actionItems, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        file_info* info = (file_info*) item->data;
        if(!files_is_base(item) && info != NULL && info->marked) {
            size_t len = strlen(info->name) + 1;
            memcpy(p, info->name, len);
            p += len;
            data->selectCount++;
        }
    }

    return true;
}

static bool files_names_filter(void* data, const char* name, u32 attributes) {
    files_data* listData = (files_data*) data;
    const char* p = listData->selectNames;
    for(u32 i = 0; i < listData->selectCount; i++) {
        if(strcmp(p, name) == 0) {
            return true;
        }

        p += strlen(p) + 1;
    }

    return false;
}

static void files_select_to_clipboard(files_data* data, bool cut) {
    if(!files_take_names(data)) {
        return;
    }

    Result res = clipboard_set_names(data->archive, data->archiveId, data->currDir, data->selectNames, data->selectCount, cut);
    if(R_FAILED(res)) {
        error_display_res(NULL, NULL, res, "Failed to copy to clipboard.");
        return;
    }

    char text[128];
    snprintf(text, sizeof(text), i18n_translate_text(cut ? "%lu items will be moved when you paste them." : "%lu items are in the clipboard."), data->selectCount);
    files_select_end(data);
    prompt_display_notify(cut ? _("Cut") : _("Copied"), text, COLOR_TEXT, NULL, NULL, NULL);
}

static void files_select_copy(void* data) { files_select_to_clipboard((files_data*) data, false); }
static void files_select_cut(void* data) { files_select_to_clipboard((files_data*) data, true); }

// An action on the ticked items of the folder: it lists the folder itself, keeping only their names.
static void files_select_run(files_data* data, void (*action)(linked_list*, list_item*, bool (*)(void*, const char*, u32), void*)) {
    list_item* base = files_base(data->actionItems);
    if(base == NULL || !files_take_names(data)) {
        return;
    }

    files_select_end(data);
    action(data->actionItems, base, files_names_filter, data);
}

static void files_install_selected(linked_list* items, list_item* base, bool (*filter)(void*, const char*, u32), void* filterData) {
    action_install_cias_selected(items, base, filter, filterData, false);
}

static void files_install_selected_delete(linked_list* items, list_item* base, bool (*filter)(void*, const char*, u32), void* filterData) {
    action_install_cias_selected(items, base, filter, filterData, true);
}

// The ticked items to another console. The marks stay, so backing out of the list of consoles loses nothing.
static void files_select_send(void* data) {
    files_data* listData = (files_data*) data;
    if(!files_take_names(listData)) {
        return;
    }

    // Only one: it goes as itself (a CIA can then be installed on arrival).
    if(listData->selectCount == 1) {
        linked_list_iter iter;
        linked_list_iterate(listData->actionItems, &iter);
        while(linked_list_iter_has_next(&iter)) {
            list_item* item = (list_item*) linked_list_iter_next(&iter);
            file_info* info = (file_info*) item->data;
            if(!files_is_base(item) && info != NULL && info->marked) {
                listData->actionSelected = item;
                if(files_is_dir(info)) {
                    files_send_dir(data);
                } else {
                    files_send(data);
                }

                return;
            }
        }

        return;
    }

    // Several: a folder called as this one, with only them in it.
    char name[FILE_NAME_MAX] = {'\0'};
    string_get_path_file(name, listData->currDir, sizeof(name));
    size_t len = strlen(name);
    while(len > 0 && name[len - 1] == '/') {
        name[--len] = '\0';
    }

    bool root = strcmp(listData->currDir, "/") == 0;
    transfer_send_selection(listData->archive, listData->currDir, root || len == 0 ? "Files" : name,
                            listData->archiveId == ARCHIVE_SDMC && !root ? listData->currDir : NULL, files_names_filter, listData);
}

static void files_select_delete(void* data) { files_select_run((files_data*) data, action_delete_selected); }
static void files_select_install(void* data) { files_select_run((files_data*) data, files_install_selected); }
static void files_select_install_delete(void* data) { files_select_run((files_data*) data, files_install_selected_delete); }
static void files_select_all(void* data) { files_mark_all(((files_data*) data)->actionItems, true); }
static void files_select_none(void* data) { files_mark_all(((files_data*) data)->actionItems, false); }

static void files_selection_actions_open(files_data* data, linked_list* items) {
    data->actionItems = items;

    bool cias = false;
    linked_list_iter iter;
    linked_list_iterate(items, &iter);
    while(linked_list_iter_has_next(&iter)) {
        list_item* item = (list_item*) linked_list_iter_next(&iter);
        file_info* info = (file_info*) item->data;
        cias = cias || (!files_is_base(item) && info != NULL && info->marked && info->isCia);
    }

    u32 count = files_marked_count(items, NULL, NULL);

    sheet_action actions[SHEET_ACTIONS_MAX];
    u32 actionCount = 0;
    if(count > 0) {
        if(cias) {
            actions[actionCount++] = (sheet_action) {ICON_DOWNLOAD, _("Install the selected CIAs"), false, files_select_install};
            actions[actionCount++] = (sheet_action) {ICON_DOWNLOAD, _("Install and delete the selected CIAs"), false, files_select_install_delete};
        }

        actions[actionCount++] = (sheet_action) {ICON_COPY, _("Copy"), false, files_select_copy};
        actions[actionCount++] = (sheet_action) {ICON_SCISSORS, _("Cut (move)"), false, files_select_cut};
        actions[actionCount++] = (sheet_action) {ICON_3DS, _("Send to another 3DS"), false, files_select_send};
    }

    actions[actionCount++] = (sheet_action) {ICON_SQUARE_CHECK, _("Select all"), false, files_select_all};
    if(count > 0) {
        actions[actionCount++] = (sheet_action) {ICON_SQUARE, _("Select none"), false, files_select_none};
        actions[actionCount++] = (sheet_action) {ICON_TRASH, _("Delete"), true, files_select_delete};
    }

    char title[48];
    snprintf(title, sizeof(title), i18n_translate_text("%lu selected"), count);
    sheet_display_list_for(_("The ticked items"), title, ICON_SQUARE_CHECK, actions, actionCount, data);
}

// From a file's or folder's own actions: selection mode, with that item ticked.
static void files_select_from_sheet(void* data) {
    files_data* listData = (files_data*) data;
    files_select_start(listData, listData->actionSelected);
}

// ---- tools: clipboard, filter and sort, search, folder actions ----

static bool files_select_active(ui_view* view, void* data) {
    return ((files_data*) data)->selecting;
}

static void files_select_press(ui_view* view, void* data) {
    files_data* listData = (files_data*) data;
    if(listData->selecting) {
        files_select_end(listData);
    } else {
        files_select_start(listData, NULL);
    }
}

static bool files_clipboard_active(ui_view* view, void* data) {
    return clipboard_has_contents();
}

static linked_list* files_items(files_data* data) {
    return data->actionItems;
}

static void files_clipboard_press(ui_view* view, void* data) {
    files_data* listData = (files_data*) data;
    list_item* base = files_base(files_items(listData));
    if(!clipboard_has_contents() || base == NULL) {
        prompt_display_notify(_("Clipboard"), _("The clipboard is empty. Copy or cut a file or folder from its actions first."), COLOR_TEXT, NULL, NULL, NULL);
        return;
    }

    listData->actionSelected = base;
    files_paste(listData);
}

static bool files_filter_active(ui_view* view, void* data) {
    files_data* listData = (files_data*) data;
    return listData->showHidden || !listData->showDirectories || !listData->showFiles || !listData->showCias || !listData->showTickets;
}

static bool files_popover_is_on(void* data, u32 group, u32 option) {
    files_data* listData = (files_data*) data;
    if(group == 0) {
        bool* flags[5] = {&listData->showDirectories, &listData->showFiles, &listData->showCias, &listData->showTickets, &listData->showHidden};
        return *flags[option];
    }

    return listData->sort == (files_sort) option;
}

// What the screen shows is kept in the settings, for the next time.
static void files_store(files_data* data) {
    files_settings* saved = &settings_get()->files;
    saved->directories = data->showDirectories;
    saved->files = data->showFiles;
    saved->cias = data->showCias;
    saved->tickets = data->showTickets;
    saved->hidden = data->showHidden;
    saved->sort = (u32) data->sort;
    saved->sortReverse = data->sortReverse;
    saved->grid = data->view != NULL && list_get_mode(data->view) == LIST_MODE_GRID;
    settings_save();
}

// The grid / rows mode is kept in the settings.
static void files_view_changed(void* data) {
    files_store((files_data*) data);
}

// SELECT: the rows, then the grid in each of its sizes, smallest first, and the rows again (Y, which switches them in
// the other lists, ticks items here).
static void files_next_view(ui_view* view) {
    u32* tile = &settings_get()->files.tile;
    if(list_get_mode(view) == LIST_MODE_ROWS) {
        *tile = LIST_TILE_LEVELS - 1;   // The next one is the smallest.
        list_next_tile_size(view);
    } else if(*tile == LIST_TILE_LEVELS - 1) {
        list_toggle_mode(view);
    } else {
        list_next_tile_size(view);
    }
}

static void files_popover_select(void* data, u32 group, u32 option) {
    files_data* listData = (files_data*) data;
    if(group == 0) {
        bool* flags[5] = {&listData->showDirectories, &listData->showFiles, &listData->showCias, &listData->showTickets, &listData->showHidden};
        *flags[option] = !*flags[option];
        listData->populated = false;
    } else {
        // Sorting needs no new listing.
        listData->sortReverse = listData->sort == (files_sort) option ? !listData->sortReverse : false;
        listData->sort = (files_sort) option;
        listData->sortedCount = 0;
        listData->sortedFinished = false;
    }

    files_store(listData);
}

static bool files_popover_is_reversed(void* data, u32 group, u32 option) {
    files_data* listData = (files_data*) data;
    return group == 1 && listData->sort == (files_sort) option && listData->sortReverse;
}

static void files_filter_open(ui_view* view, void* data) {
    popover_def def = {
            .groupCount = 2,
            .groups = {
                    {_("Show"), true, 5, {_("Folders"), _("Files"), "CIA", _("Tickets"), _("Hidden")}, {ICON_FOLDER, ICON_FILE, ICON_PACKAGE, ICON_TICKET, ICON_EYE_OFF}},
                    {_("Sort by"), false, 3, {_("Name"), _("Size"), _("Type")}, {ICON_ABC, ICON_DATABASE, ICON_APPS}, true, true}
            },
            .isOn = files_popover_is_on,
            .select = files_popover_select,
            .isReversed = files_popover_is_reversed
    };

    popover_display(&def, data);
}

static void files_folder_press(ui_view* view, void* data) {
    files_data* listData = (files_data*) data;
    files_folder_actions_open(listData, files_items(listData));
}

// ---- sorting: folders first, then by name, size or kind ----

static int files_compare(void* data, const void* p1, const void* p2) {
    files_data* listData = (files_data*) data;
    list_item* item1 = (list_item*) p1;
    list_item* item2 = (list_item*) p2;

    bool base1 = files_is_base(item1);
    bool base2 = files_is_base(item2);
    if(base1 != base2) {
        return base1 ? -1 : 1;
    }

    file_info* f1 = (file_info*) item1->data;
    file_info* f2 = (file_info*) item2->data;
    files_kind k1 = files_kind_of(f1);
    files_kind k2 = files_kind_of(f2);
    if((k1 == KIND_DIR) != (k2 == KIND_DIR)) {
        return k1 == KIND_DIR ? -1 : 1;
    }

    // Folders stay first either way; only the chosen sort turns round, the name breaks ties A to Z.
    int dir = listData->sortReverse ? -1 : 1;
    if(listData->sort == SORT_KIND && k1 != k2) {
        return dir * (k1 < k2 ? -1 : 1);
    }

    if(listData->sort == SORT_SIZE && k1 != KIND_DIR && f1->size != f2->size) {
        return dir * (f1->size > f2->size ? -1 : 1);
    }

    int byName = strncasecmp(f1->name, f2->name, FILE_NAME_MAX);
    return listData->sort == SORT_NAME ? dir * byName : byName;
}

static void files_sort_items(files_data* data, linked_list* items) {
    u32 count = linked_list_size(items);
    bool finished = data->populateData.finished;
    if(!finished || (count == data->sortedCount && finished == data->sortedFinished)) {
        return;
    }

    data->sortedCount = count;
    data->sortedFinished = finished;
    linked_list_sort(items, data, files_compare);
}

// ---- the list ----

// A long hold on an item: its actions, a folder's too.
static void files_long_press(ui_view* view, void* data, linked_list* items, list_item* item) {
    files_data* listData = (files_data*) data;
    if(item->data == NULL) {
        return;
    }

    // Selecting, a hold acts on the ticked items (this one ticked too).
    if(listData->selecting) {
        ((file_info*) item->data)->marked = true;
        files_selection_actions_open(listData, items);
        return;
    }

    if(files_is_dir((file_info*) item->data)) {
        files_dir_actions_open(listData, items, item);
    } else {
        files_file_actions_open(listData, items, item);
    }
}

static void files_repopulate(files_data* listData, linked_list* items) {
    if(!listData->populateData.finished) {
        task_stop_populate(listData->populateData.cancelEvent, &listData->populateData.finished);
    }

    listData->populateData.items = items;
    listData->populateData.archive = listData->archive;
    string_copy(listData->populateData.path, listData->currDir, FILE_PATH_MAX);

    Result res = task_populate_files(&listData->populateData);
    if(R_FAILED(res)) {
        error_display_res(NULL, NULL, res, "Failed to initiate file list population.");
    }

    listData->populated = true;
    listData->sortedCount = 0;
    listData->sortedFinished = false;
}

static void files_navigate(files_data* listData, linked_list* items, const char* path) {
    // Ticks belong to one folder.
    listData->selecting = false;
    string_copy(listData->currDir, path, FILE_PATH_MAX);
    list_set_search(listData->view, "");

    listData->populated = false;
}

static void files_free_data(files_data* data) {
    if(!data->populateData.finished) {
        task_stop_populate(data->populateData.cancelEvent, &data->populateData.finished);
    }

    if(data->archive != 0) {
        fs_close_archive(data->archive);
        data->archive = 0;
    }

    if(data->archivePath.data != NULL) {
        free((void*) data->archivePath.data);
        data->archivePath.data = NULL;
    }

    free(data->selectNames);
    free(data);
}

static void files_close(ui_view* view, files_data* listData, linked_list* items) {
    ui_pop();

    files_free_data(listData);

    task_clear_files(items);
    list_destroy(view);
}

static void files_update(ui_view* view, void* data, linked_list* items, list_item* selected, bool selectedTouched) {
    files_data* listData = (files_data*) data;
    listData->actionItems = items;
    listData->folderSheet = false;

    if(listData->populated) {
        // Detect whether the current directory was renamed by an action.
        list_item* currDirItem = linked_list_get(items, 0);
        if(currDirItem != NULL && strncmp(listData->currDir, ((file_info*) currDirItem->data)->path, FILE_PATH_MAX) != 0) {
            string_copy(listData->currDir, ((file_info*) currDirItem->data)->path, FILE_PATH_MAX);
        }
    }

    UIPROF_START(dirStart);
    // Looked at now and then: opening the folder took an Old 2DS ~5 ms of every frame.
    bool lookDir = !listData->populated || ++listData->dirFrame >= FILES_DIR_FRAMES;
    if(lookDir) {
        listData->dirFrame = 0;
    }

    while(lookDir && !fs_is_dir(listData->archive, listData->currDir)) {
        char parentDir[FILE_PATH_MAX] = {'\0'};
        string_get_parent_path(parentDir, listData->currDir, FILE_PATH_MAX);

        files_navigate(listData, items, parentDir);
    }

    UIPROF_STOP(dirStart, UIPROF_DIR);
    UIPROF_START(nameStart);
    files_update_title(listData);
    UIPROF_STOP(nameStart, UIPROF_NAME);
    view->name = listData->title;
    if(listData->selecting) {
        snprintf(listData->selectTitle, sizeof(listData->selectTitle), i18n_translate_text("%lu selected"), files_marked_count(items, NULL, NULL));
        view->name = listData->selectTitle;
    }

    view->info = _(" open   hold  actions    folder    up");
    if(listData->pick != NULL) {
        view->name = _("Choose a picture");
        view->info = _(" choose    up");
    } else if(listData->selecting) {
        view->info = _("\uE000 tick   \uE002 actions   \uE003 all   \uE001 done");
    }

    if(listData->pick != NULL && listData->pickClose) {
        files_close(view, listData, items);
        return;
    }

    if(hidKeysDown() & KEY_B) {
        // B first clears a search.
        if(list_clear_search(view)) {
            return;
        }

        // Then leaves selection mode.
        if(listData->selecting) {
            files_select_end(listData);
            return;
        }

        if(strncmp(listData->currDir, "/", FILE_PATH_MAX) == 0) {
            files_close(view, listData, items);
            return;
        } else {
            char parentDir[FILE_PATH_MAX] = {'\0'};
            string_get_parent_path(parentDir, listData->currDir, FILE_PATH_MAX);

            string_copy(listData->reselect, listData->currDir, FILE_PATH_MAX);
            files_navigate(listData, items, parentDir);
        }
    }

    if(hidKeysDown() & KEY_L) {
        files_filter_open(view, listData);
        return;
    }

    if(hidKeysDown() & KEY_SELECT) {
        files_next_view(view);
        return;
    }

    if(hidKeysDown() & KEY_R) {
        list_open_search(view);
        return;
    }

    if(!listData->populated) {
        files_repopulate(listData, items);
    }

    files_sort_items(listData, items);

    // Selected as soon as it is listed, before the rest (and the CIAs' icons) are
    // read; until then the list takes no presses, which would land on the first item.
    if(listData->reselect[0] != '\0' && listData->populated) {
        bool done = listData->populateData.finished;
        linked_list_iter iter;
        linked_list_iterate(items, &iter);
        while(linked_list_iter_has_next(&iter)) {
            list_item* item = (list_item*) linked_list_iter_next(&iter);
            if(!files_is_base(item) && strncmp(((file_info*) item->data)->path, listData->reselect, FILE_PATH_MAX) == 0) {
                list_select(view, item);
                done = true;
                break;
            }
        }

        if(done) {
            listData->reselect[0] = '\0';
        }
    }

    list_hold(view, listData->reselect[0] != '\0');

    if(listData->populateData.finished && R_FAILED(listData->populateData.result)) {
        error_display_res(NULL, NULL, listData->populateData.result, "Failed to populate file list.");

        listData->populateData.result = 0;
    }

    // Picking: only A and B (and the search and filter).
    if(listData->pick != NULL) {
        if(selected != NULL && selected->data != NULL && (selectedTouched || (hidKeysDown() & KEY_A)) && !files_is_base(selected)) {
            file_info* fileInfo = (file_info*) selected->data;
            if(files_is_dir(fileInfo)) {
                files_navigate(listData, items, fileInfo->path);
            } else if(viewers_kind_of(fileInfo->name) == VIEWER_IMAGE) {
                listData->pick(listData->pickData, fileInfo->path);
                listData->pickClose = true;
            }
        }

        return;
    }

    // Y: selection mode, with the item with the focus ticked; inside it, all or none.
    if(hidKeysDown() & KEY_Y) {
        if(!listData->selecting) {
            files_select_start(listData, selected);
        } else {
            u32 total = 0;
            linked_list_iter iter;
            linked_list_iterate(items, &iter);
            while(linked_list_iter_has_next(&iter)) {
                total += files_is_base((list_item*) linked_list_iter_next(&iter)) ? 0 : 1;
            }

            files_mark_all(items, files_marked_count(items, NULL, NULL) < total);
        }

        return;
    }

    if(hidKeysDown() & KEY_X) {
        if(listData->selecting) {
            files_selection_actions_open(listData, items);
        } else {
            files_folder_actions_open(listData, items);
        }

        return;
    }

    if(listData->selecting) {
        if(selected != NULL && selected->data != NULL && selectedTouched && !files_is_base(selected)) {
            file_info* info = (file_info*) selected->data;
            info->marked = !info->marked;
        }

        return;
    }

    if(selected != NULL && selected->data != NULL && selectedTouched) {
        file_info* fileInfo = (file_info*) selected->data;

        viewer_kind viewer = files_is_dir(fileInfo) ? VIEWER_NONE : viewers_kind_of(fileInfo->name);
        if(files_is_dir(fileInfo)) {
            files_navigate(listData, items, fileInfo->path);
        } else if(viewer == VIEWER_IMAGE) {
            files_open_media_in(listData, items, selected, VIEWER_IMAGE);
        } else if(viewer == VIEWER_AUDIO) {
            files_open_media_in(listData, items, selected, VIEWER_AUDIO);
        } else if(viewer == VIEWER_TEXT) {
            textview_open(fileInfo->archive, fileInfo->path, fileInfo->name, false);
        } else {
            files_file_actions_open(listData, items, selected);
        }

        return;
    }
}

static void files_open_at(FS_ArchiveID archiveId, FS_Path archivePath, const char* dir, void (*pick)(void* data, const char* path), void* pickData) {
    files_data* data = (files_data*) calloc(1, sizeof(files_data));
    if(data == NULL) {
        error_display(NULL, NULL, "Failed to allocate files data.");

        return;
    }

    data->populateData.recursive = false;
    data->populateData.includeBase = true;
    data->populateData.meta = true;

    data->populateData.filter = files_filter;
    data->populateData.filterData = data;

    data->populateData.finished = true;

    data->populated = false;

    files_settings* saved = &settings_get()->files;
    data->showHidden = saved->hidden;
    data->showDirectories = saved->directories;
    data->showFiles = saved->files;
    data->showCias = saved->cias;
    data->showTickets = saved->tickets;
    data->sort = saved->sort <= SORT_KIND ? (files_sort) saved->sort : SORT_NAME;
    data->sortReverse = saved->sortReverse;

    data->archiveId = archiveId;
    data->archivePath.type = archivePath.type;
    data->archivePath.size = archivePath.size;
    if(archivePath.data != NULL) {
        data->archivePath.data = calloc(1, data->archivePath.size);
        if(data->archivePath.data == NULL) {
            error_display(NULL, NULL, "Failed to allocate files data.");

            files_free_data(data);
            return;
        }

        memcpy((void*) data->archivePath.data, archivePath.data, data->archivePath.size);
    } else {
        data->archivePath.data = NULL;
    }

    snprintf(data->currDir, FILE_PATH_MAX, "%s", dir != NULL ? dir : "/");
    data->pick = pick;
    data->pickData = pickData;
    files_update_title(data);

    Result res = 0;
    if(R_FAILED(res = fs_open_archive(&data->archive, archiveId, archivePath))) {
        error_display_res(NULL, NULL, res, "Failed to open file listing archive.");

        files_free_data(data);
        return;
    }

    ui_view* view = list_display(data->title, "", data, files_update, files_draw_top);
    if(view == NULL) {
        files_free_data(data);
        return;
    }

    data->view = view;

    list_style style = {
            .rowHeight = ROW_HEIGHT,
            .drawRow = files_draw_row,
            .tileSize = list_tile_size_of(saved->tile),
            .drawTile = files_draw_tile
    };
    list_set_style(view, &style);
    if(saved->grid) {
        list_set_mode(view, LIST_MODE_GRID);
    }

    list_set_filter(view, files_visible);
    if(pick != NULL) {
        list_add_search_tool(view, _("Search files"));
        list_add_view_toggle(view, files_view_changed);
        list_set_tile_level(view, &saved->tile);
        return;
    }

    list_set_long_press(view, files_long_press);

    // Right to left.
    list_add_tool(view, ICON_DOTS, NULL, files_folder_press);
    list_add_search_tool(view, _("Search files"));
    list_add_tool(view, ICON_FILTER, files_filter_active, files_filter_open);
    list_add_tool(view, ICON_CLIPBOARD, files_clipboard_active, files_clipboard_press);
    list_add_tool(view, ICON_SQUARE_CHECK, files_select_active, files_select_press);
    list_add_view_toggle(view, files_view_changed);
    list_set_tile_level(view, &saved->tile);
}

void files_open(FS_ArchiveID archiveId, FS_Path archivePath) {
    files_open_at(archiveId, archivePath, NULL, NULL, NULL);
}

void files_pick_picture(const char* dir, void (*picked)(void* data, const char* path), void* data) {
    files_open_at(ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), dir, picked, data);
}

void files_open_sd() {
    files_open(ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""));
}

void files_open_ctr_nand() {
    files_open(ARCHIVE_NAND_CTR_FS, fsMakePath(PATH_EMPTY, ""));
}

void files_open_twl_nand() {
    files_open(ARCHIVE_NAND_TWL_FS, fsMakePath(PATH_EMPTY, ""));
}

void files_open_twl_photo() {
    files_open(ARCHIVE_TWL_PHOTO, fsMakePath(PATH_EMPTY, ""));
}

void files_open_twl_sound() {
    files_open(ARCHIVE_TWL_SOUND, fsMakePath(PATH_EMPTY, ""));
}
