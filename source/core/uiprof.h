#pragma once

#include <3ds.h>

#include "appinfo.h"

// Where the interface's time goes (DEBUG builds; "SITE PROF <ms>"). Only the main thread adds; the parts nest, so they
// do not add up to the frame.
typedef enum {
    UIPROF_UPDATE,   // ui_update without the drawing.
    UIPROF_BEGIN,    // Waiting for the GPU and the screen (part of the next).
    UIPROF_SUBMIT,   // Handing the frame to the GPU.
    UIPROF_TOP,
    UIPROF_BOTTOM,
    UIPROF_QUAD,     // Counted only: timing each would cost as much as the quad.
    UIPROF_DRAW,     // Counted only: draw calls.
    UIPROF_LAYOUT,   // Measuring and breaking text.
    UIPROF_TEXT,     // Drawing text, its layout included.
    UIPROF_FIT,      // Text cut to a width, drawing included.
    UIPROF_VISIBLE,  // The list's visible items.
    UIPROF_WIFI,     // Asking for the Wi-Fi's state.
    UIPROF_STORAGE,  // Asking for the free space.
    UIPROF_PRESS,    // Counted only: new presses.
    UIPROF_BACK,     // The title bar's arrow and the hint bar's help.
    UIPROF_VIEW,     // The view's update.
    UIPROF_DIR,      // Files: is the folder still there?
    UIPROF_NAME,     // Files: the title. Titles: grouping.
    UIPROF_LOADED,   // Titles: how many have loaded.
    UIPROF_COUNT
} uiprof_part;

#if NSA_DEBUG
extern u32 uiprof_ticks[UIPROF_COUNT];
extern u32 uiprof_calls[UIPROF_COUNT];
#define UIPROF_START(name) u64 name = svcGetSystemTick()
#define UIPROF_STOP(name, part) (uiprof_ticks[part] += (u32) (svcGetSystemTick() - (name)), uiprof_calls[part]++)
#define UIPROF_HIT(part) (uiprof_calls[part]++)
#else
#define UIPROF_START(name) ((void) 0)
#define UIPROF_STOP(name, part) ((void) 0)
#define UIPROF_HIT(part) ((void) 0)
#endif

// A frame drawn in full: the CPU time it took.
void uiprof_frame(u32 ticks);

// Counts for ms and writes the report.
void uiprof_measure(u32 ms, char* out, size_t size);
