#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <3ds.h>
#include <jansson.h>
#include <mbedtls/sha256.h>

#include "luma.h"
#include "resources.h"
#include "section.h"
#include "../core/core.h"
#include "../core/unarchive.h"
#include "../core/xferturn.h"

// ---- where Luma3DS reads /luma ----

int luma_sd_mode() {
    s64 out = 0;
    u32 major = 0;
    if(!luma_version(&major, NULL, NULL) || R_FAILED(svcGetSystemInfo(&out, 0x10000, 0x203))) {
        return -1;
    }

    return out != 0;
}

static bool luma_rw_mounted = false;

const char* luma_path(const char* path) {
    static char buffers[8][96];
    static u32 next = 0;
    char* out = buffers[next++ & 7];
    const char* device = "sdmc:";
    if(luma_sd_mode() == 0) {
        if(!luma_rw_mounted) {
            luma_rw_mounted = R_SUCCEEDED(archiveMount(ARCHIVE_NAND_RW, fsMakePath(PATH_EMPTY, ""), "lumarw"));
        }

        if(luma_rw_mounted) {
            device = "lumarw:";
        }
    }

    snprintf(out, sizeof(buffers[0]), "%s%s", device, path);
    return out;
}

bool luma_version(u32* major, u32* minor, u32* build) {
    s64 out = 0;
    if(R_FAILED(svcGetSystemInfo(&out, 0x10000, 0)) || ((out >> 8) & 0xFFFFFF) == 0) {
        return false;
    }

    if(major != NULL) {
        *major = (u32) ((out >> 24) & 0xFF);
    }

    if(minor != NULL) {
        *minor = (u32) ((out >> 16) & 0xFF);
    }

    if(build != NULL) {
        *build = (u32) ((out >> 8) & 0xFF);
    }

    return true;
}

// ---- updating it ----
//
// The latest release of LumaTeam/Luma3DS on GitHub (never a prerelease), whatever its number: its .zip has boot.firm,
// the only file that changes (Luma3DS updates its copy in CTRNAND, its config.ini and the rest at its first start).
// Before boot.firm is touched, the new one is checked whole: a FIRM header, every section inside the file and every
// section's SHA-256 as the header gives it. It is written next to the old one, read back and compared, the old one is
// kept as boot.firm.bak, and only then do they change places. Where: the SD card's boot.firm, or CTRNAND's when Luma3DS
// started from there (boot9strap tries the SD card's first).

#define LUMA_RELEASE_URL "https://api.github.com/repos/LumaTeam/Luma3DS/releases/latest"
#define LUMA_RELEASE_MAX (256 * 1024)
#define LUMA_ZIP_MAX (8 * 1024 * 1024)
#define LUMA_FIRM_MAX (4 * 1024 * 1024)
#define LUMA_WORK_ZIP "sdmc:/nsa/luma-update.zip"
#define LUMA_WORK_FIRM "sdmc:/nsa/luma-update.firm"
#define LUMA_OPT_OUT "/luma/.i_am_fine_with_outdated_luma_on_nand"
#define LUMA_STACK 0x8000

typedef enum {
    LUMA_JOB_CHECK,
    LUMA_JOB_INSTALL
} luma_job_kind;

typedef struct {
    luma_job_kind kind;
    Thread thread;
    volatile bool finished;
    Result result;
    const char* why;      // An English literal on failure, or NULL.
    char tag[32];         // The latest release ("v13.5").
    u32 latest[3];
    char zipUrl[512];
    char target[64];      // Where boot.firm goes.
} luma_job;

static bool luma_ctr_mounted = false;

// boot.firm that Luma3DS started from: the SD card's, or CTRNAND's root.
static const char* luma_boot_firm() {
    if(luma_sd_mode() == 0) {
        if(!luma_ctr_mounted) {
            luma_ctr_mounted = R_SUCCEEDED(archiveMount(ARCHIVE_NAND_CTR_FS, fsMakePath(PATH_EMPTY, ""), "lumactr"));
        }

        return luma_ctr_mounted ? "lumactr:/boot.firm" : NULL;
    }

    return "sdmc:/boot.firm";
}

// "v13.3.2" -> 13, 3, 2 (missing parts 0).
static bool luma_parse_tag(const char* tag, u32* out) {
    out[0] = out[1] = out[2] = 0;
    const char* c = tag;
    while(*c != '\0' && (*c < '0' || *c > '9')) {
        c++;
    }

    for(u32 i = 0; i < 3 && *c >= '0' && *c <= '9'; i++) {
        out[i] = (u32) strtoul(c, (char**) &c, 10);
        if(*c != '.') {
            break;
        }

        c++;
    }

    return out[0] != 0;
}

// A whole FIRM: its magic, sections inside the file, every section's SHA-256 as the header says.
static bool luma_firm_ok(const u8* firm, u32 size) {
    if(size < 0x200 || size > LUMA_FIRM_MAX || memcmp(firm, "FIRM", 4) != 0) {
        return false;
    }

    u32 arm9Entry = 0;
    memcpy(&arm9Entry, firm + 0x0C, 4);
    if(arm9Entry == 0) {
        return false;
    }

    u32 sections = 0;
    for(u32 i = 0; i < 4; i++) {
        const u8* header = firm + 0x40 + i * 0x30;
        u32 offset = 0;
        u32 length = 0;
        memcpy(&offset, header, 4);
        memcpy(&length, header + 8, 4);
        if(length == 0) {
            continue;
        }

        if(offset < 0x200 || offset > size || length > size - offset) {
            return false;
        }

        u8 hash[32];
        mbedtls_sha256_ret(firm + offset, length, hash, 0);
        if(memcmp(hash, header + 0x10, 32) != 0) {
            return false;
        }

        sections++;
    }

    return sections > 0;
}

static u8* luma_read_whole(const char* path, u32 max, u32* size) {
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

static bool luma_write_whole(const char* path, const u8* data, u32 size) {
    FILE* f = fopen(path, "wb");
    if(f == NULL) {
        return false;
    }

    bool ok = fwrite(data, 1, size, f) == size;
    ok = fclose(f) == 0 && ok;
    return ok;
}

static Result luma_check(luma_job* job) {
    json_t* release = NULL;
    Result res = http_download_json(LUMA_RELEASE_URL, &release, LUMA_RELEASE_MAX);
    if(R_FAILED(res)) {
        job->why = "Could not ask GitHub for Luma3DS's latest release.";
        return res;
    }

    json_t* tag = json_object_get(release, "tag_name");
    json_t* assets = json_object_get(release, "assets");
    if(json_is_string(tag)) {
        string_copy(job->tag, json_string_value(tag), sizeof(job->tag));
    }

    if(json_is_array(assets)) {
        size_t i = 0;
        json_t* asset = NULL;
        json_array_foreach(assets, i, asset) {
            json_t* name = json_object_get(asset, "name");
            json_t* url = json_object_get(asset, "browser_download_url");
            if(json_is_string(name) && json_is_string(url) && job->zipUrl[0] == '\0') {
                const char* n = json_string_value(name);
                size_t length = strlen(n);
                if(strncasecmp(n, "Luma3DS", 7) == 0 && length > 4 && strcasecmp(n + length - 4, ".zip") == 0) {
                    string_copy(job->zipUrl, json_string_value(url), sizeof(job->zipUrl));
                }
            }
        }
    }

    json_decref(release);
    if(job->tag[0] == '\0' || job->zipUrl[0] == '\0' || !luma_parse_tag(job->tag, job->latest)) {
        job->why = "Luma3DS's latest release on GitHub has no .zip NSA knows.";
        return R_APP_BAD_DATA;
    }

    return 0;
}

static Result luma_install(luma_job* job) {
    u32 turn = xferturn_take(XFER_DOWNLOAD, "boot.firm", 0);
    if(turn == 0) {
        job->why = "Wait until the transfer ends.";
        return R_APP_BAD_DATA;
    }

    Result res = 0;
    u8* zip = (u8*) malloc(LUMA_ZIP_MAX);
    u32 zipSize = 0;
    if(zip == NULL) {
        res = R_APP_OUT_OF_MEMORY;
    } else if(R_FAILED(res = http_download_buffer(job->zipUrl, &zipSize, zip, LUMA_ZIP_MAX)) || zipSize >= LUMA_ZIP_MAX) {
        job->why = "Failed to download Luma3DS.";
        res = R_FAILED(res) ? res : R_APP_BAD_DATA;
    } else {
        mkdir("sdmc:/nsa", 0777);
        if(!luma_write_whole(LUMA_WORK_ZIP, zip, zipSize)) {
            job->why = "Failed to write the download to the SD card.";
            res = R_APP_IO_ERROR;
        }
    }

    free(zip);
    xferturn_progress(turn, 0);

    // boot.firm out of the .zip (wherever it is inside: the first one).
    u8* firm = NULL;
    u32 firmSize = 0;
    if(R_SUCCEEDED(res)) {
        remove(LUMA_WORK_FIRM);
        u32 count = 0;
        unarchive_progress progress;
        memset(&progress, 0, sizeof(progress));
        if(R_FAILED(res = unarchive_extract(LUMA_WORK_ZIP, "^boot\\.firm$", LUMA_WORK_FIRM, &progress, &count)) || count == 0) {
            job->why = "Luma3DS's .zip has no boot.firm.";
            res = R_FAILED(res) ? res : R_APP_BAD_DATA;
        } else if((firm = luma_read_whole(LUMA_WORK_FIRM, LUMA_FIRM_MAX, &firmSize)) == NULL || !luma_firm_ok(firm, firmSize)) {
            job->why = "The downloaded boot.firm is not whole: nothing was changed.";
            res = R_APP_BAD_DATA;
        }
    }

    remove(LUMA_WORK_ZIP);
    remove(LUMA_WORK_FIRM);

    // Next to the old one, read back, the old one kept, then they change places.
    if(R_SUCCEEDED(res)) {
        char temp[80];
        char backup[80];
        snprintf(temp, sizeof(temp), "%s.tmp", job->target);
        snprintf(backup, sizeof(backup), "%s.bak", job->target);
        u32 backSize = 0;
        u8* back = NULL;
        u32 oldSize = 0;
        u8* old = NULL;
        remove(temp);
        if(!luma_write_whole(temp, firm, firmSize) || (back = luma_read_whole(temp, LUMA_FIRM_MAX, &backSize)) == NULL || backSize != firmSize ||
           memcmp(back, firm, firmSize) != 0) {
            job->why = "Failed to write the new boot.firm: nothing was changed.";
            remove(temp);
            res = R_APP_IO_ERROR;
        } else if((old = luma_read_whole(job->target, LUMA_FIRM_MAX, &oldSize)) != NULL && !luma_write_whole(backup, old, oldSize)) {
            job->why = "Failed to keep the old boot.firm as boot.firm.bak: nothing was changed.";
            remove(temp);
            res = R_APP_IO_ERROR;
        } else {
            remove(job->target);
            if(rename(temp, job->target) != 0) {
                // Put the old one back (it is still in memory, and in boot.firm.bak).
                if(old != NULL) {
                    luma_write_whole(job->target, old, oldSize);
                }

                job->why = "Failed to put the new boot.firm in place: the old one is back.";
                res = R_APP_IO_ERROR;
            }
        }

        free(back);
        free(old);
    }

    free(firm);
    xferturn_release(turn);
    return res;
}

static void luma_thread(void* arg) {
    luma_job* job = (luma_job*) arg;
    job->result = job->kind == LUMA_JOB_CHECK ? luma_check(job) : luma_install(job);
    job->finished = true;
}

static void luma_restart_answered(ui_view* view, void* data, u32 response) {
    if(response == PROMPT_YES) {
        APT_HardwareResetAsync();
    }
}

static bool luma_start(luma_job* job, const char* title);

static void luma_install_answered(ui_view* view, void* data, u32 response) {
    luma_job* job = (luma_job*) data;
    if(response != PROMPT_YES) {
        free(job);
        return;
    }

    job->kind = LUMA_JOB_INSTALL;
    job->finished = false;
    job->why = NULL;
    luma_start(job, _("Updating Luma3DS"));
}

static void luma_update(ui_view* view, void* data, float* progress, char* text) {
    luma_job* job = (luma_job*) data;
    if(!job->finished) {
        return;
    }

    threadJoin(job->thread, U64_MAX);
    threadFree(job->thread);
    ui_pop();
    info_destroy(view);

    if(R_FAILED(job->result)) {
        error_display_res(NULL, NULL, job->result, job->why != NULL ? i18n_translate_text(job->why) : _("Failed to update Luma3DS."));
        free(job);
        return;
    }

    static char text2[512];
    u32 v[3] = {0, 0, 0};
    luma_version(&v[0], &v[1], &v[2]);
    if(job->kind == LUMA_JOB_CHECK) {
        u32 have = (v[0] << 16) | (v[1] << 8) | v[2];
        u32 latest = (job->latest[0] << 16) | (job->latest[1] << 8) | job->latest[2];
        if(have >= latest) {
            snprintf(text2, sizeof(text2), i18n_translate_text("This console has Luma3DS %lu.%lu.%lu, the latest (%s)."), v[0], v[1], v[2], job->tag);
            prompt_display_notify(_("Luma3DS"), text2, COLOR_TEXT, NULL, NULL, NULL);
            free(job);
            return;
        }

        const char* where = luma_sd_mode() == 0 ? _("/boot.firm in CTRNAND (Luma3DS starts from the console's own memory)") : _("/boot.firm on the SD card");
        snprintf(text2, sizeof(text2),
                 i18n_translate_text("Luma3DS %s is out; this console has %lu.%lu.%lu.\n\nUpdate it? NSA checks the download before it changes %s, and keeps the old one as boot.firm.bak."),
                 job->tag, v[0], v[1], v[2], where);
        prompt_display_yes_no(_("Luma3DS"), text2, COLOR_TEXT, job, NULL, luma_install_answered);
        return;
    }

    char optOut[128];
    string_copy(optOut, luma_path(LUMA_OPT_OUT), sizeof(optOut));
    FILE* f = luma_sd_mode() == 1 ? fopen(optOut, "rb") : NULL;
    if(f != NULL) {
        fclose(f);
    }

    snprintf(text2, sizeof(text2),
             i18n_translate_text(f != NULL ? "Luma3DS %s is installed: it starts with the console's next start. Its copy in CTRNAND stays as it was (/luma/.i_am_fine_with_outdated_luma_on_nand).\n\nRestart now?"
                                           : "Luma3DS %s is installed: it starts with the console's next start.\n\nRestart now?"),
             job->tag);
    free(job);
    prompt_display_yes_no(_("Luma3DS"), text2, COLOR_TEXT, NULL, NULL, luma_restart_answered);
}

static bool luma_start(luma_job* job, const char* title) {
    s32 priority = 0x30;
    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    if((job->thread = threadCreate(luma_thread, job, LUMA_STACK, priority + 1, -2, false)) == NULL) {
        free(job);
        error_display(NULL, NULL, "Failed to create the install thread.");
        return false;
    }

    info_display(title, "", false, job, luma_update, NULL);
    return true;
}

const char* luma_update_value() {
    static char text[24];
    u32 v[3];
    if(!luma_version(&v[0], &v[1], &v[2])) {
        return _("Not found");
    }

    snprintf(text, sizeof(text), "%lu.%lu.%lu", v[0], v[1], v[2]);
    return text;
}

void luma_update_open() {
    if(!luma_version(NULL, NULL, NULL)) {
        prompt_display_notify(_("Luma3DS"), _("This console does not run Luma3DS (or one too old to say its version): NSA cannot update it."), COLOR_TEXT, NULL, NULL,
                              NULL);
        return;
    }

    const char* target = luma_boot_firm();
    if(target == NULL) {
        error_display(NULL, NULL, _("Failed to open CTRNAND, where Luma3DS starts from."));
        return;
    }

    luma_job* job = (luma_job*) calloc(1, sizeof(luma_job));
    if(job == NULL) {
        error_display_res(NULL, NULL, R_APP_OUT_OF_MEMORY, _("Failed to update Luma3DS."));
        return;
    }

    job->kind = LUMA_JOB_CHECK;
    string_copy(job->target, target, sizeof(job->target));
    luma_start(job, _("Looking for Luma3DS's latest version"));
}
