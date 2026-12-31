#pragma once

#include <3ds/types.h>

// SITE INSTALLBENCH (DEBUG builds): installs a CIA of the test title (INSTALLBENCH_TITLE, nothing else is taken) to the SD
// card in one of several ways and says how long each part took, to choose how NSA installs (issue #72). The title is
// deleted before and after.
#define INSTALLBENCH_TITLE 0x000400000FF3FF00ULL

typedef struct {
    u32 chunk;      // Bytes read and written at a time.
    s32 priority;   // FSUSER_SetPriority / FSFILE_SetPriority for the read and the install (0: as it is).
    u32 ahead;      // Buffers read ahead by a thread of the app's core; 0 reads and writes in turns.
    s32 core;       // Where the writes run: -1 here, else a core's number (1: the system core, as the screens' installs).
} installbench_options;

bool installbench_run(const char* path, const installbench_options* options, char* out, size_t outSize);
