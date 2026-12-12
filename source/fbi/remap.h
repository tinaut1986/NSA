#pragma once

#include <stdbool.h>
#include <stddef.h>

#include <3ds.h>

#include "remapips.h"

// NSA's own button remapping (remapips.h): the patch of the console's HID module on the SD card, and the console side
// around it (which mode the console is in, whether its HID is the one NSA was made for, Rehid's way out). Nothing here
// draws: remapview.c is the screen.

#define REMAP_HID_TITLE_ID 0x0004013000001D02ULL
#include "luma.h"

// In the /luma Luma3DS reads (luma_path: the SD card's, or CTRNAND's when it started from there).
#define REMAP_IPS_PATH luma_path("/luma/sysmodules/0004013000001D02.ips")
#define REMAP_IR_TITLE_ID 0x0004013000003302ULL

typedef enum {
    REMAP_MODE_OFF,     // No remapping: the console's own buttons.
    REMAP_MODE_NSA,     // NSA's patch is on the SD card.
    REMAP_MODE_REHID,   // Rehid's module is on the SD card (it replaces HID: NSA's patch cannot go with it).
    REMAP_MODE_OTHER    // A patch of HID that is not NSA's: NSA leaves it alone.
} remap_mode;

remap_mode remap_get_mode();

// Luma3DS's "Enable loading external FIRMs and modules", which loads the patch: 1 on, 0 off, -1 not found.
int remap_luma_modules();
bool remap_set_luma_modules(bool on);

// Whether the console's HID module is the one NSA's patch is made for (every check reads it from the NAND: a system
// update could change it). `why` gets a reason worth telling (an English literal) when not.
bool remap_hid_supported(const char** why);
// The same for the IR module (ZL, ZR, the C-Stick).
bool remap_ir_supported(const char** why);

// The remapping on the SD card: the patch's when it is on, the one kept aside when it is off, else none. `hookCurrent`
// (may be NULL) is false when the patch was written by an older NSA (saving it again updates it).
Result remap_load(remap_config* config, bool* hookCurrent);
// Writes the patch (turns the remapping on). Takes effect when the console starts again.
Result remap_save(const remap_config* config, const char** why);
// Moves the patch aside: the console's own buttons from the next start.
bool remap_turn_off();
// The patch was written after the console started: it is not in use yet.
bool remap_restart_pending();
// The hooks themselves are new since the console started (NSA's patch put there, or one of an older NSA replaced): a
// game's own remapping waits for the next start too. Only the table changing leaves games working at once.
bool remap_hooks_pending();
// Someone else's patch of the HID module (REMAP_MODE_OTHER) goes to /nsa/remap/other-hid.ips, so NSA's can take its
// place. False when there is none or it could not be moved.
bool remap_set_aside_other();
// When Luma3DS reads /luma from CTRNAND, NSA's own patches left on the SD card (by NSA before 1.1.2) go: Luma3DS never
// loads them. Anything that is not NSA's stays.
void remap_cleanup_unused();
// At NSA's start: remap_verdict's line when NSA's remapping is on but does not run (Luma3DS changed, an option went
// off...), once a console start; NULL when it runs, waits for a restart or is not on.
const char* remap_startup_problem();

// ---- NSA's own title ----

// NSA's screens want the sticks as they are (the stick screen measures them): NSA's title has its own remapping, the
// global one without the sticks' zones and the Circle Pad's mode, rewritten at every save and here (at NSA's start,
// when it changed). The hooks read it when NSA starts, so a new one is used from NSA's next start. Not listed as a game.
void remap_self_sync();
// Whether NSA reads the Circle Pad (or the C-Stick) as the console does, untouched by the remapping: no hook there, or
// it follows NSA's own table. False when the global zones may be applied to what NSA reads.
bool remap_self_sticks_raw(bool cstick);

// ---- diagnostics ----

// Luma3DS's major version, -1 when it does not say.
int remap_luma_major();
// One line (an English literal, for i18n_translate_text) on whether the remapping works now, from the files, Luma3DS
// and what the hooks themselves leave in the shared memory. `wakeIr`: opens ir:rst to see the IR hook (UI thread only).
const char* remap_verdict(bool wakeIr);
// Everything about it as plain English text, for people to send: console, Luma3DS, files, the hooks' own report.
size_t remap_report(char* out, size_t size, bool wakeIr, const char** verdict);
// The report in /nsa/remap-report.txt (with remap_verdict's line in `verdict`); its path ("/nsa/...") or NULL.
const char* remap_report_save(const char** verdict);

// ---- a game's own remapping ----
//
// The same table in /nsa/remap/<title ID>.bin: the hook reads it when that game starts (no restart) and uses it instead
// of the global one. Kept while the remapping is off.

void remap_game_path(u64 titleId, char* out, size_t size);
bool remap_game_exists(u64 titleId);
// None: an empty remapping. A file that is not one: R_APP_BAD_DATA (and an empty remapping).
Result remap_game_load(u64 titleId, remap_config* config);
Result remap_game_save(u64 titleId, const remap_config* config, const char** why);
bool remap_game_delete(u64 titleId);
// The games that have one (up to `max`); how many.
u32 remap_game_list(u64* out, u32 max);

// ---- Rehid ----

// What Rehid's remappings become in NSA's: `out` gets the global one, `report` a list for people (translated) of what
// NSA cannot do (empty when everything came). Games' own remappings come too: with `write`, written as NSA's (only
// counted otherwise, for the report). False when Rehid's global file could not be read (`report` says why).
bool remap_import_rehid(remap_config* out, bool write, char* report, size_t reportSize);
// Rehid's module and its IR patch go (only that patch if it is one Rehid writes); /rehid stays, as a copy.
bool remap_uninstall_rehid();
// Rehid's IR patch left behind once Rehid is gone (one moving to NSA did not take away, 2026-11-28): it goes.
void remap_cleanup_rehid_ir();
// DEBUG (SITE REMAPIR): what remap_uninstall_rehid sees of Rehid's IR patch, deleting nothing.
void remap_describe_rehid_ir(char* out, size_t size);
