#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <3ds.h>

#include "ftplog.h"
#include "stringutil.h"
#include "xferturn.h"

#ifndef NSA_FTPLOG
#define NSA_FTPLOG 0
#endif

#define FTPLOG_FLAG "/nsa/ftplog.flag"
#define FTPLOG_OLD_PATH "sdmc:/nsa/ftp-log-old.txt"
// The file is put aside (FTPLOG_OLD_PATH) at this size and a new one begins: twice this on the card at most.
#define FTPLOG_FILE_MAX (1024 * 1024)
#define FTPLOG_MEMORY (256 * 1024)
// Written this many bytes at a time, looking again whether the server is quiet between them.
#define FTPLOG_CHUNK (16 * 1024)
#define FTPLOG_QUIET_MS 3000
#define FTPLOG_NAP_MS 500

static LightLock ftplog_lock;         // The memory.
static LightLock ftplog_file_lock;    // Who writes the file (the thread, ftplog_flush); taken before the other one.
static bool ftplog_locks_ready = false;
static volatile bool ftplog_active = false;
static Thread ftplog_thread = NULL;
static LightEvent ftplog_wake;

static char* ftplog_ring = NULL;
static size_t ftplog_from = 0;
static size_t ftplog_used = 0;
static u32 ftplog_lost = 0;
static u64 ftplog_zero = 0;           // The ticks the times count from.
static volatile u64 ftplog_last = 0;  // osGetTime() of the last ftplog_busy().
static u32 ftplog_salt = 0;

static bool ftplog_wanted() {
    if(NSA_FTPLOG) {
        return true;
    }

    Handle file = 0;
    if(R_SUCCEEDED(FSUSER_OpenFileDirectly(&file, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), fsMakePath(PATH_ASCII, FTPLOG_FLAG), FS_OPEN_READ, 0))) {
        FSFILE_Close(file);
        return true;
    }

    return false;
}

bool ftplog_on() {
    return ftplog_active;
}

void ftplog_busy() {
    ftplog_last = osGetTime();
}

static void ftplog_put(const char* text, size_t n) {
    size_t at = (ftplog_from + ftplog_used) % FTPLOG_MEMORY;
    size_t first = n < FTPLOG_MEMORY - at ? n : FTPLOG_MEMORY - at;
    memcpy(ftplog_ring + at, text, first);
    memcpy(ftplog_ring, text + first, n - first);
    ftplog_used += n;
}

void ftplog_line(const char* format, ...) {
    if(!ftplog_active) {
        return;
    }

    char line[400];
    u32 ms = ftplog_ms(svcGetSystemTick() - ftplog_zero);
    int head = snprintf(line, sizeof(line), "%6lu.%03lu ", ms / 1000, ms % 1000);

    va_list args;
    va_start(args, format);
    int n = vsnprintf(line + head, sizeof(line) - (size_t) head - 1, format, args);
    va_end(args);
    if(n < 0) {
        return;
    }

    n += head;
    if(n > (int) sizeof(line) - 2) {
        n = (int) sizeof(line) - 2;
    }

    line[n++] = '\n';

    LightLock_Lock(&ftplog_lock);
    if(ftplog_ring != NULL) {
        char lost[48] = "";
        int m = ftplog_lost > 0 ? snprintf(lost, sizeof(lost), "(%lu lines did not fit in memory)\n", ftplog_lost) : 0;
        if(ftplog_used + (size_t) (n + m) > FTPLOG_MEMORY) {
            ftplog_lost++;
        } else {
            ftplog_put(lost, (size_t) m);
            ftplog_put(line, (size_t) n);
            ftplog_lost = 0;
        }
    }
    LightLock_Unlock(&ftplog_lock);
}

static bool ftplog_quiet() {
    xferturn_status turn;
    xferturn_get(&turn);
    return !turn.busy && osGetTime() - ftplog_last >= FTPLOG_QUIET_MS;
}

// `all`: to the end, whatever the server does.
static void ftplog_write(bool all) {
    LightLock_Lock(&ftplog_file_lock);
    if(ftplog_ring == NULL || ftplog_used == 0) {
        LightLock_Unlock(&ftplog_file_lock);
        return;
    }

    char* chunk = (char*) malloc(FTPLOG_CHUNK);
    FILE* f = chunk != NULL ? fopen(FTPLOG_PATH, "ab") : NULL;
    if(f != NULL) {
        setvbuf(f, NULL, _IONBF, 0);
        if(fseek(f, 0, SEEK_END) == 0 && ftell(f) > FTPLOG_FILE_MAX) {
            fclose(f);
            remove(FTPLOG_OLD_PATH);
            rename(FTPLOG_PATH, FTPLOG_OLD_PATH);
            f = fopen(FTPLOG_PATH, "ab");
            if(f != NULL) {
                setvbuf(f, NULL, _IONBF, 0);
            }
        }
    }

    while(f != NULL && (all || ftplog_quiet())) {
        LightLock_Lock(&ftplog_lock);
        size_t n = ftplog_used < FTPLOG_CHUNK ? ftplog_used : FTPLOG_CHUNK;
        size_t first = n < FTPLOG_MEMORY - ftplog_from ? n : FTPLOG_MEMORY - ftplog_from;
        memcpy(chunk, ftplog_ring + ftplog_from, first);
        memcpy(chunk + first, ftplog_ring, n - first);
        LightLock_Unlock(&ftplog_lock);
        if(n == 0 || fwrite(chunk, 1, n, f) != n) {
            break;
        }

        LightLock_Lock(&ftplog_lock);
        ftplog_from = (ftplog_from + n) % FTPLOG_MEMORY;
        ftplog_used -= n;
        LightLock_Unlock(&ftplog_lock);
    }

    if(f != NULL) {
        fclose(f);
    }

    free(chunk);
    LightLock_Unlock(&ftplog_file_lock);
}

void ftplog_flush() {
    if(ftplog_active) {
        ftplog_write(true);
    }
}

static void ftplog_main(void* arg) {
    while(ftplog_active) {
        LightEvent_WaitTimeout(&ftplog_wake, FTPLOG_NAP_MS * 1000000LL);
        if(ftplog_active && ftplog_used > 0 && ftplog_quiet()) {
            ftplog_write(false);
        }
    }
}

void ftplog_start(const char* setup) {
    if(!ftplog_locks_ready) {
        LightLock_Init(&ftplog_lock);
        LightLock_Init(&ftplog_file_lock);
        LightEvent_Init(&ftplog_wake, RESET_ONESHOT);
        ftplog_locks_ready = true;
    }

    if(ftplog_active || !ftplog_wanted() || (ftplog_ring = (char*) malloc(FTPLOG_MEMORY)) == NULL) {
        return;
    }

    // The codes of the names (ftplog_path): from a number of this console's that is not in the log.
    u64 seed = 0;
    CFGU_GenHashConsoleUnique(0xFB1A0, &seed);
    ftplog_salt = (u32) seed ^ (u32) (seed >> 32);

    ftplog_from = ftplog_used = 0;
    ftplog_lost = 0;
    ftplog_zero = svcGetSystemTick();
    ftplog_busy();
    ftplog_active = true;
    // Below every other thread of NSA's, on the app's core.
    ftplog_thread = threadCreate(ftplog_main, NULL, 0x4000, 0x3E, 0, false);

    time_t now = time(NULL);
    struct tm t;
    gmtime_r(&now, &t);
    ftplog_line("---- server on, %04d-%02d-%02d %02d:%02d:%02d, NSA %s, %s", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec,
                VERSION_STRING, setup);
}

void ftplog_stop() {
    if(!ftplog_active) {
        return;
    }

    ftplog_line("---- server off");
    ftplog_active = false;
    LightEvent_Signal(&ftplog_wake);
    if(ftplog_thread != NULL) {
        threadJoin(ftplog_thread, U64_MAX);
        threadFree(ftplog_thread);
        ftplog_thread = NULL;
    }

    ftplog_write(true);
    LightLock_Lock(&ftplog_file_lock);
    LightLock_Lock(&ftplog_lock);
    free(ftplog_ring);
    ftplog_ring = NULL;
    ftplog_used = 0;
    LightLock_Unlock(&ftplog_lock);
    LightLock_Unlock(&ftplog_file_lock);
}

void ftplog_path(const char* vpath, char* out, size_t size) {
    static const char* const known[] = {"3ds", "nsa", "luma", "cias", "Nintendo 3DS"};
    size_t used = 0;
    out[0] = '\0';
    const char* p = vpath;
    while(*p == '/' && used + 1 < size) {
        const char* name = ++p;
        size_t n = strcspn(name, "/");
        p = name + n;
        if(n == 0 && *p == '/') {
            continue;
        }

        out[used++] = '/';
        out[used] = '\0';
        if(n == 0) {
            break;
        }

        bool plain = false;
        for(size_t i = 0; i < sizeof(known) / sizeof(*known); i++) {
            plain = plain || (strlen(known[i]) == n && strncasecmp(known[i], name, n) == 0);
        }

        if(plain) {
            used += (size_t) snprintf(out + used, size - used, "%.*s", (int) n, name);
        } else {
            u32 hash = 2166136261u ^ ftplog_salt;
            for(size_t i = 0; i < n; i++) {
                hash = (hash ^ (u8) name[i]) * 16777619u;
            }

            // The extension, when it looks like one.
            size_t dot = n;
            while(dot > 0 && n - dot <= 5 && isalnum((unsigned char) name[dot - 1])) {
                dot--;
            }

            bool extension = dot > 1 && dot < n && name[dot - 1] == '.';
            used += (size_t) snprintf(out + used, size - used, "~%04lx%.*s", (hash ^ (hash >> 16)) & 0xFFFF,
                                      extension ? (int) (n - dot + 1) : 0, extension ? name + dot - 1 : "");
        }

        if(used >= size) {
            break;
        }
    }
}
