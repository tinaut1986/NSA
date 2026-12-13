#include <dirent.h>
#include <stdarg.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <3ds.h>
#include <mbedtls/sha256.h>

#include "remap.h"
#include "remaphook.h"
#include "rehid.h"
#include "section.h"
#include "../core/core.h"

// NSA's button remapping on the console (remap.h). Nothing here draws: remapview.c is the screen.

#define REMAP_DIR "sdmc:" APP_DATA_DIR "remap"
#define REMAP_OFF_PATH REMAP_DIR "/off.ips"
#define REMAP_IR_PATH luma_path("/luma/sysmodules/0004013000003302.ips")
#define REMAP_IR_OFF_PATH REMAP_DIR "/off_ir.ips"
// Written when a save puts hooks on the SD card that the console may not be running yet (no NSA patch there before, or
// one of an older NSA): until the next start, games' own files are read by the old hooks, or by none.
#define REMAP_HOOKS_NEW_PATH REMAP_DIR "/hooks-new"
// Written at every save, on the SD card: the dates of CTRNAND's files cannot be read, so this one says whether the
// patches changed since the console started wherever Luma3DS reads them.
#define REMAP_SAVED_PATH REMAP_DIR "/saved"
// Once a console start: NSA's start checked whether the remapping runs (remap_startup_problem).
#define REMAP_CHECKED_PATH REMAP_DIR "/checked"
// A patch of the HID module that was not NSA's, set aside when NSA's took its place (remap_set_aside_other).
#define REMAP_OTHER_PATH REMAP_DIR "/other-hid.ips"
// NSA's patches on the SD card when Luma3DS reads /luma from CTRNAND: from NSA before 1.1.2, never loaded.
#define REMAP_SD_IPS_PATH "sdmc:/luma/sysmodules/0004013000001D02.ips"
#define REMAP_SD_IR_PATH "sdmc:/luma/sysmodules/0004013000003302.ips"
#define REMAP_REPORT_PATH "sdmc:" APP_DATA_DIR "remap-report.txt"
#define REMAP_LUMA_MIN 13   // Luma3DS patches system modules with an .ips from 13.0 (2023) on
#define REMAP_SYSMODULES_DIR luma_path("/luma/sysmodules")
#define REMAP_FILE_MAX 4096

#define COUNT_OF(a) (sizeof(a) / sizeof(*(a)))

// The console's HID module NSA's patch is made for: the SHA-256 of its ExeFS ".code" (as the title ships it, compressed).
// The same on the New 3DS XL and the 2DS the patch was tried on (system 11.17).
static const u8 remap_hid_sha256[32] = {
        0xED, 0x4E, 0x09, 0xCC, 0xB1, 0xBD, 0x50, 0xD0, 0x50, 0xBA, 0xFB, 0xA0, 0x9E, 0x46, 0x1B, 0xC5,
        0x60, 0xCC, 0x74, 0x6D, 0xBD, 0x4A, 0x70, 0xF9, 0x03, 0x40, 0x6C, 0x77, 0x13, 0x91, 0xB4, 0x25,
};

// The console's IR module (ZL, ZR, the C-Stick) NSA's other patch is made for, the same way (identical on both consoles).
static const u8 remap_ir_sha256[32] = {
        0x2A, 0x16, 0xCA, 0xD2, 0x57, 0x42, 0x4A, 0x2E, 0x21, 0x77, 0x7F, 0x3F, 0x80, 0x2B, 0xB5, 0xBC,
        0x87, 0x57, 0xBE, 0x76, 0x83, 0xD9, 0x82, 0x33, 0xAC, 0xAB, 0xE8, 0x1D, 0x0F, 0xC3, 0x46, 0xC2,
};

// The IR patches Rehid writes for itself (/luma/sysmodules/0004013000003302.ips), every version since 2021: only one of
// these goes with Rehid (anything else there is someone else's).
static const u8 remap_rehid_ir_sha256[][32] = {
        {0xF0, 0xAB, 0x2C, 0xB7, 0x57, 0x9C, 0x07, 0x33, 0x19, 0x9C, 0x2A, 0x6B, 0x96, 0xDA, 0x2E, 0xB3,
         0x99, 0xE5, 0xFB, 0x1F, 0x05, 0xDD, 0x22, 0x84, 0x9C, 0xE8, 0x98, 0xB4, 0xB6, 0xE2, 0xA6, 0xF2},
        {0xF1, 0xDC, 0x12, 0x6D, 0xB1, 0x49, 0x21, 0xE3, 0xBF, 0x72, 0x18, 0x31, 0x40, 0x66, 0xAF, 0x4B,
         0xC8, 0x81, 0x97, 0x7B, 0xE2, 0xDC, 0x90, 0x06, 0xA1, 0x75, 0x3C, 0x4F, 0x69, 0x80, 0xD6, 0xA5},
        {0x0D, 0x85, 0xCF, 0x3E, 0x87, 0xF9, 0x4B, 0xC8, 0x3B, 0x07, 0xA1, 0x66, 0xB5, 0x7C, 0x41, 0xFB,
         0x7B, 0x00, 0x6D, 0x70, 0xBD, 0x72, 0x8F, 0xA8, 0x5A, 0xF4, 0x22, 0x04, 0x2D, 0x02, 0xEA, 0xB4},
        {0xC1, 0x38, 0xF1, 0xC1, 0xE4, 0x54, 0x4E, 0xA7, 0x03, 0x3C, 0x17, 0x52, 0xFB, 0x8C, 0xF2, 0x2B,
         0x37, 0x9D, 0x5A, 0xEC, 0xDA, 0x4C, 0xD1, 0xF2, 0xC8, 0x02, 0xB3, 0xE1, 0xA3, 0xD9, 0x09, 0x08},
};

static bool remap_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static u8* remap_read_file(const char* path, size_t max, size_t* size) {
    FILE* f = fopen(path, "rb");
    if(f == NULL) {
        return NULL;
    }

    u8* data = (u8*) malloc(max + 1);
    if(data != NULL) {
        *size = fread(data, 1, max + 1, f);
        if(*size > max || ferror(f)) {
            free(data);
            data = NULL;
        }
    }

    fclose(f);
    return data;
}

// Into place through a file of its own: the old one stays until the new one is whole.
static bool remap_replace(const char* path, const void* data, size_t size) {
    char temp[300];
    snprintf(temp, sizeof(temp), "%s.tmp", path);
    FILE* f = fopen(temp, "wb");
    if(f == NULL) {
        return false;
    }

    bool ok = fwrite(data, 1, size, f) == size;
    ok = fclose(f) == 0 && ok;
    if(!ok) {
        remove(temp);
        return false;
    }

    remove(path);
    if(rename(temp, path) != 0) {
        remove(temp);
        return false;
    }

    return true;
}

// Copies a file whole (NULL data: false).
static bool remap_copy(const char* from, const char* to) {
    size_t size = 0;
    u8* data = remap_read_file(from, REMAP_FILE_MAX * 16, &size);
    if(data == NULL) {
        return false;
    }

    bool ok = remap_replace(to, data, size);
    free(data);
    return ok;
}

// Moves a file, also from CTRNAND to the SD card (rename only works inside one archive). The old one goes only once the
// new one is whole.
static bool remap_move(const char* from, const char* to) {
    remove(to);
    if(rename(from, to) == 0) {
        return true;
    }

    return remap_copy(from, to) && remove(from) == 0;
}

static void remap_mark(const char* path) {
    mkdir("sdmc:" APP_DATA_DIR, 0777);
    mkdir(REMAP_DIR, 0777);
    FILE* f = fopen(path, "wb");
    if(f != NULL) {
        fputc('1', f);
        fclose(f);
    }
}

// Reads one of NSA's patches; false when the file is missing or not NSA's.
static bool remap_read_patch(const char* path, remap_config* config, bool* hookCurrent) {
    size_t size = 0;
    u8* data = remap_read_file(path, REMAP_FILE_MAX, &size);
    if(data == NULL) {
        remap_config_init(config);
        return false;
    }

    bool ok = remap_ips_parse(data, size, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, config, hookCurrent);
    free(data);
    return ok;
}

// Adds the IR module's part of one of NSA's IR patches to `config`; false when missing or not NSA's.
static bool remap_read_ir_patch(const char* path, remap_config* config, bool* hookCurrent) {
    size_t size = 0;
    u8* data = remap_read_file(path, REMAP_FILE_MAX, &size);
    if(data == NULL) {
        return false;
    }

    bool ok = remap_ir_ips_parse(data, size, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE,
                                 REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, config, hookCurrent);
    free(data);
    return ok;
}

static bool remap_is_rehid_ir(const char* path);

typedef enum {
    REMAP_IR_NONE,     // No patch of the IR module.
    REMAP_IR_NSA,      // NSA's.
    REMAP_IR_REHID,    // The one Rehid writes (left behind): NSA may replace it.
    REMAP_IR_OTHER     // Someone else's: NSA leaves it alone.
} remap_ir_state;

static remap_ir_state remap_get_ir_state() {
    if(!remap_exists(REMAP_IR_PATH)) {
        return REMAP_IR_NONE;
    }

    remap_config config;
    remap_config_init(&config);
    if(remap_read_ir_patch(REMAP_IR_PATH, &config, NULL)) {
        return REMAP_IR_NSA;
    }

    return remap_is_rehid_ir(REMAP_IR_PATH) ? REMAP_IR_REHID : REMAP_IR_OTHER;
}

remap_mode remap_get_mode() {
    if(remap_exists(REHID_MODULE_PATH)) {
        return REMAP_MODE_REHID;
    }

    if(!remap_exists(REMAP_IPS_PATH)) {
        return REMAP_MODE_OFF;
    }

    remap_config config;
    return remap_read_patch(REMAP_IPS_PATH, &config, NULL) ? REMAP_MODE_NSA : REMAP_MODE_OTHER;
}

int remap_luma_modules() {
    return rehid_luma_modules();
}

bool remap_set_luma_modules(bool on) {
    return rehid_set_luma_modules(on);
}

// Whether one of the console's modules is the version NSA's patch is made for: the SHA-256 of its ExeFS ".code".
static bool remap_module_supported(u64 titleId, const u8* sha256, const char* unknown, const char* unreadable, const char** why) {
    *why = NULL;

    // The module's code as the title holds it: content 0, ExeFS, ".code" (read whole: ExeFS files take no offsets).
    static const u32 filePath[5] = {0x00000000, 0x00000000, 0x00000002, 0x646F632E, 0x00000065};
    u32 archivePath[4] = {(u32) titleId, (u32) (titleId >> 32), MEDIATYPE_NAND, 0x00000000};

    Handle file = 0;
    if(R_FAILED(FSUSER_OpenFileDirectly(&file, ARCHIVE_SAVEDATA_AND_CONTENT, fs_make_path_binary(archivePath, sizeof(archivePath)),
                                        fs_make_path_binary(filePath, sizeof(filePath)), FS_OPEN_READ, 0))) {
        *why = unreadable;
        return false;
    }

    bool ok = false;
    u64 size = 0;
    if(R_SUCCEEDED(FSFILE_GetSize(file, &size)) && size > 0 && size < 1024 * 1024) {
        u8* code = (u8*) malloc((size_t) size);
        u32 bytesRead = 0;
        if(code != NULL && R_SUCCEEDED(FSFILE_Read(file, &bytesRead, 0, code, (u32) size)) && bytesRead == size) {
            u8 digest[32];
            mbedtls_sha256_ret(code, (size_t) size, digest, 0);
            ok = memcmp(digest, sha256, sizeof(digest)) == 0;
            if(!ok) {
                *why = unknown;
            }
        } else {
            *why = unreadable;
        }

        free(code);
    } else {
        *why = unreadable;
    }

    FSFILE_Close(file);
    return ok;
}

bool remap_hid_supported(const char** why) {
    return remap_module_supported(REMAP_HID_TITLE_ID, remap_hid_sha256,
                                  "This console's HID module is a version NSA's remapping was not made for (another system version). Nothing was changed.",
                                  "NSA could not read the console's HID module to check it.", why);
}

bool remap_ir_supported(const char** why) {
    return remap_module_supported(REMAP_IR_TITLE_ID, remap_ir_sha256,
                                  "This console's IR module (ZL, ZR and the C-Stick) is a version NSA's remapping was not made for (another system version).",
                                  "NSA could not read the console's IR module (ZL, ZR and the C-Stick) to check it.", why);
}

Result remap_load(remap_config* config, bool* hookCurrent) {
    if(hookCurrent != NULL) {
        *hookCurrent = true;
    }

    if(remap_read_patch(REMAP_IPS_PATH, config, hookCurrent)) {
        // The IR module's part: its patch should be NSA's too (missing, or an older hook: written again).
        bool irCurrent = false;
        if(!remap_read_ir_patch(REMAP_IR_PATH, config, &irCurrent) || !irCurrent) {
            if(hookCurrent != NULL && remap_get_ir_state() != REMAP_IR_OTHER) {
                *hookCurrent = false;
            }
        }

        return 0;
    }

    // Off: the remapping kept aside (its hooks do not matter, new ones are written when it goes back).
    remap_read_patch(REMAP_OFF_PATH, config, NULL);
    remap_read_ir_patch(REMAP_IR_OFF_PATH, config, NULL);
    if(hookCurrent != NULL) {
        *hookCurrent = true;
    }

    return 0;
}

// The games' own files of an older NSA (version 1 tables), written again in today's layout: the hooks a save writes
// read today's only (an older file would leave its game on the global remapping).
static void remap_games_upgrade() {
    u64 titles[256];
    u32 count = remap_game_list(titles, COUNT_OF(titles));
    for(u32 i = 0; i < count; i++) {
        char path[64];
        remap_game_path(titles[i], path, sizeof(path));
        size_t size = 0;
        u8* data = remap_read_file(path, REMAP_FILE_MAX, &size);
        if(data == NULL) {
            continue;
        }

        remap_config game;
        bool old = size != REMAP_GAME_FILE_SIZE && remap_game_file_parse(data, size, &game);
        free(data);
        const char* why = NULL;
        if(old) {
            remap_game_save(titles[i], &game, &why);
        }
    }
}

// NSA's own title gets the global remapping without the sticks' zones and the Circle Pad's mode (remap.h,
// remap_self_sync): written only when it changes.
static void remap_self_write(const remap_config* global) {
    remap_config self = *global;
    self.deadzone = 0;
    self.outer = 0;
    self.cdeadzone = 0;
    self.couter = 0;
    self.stick = REMAP_STICK_NONE;
    u8 table[REMAP_GAME_FILE_SIZE];
    if(!remap_game_file_build(&self, table)) {
        return;
    }

    char path[64];
    remap_game_path(REHID_NSA_TITLE_ID, path, sizeof(path));
    size_t size = 0;
    u8* old = remap_read_file(path, REMAP_FILE_MAX, &size);
    bool same = old != NULL && size == sizeof(table) && memcmp(old, table, sizeof(table)) == 0;
    free(old);
    if(!same) {
        mkdir("sdmc:" APP_DATA_DIR, 0777);
        mkdir(REMAP_DIR, 0777);
        remap_replace(path, table, sizeof(table));
    }
}

void remap_self_sync() {
    if(remap_get_mode() != REMAP_MODE_NSA) {
        return;
    }

    remap_config global;
    if(R_SUCCEEDED(remap_load(&global, NULL))) {
        remap_self_write(&global);
    }
}

// The hooks' report block (DIAG_*, below): whether the module is NSA's, and the application it follows has its table.
static bool remap_self_block(vu32* block) {
    if(block == NULL || (block[0] != 0x31444D52u && block[0] != 0x31494D52u)) {
        return true;   // no hook there: the console's own values
    }

    return block[4] == (u32) REHID_NSA_TITLE_ID && block[5] == (u32) (REHID_NSA_TITLE_ID >> 32) && block[6] != 0;
}

extern vu32* hidSharedMem;
extern vu32* irrstSharedMem;

bool remap_self_sticks_raw(bool cstick) {
    return cstick ? remap_self_block(irrstSharedMem != NULL ? irrstSharedMem + 0x110 / 4 : NULL)
                  : remap_self_block(hidSharedMem != NULL ? hidSharedMem + 0x300 / 4 : NULL);
}

Result remap_save(const remap_config* config, const char** why) {
    *why = NULL;
    if(remap_exists(REHID_MODULE_PATH)) {
        *why = "Rehid is installed: NSA's remapping cannot go with it.";
        return R_APP_INVALID_ARGUMENT;
    }

    if(remap_exists(REMAP_IPS_PATH) && remap_get_mode() == REMAP_MODE_OTHER) {
        *why = "/luma/sysmodules already has a patch of the HID module that is not NSA's. NSA leaves it alone.";
        return R_APP_INVALID_ARGUMENT;
    }

    if(!remap_config_valid(config, why)) {
        return R_APP_INVALID_ARGUMENT;
    }

    if(!remap_hid_supported(why)) {
        return R_APP_SKIPPED;
    }

    int luma = remap_luma_major();
    if(luma >= 0 && luma < REMAP_LUMA_MIN) {
        *why = "NSA's remapping needs Luma3DS 13.0 or newer: older ones do not load patches of system modules. Update Luma3DS first.";
        return R_APP_SKIPPED;
    }

    // The IR module's patch (ZL, ZR, the C-Stick): written when its place is free (or holds NSA's, or the one Rehid left)
    // and the console's IR module is the one NSA knows. Without it the rest still works; a remapping that uses ZL, ZR or
    // the C-Stick needs it.
    const char* irWhy = NULL;
    if(remap_get_ir_state() == REMAP_IR_OTHER) {
        irWhy = "/luma/sysmodules already has a patch of the IR module that is not NSA's: ZL, ZR and the C-Stick cannot be remapped.";
    } else {
        remap_ir_supported(&irWhy);
    }

    if(irWhy != NULL && remap_config_uses_ir(config)) {
        *why = irWhy;
        return R_APP_SKIPPED;
    }

    // Whether the hooks there already are this NSA's (then the console runs them, or the same ones from the next start).
    remap_config before;
    bool hooksSame = true;
    if(!remap_read_patch(REMAP_IPS_PATH, &before, &hooksSame)) {
        hooksSame = false;
    }

    if(irWhy == NULL) {
        bool irSame = true;
        if(!remap_read_ir_patch(REMAP_IR_PATH, &before, &irSame) || !irSame) {
            hooksSame = false;
        }
    }

    u8 patch[REMAP_IPS_MAX];
    size_t size = remap_ips_build(config, remap_hook_code, REMAP_HOOK_SIZE, REMAP_HID_COMMAND_ENTRY, patch, sizeof(patch));
    if(size == 0) {
        *why = "The remapping is not valid.";
        return R_APP_INVALID_ARGUMENT;
    }

    mkdir(luma_path("/luma"), 0777);
    mkdir(REMAP_SYSMODULES_DIR, 0777);
    if(!remap_replace(REMAP_IPS_PATH, patch, size)) {
        *why = "Failed to write the patch in /luma/sysmodules.";
        return R_APP_IO_ERROR;
    }

    remove(REMAP_OFF_PATH);
    if(irWhy == NULL) {
        u8 irPatch[REMAP_IR_IPS_MAX];
        size_t irSize = remap_ir_ips_build(config, remap_ir_hook_code, REMAP_IR_HOOK_SIZE, REMAP_IR_KEYS_ENTRY, REMAP_IR_CSTICK_ENTRY, REMAP_IR_INIT_GATE,
                                           REMAP_IR_SHUTDOWN_GATE, REMAP_IR_EXIT_ENTRY, REMAP_IR_CPP_CONNECT, REMAP_IR_CPP_ENTRY, irPatch, sizeof(irPatch));
        if(irSize == 0 || !remap_replace(REMAP_IR_PATH, irPatch, irSize)) {
            *why = "Failed to write the IR module's patch in /luma/sysmodules.";
            return R_APP_IO_ERROR;
        }

        remove(REMAP_IR_OFF_PATH);
    }

    if(!hooksSame) {
        remap_mark(REMAP_HOOKS_NEW_PATH);
    }

    remap_mark(REMAP_SAVED_PATH);
    remap_games_upgrade();
    remap_self_write(config);
    return 0;
}

bool remap_turn_off() {
    if(!remap_exists(REMAP_IPS_PATH)) {
        return true;
    }

    if(remap_get_mode() != REMAP_MODE_NSA) {
        return false;   // Not NSA's patch: not NSA's to move.
    }

    mkdir("sdmc:" APP_DATA_DIR, 0777);
    mkdir(REMAP_DIR, 0777);
    // Kept aside on the SD card (from CTRNAND too: a plain rename failed there and the global remapping was lost).
    if(remap_get_ir_state() == REMAP_IR_NSA && !remap_move(REMAP_IR_PATH, REMAP_IR_OFF_PATH)) {
        remove(REMAP_IR_PATH);
    }

    if(remap_move(REMAP_IPS_PATH, REMAP_OFF_PATH)) {
        return true;
    }

    return remove(REMAP_IPS_PATH) == 0;
}

static bool remap_newer_than_start(const char* path) {
    u64 mtime = 0;
    if(!remap_exists(path) || R_FAILED(archive_getmtime(path, &mtime)) || mtime == 0) {
        return false;
    }

    // When the console started, by the same clock the SD card's dates come from (a little slack for rounding).
    u64 uptime = svcGetSystemTick() / SYSCLOCK_ARM11;
    u64 boot = (u64) time(NULL) - uptime;
    return mtime + 2 > boot;
}

bool remap_restart_pending() {
    return remap_exists(REMAP_IPS_PATH) && (remap_newer_than_start(REMAP_SAVED_PATH) || remap_newer_than_start(REMAP_IPS_PATH) ||
                                            remap_newer_than_start(REMAP_IR_PATH));
}

bool remap_hooks_pending() {
    return remap_exists(REMAP_IPS_PATH) && remap_newer_than_start(REMAP_HOOKS_NEW_PATH);
}

bool remap_set_aside_other() {
    if(remap_get_mode() != REMAP_MODE_OTHER) {
        return false;
    }

    // A name of its own: one set aside before stays too (other-hid.ips, other-hid-2.ips...).
    mkdir("sdmc:" APP_DATA_DIR, 0777);
    mkdir(REMAP_DIR, 0777);
    char to[64];
    string_copy(to, REMAP_OTHER_PATH, sizeof(to));
    for(u32 n = 2; remap_exists(to) && n < 100; n++) {
        snprintf(to, sizeof(to), REMAP_DIR "/other-hid-%lu.ips", n);
    }

    return remap_move(REMAP_IPS_PATH, to);
}

void remap_cleanup_unused() {
    if(luma_sd_mode() != 0) {
        return;   // Luma3DS reads the SD card's (or does not say): those are the ones in use.
    }

    remap_config config;
    if(remap_read_patch(REMAP_SD_IPS_PATH, &config, NULL)) {
        remove(REMAP_SD_IPS_PATH);
    }

    remap_config_init(&config);
    if(remap_read_ir_patch(REMAP_SD_IR_PATH, &config, NULL)) {
        remove(REMAP_SD_IR_PATH);
    }
}

const char* remap_startup_problem() {
    // Once a console start (the hooks' check takes 0.15 s): a restart, a new Luma3DS for instance, checks again.
    if(remap_get_mode() != REMAP_MODE_NSA || remap_newer_than_start(REMAP_CHECKED_PATH)) {
        return NULL;
    }

    remap_mark(REMAP_CHECKED_PATH);
    // Fine, or waiting for a restart NSA already asked for: nothing to tell.
    const char* verdict = remap_verdict(false);
    if(strcmp(verdict, "NSA's remapping runs.") == 0 || strncmp(verdict, "NSA's remapping runs. ", 22) == 0 || strstr(verdict, "restart it.") != NULL) {
        return NULL;
    }

    return verdict;
}

// ---- a game's own remapping ----

void remap_game_path(u64 titleId, char* out, size_t size) {
    snprintf(out, size, REMAP_DIR "/%016llX.bin", titleId);
}

bool remap_game_exists(u64 titleId) {
    char path[64];
    remap_game_path(titleId, path, sizeof(path));
    return remap_exists(path);
}

Result remap_game_load(u64 titleId, remap_config* config) {
    remap_config_init(config);
    char path[64];
    remap_game_path(titleId, path, sizeof(path));
    size_t size = 0;
    u8* data = remap_read_file(path, REMAP_FILE_MAX, &size);
    if(data == NULL) {
        return 0;
    }

    bool ok = remap_game_file_parse(data, size, config);
    free(data);
    return ok ? 0 : R_APP_BAD_DATA;
}

Result remap_game_save(u64 titleId, const remap_config* config, const char** why) {
    *why = NULL;
    u8 table[REMAP_GAME_FILE_SIZE];
    if(!remap_game_file_build(config, table)) {
        remap_config_valid(config, why);
        return R_APP_INVALID_ARGUMENT;
    }

    mkdir("sdmc:" APP_DATA_DIR, 0777);
    mkdir(REMAP_DIR, 0777);
    char path[64];
    remap_game_path(titleId, path, sizeof(path));
    if(!remap_replace(path, table, sizeof(table))) {
        *why = "Failed to write the game's remapping in /nsa/remap.";
        return R_APP_IO_ERROR;
    }

    return 0;
}

bool remap_game_delete(u64 titleId) {
    char path[64];
    remap_game_path(titleId, path, sizeof(path));
    return !remap_exists(path) || remove(path) == 0;
}

u32 remap_game_list(u64* out, u32 max) {
    DIR* dir = opendir(REMAP_DIR);
    if(dir == NULL) {
        return 0;
    }

    u32 count = 0;
    struct dirent* entry = NULL;
    while(count < max && (entry = readdir(dir)) != NULL) {
        // "<16 hex digits>.bin": off.ips and anything else are not games.
        const char* name = entry->d_name;
        if(strlen(name) != 20 || strcasecmp(name + 16, ".bin") != 0) {
            continue;
        }

        char* end = NULL;
        char digits[17];
        memcpy(digits, name, 16);
        digits[16] = '\0';
        u64 titleId = strtoull(digits, &end, 16);
        if(end == digits + 16 && titleId != 0 && titleId != REHID_NSA_TITLE_ID) {   // NSA's own: not a game's
            out[count++] = titleId;
        }
    }

    closedir(dir);
    return count;
}

// ---- Rehid ----

static void remap_report_add(char* report, size_t size, u32 count, const char* one, const char* many) {
    if(count == 0) {
        return;
    }

    char line[160];
    snprintf(line, sizeof(line), i18n_translate_text(count == 1 ? one : many), count);
    size_t used = strlen(report);
    snprintf(report + used, size - used, "%s- %s", used > 0 ? "\n" : "", line);
}

typedef struct {
    u32 keys;
    u32 touch;
    u32 boxes;
    u32 turbo;
    u32 cpad;
    u32 home;
    u32 damaged;   // games' files Rehid has that could not be read
} remap_lost;

// One of Rehid's remappings as NSA's: what has nothing like it is counted in `lost`.
static void remap_from_rehid(const rehid_config* in, remap_config* out, remap_lost* lost) {
    remap_config_init(out);
    for(u32 i = 0; i < in->keyCount; i++) {
        const rehid_key* k = &in->keys[i];
        remap_key key = {k->press, k->get, 0};
        if(((k->press | k->get) & ~REMAP_KEYS_ALL) != 0 || k->press == 0 || out->keyCount >= REMAP_KEYS_MAX) {
            lost->keys++;
        } else {
            out->keys[out->keyCount++] = key;
        }
    }

    for(u32 i = 0; i < in->touchCount; i++) {
        const rehid_point* p = &in->touch[i];
        if((p->press & ~REMAP_KEYS_HID) != 0 || p->press == 0 || p->x < 0 || p->x >= 320 || p->y < 0 || p->y >= 240 || out->touchCount >= REMAP_TOUCH_MAX) {
            lost->touch++;
        } else {
            out->touch[out->touchCount++] = (remap_touch) {p->press, (u16) p->x, (u16) p->y};
        }
    }

    for(u32 i = 0; i < in->boxCount; i++) {
        const rehid_box* b = &in->boxes[i];
        if((b->get & ~REMAP_KEYS_HID) != 0 || b->get == 0 || b->w == 0 || b->h == 0 || b->x + b->w > 320 || b->y + b->h > 240
           || out->boxCount >= REMAP_BOXES_MAX) {
            lost->boxes++;
        } else {
            out->boxes[out->boxCount++] = (remap_box) {b->get, b->x, b->y, b->w, b->h};
        }
    }

    out->stick = in->cpadToDpad && in->dpadToCpad ? REMAP_STICK_SWAP : in->cpadToDpad ? REMAP_STICK_TO_DPAD : in->dpadToCpad ? REMAP_DPAD_TO_STICK : REMAP_STICK_NONE;
    // Rehid's turbos: `press` turns `get`'s turbo on or off; NSA's runs while `press` is held (the closest). A change
    // every `frames` frames of 60 a second: 30 / frames presses a second.
    for(u32 i = 0; i < in->turboCount; i++) {
        const rehid_turbo* t = &in->turbo[i];
        if(((t->press | t->get) & ~REMAP_KEYS_ALL) != 0 || t->press == 0 || t->get == 0 || out->keyCount >= REMAP_KEYS_MAX) {
            lost->turbo++;
        } else {
            u32 rate = t->frames == 0 ? REMAP_TURBO_MAX : 30 / t->frames;
            out->keys[out->keyCount++] = (remap_key) {t->press, t->get, (u8) (rate < 1 ? 1 : rate > REMAP_TURBO_MAX ? REMAP_TURBO_MAX : rate)};
        }
    }

    for(u32 i = 0; i < in->cpadCount; i++) {
        const rehid_point* p = &in->cpad[i];
        if((p->press & ~REMAP_KEYS_HID) != 0 || p->press == 0 || p->x < -REMAP_STICK_RANGE || p->x > REMAP_STICK_RANGE || p->y < -REMAP_STICK_RANGE
           || p->y > REMAP_STICK_RANGE || out->stickCount >= REMAP_STICKS_MAX) {
            lost->cpad++;
        } else {
            out->sticks[out->stickCount++] = (remap_stickpos) {p->press, p->x, p->y};
        }
    }
    lost->home += in->home != 0;
}

bool remap_import_rehid(remap_config* out, bool write, char* report, size_t reportSize) {
    remap_config_init(out);
    report[0] = '\0';

    rehid_config in;
    const char* why = NULL;
    if(R_FAILED(rehid_config_load(0, &in, &why))) {
        string_copy(report, why != NULL ? i18n_translate_text(why) : _("Failed to read Rehid's global remapping."), reportSize);
        rehid_config_free(&in);
        return false;
    }

    remap_lost lost;
    memset(&lost, 0, sizeof(lost));
    remap_from_rehid(&in, out, &lost);
    rehid_config_free(&in);

    // Games' own remappings (NSA's own title kept "{}" for itself: not a game's).
    u64 titles[128];
    u32 count = rehid_list_titles(titles, COUNT_OF(titles));
    for(u32 i = 0; i < count; i++) {
        if(titles[i] == REHID_NSA_TITLE_ID) {
            continue;
        }

        rehid_config game;
        if(R_FAILED(rehid_config_load(titles[i], &game, &why))) {
            lost.damaged++;
        } else {
            remap_config converted;
            remap_from_rehid(&game, &converted, &lost);
            if(write) {
                remap_game_save(titles[i], &converted, &why);
            }
        }

        rehid_config_free(&game);
    }

    remap_report_add(report, reportSize, lost.keys, "%lu button rule past NSA's limit (or with unknown buttons)",
                     "%lu button rules past NSA's limit (or with unknown buttons)");
    remap_report_add(report, reportSize, lost.touch, "%lu button that touches the screen", "%lu buttons that touch the screen");
    remap_report_add(report, reportSize, lost.boxes, "%lu touch zone", "%lu touch zones");
    remap_report_add(report, reportSize, lost.turbo, "%lu turbo button past NSA's limit", "%lu turbo buttons past NSA's limit");
    remap_report_add(report, reportSize, lost.cpad, "%lu button that moves the Circle Pad (with ZL, ZR or past NSA's limit)",
                     "%lu buttons that move the Circle Pad (with ZL, ZR or past NSA's limit)");
    remap_report_add(report, reportSize, lost.home, "the HOME button combo", "%lu HOME button combos");
    remap_report_add(report, reportSize, lost.damaged, "%lu game's remapping file that could not be read", "%lu games' remapping files that could not be read");
    return true;
}

static bool remap_is_rehid_ir(const char* path) {
    size_t size = 0;
    u8* data = remap_read_file(path, REMAP_FILE_MAX, &size);
    if(data == NULL) {
        return false;
    }

    u8 digest[32];
    mbedtls_sha256_ret(data, size, digest, 0);
    free(data);
    for(u32 i = 0; i < COUNT_OF(remap_rehid_ir_sha256); i++) {
        if(memcmp(digest, remap_rehid_ir_sha256[i], sizeof(digest)) == 0) {
            return true;
        }
    }

    return false;
}

void remap_cleanup_rehid_ir() {
    if(!remap_exists(REHID_MODULE_PATH) && remap_exists(REHID_IR_PATH) && remap_is_rehid_ir(REHID_IR_PATH)) {
        remove(REHID_IR_PATH);
    }
}

void remap_describe_rehid_ir(char* out, size_t size) {
    size_t length = 0;
    u8* data = remap_read_file(REHID_IR_PATH, REMAP_FILE_MAX, &length);
    if(data == NULL) {
        snprintf(out, size, "exists %d, not read", remap_exists(REHID_IR_PATH));
        return;
    }

    u8 digest[32];
    mbedtls_sha256_ret(data, length, digest, 0);
    free(data);
    char hex[65];
    for(u32 i = 0; i < 32; i++) {
        snprintf(hex + i * 2, 3, "%02x", digest[i]);
    }

    snprintf(out, size, "exists %d, %lu bytes, Rehid's %d, sha256 %s", remap_exists(REHID_IR_PATH), (u32) length, remap_is_rehid_ir(REHID_IR_PATH), hex);
}

bool remap_uninstall_rehid() {
    // The module first: once it is gone the console's HID starts (and NSA's patch can be written).
    if(remap_exists(REHID_MODULE_PATH) && remove(REHID_MODULE_PATH) != 0) {
        return false;
    }

    remove(REHID_MODULE_OFF_PATH);
    remove(REHID_IR_OFF_PATH);   // rehidhelper's name for Rehid's own IR patch while it is off.
    if(remap_exists(REHID_IR_PATH) && remap_is_rehid_ir(REHID_IR_PATH)) {
        remove(REHID_IR_PATH);
    }

    return true;
}

// ---- diagnostics ----

// The hooks' own report (hookcommon.h, DIAG_*): in HID's shared memory at 0x300, in ir:rst's at 0x110.
#define DIAG_MAGIC_HID 0x31444D52u
#define DIAG_MAGIC_IR 0x31494D52u
#define DIAG_LOADED 0x40000000u
#define DIAG_HIST 4
#define DIAG_WORDS (4 + 6 + DIAG_HIST * 3)

extern vu32* hidSharedMem;
extern vu32* irrstSharedMem;

typedef struct {
    bool present;     // the hook's mark is there
    bool running;     // its sample count moves
    u32 w[DIAG_WORDS];
    u32 samples;      // how many samples while it was watched
} remap_diag;

static void remap_diag_copy(vu32* block, u32* out) {
    for(u32 i = 0; i < DIAG_WORDS; i++) {
        out[i] = block[i];
    }
}

// Two looks at the hooks' blocks, 0.15 s apart. `ir`: ir:rst is opened for it (its module samples only while someone
// has it), so not from another thread than the UI's.
static void remap_diag_read(remap_diag* hid, remap_diag* ir, bool wakeIr) {
    memset(hid, 0, sizeof(*hid));
    memset(ir, 0, sizeof(*ir));
    bool irOpened = false;
    if(wakeIr && irrstSharedMem == NULL && R_SUCCEEDED(irrstInit())) {
        irOpened = true;
    }

    u32 before[DIAG_WORDS];
    u32 irBefore[DIAG_WORDS];
    if(hidSharedMem != NULL) {
        remap_diag_copy(hidSharedMem + 0x300 / 4, before);
    }

    if(irrstSharedMem != NULL) {
        remap_diag_copy(irrstSharedMem + 0x110 / 4, irBefore);
    }

    svcSleepThread(150000000);
    if(hidSharedMem != NULL) {
        remap_diag_copy(hidSharedMem + 0x300 / 4, hid->w);
        hid->present = hid->w[0] == DIAG_MAGIC_HID;
        hid->samples = hid->w[2] - before[2];
        hid->running = hid->present && before[0] == DIAG_MAGIC_HID && hid->samples != 0;
    }

    if(irrstSharedMem != NULL) {
        remap_diag_copy(irrstSharedMem + 0x110 / 4, ir->w);
        ir->present = ir->w[0] == DIAG_MAGIC_IR;
        ir->samples = ir->w[2] - irBefore[2];
        ir->running = ir->present && irBefore[0] == DIAG_MAGIC_IR && ir->samples != 0;
    }

    if(irOpened) {
        irrstExit();
    }
}

// What the Luma3DS that runs uses (not /luma/config.ini on the SD card, which may be another one's): its options' bits
// (0x10000, 3; bit 1 "Enable loading external FIRMs and modules") and whether it reads /luma from the SD card or from
// CTRNAND (0x10000, 0x203). -1 when it does not say.
static int remap_luma_live_modules() {
    s64 out = 0;
    if(remap_luma_major() < 0 || R_FAILED(svcGetSystemInfo(&out, 0x10000, 3))) {
        return -1;
    }

    return (out >> 1) & 1;
}

static int remap_luma_sd_mode() {
    s64 out = 0;
    if(remap_luma_major() < 0 || R_FAILED(svcGetSystemInfo(&out, 0x10000, 0x203))) {
        return -1;
    }

    return out != 0;
}

int remap_luma_major() {
    s64 out = 0;
    if(R_FAILED(svcGetSystemInfo(&out, 0x10000, 0)) || ((out >> 8) & 0xFFFFFF) == 0) {
        return -1;
    }

    return (int) ((out >> 24) & 0xFF);
}

static size_t remap_add(char* out, size_t size, size_t used, const char* format, ...) {
    if(used >= size) {
        return used;
    }

    va_list args;
    va_start(args, format);
    int n = vsnprintf(out + used, size - used, format, args);
    va_end(args);
    return n < 0 ? used : used + (size_t) n >= size ? size - 1 : used + (size_t) n;
}

static size_t remap_add_date(char* out, size_t size, size_t used, u64 seconds) {
    time_t t = (time_t) seconds;
    struct tm* tm = gmtime(&t);   // the 3DS keeps local time as if it were UTC
    if(tm == NULL) {
        return remap_add(out, size, used, "?");
    }

    return remap_add(out, size, used, "%04d-%02d-%02d %02d:%02d:%02d", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min,
                     tm->tm_sec);
}

static size_t remap_add_file(char* out, size_t size, size_t used, const char* label, const char* path, u64 boot) {
    const char* shown = strchr(path, ':');
    used = remap_add(out, size, used, "%s %s%s: ", label, strncmp(path, "sdmc:", 5) == 0 ? "" : "CTRNAND ", shown != NULL ? shown + 1 : path);
    FILE* f = fopen(path, "rb");
    if(f == NULL) {
        return remap_add(out, size, used, "none\n");
    }

    fseek(f, 0, SEEK_END);
    long bytes = ftell(f);
    fclose(f);
    used = remap_add(out, size, used, "%ld bytes", bytes);
    u64 mtime = 0;
    if(R_SUCCEEDED(archive_getmtime(path, &mtime)) && mtime != 0) {
        used = remap_add(out, size, used, ", written ");
        used = remap_add_date(out, size, used, mtime);
        used = remap_add(out, size, used, mtime + 2 > boot ? " (after this start)" : " (before this start)");
    }

    return remap_add(out, size, used, "\n");
}

static size_t remap_add_diag(char* out, size_t size, size_t used, const char* name, const remap_diag* d) {
    if(!d->present) {
        return remap_add(out, size, used, "%s hook: no sign of it (not loaded, or not sampling)\n", name);
    }

    used = remap_add(out, size, used, "%s hook: %s, version %lu, %lu samples in 0.15 s, global table %s\n", name, d->running ? "running" : "not moving",
                     d->w[1], d->samples, d->w[3] ? "valid" : "NOT valid");
    used = remap_add(out, size, used, "  application now: %08lX%08lX%s\n", d->w[5], d->w[4], d->w[6] ? " (its own table in use)" : "");
    used = remap_add(out, size, used, "  asked which application runs: %lu times, not answered %lu\n", d->w[7], d->w[8]);
    u32 next = d->w[9];
    u32 count = next < DIAG_HIST ? next : DIAG_HIST;
    if(count == 0) {
        return remap_add(out, size, used, "  no game's table looked for yet\n");
    }

    used = remap_add(out, size, used, "  last games' tables looked for (oldest first):\n");
    for(u32 i = 0; i < count; i++) {
        u32 slot = (next - count + i) & (DIAG_HIST - 1);
        const u32* h = &d->w[10 + slot * 3];
        used = remap_add(out, size, used, "    %08lX%08lX: ", h[1], h[0]);
        if((s32) h[2] < 0) {
            // FS's own "not found" description (0xC8804478), not libctru's RD_NOT_FOUND.
            used = remap_add(out, size, used, R_DESCRIPTION(h[2]) == 0x78 ? "no file (0x%08lX)\n" : "read error 0x%08lX\n", h[2]);
        } else if(h[2] & DIAG_LOADED) {
            used = remap_add(out, size, used, "loaded (%lu bytes)\n", h[2] & ~DIAG_LOADED);
        } else {
            used = remap_add(out, size, used, "NOT valid (%lu bytes read)\n", h[2]);
        }
    }

    return used;
}

const char* remap_verdict(bool wakeIr) {
    remap_mode mode = remap_get_mode();
    if(mode == REMAP_MODE_REHID) {
        return "Rehid is installed: NSA's remapping is not used.";
    }

    if(mode == REMAP_MODE_OTHER) {
        return "Another patch of the HID module is in /luma/sysmodules: NSA's remapping is not used. Button remapping can set it aside.";
    }

    if(mode == REMAP_MODE_OFF) {
        return "NSA's remapping is off: neither the global remapping nor the games' own ones are used.";
    }

    int luma = remap_luma_major();
    if(luma >= 0 && luma < REMAP_LUMA_MIN) {
        return "This Luma3DS is too old: NSA's remapping needs Luma3DS 13.0 or newer.";
    }

    // Luma3DS reading /luma from CTRNAND is no problem: NSA writes the patches there then (luma_path).
    int live = remap_luma_live_modules();
    if(live == 0 && remap_luma_modules() == 1) {
        return "Luma3DS's option \"Enable loading external FIRMs and modules\" is on in /luma/config.ini but off in the Luma3DS that runs: restart the console, or turn it on in Luma3DS's menu (hold SELECT while it starts).";
    }

    if(live == 0 || (live < 0 && remap_luma_modules() != 1)) {
        return "Luma3DS's option \"Enable loading external FIRMs and modules\" is off: Luma3DS does not load NSA's remapping.";
    }

    // A patch of an older NSA (before 1.1.1): its hooks leave no report; opening Button remapping writes it again.
    remap_config config;
    bool hookCurrent = true;
    remap_load(&config, &hookCurrent);
    if(!hookCurrent) {
        return "NSA's remapping on the SD card was written by an older NSA: open Button remapping (NSA writes it again), then restart the console.";
    }

    remap_diag hid;
    remap_diag ir;
    remap_diag_read(&hid, &ir, wakeIr);
    if(!hid.present) {
        return remap_restart_pending() || remap_hooks_pending() ? "NSA's remapping changed since the console started: restart it."
                                                                : "NSA's remapping is not running: Luma3DS did not load it.";
    }

    if(remap_hooks_pending()) {
        return "NSA's remapping changed since the console started: restart it.";
    }

    if(!hid.running) {
        return "NSA's remapping is loaded but does not answer.";
    }

    if(hid.w[7] != 0 && hid.w[8] == hid.w[7]) {
        return "NSA's remapping runs, but Luma3DS never says which game runs: games' own remappings cannot work.";
    }

    return remap_restart_pending() ? "NSA's remapping runs. The global remapping changes when the console restarts."
                                   : "NSA's remapping runs.";
}

size_t remap_report(char* out, size_t size, bool wakeIr, const char** verdictOut) {
    size_t used = 0;
    out[0] = '\0';
    u64 now = (u64) time(NULL);
    u64 boot = now - svcGetSystemTick() / SYSCLOCK_ARM11;
    used = remap_add(out, size, used, "NSA button remapping report\nNSA %s\nNow: ", VERSION_STRING);
    used = remap_add_date(out, size, used, now);
    used = remap_add(out, size, used, ", console started ");
    used = remap_add_date(out, size, used, boot);
    const char* verdict = remap_verdict(wakeIr);
    if(verdictOut != NULL) {
        *verdictOut = verdict;
    }

    used = remap_add(out, size, used, "\nVerdict: %s\n\n", verdict);

    u8 model = 0;
    char system[48] = "?";
    OS_VersionBin nver;
    OS_VersionBin cver;
    if(R_FAILED(osGetSystemVersionDataString(&nver, &cver, system, sizeof(system)))) {
        string_copy(system, "?", sizeof(system));
    }

    s64 luma = 0;
    bool lumaKnown = R_SUCCEEDED(svcGetSystemInfo(&luma, 0x10000, 0)) && ((luma >> 8) & 0xFFFFFF) != 0;
    used = remap_add(out, size, used, "Console model %d, system %s\n", R_SUCCEEDED(CFGU_GetSystemModel(&model)) ? (int) model : -1, system);
    if(lumaKnown) {
        used = remap_add(out, size, used, "Luma3DS %d.%d.%d\n", (int) ((luma >> 24) & 0xFF), (int) ((luma >> 16) & 0xFF), (int) ((luma >> 8) & 0xFF));
    } else {
        used = remap_add(out, size, used, "Luma3DS: version not given\n");
    }

    int liveModules = remap_luma_live_modules();
    int sdMode = remap_luma_sd_mode();
    used = remap_add(out, size, used, "Luma3DS running now: external FIRMs and modules %s, /luma read from %s\n",
                     liveModules == 1 ? "on" : liveModules == 0 ? "OFF" : "?", sdMode == 1 ? "the SD card" : sdMode == 0 ? "CTRNAND" : "?");
    int option = remap_luma_modules();
    used = remap_add(out, size, used, "/luma/config.ini (where Luma3DS reads it), \"Enable loading external FIRMs and modules\": %s\n",
                     option == 1 ? "on" : option == 0 ? "OFF" : "not found in /luma/config.ini");

    static const char* modes[] = {"off", "NSA", "Rehid", "another patch"};
    remap_mode mode = remap_get_mode();
    used = remap_add(out, size, used, "Mode: %s\n", mode <= REMAP_MODE_OTHER ? modes[mode] : "?");
    const char* why = NULL;
    used = remap_add(out, size, used, "HID module: %s\n", remap_hid_supported(&why) ? "supported" : why != NULL ? why : "not supported");
    why = NULL;
    used = remap_add(out, size, used, "IR module: %s\n", remap_ir_supported(&why) ? "supported" : why != NULL ? why : "not supported");
    used = remap_add(out, size, used, "Restart pending: %s, hooks new since this start: %s\n", remap_restart_pending() ? "yes" : "no",
                     remap_hooks_pending() ? "yes" : "no");
    used = remap_add_file(out, size, used, "HID patch", REMAP_IPS_PATH, boot);
    used = remap_add_file(out, size, used, "IR patch", REMAP_IR_PATH, boot);
    used = remap_add_file(out, size, used, "Rehid module", REHID_MODULE_PATH, boot);
    used = remap_add_file(out, size, used, "Kept aside (off)", REMAP_OFF_PATH, boot);
    used = remap_add_file(out, size, used, "Hooks-new mark", REMAP_HOOKS_NEW_PATH, boot);
    used = remap_add_file(out, size, used, "Last save mark", REMAP_SAVED_PATH, boot);
    used = remap_add_file(out, size, used, "Another HID patch set aside", REMAP_OTHER_PATH, boot);
    if(sdMode == 0) {
        used = remap_add_file(out, size, used, "Unused (Luma3DS reads CTRNAND) HID patch", REMAP_SD_IPS_PATH, boot);
        used = remap_add_file(out, size, used, "Unused (Luma3DS reads CTRNAND) IR patch", REMAP_SD_IR_PATH, boot);
    }

    remap_config config;
    bool hookCurrent = true;
    remap_load(&config, &hookCurrent);
    used = remap_add(out, size, used, "Global remapping: %lu rules, %lu touches, %lu zones, %lu stick buttons, stick mode %u, dead zones %u/%u%s\n",
                     config.keyCount, config.touchCount, config.boxCount, config.stickCount, config.stick, config.deadzone, config.cdeadzone,
                     hookCurrent ? "" : " (written by an older NSA)");

    u64 titles[64];
    u32 count = remap_game_list(titles, 64);
    used = remap_add(out, size, used, "Games with their own remapping: %lu\n", count);
    for(u32 i = 0; i < count; i++) {
        remap_config game;
        Result res = remap_game_load(titles[i], &game);
        used = remap_add(out, size, used, "  %016llX: %s, %lu rules, stick mode %u, dead zones %u/%u\n", titles[i], R_SUCCEEDED(res) ? "valid" : "DAMAGED",
                         game.keyCount, game.stick, game.deadzone, game.cdeadzone);
    }

    remap_diag hid;
    remap_diag ir;
    remap_diag_read(&hid, &ir, wakeIr);
    used = remap_add(out, size, used, "\n");
    used = remap_add_diag(out, size, used, "HID", &hid);
    used = remap_add_diag(out, size, used, "IR", &ir);
    return used;
}

const char* remap_report_save(const char** verdict) {
    size_t size = 8192;
    char* text = (char*) malloc(size);
    if(text == NULL) {
        return NULL;
    }

    size_t used = remap_report(text, size, true, verdict);
    mkdir("sdmc:" APP_DATA_DIR, 0777);
    bool ok = remap_replace(REMAP_REPORT_PATH, text, used);
    free(text);
    return ok ? REMAP_REPORT_PATH + 5 : NULL;
}
