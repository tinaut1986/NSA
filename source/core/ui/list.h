#pragma once

#define LIST_ITEM_NAME_MAX 512

typedef struct linked_list_s linked_list;
typedef struct ui_view_s ui_view;

typedef struct list_item_s {
    char name[LIST_ITEM_NAME_MAX];
    u32 color;
    void* data;
} list_item;

// The list every collection screen is built on: rows or a grid of tiles,
// D-Pad and touch (one tap opens: the update callback gets selectedTouched),
// optional tool icons in the title bar and a search filter on item names.
ui_view* list_display(const char* name, const char* info, void* data, void (*update)(ui_view* view, void* data, linked_list* items, list_item* selected, bool selectedTouched),
                                                                      void (*drawTop)(ui_view* view, void* data, float x1, float y1, float x2, float y2, list_item* selected));
void list_destroy(ui_view* view);
// What the list `view` shows (selftest.c); false when `view` is not one.
typedef struct ui_description_s ui_description;
bool list_describe(ui_view* view, ui_description* out);

typedef enum {
    LIST_MODE_ROWS,
    LIST_MODE_GRID
} list_mode;

// How items are drawn; NULL callbacks keep the default row (name in its colour).
// A grid needs drawTile.
typedef struct {
    float rowHeight;
    void (*drawRow)(void* data, list_item* item, float x, float y, float width, float height, bool selected);
    float tileSize;
    void (*drawTile)(void* data, list_item* item, float x, float y, float size, bool selected);
} list_style;

void list_set_style(ui_view* view, const list_style* style);
void list_set_mode(ui_view* view, list_mode mode);
// The size of the tiles in a grid: `level` 0 to LIST_TILE_LEVELS - 1 picks one of a few sizes, smallest first.
#define LIST_TILE_LEVELS 4
float list_tile_size_of(u32 level);
void list_set_tile_size(ui_view* view, float size);
list_mode list_get_mode(ui_view* view);

// A tool icon in the title bar, right to left in the order added. `active`
// (may be NULL) highlights it; `press` runs on a tap.
void list_add_tool(ui_view* view, u32 icon, bool (*active)(ui_view* view, void* data), void (*press)(ui_view* view, void* data));

// The title bar with its back arrow (and count) even without tools.
void list_show_title_bar(ui_view* view);

// Hides items for which `visible` returns false (NULL shows all), on top of the search.
void list_set_filter(ui_view* view, bool (*visible)(void* data, list_item* item));

// The search tool: it opens the keyboard with `prompt` (already translated) and shows only what matches what is typed;
// highlighted while there is a search. list_open_search opens it (R), list_clear_search empties it and says whether
// there was one (B clears a search before it goes back).
void list_add_search_tool(ui_view* view, const char* prompt);
void list_open_search(ui_view* view);
bool list_clear_search(ui_view* view);

// The grid and rows tools, which switch the mode; list_toggle_mode switches it too (Y). `changed` (may be NULL) runs
// with the list's data after each switch, to keep the mode in the settings.
void list_add_view_tools(ui_view* view, void (*changed)(void* data));
// The same as one tool, for a title bar with no room for two: highlighted in the grid, each press switches.
void list_add_view_toggle(ui_view* view, void (*changed)(void* data));
// The tile size tool (a zoom icon): each press shows the grid's tiles in the next of the LIST_TILE_LEVELS sizes (and the
// grid, when the rows were showing). `level` is the caller's (kept in its settings); the view tools' `changed` runs after
// it changes. list_next_tile_size does the same (SELECT).
void list_add_tile_tool(ui_view* view, u32* level);
void list_next_tile_size(ui_view* view);
// The level list_next_tile_size changes, for a screen without the tool.
void list_set_tile_level(ui_view* view, u32* level);
void list_toggle_mode(ui_view* view);

// Shows only items whose name contains `text` (case-insensitive); "" for all.
void list_set_search(ui_view* view, const char* text);
const char* list_get_search(ui_view* view);
// Selects an item and scrolls it into view.
void list_select(ui_view* view, list_item* item);
// Whether the selection was chosen (moved to, touched, A, list_select) and so follows its item when the list changes;
// until then it stays on its index (the top), whatever loading and sorting bring there.
bool list_selection_chosen(ui_view* view);
// While held, D-Pad, A and taps on items do nothing (the screen's update still runs):
// for a selection still to come, so a press does not land on the wrong item.
void list_hold(ui_view* view, bool held);
// Rows leave Left and Right to the screen (a value to change) instead of turning a page with them.
void list_set_side_keys(ui_view* view, bool own);
// The list's items (the same the screen's update gets), for a screen that closes from a dialog's answer.
linked_list* list_get_items(ui_view* view);
// While items load (`loading`), the title bar shows how many of `items` are `ready` of how many; once loaded, the count.
// Returns how many are ready (0 once loaded).
u32 list_count_progress(ui_view* view, linked_list* items, bool loading, bool (*ready)(list_item* item));
// While items load, the title bar shows "done/total" instead of the count.
void list_set_progress(ui_view* view, u32 done, u32 total);
// While the list is empty: a turning wheel in the middle with `text` (English, translated when drawn) under it; NULL
// takes it away.
void list_set_busy(ui_view* view, const char* text);
// Items shown after the search filter.
u32 list_visible_count(ui_view* view);

// A long hold on an item (touch, or A) runs `longPress` with it, after a fill
// that grows from where it was pressed. With it set, A acts on release: the
// update callback gets selectedTouched for a short A as for a tap, and should
// not read KEY_A itself.
void list_set_long_press(ui_view* view, void (*longPress)(ui_view* view, void* data, linked_list* items, list_item* item));
