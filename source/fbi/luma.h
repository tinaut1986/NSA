#pragma once

#include <stdbool.h>

#include <3ds.h>

// Luma3DS as the console runs it (luma.c): where it reads its /luma folder, its version, and updating it.
//
// Luma3DS reads /luma from the SD card when it was started from the SD card's boot.firm (boot9strap tries that one
// first), else from CTRNAND's rw partition (a console started from CTRNAND's own boot.firm, with no boot.firm on the SD
// card). Everything NSA puts in /luma for Luma3DS (the remapping's patches, config.ini's options) goes where it reads.

// 1: Luma3DS reads /luma from the SD card; 0: from CTRNAND; -1: it does not say (not Luma3DS, or a very old one: the
// SD card is used then).
int luma_sd_mode();
// `path` ("/luma/config.ini") where Luma3DS reads it: "sdmc:/luma/config.ini", or "lumarw:/luma/config.ini" (CTRNAND's
// rw partition, mounted by NSA) when it started from CTRNAND. One of 8 buffers used in turn: copy it to keep it.
const char* luma_path(const char* path);
// The version of the Luma3DS that runs; false when it does not say.
bool luma_version(u32* major, u32* minor, u32* build);

// Utilities -> Luma3DS: its version on the right; A looks for the latest release on GitHub and offers to install it.
const char* luma_update_value();
void luma_update_open();
