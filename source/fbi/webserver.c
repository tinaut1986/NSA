#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>

#include "../core/netpoll.h"
#include <jansson.h>

#include "datetime.h"
#include "ftpserver.h"
#include "linkserver.h"
#include "settings.h"
#include "section.h"
#include "relaunch.h"
#include "dlqueue.h"
#include "remotehelp.h"
#include "foldersize.h"
#include "launch3dsx.h"
#include "remapweb.h"
#include "storelist.h"
#include "viewers.h"
#include "webmanage.h"
#include "websystem.h"
#include "transfer.h"
#include "webserver.h"
#include "action/action.h"
#include "task/uitask.h"
#include "../core/backdrop.h"
#include "../core/bgmusic.h"
#include "../core/core.h"
#include "../core/speedlog.h"
#include "../core/themefile.h"
#include "../core/xferturn.h"
#include "../core/input.h"
#include "../core/ui/ui.h"
#include "../core/data/smdh.h"

#define WEB_PATH_MAX 512
#define WEB_HEAD_MAX 8192
#define WEB_IO_SIZE (64 * 1024)
#define WEB_FILE_BUFFER (256 * 1024)
#define WEB_NAP_MS 10
#define WEB_SEND_CHUNK (64 * 1024)
// SO_RCVBUF / SO_SNDBUF of the listening socket (0: the system's); see webserver_start.
#define WEB_SOCKET_BUFFER (32 * 1024)
#define WEB_IDLE_MS 30000
// A file transfer stalled this long gives up when another request is waiting: the page is served one
// request at a time, and the 3DS does not always see a client's reset.
#define WEB_STALL_MS 10000
// A new connection that sends nothing (a browser's speculative preconnect) gives up after this: the page is served
// one request at a time, so it would keep every real request waiting.
#define WEB_FIRST_BYTE_MS 4000
#define WEB_PIN_DIGITS 6
#define WEB_FAILS_MAX 10
#define WEB_LOCK_MS 60000

static Thread web_thread = NULL;
static volatile bool web_run = false;
static bool web_paused = false;
static bool web_retry = false;
static u64 web_retry_next = 0;
static u64 web_retry_end = 0;
static int web_listen = -1;
static volatile int web_client = -1;
static u32 web_ip = 0;
static char web_status[48] = "Off";
static char web_pin[WEB_PIN_DIGITS + 1] = "";
static bool web_open = false;                 // No PIN is asked (settings: none).
static volatile u32 web_asked_until = 0;      // osGetTime() as u32: the toast with the PIN shows until then.
#define WEB_ASK_TOAST_MS 15000
static u32 web_fails = 0;
static u64 web_locked_until = 0;
static char* web_io = NULL;
// The transfer turn (xferturn.h) held by the file going up or down, and its socket; 0 / -1 when none.
static u32 web_turn = 0;
static int web_turn_fd = -1;

typedef struct {
    int fd;
    char head[WEB_HEAD_MAX + 1];
    u32 headLen;            // Bytes of the request's head.
    u32 have;               // Bytes read in total (the head and the start of the body).
    char method[8];
    char path[WEB_PATH_MAX];
    char query[1024];
    u64 contentLength;
    u64 rangeFrom;
    bool hasRange;
    char pin[16];           // From the cookie or the X-Pin header.
    bool pinHeader;         // ...it came in the header.
} web_request;

// ---- sockets (as the FTP server's: libctru has one SOC session, so never block in poll) ----

static void web_close_socket(int* fd) {
    if(*fd >= 0) {
        shutdown(*fd, SHUT_RDWR);
        close(*fd);
        *fd = -1;
    }
}

// The socket of a file transfer that holds the turn waits inside poll(), a few ms at a time, as the
// FTP server's does (ftp_wait_fd).
static bool web_wait_fd(int fd, short events, int timeoutMs) {
    bool owner = web_turn != 0 && fd == web_turn_fd;
    int waited = 0;
    while(web_run) {
        struct pollfd p = {.fd = fd, .events = events, .revents = 0};
        bool polls = owner && net_owner_polls((u32) waited);
        u64 start = polls ? osGetTime() : 0;
        int r = polls ? net_poll_owner(&p, 1, NET_OWNER_POLL_MS) : poll(&p, 1, 0);
        if(r > 0) {
            return (p.revents & (events | POLLHUP | POLLERR)) != 0;
        }

        if(r < 0) {
            return false;
        }

        // Short naps while data flows, longer once idle (see ftp_wait_fd).
        if(polls) {
            u64 took = osGetTime() - start;
            waited += took > 0 ? (int) took : 1;
        } else {
            int nap = (int) net_nap_ms((u32) waited);
            svcSleepThread((s64) nap * 1000000);
            waited += nap;
        }
        if(timeoutMs > 0 && waited >= timeoutMs) {
            return false;
        }
    }

    return false;
}

// A file transfer's wait, up to WEB_IDLE_MS; after WEB_STALL_MS with nothing, it gives up if another
// request is waiting (see WEB_STALL_MS).
static bool web_wait_transfer(int fd, short events) {
    for(int waited = 0; waited < WEB_IDLE_MS; waited += WEB_STALL_MS) {
        if(web_wait_fd(fd, events, WEB_STALL_MS)) {
            return true;
        }

        struct pollfd p = {.fd = web_listen, .events = POLLIN, .revents = 0};
        if(!web_run || (poll(&p, 1, 0) > 0 && (p.revents & POLLIN) != 0)) {
            return false;
        }
    }

    return false;
}

// `log` (may be NULL) gets the time spent waiting for room and inside send().
static bool web_send_logged(int fd, const char* data, size_t n, speedlog* log) {
    while(n > 0) {
        u64 start = speedlog_ticks();
        bool ready = web_wait_transfer(fd, POLLOUT);
        speedlog_wait(log, speedlog_ticks() - start);
        if(!ready) {
            return false;
        }

        // The sockets do not block (net_set_nonblocking): what does not fit now waits for room.
        start = speedlog_ticks();
        ssize_t w = send(fd, data, n > WEB_SEND_CHUNK ? WEB_SEND_CHUNK : n, 0);
        speedlog_net(log, w > 0 ? (u64) w : 0, speedlog_ticks() - start);
        if(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }

        if(w <= 0) {
            return false;
        }

        data += w;
        n -= (size_t) w;
    }

    return true;
}

static bool web_send_all(int fd, const char* data, size_t n) {
    return web_send_logged(fd, data, n, NULL);
}

// ---- responses ----

static const char* web_status_text(int status) {
    switch(status) {
        case 200: return "OK";
        case 206: return "Partial Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        default: return "Error";
    }
}

// The head of a response. `length` < 0 sends none (the connection closing ends the body).
static bool web_send_head(web_request* r, int status, const char* type, s64 length, const char* extra) {
    char head[512];
    int n = snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nConnection: close\r\n", status, web_status_text(status), type);
    if(extra == NULL || strstr(extra, "Cache-Control") == NULL) {
        n += snprintf(head + n, sizeof(head) - n, "Cache-Control: no-store\r\n");
    }

    if(length >= 0) {
        n += snprintf(head + n, sizeof(head) - n, "Content-Length: %lld\r\n", (long long) length);
    }

    if(extra != NULL) {
        n += snprintf(head + n, sizeof(head) - n, "%s", extra);
    }

    n += snprintf(head + n, sizeof(head) - n, "\r\n");
    return web_send_all(r->fd, head, (size_t) n);
}

static void web_send_text(web_request* r, int status, const char* type, const char* body) {
    size_t len = strlen(body);
    if(web_send_head(r, status, type, (s64) len, NULL)) {
        web_send_all(r->fd, body, len);
    }
}

static void web_send_json(web_request* r, int status, json_t* json) {
    char* text = json_dumps(json, JSON_COMPACT);
    json_decref(json);
    if(text == NULL) {
        web_send_text(r, 500, "text/plain", "out of memory");
        return;
    }

    web_send_text(r, status, "application/json", text);
    free(text);
}

static void web_send_error(web_request* r, int status, const char* message) {
    web_send_json(r, status, json_pack("{s:b,s:s}", "ok", 0, "error", message));
}

static void web_send_ok(web_request* r) {
    web_send_json(r, 200, json_pack("{s:b}", "ok", 1));
}

// ---- one transfer at a time ----

// What moves data now, for the page: null when nothing does.
static json_t* web_transfer_json() {
    xferturn_status status;
    xferturn_get(&status);
    if(!status.busy) {
        return json_null();
    }

    return json_pack("{s:s,s:s,s:I,s:I,s:i,s:i}", "kind", xferturn_kind_name(status.kind), "name", status.name, "done", (json_int_t) status.done,
                     "total", (json_int_t) status.total, "kbs", (int) status.kbs, "seconds", (int) status.seconds);
}

// 503 with what holds the turn: the page says so and lets the user try again when it ends.
static void web_send_busy(web_request* r) {
    char text[128];
    if(!xferturn_describe(text, sizeof(text))) {
        string_copy(text, "Busy", sizeof(text));
    }

    web_send_json(r, 503, json_pack("{s:b,s:s,s:o}", "ok", 0, "error", text, "busy", web_transfer_json()));
}

// Files from this size up take the turn to go down; smaller ones (a text, a picture) do not.
#define WEB_TURN_MIN_GET (1024 * 1024)

static bool web_take_turn(web_request* r, const char* vpath, u64 total, bool incoming) {
    web_turn = xferturn_take(XFER_WEB, vpath, total);
    if(web_turn == 0) {
        web_send_busy(r);
        return false;
    }

    xferturn_incoming(web_turn, incoming);

    web_turn_fd = r->fd;
    return true;
}

static void web_release_turn() {
    xferturn_release(web_turn);
    web_turn = 0;
    web_turn_fd = -1;
}

// ---- request ----

static int web_hex(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// The value of `key` in the query, decoded; false when it is not there.
static bool web_query_get(const char* query, const char* key, char* out, size_t cap) {
    size_t keyLen = strlen(key);
    for(const char* p = query; *p != '\0'; ) {
        const char* end = strchr(p, '&');
        size_t len = end != NULL ? (size_t) (end - p) : strlen(p);
        if(len > keyLen && strncmp(p, key, keyLen) == 0 && p[keyLen] == '=') {
            size_t n = 0;
            for(const char* c = p + keyLen + 1; c < p + len && n + 1 < cap; c++) {
                if(*c == '%' && c + 2 < p + len && web_hex(c[1]) >= 0 && web_hex(c[2]) >= 0) {
                    out[n++] = (char) (web_hex(c[1]) * 16 + web_hex(c[2]));
                    c += 2;
                } else if(*c == '+') {
                    out[n++] = ' ';
                } else {
                    out[n++] = *c;
                }
            }

            out[n] = '\0';
            return true;
        }

        p = end != NULL ? end + 1 : p + len;
    }

    return false;
}

// Reads the request's head. False when the connection should just be dropped.
static bool web_read_head(web_request* r) {
    r->have = 0;
    for(;;) {
        int waitMs = r->have == 0 ? WEB_FIRST_BYTE_MS : WEB_IDLE_MS;
        if(r->have >= WEB_HEAD_MAX || !web_wait_fd(r->fd, POLLIN, waitMs)) {
            return false;
        }

        ssize_t n = net_recv(r->fd, r->head + r->have, WEB_HEAD_MAX - r->have, waitMs);
        if(n <= 0) {
            return false;
        }

        // A TLS handshake (0x16) or an SSLv2 hello (0x80): the browser is forcing https:// on this plain HTTP port.
        // Closing at once lets it fall back to http://; waiting for a head that never comes would hold the server.
        if(r->have == 0 && ((unsigned char) r->head[0] == 0x16 || (unsigned char) r->head[0] == 0x80)) {
            return false;
        }

        r->have += (u32) n;
        r->head[r->have] = '\0';
        char* end = strstr(r->head, "\r\n\r\n");
        if(end != NULL) {
            r->headLen = (u32) (end - r->head) + 4;
            *end = '\0';
            return true;
        }
    }
}

static void web_parse_head(web_request* r) {
    char* line = r->head;
    char* next = strstr(line, "\r\n");
    if(next != NULL) {
        *next = '\0';
        next += 2;
    }

    // METHOD target HTTP/1.1
    char target[WEB_PATH_MAX + 1024];
    target[0] = '\0';
    sscanf(line, "%7s %1535s", r->method, target);
    char* q = strchr(target, '?');
    if(q != NULL) {
        *q = '\0';
        string_copy(r->query, q + 1, sizeof(r->query));
    } else {
        r->query[0] = '\0';
    }

    string_copy(r->path, target, sizeof(r->path));

    r->contentLength = 0;
    r->hasRange = false;
    r->rangeFrom = 0;
    r->pin[0] = '\0';
    r->pinHeader = false;

    while(next != NULL && *next != '\0') {
        char* eol = strstr(next, "\r\n");
        if(eol != NULL) {
            *eol = '\0';
        }

        if(strncasecmp(next, "Content-Length:", 15) == 0) {
            r->contentLength = strtoull(next + 15, NULL, 10);
        } else if(strncasecmp(next, "Range:", 6) == 0) {
            const char* eq = strstr(next, "bytes=");
            if(eq != NULL) {
                r->hasRange = true;
                r->rangeFrom = strtoull(eq + 6, NULL, 10);
            }
        } else if(strncasecmp(next, "X-Pin:", 6) == 0) {
            const char* v = next + 6;
            while(*v == ' ') {
                v++;
            }

            string_copy(r->pin, v, sizeof(r->pin));
            r->pinHeader = true;
        } else if(strncasecmp(next, "Cookie:", 7) == 0 && !r->pinHeader) {
            const char* c = strstr(next + 7, "pin=");
            if(c != NULL) {
                c += 4;
                size_t n = strcspn(c, "; ");
                if(n < sizeof(r->pin)) {
                    memcpy(r->pin, c, n);
                    r->pin[n] = '\0';
                }
            }
        }

        next = eol != NULL ? eol + 2 : NULL;
    }
}

// ---- the PIN ----

static bool web_check_pin(web_request* r) {
    u64 now = osGetTime();
    if(web_locked_until > now) {
        return false;
    }

    // Anything that changes something needs the header: a page of another site cannot send it.
    bool reads = strcmp(r->method, "GET") == 0;
    // No PIN: reads are free; what changes something still needs the (empty) header, which a page of another site cannot send.
    if(web_open) {
        return reads || r->pinHeader;
    }

    if(r->pin[0] != '\0' && strcmp(r->pin, web_pin) == 0 && (reads || r->pinHeader)) {
        web_fails = 0;
        if(strcmp(r->path, "/api/info") == 0) {
            web_asked_until = 0;   // The page signed in: the toast has done its job.
        }

        return true;
    }

    // Someone asks and has no valid PIN: the console shows it (a toast that comes back only once the last one is gone).
    if(web_asked_until == 0 || (s32) (web_asked_until - (u32) now) <= 0) {
        web_asked_until = (u32) now + WEB_ASK_TOAST_MS;
    }

    if(r->pin[0] != '\0' && ++web_fails >= WEB_FAILS_MAX) {
        web_fails = 0;
        web_locked_until = now + WEB_LOCK_MS;
    }

    return false;
}

// ---- paths ----

// "/dir/file" as "sdmc:/dir/file"; false for anything that is not a plain path inside the SD card.
static bool web_real_path(const char* vpath, char* out, size_t cap) {
    if(vpath[0] != '/' || strlen(vpath) + 6 >= cap) {
        return false;
    }

    for(const char* c = vpath; *c != '\0'; c++) {
        if((unsigned char) *c < 0x20 || *c == '\\' || *c == ':') {
            return false;
        }
    }

    for(const char* part = vpath + 1; part != NULL && *part != '\0'; ) {
        const char* slash = strchr(part, '/');
        size_t len = slash != NULL ? (size_t) (slash - part) : strlen(part);
        if((len == 2 && part[0] == '.' && part[1] == '.') || (len == 1 && part[0] == '.')) {
            return false;
        }

        part = slash != NULL ? slash + 1 : NULL;
    }

    snprintf(out, cap, "sdmc:%s", vpath);
    return true;
}

static bool web_path_param(web_request* r, const char* key, char* vpath, size_t vcap, char* rpath, size_t rcap) {
    if(!web_query_get(r->query, key, vpath, vcap) || !web_real_path(vpath, rpath, rcap)) {
        web_send_error(r, 400, "bad path");
        return false;
    }

    return true;
}

// ---- API ----

static void web_api_info(web_request* r) {
    char name[64] = "";
    transfer_local_name(name, sizeof(name));

    FS_ArchiveResource resource = {0};
    u64 total = 0;
    u64 free_ = 0;
    if(R_SUCCEEDED(FSUSER_GetArchiveResource(&resource, SYSTEM_MEDIATYPE_SD))) {
        total = (u64) resource.totalClusters * resource.clusterSize;
        free_ = (u64) resource.freeClusters * resource.clusterSize;
    }

    u8 battery = 0;
    u8 charging = 0;
    PTMU_GetBatteryLevel(&battery);
    PTMU_GetBatteryChargeState(&charging);

    web_send_json(r, 200, json_pack("{s:b,s:s,s:s,s:I,s:I,s:i,s:b,s:o}", "ok", 1, "console", name, "version", VERSION_STRING,
                                    "free", (json_int_t) free_, "total", (json_int_t) total, "battery", (int) battery, "charging", charging != 0,
                                    "transfer", web_transfer_json()));
}

static void web_api_list(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath))) {
        return;
    }

    DIR* dir = opendir(rpath);
    if(dir == NULL) {
        web_send_error(r, 404, "no such folder");
        return;
    }

    json_t* list = json_array();
    struct dirent* entry;
    while((entry = readdir(dir)) != NULL) {
        if(strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char full[WEB_PATH_MAX * 2];
        snprintf(full, sizeof(full), "%s%s%s", rpath, rpath[strlen(rpath) - 1] == '/' ? "" : "/", entry->d_name);

        struct stat st;
        if(stat(full, &st) != 0) {
            continue;
        }

        u64 mtime = 0;
        archive_getmtime(full, &mtime);   // libctru's stat gives 0.
        json_array_append_new(list, json_pack("{s:s,s:b,s:I,s:I}", "name", entry->d_name, "dir", S_ISDIR(st.st_mode), "size", (json_int_t) st.st_size, "mtime", (json_int_t) mtime));
    }

    closedir(dir);
    web_send_json(r, 200, json_pack("{s:b,s:o}", "ok", 1, "files", list));
}

static void web_api_get_file(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath))) {
        return;
    }

    struct stat st;
    FILE* f = stat(rpath, &st) == 0 && !S_ISDIR(st.st_mode) ? fopen(rpath, "rb") : NULL;
    if(f == NULL) {
        web_send_error(r, 404, "no such file");
        return;
    }

    u64 size = (u64) st.st_size;
    u64 from = r->hasRange && r->rangeFrom < size ? r->rangeFrom : 0;
    bool partial = r->hasRange && from > 0;

    if(size - from >= WEB_TURN_MIN_GET && !web_take_turn(r, vpath, size - from, false)) {
        fclose(f);
        return;
    }

    const char* name = strrchr(vpath, '/');
    name = name != NULL ? name + 1 : vpath;
    char extra[400];
    int n = snprintf(extra, sizeof(extra), "Accept-Ranges: bytes\r\nContent-Disposition: attachment; filename=\"%.200s\"\r\n", name);
    if(partial) {
        snprintf(extra + n, sizeof(extra) - n, "Content-Range: bytes %llu-%llu/%llu\r\n", (unsigned long long) from, (unsigned long long) (size - 1), (unsigned long long) size);
    }

    if(!web_send_head(r, partial ? 206 : 200, "application/octet-stream", (s64) (size - from), extra)) {
        fclose(f);
        web_release_turn();
        return;
    }

    fseek(f, (long) from, SEEK_SET);
    speedlog* log = speedlog_begin("web-down", vpath, size - from);
    u64 sent = 0;
    bool ok = true;
    while(ok) {
        u64 start = speedlog_ticks();
        size_t got = fread(web_io, 1, WEB_IO_SIZE, f);
        speedlog_disk(log, got, speedlog_ticks() - start);
        if(got == 0) {
            break;
        }

        ok = web_send_logged(r->fd, web_io, got, log);
        sent += got;
        xferturn_progress(web_turn, sent);
    }

    fclose(f);
    web_release_turn();
    speedlog_end(log, ok);
}

static void web_api_put_file(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath))) {
        return;
    }

    if(!web_take_turn(r, vpath, r->contentLength, true)) {
        return;
    }

    char part[WEB_PATH_MAX + 16];
    snprintf(part, sizeof(part), "%s.part", rpath);
    FILE* f = fopen(part, "wb");
    if(f == NULL) {
        web_release_turn();
        web_send_error(r, 500, "cannot create the file");
        return;
    }

    // Big writes to the SD card, not one per piece the network hands over (see the FTP server's STOR).
    setvbuf(f, NULL, _IOFBF, WEB_FILE_BUFFER);

    // Its whole size first: the card writes faster so (issue #26), and a card without room says so at once.
    if(r->contentLength > 0 && ftruncate(fileno(f), (off_t) r->contentLength) != 0) {
        fclose(f);
        remove(part);
        web_release_turn();
        web_send_error(r, 507, "not enough free space on the SD card");
        return;
    }

    // What came with the head, then the rest.
    u64 left = r->contentLength;
    u32 early = r->have - r->headLen;
    if(early > left) {
        early = (u32) left;
    }

    speedlog* log = speedlog_begin("web-up", vpath, r->contentLength);
    bool ok = early == 0 || fwrite(r->head + r->headLen, 1, early, f) == early;
    bool gone = false;   // The client went away: nobody to answer.
    left -= early;
    while(ok && left > 0) {
        u64 start = speedlog_ticks();
        bool ready = web_wait_transfer(r->fd, POLLIN);
        speedlog_wait(log, speedlog_ticks() - start);
        if(!ready) {
            ok = false;
            gone = true;
            break;
        }

        start = speedlog_ticks();
        // The socket said it is readable: nothing within a second means a client that reset (the 3DS flags
        // the socket but recv() keeps saying "not yet").
        ssize_t n = net_recv(r->fd, web_io, left > WEB_IO_SIZE ? WEB_IO_SIZE : (size_t) left, 1000);
        speedlog_net(log, n > 0 ? (u64) n : 0, speedlog_ticks() - start);
        if(n <= 0) {
            ok = false;
            gone = true;
            break;
        }

        start = speedlog_ticks();
        bool written = fwrite(web_io, 1, (size_t) n, f) == (size_t) n;
        speedlog_disk(log, (u64) n, speedlog_ticks() - start);
        if(!written) {
            ok = false;
            break;
        }

        left -= (u64) n;
        xferturn_progress(web_turn, r->contentLength - left);
    }

    web_release_turn();
    u64 closing = speedlog_ticks();
    if(fclose(f) != 0) {
        ok = false;
    }

    speedlog_disk(log, 0, speedlog_ticks() - closing);
    speedlog_end(log, ok);

    if(ok) {
        remove(rpath);
        ok = rename(part, rpath) == 0;
    }

    if(!ok) {
        remove(part);
        if(!gone) {
            web_send_error(r, 500, "the upload failed");
        }

        return;
    }

    web_send_ok(r);
}

static void web_api_delete_file(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath))) {
        return;
    }

    if(strcmp(vpath, "/") == 0) {
        web_send_error(r, 403, "not the root of the SD card");
        return;
    }

    struct stat st;
    if(stat(rpath, &st) != 0) {
        web_send_error(r, 404, "no such file");
        return;
    }

    Result res = 0;
    FS_Archive sd = 0;
    FS_Path* fsPath = fs_make_path_utf8(vpath);
    if(fsPath == NULL) {
        web_send_error(r, 500, "out of memory");
        return;
    }

    if(R_SUCCEEDED(res = fs_open_archive(&sd, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        res = S_ISDIR(st.st_mode) ? fs_delete_dir_recursively(sd, vpath) : FSUSER_DeleteFile(sd, *fsPath);
        fs_close_archive(sd);
    }

    fs_free_path_utf8(fsPath);
    if(R_FAILED(res)) {
        char text[48];
        snprintf(text, sizeof(text), "delete failed (%08lX)", res);
        web_send_error(r, 500, text);
        return;
    }

    web_send_ok(r);
}

static void web_api_mkdir(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath))) {
        return;
    }

    if(mkdir(rpath, 0777) != 0 && errno != EEXIST) {
        web_send_error(r, 500, "cannot create the folder");
        return;
    }

    web_send_ok(r);
}

static void web_api_rename(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    char vto[WEB_PATH_MAX];
    char rto[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath)) || !web_path_param(r, "to", vto, sizeof(vto), rto, sizeof(rto))) {
        return;
    }

    struct stat st;
    if(stat(rto, &st) == 0) {
        web_send_error(r, 409, "that name is taken");
        return;
    }

    if(rename(rpath, rto) != 0) {
        web_send_error(r, 500, "cannot rename");
        return;
    }

    web_send_ok(r);
}

// Copies a file or a folder tree (stdio, on the web thread). `depth` stops a runaway tree.
static bool web_copy_tree(const char* from, const char* to, int depth) {
    struct stat st;
    if(depth > 24 || stat(from, &st) != 0) {
        return false;
    }

    if(S_ISDIR(st.st_mode)) {
        if(mkdir(to, 0777) != 0 && errno != EEXIST) {
            return false;
        }

        DIR* dir = opendir(from);
        if(dir == NULL) {
            return false;
        }

        bool ok = true;
        struct dirent* ent;
        while(ok && (ent = readdir(dir)) != NULL) {
            if(strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                continue;
            }

            char a[WEB_PATH_MAX + 8];
            char b[WEB_PATH_MAX + 8];
            if(snprintf(a, sizeof(a), "%s/%s", from, ent->d_name) >= (int) sizeof(a) || snprintf(b, sizeof(b), "%s/%s", to, ent->d_name) >= (int) sizeof(b)) {
                ok = false;
            } else {
                ok = web_copy_tree(a, b, depth + 1);
            }
        }

        closedir(dir);
        return ok;
    }

    FILE* in = fopen(from, "rb");
    if(in == NULL) {
        return false;
    }

    FILE* out = fopen(to, "wb");
    if(out == NULL) {
        fclose(in);
        return false;
    }

    u8* buf = (u8*) malloc(64 * 1024);
    bool ok = buf != NULL;
    size_t n;
    while(ok && (n = fread(buf, 1, 64 * 1024, in)) > 0) {
        ok = fwrite(buf, 1, n, out) == n;
    }

    free(buf);
    fclose(in);
    ok = (fclose(out) == 0) && ok;
    if(!ok) {
        remove(to);
    }

    return ok;
}

static void web_api_copy(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    char vto[WEB_PATH_MAX];
    char rto[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath)) || !web_path_param(r, "to", vto, sizeof(vto), rto, sizeof(rto))) {
        return;
    }

    struct stat st;
    if(stat(rpath, &st) != 0) {
        web_send_error(r, 404, "no such file");
        return;
    }

    if(stat(rto, &st) == 0) {
        web_send_error(r, 409, "that name is taken");
        return;
    }

    // A folder cannot be copied into itself.
    size_t len = strlen(vpath);
    if(strncmp(vto, vpath, len) == 0 && (vto[len] == '/' || vto[len] == '\0')) {
        web_send_error(r, 400, "cannot copy a folder into itself");
        return;
    }

    if(!web_copy_tree(rpath, rto, 0)) {
        web_send_error(r, 500, "the copy failed");
        return;
    }

    web_send_ok(r);
}

static void web_api_install(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath))) {
        return;
    }

    if(relaunch_pending()) {
        web_send_error(r, 409, "NSA is restarting into the build just installed");
        return;
    }

    char error[128] = "";
    if(!ftpserver_install(vpath, error, sizeof(error))) {
        web_send_error(r, 500, error);
        return;
    }

    web_send_json(r, 200, json_pack("{s:b,s:b}", "ok", 1, "restarting", relaunch_pending()));
}

// ---- the page ----

// `cache`: the browser may keep it for an hour (icons and the font only change with a new build).
static void web_send_romfs(web_request* r, const char* path, const char* type, bool cache) {
    FILE* f = fopen(path, "rb");
    if(f == NULL) {
        web_send_text(r, 404, "text/plain", "missing from this build");
        return;
    }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if(size < 0 || !web_send_head(r, 200, type, size, cache ? "Cache-Control: max-age=3600\r\n" : NULL)) {
        fclose(f);
        return;
    }

    size_t got;
    bool ok = true;
    while(ok && (got = fread(web_io, 1, WEB_IO_SIZE, f)) > 0) {
        ok = web_send_all(r->fd, web_io, got);
    }

    fclose(f);
}

// ---- the console's theme, for the page to look the same ----

static void web_color(char* out, u32 color) {
    snprintf(out, 8, "#%02x%02x%02x", (unsigned) (color & 0xFF), (unsigned) ((color >> 8) & 0xFF), (unsigned) ((color >> 16) & 0xFF));
}

// Public: only colours and shapes, and the login page wears them too.
static void web_send_theme(web_request* r) {
    const theme_current* t = theme();
    char background[8], surface[8], border[8], text[8], muted[8], success[8], danger[8], warning[8], accent[8], onAccent[8], soft[8];
    web_color(background, t->palette->background);
    web_color(surface, t->palette->surface);
    web_color(border, t->palette->border);
    web_color(text, t->palette->text);
    web_color(muted, t->palette->textMuted);
    web_color(success, t->palette->success);
    web_color(danger, t->palette->danger);
    web_color(warning, t->palette->warning);
    web_color(accent, t->accent);
    web_color(onAccent, t->onAccent);
    web_color(soft, t->accentSoft);

    web_send_json(r, 200, json_pack("{s:s,s:b,s:b,s:f,s:f,s:f,s:{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s}}",
                                    "theme", t->def->id, "night", t->night, "pixel", t->def->pixelFont,
                                    "radius", (double) t->def->radius, "radiusSmall", (double) t->def->radiusSmall, "border", (double) t->def->border,
                                    "colors", "background", background, "surface", surface, "border", border, "text", text, "muted", muted,
                                    "success", success, "danger", danger, "warning", warning, "accent", accent, "onAccent", onAccent, "accentSoft", soft));
}

// ---- titles ----

static bool web_parse_title(web_request* r, title_info* title) {
    char id[32] = "";
    char media[8] = "";
    if(!web_query_get(r->query, "id", id, sizeof(id)) || !web_query_get(r->query, "media", media, sizeof(media)) || strlen(id) != 16) {
        web_send_error(r, 400, "bad title");
        return false;
    }

    memset(title, 0, sizeof(*title));
    title->titleId = strtoull(id, NULL, 16);
    title->mediaType = strcmp(media, "nand") == 0 ? MEDIATYPE_NAND : strcmp(media, "card") == 0 ? MEDIATYPE_GAME_CARD : MEDIATYPE_SD;

    // As in web_api_titles: AM is only asked about a card that is there and is a 3DS one.
    if(title->mediaType == MEDIATYPE_GAME_CARD && task_titles_card_state() != TASK_CARD_CTR) {
        web_send_error(r, 404, "no such title");
        return false;
    }

    AM_TitleEntry entry;
    if(R_FAILED(AM_GetTitleInfo(title->mediaType, 1, &title->titleId, &entry))) {
        web_send_error(r, 404, "no such title");
        return false;
    }

    title->version = entry.version;
    title->installedSize = entry.size;
    return true;
}

static const char* web_kind_name(u64 id) {
    switch(title_kind_of(id)) {
        case TITLE_KIND_GAME: return "game";
        case TITLE_KIND_UPDATE: return "update";
        case TITLE_KIND_DLC: return "dlc";
        case TITLE_KIND_DEMO: return "demo";
        case TITLE_KIND_DSIWARE: return "dsiware";
        default: return "system";
    }
}

static const char* web_media_name(FS_MediaType media) {
    return media == MEDIATYPE_NAND ? "nand" : media == MEDIATYPE_GAME_CARD ? "card" : "sd";
}

static int web_compare_ids(const void* a, const void* b) {
    u64 x = *(const u64*) a;
    u64 y = *(const u64*) b;
    return x < y ? -1 : x > y ? 1 : 0;
}

// Fast: ids, kind, version and size only. The names and icons come title by title.
// The game card only when it is a 3DS one, as the Titles screen does: a DS card has no titles for AM to list, and asking
// anyway is the suspect of a Process9 (ARM9) crash (#79).
static void web_api_titles(web_request* r) {
    json_t* list = json_array();
    static const FS_MediaType media[3] = {MEDIATYPE_SD, MEDIATYPE_NAND, MEDIATYPE_GAME_CARD};
    for(u32 m = 0; m < 3; m++) {
        if(media[m] == MEDIATYPE_GAME_CARD && task_titles_card_state() != TASK_CARD_CTR) {
            continue;
        }

        u32 count = 0;
        if(R_FAILED(AM_GetTitleCount(media[m], &count)) || count == 0) {
            continue;
        }

        u64* ids = (u64*) calloc(count, sizeof(u64));
        if(ids == NULL) {
            continue;
        }

        if(R_SUCCEEDED(AM_GetTitleList(&count, media[m], count, ids))) {
            qsort(ids, count, sizeof(u64), web_compare_ids);
            for(u32 i = 0; i < count; i++) {
                AM_TitleEntry entry;
                if(R_FAILED(AM_GetTitleInfo(media[m], 1, &ids[i], &entry))) {
                    continue;
                }

                char id[17];
                snprintf(id, sizeof(id), "%016llX", (unsigned long long) ids[i]);
                char name[128];
                task_system_title_name(ids[i], name, sizeof(name));
                json_array_append_new(list, json_pack("{s:s,s:s,s:s,s:s,s:i,s:I}", "id", id, "name", name, "media", web_media_name(media[m]), "kind", web_kind_name(ids[i]),
                                                      "version", (int) entry.version, "size", (json_int_t) entry.size));
            }
        }

        free(ids);
    }

    web_send_json(r, 200, json_pack("{s:b,s:o}", "ok", 1, "titles", list));
}

// The title's SMDH, or NULL (a DSiWare title has none: it is not opened as a 3DS title).
static SMDH* web_read_smdh(title_info* title) {
    if(title_kind_of(title->titleId) == TITLE_KIND_DSIWARE) {
        return NULL;
    }

    static const u32 filePath[5] = {0x00000000, 0x00000000, 0x00000002, 0x6E6F6369, 0x00000000};
    u32 archivePath[4] = {(u32) (title->titleId & 0xFFFFFFFF), (u32) ((title->titleId >> 32) & 0xFFFFFFFF), title->mediaType, 0x00000000};

    SMDH* smdh = (SMDH*) calloc(1, sizeof(SMDH));
    if(smdh == NULL) {
        return NULL;
    }

    Handle file = 0;
    bool ok = false;
    if(R_SUCCEEDED(FSUSER_OpenFileDirectly(&file, ARCHIVE_SAVEDATA_AND_CONTENT, fs_make_path_binary(archivePath, sizeof(archivePath)),
                                           fs_make_path_binary(filePath, sizeof(filePath)), FS_OPEN_READ, 0))) {
        u32 got = 0;
        ok = R_SUCCEEDED(FSFILE_Read(file, &got, 0, smdh, sizeof(SMDH))) && got == sizeof(SMDH)
             && smdh->magic[0] == 'S' && smdh->magic[1] == 'M' && smdh->magic[2] == 'D' && smdh->magic[3] == 'H';
        FSFILE_Close(file);
    }

    if(!ok) {
        free(smdh);
        return NULL;
    }

    return smdh;
}

// Which kinds of data a title has (opening each archive is the slow part, so the page asks for it apart).
static void web_title_data_flags(title_info* title, bool* save, bool* ext, bool* boss) {
    bool game = title_kind_of(title->titleId) == TITLE_KIND_GAME || title_kind_of(title->titleId) == TITLE_KIND_DEMO;
    u32 extId = 0;
    *save = game && action_save_data_exists(title, SAVE_KIND_SAVE, &extId);
    *ext = game && action_save_data_exists(title, SAVE_KIND_EXT, &extId);
    *boss = game && action_save_data_exists(title, SAVE_KIND_BOSS, &extId);
}

static void web_api_title_data(web_request* r) {
    title_info title;
    if(!web_parse_title(r, &title)) {
        return;
    }

    bool save, ext, boss;
    web_title_data_flags(&title, &save, &ext, &boss);
    web_send_json(r, 200, json_pack("{s:b,s:b,s:b,s:b}", "ok", 1, "save", save, "ext", ext, "boss", boss));
}

// One title's details: name, publisher, product code and, unless data=0, which kinds of data it has.
static void web_api_title(web_request* r) {
    title_info title;
    if(!web_parse_title(r, &title)) {
        return;
    }

    char name[0x100] = "";
    char publisher[0x100] = "";
    char description[0x200] = "";
    u32 smdhRegion = 0;
    SMDH* smdh = web_read_smdh(&title);
    if(smdh != NULL) {
        SMDH_title* names = smdh_select_title(smdh);
        utf16_to_utf8((uint8_t*) name, names->shortDescription, sizeof(name) - 1);
        utf16_to_utf8((uint8_t*) publisher, names->publisher, sizeof(publisher) - 1);
        utf16_to_utf8((uint8_t*) description, names->longDescription, sizeof(description) - 1);
        smdhRegion = smdh->region;
        free(smdh);
    }

    if(task_system_title_rename(title.titleId, name, sizeof(name))) {
        description[0] = '\0';
    }

    char code[0x10] = "";
    AM_GetTitleProductCode(title.mediaType, title.titleId, code);

    // Its regions (the SMDH's lock bits), for the page's filter: "free", or some of jpn usa eur aus chn kor twn.
    json_t* regions = json_array();
    if(smdhRegion != 0) {
        static const char* const names[] = {"jpn", "usa", "eur", "aus", "chn", "kor", "twn"};
        if((smdhRegion & 0x7F) == 0x7F) {
            json_array_append_new(regions, json_string("free"));
        } else {
            for(u32 i = 0; i < 7; i++) {
                if(smdhRegion & (1u << i)) {
                    json_array_append_new(regions, json_string(names[i]));
                }
            }
        }
    }

    char skip[4] = "";
    if(web_query_get(r->query, "data", skip, sizeof(skip)) && strcmp(skip, "0") == 0) {
        web_send_json(r, 200, json_pack("{s:b,s:s,s:s,s:s,s:s,s:o}", "ok", 1, "name", name, "publisher", publisher, "code", code, "description", description,
                                        "regions", regions));
        return;
    }

    bool save, ext, boss;
    web_title_data_flags(&title, &save, &ext, &boss);
    web_send_json(r, 200, json_pack("{s:b,s:s,s:s,s:s,s:s,s:b,s:b,s:b,s:o}", "ok", 1, "name", name, "publisher", publisher, "code", code, "description", description, "save", save, "ext", ext, "boss", boss,
                                    "regions", regions));
}

// Sends an SMDH's large icon as a 48x48 BMP (frees the SMDH).
static void web_send_smdh_icon(web_request* r, SMDH* smdh) {
    enum { SIZE = 48, ROW = SIZE * 3, DATA = ROW * SIZE, HEAD = 54 };
    u8* bmp = (u8*) calloc(1, HEAD + DATA);
    if(bmp == NULL) {
        free(smdh);
        web_send_error(r, 500, "out of memory");
        return;
    }

    bmp[0] = 'B';
    bmp[1] = 'M';
    u32 fileSize = HEAD + DATA;
    memcpy(bmp + 2, &fileSize, 4);
    u32 offset = HEAD;
    memcpy(bmp + 10, &offset, 4);
    u32 header = 40;
    memcpy(bmp + 14, &header, 4);
    s32 width = SIZE;
    s32 height = SIZE;   // Positive: rows from the bottom.
    memcpy(bmp + 18, &width, 4);
    memcpy(bmp + 22, &height, 4);
    u16 planes = 1;
    u16 bits = 24;
    memcpy(bmp + 26, &planes, 2);
    memcpy(bmp + 28, &bits, 2);
    u32 dataSize = DATA;
    memcpy(bmp + 34, &dataSize, 4);

    // The icon is RGB565 in 8x8 tiles, each in Morton order.
    const u16* pixels = (const u16*) smdh->largeIcon;
    for(u32 tile = 0; tile < (SIZE / 8) * (SIZE / 8); tile++) {
        u32 tx = (tile % (SIZE / 8)) * 8;
        u32 ty = (tile / (SIZE / 8)) * 8;
        for(u32 i = 0; i < 64; i++) {
            u32 x = tx + ((i & 1) | ((i >> 1) & 2) | ((i >> 2) & 4));
            u32 y = ty + (((i >> 1) & 1) | ((i >> 2) & 2) | ((i >> 3) & 4));
            u16 c = pixels[tile * 64 + i];
            u8* out = bmp + HEAD + (SIZE - 1 - y) * ROW + x * 3;
            out[0] = (u8) (((c & 0x1F) * 255) / 31);
            out[1] = (u8) ((((c >> 5) & 0x3F) * 255) / 63);
            out[2] = (u8) ((((c >> 11) & 0x1F) * 255) / 31);
        }
    }

    free(smdh);
    if(web_send_head(r, 200, "image/bmp", HEAD + DATA, "Cache-Control: max-age=3600\r\n")) {
        web_send_all(r->fd, (const char*) bmp, HEAD + DATA);
    }

    free(bmp);
}


// The large icon as a 48x48 BMP.
static void web_api_icon(web_request* r) {
    title_info title;
    if(!web_parse_title(r, &title)) {
        return;
    }

    SMDH* smdh = web_read_smdh(&title);
    if(smdh == NULL) {
        web_send_error(r, 404, "no icon");
        return;
    }

    web_send_smdh_icon(r, smdh);
}

// ---- tickets and extra data (read only: deleting stays a question on the console) ----

// Every ticket's title ID, and where that title is installed ("" when it is not).
static void web_api_tickets(web_request* r) {
    u32 count = 0;
    if(R_FAILED(AM_GetTicketCount(&count))) {
        web_send_error(r, 500, "cannot read the tickets");
        return;
    }

    json_t* list = json_array();
    u64* ids = (u64*) calloc(count == 0 ? 1 : count, sizeof(u64));
    if(ids == NULL) {
        json_decref(list);
        web_send_error(r, 500, "out of memory");
        return;
    }

    u32 got = 0;
    if(R_SUCCEEDED(AM_GetTicketList(&got, count, 0, ids))) {
        qsort(ids, got, sizeof(u64), web_compare_ids);
        for(u32 i = 0; i < got; i++) {
            if(i > 0 && ids[i] == ids[i - 1]) {
                continue;   // A title can hold several tickets (Azahar repeats them).
            }

            const char* where = "";
            AM_TitleEntry entry;
            if(R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_SD, 1, &ids[i], &entry))) {
                where = "sd";
            } else if(R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_NAND, 1, &ids[i], &entry))) {
                where = "nand";
            }

            char id[17];
            snprintf(id, sizeof(id), "%016llX", (unsigned long long) ids[i]);
            // `name`, the console's own titles': the others' come from the title, when it is installed.
            char name[128];
            task_system_title_name(ids[i], name, sizeof(name));
            json_array_append_new(list, json_pack("{s:s,s:s,s:s,s:s}", "id", id, "media", where, "kind", title_is_system(ids[i]) ? "system" : web_kind_name(ids[i]), "name", name));
        }
    }

    free(ids);
    web_send_json(r, 200, json_pack("{s:b,s:o}", "ok", 1, "tickets", list));
}

#define WEB_MAX_EXT 512

static bool web_parse_ext(web_request* r, FS_ExtSaveDataInfo* info) {
    char id[32] = "";
    char media[8] = "";
    if(!web_query_get(r->query, "id", id, sizeof(id)) || !web_query_get(r->query, "media", media, sizeof(media)) || strlen(id) != 16
       || (strcmp(media, "sd") != 0 && strcmp(media, "nand") != 0)) {
        web_send_error(r, 400, "bad extra data");
        return false;
    }

    memset(info, 0, sizeof(*info));
    info->mediaType = strcmp(media, "nand") == 0 ? MEDIATYPE_NAND : MEDIATYPE_SD;
    info->saveId = strtoull(id, NULL, 16);
    return true;
}

// Every extra data archive (SD and NAND): {id, media, shared}.
static void web_api_extdata(web_request* r) {
    json_t* list = json_array();
    static const FS_MediaType media[2] = {MEDIATYPE_SD, MEDIATYPE_NAND};
    u64* ids = (u64*) calloc(WEB_MAX_EXT, sizeof(u64));
    if(ids == NULL) {
        json_decref(list);
        web_send_error(r, 500, "out of memory");
        return;
    }

    for(u32 m = 0; m < 2; m++) {
        u32 count = 0;
        if(R_FAILED(FSUSER_EnumerateExtSaveData(&count, WEB_MAX_EXT, media[m], 8, media[m] == MEDIATYPE_NAND, (u8*) ids))) {
            continue;
        }

        qsort(ids, count, sizeof(u64), web_compare_ids);
        for(u32 i = 0; i < count; i++) {
            char id[17];
            snprintf(id, sizeof(id), "%016llX", (unsigned long long) ids[i]);
            json_array_append_new(list, json_pack("{s:s,s:s}", "id", id, "media", web_media_name(media[m])));
        }
    }

    free(ids);
    web_send_json(r, 200, json_pack("{s:b,s:o}", "ok", 1, "extdata", list));
}

// The SMDH an extra data archive keeps, or NULL.
static SMDH* web_read_ext_smdh(const FS_ExtSaveDataInfo* info) {
    SMDH* smdh = (SMDH*) calloc(1, sizeof(SMDH));
    if(smdh == NULL) {
        return NULL;
    }

    u32 got = 0;
    if(R_FAILED(FSUSER_ReadExtSaveDataIcon(&got, *info, sizeof(SMDH), (u8*) smdh)) || got != sizeof(SMDH)
       || smdh->magic[0] != 'S' || smdh->magic[1] != 'M' || smdh->magic[2] != 'D' || smdh->magic[3] != 'H') {
        free(smdh);
        return NULL;
    }

    return smdh;
}

static void web_api_extdata_info(web_request* r) {
    FS_ExtSaveDataInfo info;
    if(!web_parse_ext(r, &info)) {
        return;
    }

    char name[0x100] = "";
    char publisher[0x100] = "";
    SMDH* smdh = web_read_ext_smdh(&info);
    if(smdh != NULL) {
        SMDH_title* names = smdh_select_title(smdh);
        utf16_to_utf8((uint8_t*) name, names->shortDescription, sizeof(name) - 1);
        utf16_to_utf8((uint8_t*) publisher, names->publisher, sizeof(publisher) - 1);
        free(smdh);
    }

    web_send_json(r, 200, json_pack("{s:b,s:s,s:s}", "ok", 1, "name", name, "publisher", publisher));
}

static void web_api_extdata_icon(web_request* r) {
    FS_ExtSaveDataInfo info;
    if(!web_parse_ext(r, &info)) {
        return;
    }

    SMDH* smdh = web_read_ext_smdh(&info);
    if(smdh == NULL) {
        web_send_error(r, 404, "no icon");
        return;
    }

    web_send_smdh_icon(r, smdh);
}

// ---- saves ----

static bool web_parse_kind(web_request* r, save_kind* kind) {
    char text[8] = "";
    web_query_get(r->query, "kind", text, sizeof(text));
    if(strcmp(text, "save") == 0) {
        *kind = SAVE_KIND_SAVE;
    } else if(strcmp(text, "ext") == 0) {
        *kind = SAVE_KIND_EXT;
    } else if(strcmp(text, "boss") == 0) {
        *kind = SAVE_KIND_BOSS;
    } else {
        web_send_error(r, 400, "bad kind");
        return false;
    }

    return true;
}

// Makes the package of a title's save, extra or SpotPass data: the page then downloads it as a file.
// ---- the screens, live, and the buttons ----

#define WEB_TOP_W 400
#define WEB_BOTTOM_W 320
#define WEB_SCREEN_H 240
#define WEB_FRAME_BYTES ((WEB_TOP_W + WEB_BOTTOM_W) * WEB_SCREEN_H * 2)

static u16* web_frame = NULL;
static volatile int web_frame_state = 0;   // 0 nothing asked, 1 asked, 2 made, 3 failed

// Both screens as RGB565 (the top's 400x240, then the bottom's 320x240), as the last frame drawn. The
// main thread reads the framebuffers (webserver_poll_main).
static void web_api_screens(web_request* r) {
    // Not while something transfers: a frame is ~340 KB, and the owner does not need the live view then.
    xferturn_status status;
    xferturn_get(&status);
    if(status.busy) {
        web_send_busy(r);
        return;
    }

    if(web_frame == NULL) {
        web_frame = (u16*) malloc(WEB_FRAME_BYTES);
        if(web_frame == NULL) {
            web_send_error(r, 500, "out of memory");
            return;
        }
    }

    web_frame_state = 1;
    for(int waited = 0; web_frame_state == 1 && web_run; waited += WEB_NAP_MS) {
        if(waited > 1500) {
            web_frame_state = 0;
            web_send_error(r, 503, "the console did not answer in time");
            return;
        }

        svcSleepThread((s64) WEB_NAP_MS * 1000000);
    }

    if(web_frame_state != 2) {
        web_send_error(r, 503, "no frame");
        return;
    }

    if(web_send_head(r, 200, "application/octet-stream", WEB_FRAME_BYTES, NULL)) {
        web_send_all(r->fd, (const char*) web_frame, WEB_FRAME_BYTES);
    }
}

static u32 web_key_from_name(const char* name) {
    static const struct {
        const char* name;
        u32 key;
    } names[] = {
            {"A", KEY_A}, {"B", KEY_B}, {"X", KEY_X}, {"Y", KEY_Y}, {"L", KEY_L}, {"R", KEY_R},
            {"ZL", KEY_ZL}, {"ZR", KEY_ZR}, {"START", KEY_START}, {"SELECT", KEY_SELECT},
            {"UP", KEY_DUP}, {"DOWN", KEY_DDOWN}, {"LEFT", KEY_DLEFT}, {"RIGHT", KEY_DRIGHT}
    };

    for(u32 i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if(strcasecmp(names[i].name, name) == 0) {
            return names[i].key;
        }
    }

    return 0;
}

static u32 web_number(web_request* r, const char* key, u32 fallback) {
    char text[16];
    return web_query_get(r->query, key, text, sizeof(text)) ? (u32) strtoul(text, NULL, 10) : fallback;
}

// Holds buttons ("A", "A+R", "UP") for some frames: the same as the FTP server's SITE PRESS.
static void web_api_press(web_request* r) {
    char text[64] = "";
    web_query_get(r->query, "keys", text, sizeof(text));

    u32 keys = 0;
    char* save = NULL;
    for(char* k = strtok_r(text, "+ ", &save); k != NULL; k = strtok_r(NULL, "+ ", &save)) {
        u32 key = web_key_from_name(k);
        if(key == 0) {
            web_send_error(r, 400, "unknown button");
            return;
        }

        keys |= key;
    }

    u32 frames = web_number(r, "frames", 4);
    if(keys == 0 || frames == 0 || frames > 600) {
        web_send_error(r, 400, "keys and frames (1 to 600)");
        return;
    }

    input_inject_keys(keys, frames);
    web_send_ok(r);
}

static void web_api_tap(web_request* r) {
    u32 x = web_number(r, "x", 999);
    u32 y = web_number(r, "y", 999);
    u32 frames = web_number(r, "frames", 4);
    if(x >= WEB_BOTTOM_W || y >= WEB_SCREEN_H || frames == 0 || frames > 600) {
        web_send_error(r, 400, "x 0-319, y 0-239");
        return;
    }

    input_inject_tap((u16) x, (u16) y, frames);
    web_send_ok(r);
}

static void web_api_drag(web_request* r) {
    u32 x = web_number(r, "x", 999);
    u32 y1 = web_number(r, "y1", 999);
    u32 y2 = web_number(r, "y2", 999);
    u32 x2 = web_number(r, "x2", x);   // To slide sideways too (a box drawn on the screen).
    u32 frames = web_number(r, "frames", 20);
    if(x >= WEB_BOTTOM_W || x2 >= WEB_BOTTOM_W || y1 >= WEB_SCREEN_H || y2 >= WEB_SCREEN_H || frames == 0 || frames > 600) {
        web_send_error(r, 400, "x and x2 0-319, y1 and y2 0-239");
        return;
    }

    if(x2 != x) {
        input_inject_slide((u16) x, (u16) y1, (u16) x2, (u16) y2, frames);
    } else {
        input_inject_drag((u16) x, (u16) y1, (u16) y2, frames);
    }
    web_send_ok(r);
}

// ---- what has to happen on the main thread ----
//
// Anything that opens a question or a screen on the console is done by the main thread (webserver_poll_main),
// one request at a time. The page never changes anything this way on its own: the console asks first.

typedef enum {
    REQ_NONE,
    REQ_RECEIVE,       // A package the page uploaded: unpacked, and imported if asked.
    REQ_IMPORT,        // A backup already on the SD card.
    REQ_LAUNCH,
    REQ_DELETE,
    REQ_INSTALL_URL,
    REQ_PACK,          // A save package for the page to download.
    REQ_TITLE_ACTION,  // One of a title's actions (`action`), as its sheet in Titles runs it.
    REQ_SAVE_ACTION,   // A save's: back it up now, send it, send one of its backups.
    REQ_FILE_ACTION    // One of a file's or a folder's actions in Files (`path`, SD card).
} web_request_kind;

static struct {
    volatile bool pending;
    web_request_kind kind;
    title_info title;
    char name[0x100];
    save_kind saveKind;
    u32 extId;
    bool flag;                 // REQ_RECEIVE: import; REQ_DELETE: with the ticket.
    char path[WEB_PATH_MAX];
    char urls[4096];
    char action[24];
} web_job;

// Claims the slot; false (and the answer sent) when the console is still on the last request.
static bool web_job_begin(web_request* r, web_request_kind kind) {
    if(web_job.pending) {
        web_send_error(r, 409, "the console is still asking about the last request");
        return false;
    }

    memset(&web_job, 0, sizeof(web_job));
    web_job.kind = kind;
    return true;
}

// An empty list the actions can take items into and out of (they keep what they are given while their question is open).
static linked_list* web_action_list() {
    static linked_list list;
    static bool ready = false;
    if(!ready) {
        linked_list_init(&list);
        ready = true;
    }

    return &list;
}

// REQ_TITLE_ACTION: what the title's sheet in Titles runs, on an item made for it (the action keeps it).
static void web_title_action() {
    list_item* item = task_title_item(web_job.title.mediaType, web_job.title.titleId);
    if(item == NULL) {
        error_display(NULL, NULL, "Failed to read the title.");
        return;
    }

    static const struct {
        const char* name;
        void (*run)(linked_list* items, list_item* selected);
    } actions[] = {
            {"extract-icon", action_extract_smdh},       {"extract-exefs", action_extract_exefs},
            {"export-cia", action_export_cia},           {"send-cia", action_export_cia_send},
            {"import-seed", action_import_seed},         {"sv-import", action_import_secure_value},
            {"sv-export", action_export_secure_value},   {"sv-delete", action_delete_secure_value},
    };

    for(u32 i = 0; i < sizeof(actions) / sizeof(*actions); i++) {
        if(strcmp(actions[i].name, web_job.action) == 0) {
            linked_list* list = web_action_list();
            linked_list_add(list, item);
            actions[i].run(list, item);
            return;
        }
    }
}

static FS_Archive web_sd_archive() {
    static FS_Archive sd = 0;
    if(sd == 0 && R_FAILED(fs_open_archive(&sd, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
        sd = 0;
    }

    return sd;
}

static void web_launch_answer(ui_view* view, void* data, u32 response) {
    char* path = (char*) data;
    if(response == PROMPT_YES) {
        Result res = launch3dsx_start(path);
        if(R_FAILED(res)) {
            error_display_res(NULL, NULL, res, "Failed to start the program.");
        }
    }

    free(path);
}

// REQ_FILE_ACTION: what the file's (or folder's) sheet in Files runs.
static void web_file_action() {
    const char* a = web_job.action;
    const char* path = web_job.path;
    const char* slash = strrchr(path, '/');
    const char* name = slash != NULL && slash[1] != '\0' ? slash + 1 : path;

    if(strcmp(a, "run") == 0) {
        char why[200];
        if(!launch3dsx_available(why, sizeof(why))) {
            prompt_display_notify("Failure", why, COLOR_TEXT, NULL, NULL, NULL);
            return;
        }

        char* copy = strdup(path);
        if(copy != NULL) {
            prompt_display_yes_no("Confirmation", "Start this program? NSA closes first.", COLOR_TEXT, copy, NULL, web_launch_answer);
        }

        return;
    }

    if(strcmp(a, "home") == 0) {
        homeicon_open(path);
        return;
    }

    if(strcmp(a, "nds-home") == 0) {
        ndsfwd_open(path);
        return;
    }

    if(strcmp(a, "extract") == 0 || strcmp(a, "extract-here") == 0) {
        action_extract_archive(path, strcmp(a, "extract") == 0, NULL, NULL);
        return;
    }

    if(strcmp(a, "view-archive") == 0) {
        archiveview_open(path, NULL, NULL);
        return;
    }

    FS_Archive sd = web_sd_archive();
    if(sd == 0) {
        error_display(NULL, NULL, "Failed to open the SD card.");
        return;
    }

    bool dir = web_job.flag;
    if(strcmp(a, "send") == 0) {
        if(dir) {
            transfer_send_folder(sd, path, name, path);
        } else {
            struct stat st;
            char full[WEB_PATH_MAX + 8];
            snprintf(full, sizeof(full), "sdmc:%s", path);
            transfer_send_file(sd, path, name, stat(full, &st) == 0 ? (u64) st.st_size : 0, path);
        }

        return;
    }

    list_item* item = NULL;
    if(R_FAILED(task_create_file_item(&item, sd, path, dir ? FS_ATTRIBUTE_DIRECTORY : 0, false)) || item == NULL) {
        error_display(NULL, NULL, "Failed to read the file.");
        return;
    }

    static const struct {
        const char* name;
        void (*run)(linked_list* items, list_item* selected);
    } actions[] = {
            {"install-delete", action_install_cia_delete}, {"ticket", action_install_ticket},
            {"ticket-delete", action_install_ticket_delete}, {"delete-cias", action_delete_dir_cias},
            {"delete-tickets", action_delete_dir_tickets},
    };

    linked_list* list = web_action_list();
    for(u32 i = 0; i < sizeof(actions) / sizeof(*actions); i++) {
        if(strcmp(actions[i].name, a) == 0) {
            linked_list_add(list, item);
            actions[i].run(list, item);
            return;
        }
    }

    // A folder's: install every CIA and ticket in it (and delete them after).
    if(strcmp(a, "install-all") == 0 || strcmp(a, "install-all-delete") == 0) {
        linked_list_add(list, item);
        if(strcmp(a, "install-all") == 0) {
            action_install_cias(list, item, NULL, NULL);
        } else {
            action_install_cias_delete(list, item, NULL, NULL);
        }

        return;
    }

    task_free_file(item);
}

static void web_job_run() {
    switch(web_job.kind) {
        case REQ_RECEIVE:
            action_save_package_received(web_job.path, web_job.flag);
            break;
        case REQ_IMPORT:
            action_save_import_backup(&web_job.title, web_job.name, web_job.saveKind, web_job.extId, web_job.path);
            break;
        case REQ_LAUNCH:
        case REQ_DELETE: {
            // The actions keep the item while their question is open: it is never freed here.
            list_item* item = task_title_item(web_job.title.mediaType, web_job.title.titleId);
            if(item == NULL) {
                break;
            }

            if(web_job.kind == REQ_LAUNCH) {
                action_launch_title(NULL, item);
            } else {
                static linked_list deleting;
                static bool ready = false;
                if(!ready) {
                    linked_list_init(&deleting);
                    ready = true;
                }

                linked_list_add(&deleting, item);
                if(web_job.flag) {
                    action_delete_title_ticket(&deleting, item);
                } else {
                    action_delete_title(&deleting, item);
                }
            }

            break;
        }
        case REQ_PACK:
            action_save_pack_web_start(&web_job.title, web_job.name, web_job.saveKind, web_job.extId);
            break;
        case REQ_INSTALL_URL:
            action_install_url_remote("Install from the URL(s) sent from the web page?", web_job.urls, NULL, NULL);
            break;
        case REQ_TITLE_ACTION:
            web_title_action();
            break;
        case REQ_SAVE_ACTION:
            if(strcmp(web_job.action, "backup") == 0) {
                action_export_save_files(&web_job.title, web_job.name, web_job.saveKind, web_job.extId);
            } else if(strcmp(web_job.action, "send") == 0) {
                action_send_save_files(&web_job.title, web_job.name, web_job.saveKind, web_job.extId);
            } else if(strcmp(web_job.action, "send-backup") == 0) {
                action_send_save_backup(&web_job.title, web_job.name, web_job.saveKind, web_job.path);
            }
            break;
        case REQ_FILE_ACTION:
            web_file_action();
            break;
        default:
            break;
    }

    web_job.kind = REQ_NONE;
    web_job.pending = false;
}

// POST /api/title/action?id=&media=&action=: one of a title's actions (web_title_action); the console asks or shows it.
static void web_api_title_action(web_request* r) {
    title_info title;
    char action[24] = "";
    if(!web_parse_title(r, &title)) {
        return;
    }

    if(!web_query_get(r->query, "action", action, sizeof(action))) {
        web_send_error(r, 400, "action missing");
        return;
    }

    if(!web_job_begin(r, REQ_TITLE_ACTION)) {
        return;
    }

    web_job.title = title;
    string_copy(web_job.action, action, sizeof(web_job.action));
    web_job.pending = true;
    web_send_ok(r);
}

// POST /api/save/action?id=&media=&kind=&action=backup|send|send-backup[&path=][&name=]: a save's, on the console.
static void web_api_save_action(web_request* r) {
    title_info title;
    save_kind kind;
    if(!web_parse_title(r, &title) || !web_parse_kind(r, &kind)) {
        return;
    }

    char action[24] = "";
    char path[WEB_PATH_MAX] = "";
    u32 extId = 0;
    web_query_get(r->query, "action", action, sizeof(action));
    web_query_get(r->query, "path", path, sizeof(path));
    bool known = strcmp(action, "backup") == 0 || strcmp(action, "send") == 0 || strcmp(action, "send-backup") == 0;
    if(!known || (strcmp(action, "send-backup") == 0 && path[0] == '\0')) {
        web_send_error(r, 400, "action: backup, send, or send-backup with a path");
        return;
    }

    if(!action_save_data_exists(&title, kind, &extId)) {
        web_send_error(r, 404, "the title has no data of that kind");
        return;
    }

    if(!web_job_begin(r, REQ_SAVE_ACTION)) {
        return;
    }

    web_job.title = title;
    web_job.saveKind = kind;
    web_job.extId = extId;
    web_query_get(r->query, "name", web_job.name, sizeof(web_job.name));
    string_copy(web_job.action, action, sizeof(web_job.action));
    string_copy(web_job.path, path, sizeof(web_job.path));
    web_job.pending = true;
    web_send_ok(r);
}

// POST /api/file/action?path=&action=[&dir=1]: a file's or a folder's action in Files (SD card).
static void web_api_file_action(web_request* r) {
    char action[24] = "";
    char path[WEB_PATH_MAX] = "";
    char dir[4] = "";
    web_query_get(r->query, "action", action, sizeof(action));
    web_query_get(r->query, "dir", dir, sizeof(dir));
    if(!web_query_get(r->query, "path", path, sizeof(path)) || path[0] != '/' || strstr(path, "..") != NULL) {
        web_send_error(r, 400, "path: a plain path inside the SD card");
        return;
    }

    if(action[0] == '\0') {
        web_send_error(r, 400, "action missing");
        return;
    }

    if(!web_job_begin(r, REQ_FILE_ACTION)) {
        return;
    }

    string_copy(web_job.path, path, sizeof(web_job.path));
    string_copy(web_job.action, action, sizeof(web_job.action));
    web_job.flag = strcmp(dir, "1") == 0;
    web_job.pending = true;
    web_send_ok(r);
}

// GET /api/dir/size?path=: files, folders and bytes under a folder of the SD card (read here, on the server's thread, as
// "What takes the room" counts: the listings carry the sizes, and folders counted before are remembered).
static void web_api_dir_size(web_request* r) {
    char path[WEB_PATH_MAX] = "";
    if(!web_query_get(r->query, "path", path, sizeof(path)) || path[0] != '/' || strstr(path, "..") != NULL) {
        web_send_error(r, 400, "path: a plain path inside the SD card");
        return;
    }

    size_t len = strlen(path);
    if(path[len - 1] != '/' && len + 1 < sizeof(path)) {
        path[len] = '/';
        path[len + 1] = '\0';
    }

    FS_Archive sd = web_sd_archive();
    u64 bytes = 0;
    u32 files = 0, folders = 0;
    bool whole = sd != 0 && foldersize_count_now(sd, ARCHIVE_SDMC, path, &bytes, &files, &folders);
    web_send_json(r, 200, json_pack("{s:b,s:I,s:I,s:I,s:b}", "ok", true, "files", (json_int_t) files, "folders", (json_int_t) folders, "size", (json_int_t) bytes,
                                    "whole", whole));
}

static void web_main_call(web_request* r, web_main_fn fn, const char* command, char* body, int waitMs);

// ---- the Store (store.c): its stores, an app's icon, asking the console to get an app ----

// The path the page fetches a store's file at (/api/file): "sdmc:/nsa/x" -> "/nsa/x".
static const char* web_sd_path(const char* path) {
    return strncmp(path, "sdmc:", 5) == 0 ? path + 5 : path;
}

static void web_api_store_sources(web_request* r) {
    store_source* all = (store_source*) calloc(17, sizeof(store_source));
    if(all == NULL) {
        web_send_error(r, 500, "out of memory");
        return;
    }

    u32 count = storelist_sources(all, 17);
    json_t* list = json_array();
    for(u32 i = 0; i < count; i++) {
        char cache[FILE_PATH_MAX];
        char installed[FILE_PATH_MAX];
        store_source_file(&all[i], STORE_FILE_CACHE, cache, sizeof(cache));
        store_source_file(&all[i], STORE_FILE_INSTALLED, installed, sizeof(installed));
        struct stat st;
        bool have = stat(cache, &st) == 0;
        u64 mtime = 0;
        if(have) {
            archive_getmtime(cache, &mtime);   // libctru's stat gives 0
        }
        json_array_append_new(list, json_pack("{s:s,s:s,s:s,s:s,s:s,s:s?,s:I,s:s}", "key", all[i].key, "title", all[i].title, "author", all[i].author,
                                              "description", all[i].description, "url", all[i].url, "cache", have ? web_sd_path(cache) : NULL,
                                              "cacheTime", (json_int_t) mtime, "installed", web_sd_path(installed)));
    }

    free(all);
    web_send_json(r, 200, json_pack("{s:b,s:o}", "ok", true, "stores", list));
}

// An app's icon from the store's pack (STORE_FILE_PACK: 64 bytes of slug, then 48x48 pixels of 4 bytes, A B G R): the raw
// pixels, which the page draws. The pack's slugs are read once per store and kept (the server's thread only).
#define WEB_ICON_SIDE 48
#define WEB_ICON_RECORD (64 + WEB_ICON_SIDE * WEB_ICON_SIDE * 4)

static struct {
    char key[16];
    u64 mtime;   // with the size: a new pack is read again
    u64 size;
    char (*slugs)[64];
    u32 count;
} web_icons;

static void web_api_store_icon(web_request* r) {
    char key[16] = "";
    char slug[64] = "";
    store_source source;
    web_query_get(r->query, "source", key, sizeof(key));
    if(!web_query_get(r->query, "slug", slug, sizeof(slug)) || !storelist_find(key, &source)) {
        web_send_error(r, 400, "source and slug");
        return;
    }

    char path[FILE_PATH_MAX];
    store_source_file(&source, STORE_FILE_PACK, path, sizeof(path));
    struct stat st;
    FILE* file = stat(path, &st) == 0 ? fopen(path, "rb") : NULL;
    if(file == NULL) {
        web_send_error(r, 404, "no icons yet: open that store on the console once");
        return;
    }

    u64 mtime = 0;
    archive_getmtime(path, &mtime);
    if(strcmp(web_icons.key, key) != 0 || web_icons.mtime != mtime || web_icons.size != (u64) st.st_size || web_icons.slugs == NULL) {
        free(web_icons.slugs);
        web_icons.count = (u32) (st.st_size / WEB_ICON_RECORD);
        web_icons.slugs = (char (*)[64]) calloc(web_icons.count + 1, 64);
        for(u32 i = 0; web_icons.slugs != NULL && i < web_icons.count; i++) {
            if(fseek(file, (long) i * WEB_ICON_RECORD, SEEK_SET) != 0 || fread(web_icons.slugs[i], 1, 64, file) != 64) {
                web_icons.count = i;
                break;
            }

            web_icons.slugs[i][63] = '\0';
        }

        string_copy(web_icons.key, key, sizeof(web_icons.key));
        web_icons.mtime = mtime;
        web_icons.size = (u64) st.st_size;
    }

    u8* pixels = NULL;
    for(u32 i = 0; web_icons.slugs != NULL && i < web_icons.count; i++) {
        if(strcmp(web_icons.slugs[i], slug) == 0) {
            pixels = (u8*) malloc(WEB_ICON_SIDE * WEB_ICON_SIDE * 4);
            if(pixels != NULL && (fseek(file, (long) i * WEB_ICON_RECORD + 64, SEEK_SET) != 0 || fread(pixels, 1, WEB_ICON_SIDE * WEB_ICON_SIDE * 4, file) != WEB_ICON_SIDE * WEB_ICON_SIDE * 4)) {
                free(pixels);
                pixels = NULL;
            }

            break;
        }
    }

    fclose(file);
    if(pixels == NULL) {
        web_send_error(r, 404, "no icon");
        return;
    }

    if(web_send_head(r, 200, "application/octet-stream", WEB_ICON_SIDE * WEB_ICON_SIDE * 4, "Cache-Control: max-age=3600\r\n")) {
        web_send_all(r->fd, (const char*) pixels, WEB_ICON_SIDE * WEB_ICON_SIDE * 4);
    }

    free(pixels);
}

// The app is looked up here (its store's copy, on this thread), then the console asks as the Store's sheet does.
static void web_api_store_install(web_request* r) {
    char key[16] = "";
    char slug[64] = "";
    store_source source;
    web_query_get(r->query, "source", key, sizeof(key));
    if(!web_query_get(r->query, "slug", slug, sizeof(slug)) || !storelist_find(key, &source)) {
        web_send_error(r, 400, "source and slug");
        return;
    }

    char* entry = store_web_entry(&source, slug);
    if(entry == NULL) {
        web_send_error(r, 404, "no such app in that store's copy (open the store on the console to update it)");
        return;
    }

    web_main_call(r, store_web, "install", entry, 5000);
}

static void web_api_save_pack(web_request* r) {
    title_info title;
    save_kind kind;
    if(!web_parse_title(r, &title) || !web_parse_kind(r, &kind)) {
        return;
    }

    char name[0x100] = "";
    web_query_get(r->query, "name", name, sizeof(name));
    if(name[0] == '\0') {
        string_copy(name, "title", sizeof(name));
    }

    u32 extId = 0;
    if(!action_save_data_exists(&title, kind, &extId)) {
        web_send_error(r, 404, "this title has no such data (or it was never started)");
        return;
    }

    // Made on the console, which shows its progress there; the page follows it with save/pack/status.
    if(!action_save_pack_web_claim()) {
        web_send_error(r, 409, "the console is still packing the last one");
        return;
    }

    if(!web_job_begin(r, REQ_PACK)) {
        action_save_pack_web_release();
        return;
    }

    web_job.title = title;
    string_copy(web_job.name, name, sizeof(web_job.name));
    web_job.saveKind = kind;
    web_job.extId = extId;
    web_job.pending = true;
    web_send_ok(r);
}

static void web_api_save_pack_status(web_request* r) {
    save_pack_status st;
    action_save_pack_web_status(&st);

    char error[48] = "";
    if(st.finished && R_FAILED(st.res)) {
        if(st.res == R_APP_CANCELLED) {
            string_copy(error, "cancelled", sizeof(error));
        } else {
            snprintf(error, sizeof(error), "packing failed (%08lX)", st.res);
        }
    }

    web_send_json(r, 200, json_pack("{s:b,s:b,s:b,s:b,s:I,s:I,s:s,s:I,s:s}", "ok", 1, "running", st.running, "finished", st.finished,
                                    "counting", st.counting, "processed", (json_int_t) st.processed, "total", (json_int_t) st.total,
                                    "path", st.path, "size", (json_int_t) st.size, "error", error));
}

static void web_api_save_pack_cancel(web_request* r) {
    action_save_pack_web_cancel();
    web_send_ok(r);
}

static void web_api_save_receive(web_request* r) {
    char vpath[WEB_PATH_MAX];
    char rpath[WEB_PATH_MAX + 8];
    if(!web_path_param(r, "path", vpath, sizeof(vpath), rpath, sizeof(rpath))) {
        return;
    }

    u64 id = 0;
    save_kind kind = SAVE_KIND_SAVE;
    char name[64];
    const char* file = strrchr(vpath, '/');
    if(strncmp(vpath, "/nsa/received/", 14) != 0 || !action_save_package_name(file + 1, &id, &kind, name, sizeof(name))) {
        web_send_error(r, 400, "not a save package in /nsa/received/");
        return;
    }

    char want[8] = "";
    web_query_get(r->query, "import", want, sizeof(want));
    if(!web_job_begin(r, REQ_RECEIVE)) {
        return;
    }

    string_copy(web_job.path, vpath, sizeof(web_job.path));
    web_job.flag = strcmp(want, "1") == 0 && action_save_package_can_import(id, kind);
    bool import = web_job.flag;
    web_job.pending = true;
    web_send_json(r, 200, json_pack("{s:b,s:b}", "ok", 1, "import", import));
}

// The backups of a title's data that are on the SD card: NSA's exports and Checkpoint's.
static void web_api_save_backups(web_request* r) {
    title_info title;
    save_kind kind;
    if(!web_parse_title(r, &title) || !web_parse_kind(r, &kind)) {
        return;
    }

    save_backup* backups = NULL;
    u32 count = action_save_backups(&title, kind, &backups);
    json_t* list = json_array();
    for(u32 i = 0; i < count; i++) {
        json_array_append_new(list, json_pack("{s:s,s:s,s:b,s:b,s:b}", "path", backups[i].path, "label", backups[i].label, "checkpoint", backups[i].checkpoint, "jksm", backups[i].jksm, "pksm", backups[i].pksm));
    }

    free(backups);
    web_send_json(r, 200, json_pack("{s:b,s:o}", "ok", 1, "backups", list));
}

// Only a backup the console lists for that title (NSA's exports, Checkpoint's) can be deleted.
static void web_api_save_backup_delete(web_request* r) {
    title_info title;
    save_kind kind;
    if(!web_parse_title(r, &title) || !web_parse_kind(r, &kind)) {
        return;
    }

    char path[WEB_PATH_MAX];
    if(!web_query_get(r->query, "path", path, sizeof(path))) {
        web_send_error(r, 400, "path missing");
        return;
    }

    Result res = action_save_delete_backup(&title, kind, path);
    if(res == R_APP_INVALID_ARGUMENT) {
        web_send_error(r, 404, "no such backup of this title");
    } else if(R_FAILED(res)) {
        char text[48];
        snprintf(text, sizeof(text), "delete failed (%08lX)", res);
        web_send_error(r, 500, text);
    } else {
        web_send_ok(r);
    }
}

static void web_api_save_import(web_request* r) {
    title_info title;
    save_kind kind;
    char path[WEB_PATH_MAX] = "";
    if(!web_parse_title(r, &title) || !web_parse_kind(r, &kind)) {
        return;
    }

    u32 extId = 0;
    if(!web_query_get(r->query, "path", path, sizeof(path)) || !action_save_data_exists(&title, kind, &extId)) {
        web_send_error(r, 404, "this title has no such data (or it was never started)");
        return;
    }

    if(!web_job_begin(r, REQ_IMPORT)) {
        return;
    }

    web_job.title = title;
    web_query_get(r->query, "name", web_job.name, sizeof(web_job.name));
    web_job.saveKind = kind;
    web_job.extId = extId;
    string_copy(web_job.path, path, sizeof(web_job.path));
    web_job.pending = true;
    web_send_ok(r);
}

static void web_api_title_launch(web_request* r) {
    title_info title;
    if(!web_parse_title(r, &title) || !web_job_begin(r, REQ_LAUNCH)) {
        return;
    }

    web_job.title = title;
    web_job.pending = true;
    web_send_ok(r);
}

static void web_api_title_delete(web_request* r) {
    title_info title;
    if(!web_parse_title(r, &title)) {
        return;
    }

    char ticket[8] = "";
    web_query_get(r->query, "ticket", ticket, sizeof(ticket));
    if(!web_job_begin(r, REQ_DELETE)) {
        return;
    }

    web_job.title = title;
    web_job.flag = strcmp(ticket, "1") == 0;
    web_job.pending = true;
    web_send_ok(r);
}

// The body is the URLs, one per line: the console asks before installing them. Even while another transfer has the
// connection: its question offers the download queue (issue #41), which waits for it.
static void web_api_install_url(web_request* r) {
    if(r->contentLength == 0 || r->contentLength >= sizeof(web_job.urls)) {
        web_send_error(r, 400, "send between 1 and 4000 bytes of URLs");
        return;
    }

    char* urls = (char*) calloc(1, sizeof(web_job.urls));
    if(urls == NULL) {
        web_send_error(r, 500, "out of memory");
        return;
    }

    u32 early = r->have - r->headLen;
    if(early > r->contentLength) {
        early = (u32) r->contentLength;
    }

    memcpy(urls, r->head + r->headLen, early);
    u32 got = early;
    bool ok = true;
    while(ok && got < r->contentLength) {
        if(!web_wait_fd(r->fd, POLLIN, WEB_IDLE_MS)) {
            ok = false;
            break;
        }

        ssize_t n = net_recv(r->fd, urls + got, (size_t) (r->contentLength - got), WEB_IDLE_MS);
        if(n <= 0) {
            ok = false;
            break;
        }

        got += (u32) n;
    }

    // Only web addresses, one per line.
    bool valid = ok && got > 0;
    for(char* line = urls; valid && *line != '\0'; ) {
        char* end = strchr(line, '\n');
        size_t len = end != NULL ? (size_t) (end - line) : strlen(line);
        if(len > 0 && !(strncmp(line, "http://", 7) == 0 || strncmp(line, "https://", 8) == 0)) {
            valid = false;
        }

        line = end != NULL ? end + 1 : line + len;
    }

    if(!valid) {
        free(urls);
        web_send_error(r, 400, "only http:// and https:// addresses, one per line");
        return;
    }

    if(!web_job_begin(r, REQ_INSTALL_URL)) {
        free(urls);
        return;
    }

    string_copy(web_job.urls, urls, sizeof(web_job.urls));
    free(urls);
    remoteinstall_note_urls(web_job.urls);
    web_job.pending = true;
    web_send_ok(r);
}

// ---- the console's settings: appearance, sounds and music ----
//
// Read here; changed by the main thread (webserver_poll_main), which applies and saves them as the Settings screen does.

static const char* web_night_ids[] = {"off", "on", "auto"};

// ---- the theme editor of the page: what it sends is drawn, or saved, by the main thread ----

typedef enum {
    WEB_THEME_PREVIEW,
    WEB_THEME_END,
    WEB_THEME_SAVE,
    WEB_THEME_DELETE
} web_theme_kind;

static struct {
    volatile int state;    // 0 nothing, 1 asked, 2 done.
    web_theme_kind kind;
    theme_def def;
    char name[48];
    int night;             // -1 as the settings say, 0 day, 1 night.
    u32 editing;
    bool ok;
    char id[64];
} web_theme;

// The body, up to `max` bytes, as text (malloc'd); NULL when it is empty, too big or cut.
static char* web_read_body(web_request* r, size_t max) {
    if(r->contentLength == 0 || r->contentLength > max) {
        return NULL;
    }

    char* body = (char*) calloc(1, (size_t) r->contentLength + 1);
    if(body == NULL) {
        return NULL;
    }

    u32 early = r->have - r->headLen;
    if(early > r->contentLength) {
        early = (u32) r->contentLength;
    }

    memcpy(body, r->head + r->headLen, early);
    u32 got = early;
    while(got < r->contentLength) {
        if(!web_wait_fd(r->fd, POLLIN, WEB_IDLE_MS)) {
            break;
        }

        ssize_t n = net_recv(r->fd, body + got, (size_t) (r->contentLength - got), WEB_IDLE_MS);
        if(n <= 0) {
            break;
        }

        got += (u32) n;
    }

    if(got < r->contentLength) {
        free(body);
        return NULL;
    }

    return body;
}

static void web_api_theme_edit(web_request* r) {
    char id[64];
    u32 index = settings_get()->theme;
    if(web_query_get(r->query, "id", id, sizeof(id)) && strcmp(id, "blank") == 0) {
        // A new theme of one's own from greys.
        char* text = themefile_write(theme_blank(), "My theme");
        json_t* theme = text != NULL ? json_loads(text, 0, NULL) : NULL;
        free(text);
        if(theme == NULL) {
            web_send_error(r, 500, "out of memory");
            return;
        }

        web_send_json(r, 200, json_pack("{s:b,s:s,s:b,s:o}", "ok", 1, "id", "blank", "custom", 0, "theme", theme));
        return;
    }

    if(web_query_get(r->query, "id", id, sizeof(id))) {
        index = theme_count();
        for(u32 i = 0; i < theme_count(); i++) {
            if(strcmp(theme_get(i)->id, id) == 0) {
                index = i;
            }
        }

        if(index == theme_count()) {
            web_send_error(r, 404, "unknown theme");
            return;
        }
    }

    const theme_def* def = theme_get(index);
    bool custom = theme_is_custom(index);
    char name[64];
    snprintf(name, sizeof(name), custom ? "%s" : "%s 2", def->name);
    char* text = themefile_write(def, name);
    json_t* theme = text != NULL ? json_loads(text, 0, NULL) : NULL;
    free(text);
    if(theme == NULL) {
        web_send_error(r, 500, "out of memory");
        return;
    }

    web_send_json(r, 200, json_pack("{s:b,s:s,s:b,s:o}", "ok", 1, "id", def->id, "custom", custom, "theme", theme));
}

// Reads the body into web_theme.def and .name; false (answered) when it is not a theme.
static bool web_theme_from_body(web_request* r) {
    char* body = web_read_body(r, 16 * 1024);
    if(body == NULL) {
        web_send_error(r, 400, "send a theme file's JSON, up to 16 KB");
        return false;
    }

    u32 count;
    const theme_def* bases = theme_builtins(&count);
    char error[96];
    bool ok = themefile_parse(body, bases, count, &web_theme.def, web_theme.name, sizeof(web_theme.name), error, sizeof(error));
    free(body);
    if(!ok) {
        web_send_error(r, 400, error);
        return false;
    }

    return true;
}

// Hands the job to the main thread and waits for it (2 s at most).
static bool web_theme_run(web_theme_kind kind) {
    web_theme.kind = kind;
    web_theme.ok = false;
    web_theme.state = 1;
    for(int waited = 0; web_theme.state == 1 && web_run; waited += WEB_NAP_MS) {
        if(waited > 2000) {
            break;
        }

        svcSleepThread((s64) WEB_NAP_MS * 1000000);
    }

    bool done = web_theme.state == 2;
    web_theme.state = 0;
    return done;
}

static void web_api_theme_preview(web_request* r) {
    if(web_theme.state == 1) {
        web_send_error(r, 409, "the console is still drawing the last one");
        return;
    }

    if(!web_theme_from_body(r)) {
        return;
    }

    char night[8] = "";
    web_query_get(r->query, "night", night, sizeof(night));
    web_theme.night = strcmp(night, "night") == 0 ? 1 : strcmp(night, "day") == 0 ? 0 : -1;
    if(!web_theme_run(WEB_THEME_PREVIEW)) {
        web_send_error(r, 503, "the console did not answer in time");
        return;
    }

    web_send_json(r, 200, json_pack("{s:b}", "ok", 1));
}

static void web_api_theme_preview_end(web_request* r) {
    if(web_theme.state == 1) {
        web_send_error(r, 409, "the console is still drawing the last one");
        return;
    }

    web_theme_run(WEB_THEME_END);
    web_send_json(r, 200, json_pack("{s:b}", "ok", 1));
}

static void web_api_theme_save(web_request* r) {
    if(web_theme.state == 1) {
        web_send_error(r, 409, "the console is still drawing the last one");
        return;
    }

    if(!web_theme_from_body(r)) {
        return;
    }

    if(web_theme.name[0] == '\0') {
        web_send_error(r, 400, "the theme needs a name");
        return;
    }

    // Which theme it was made from: over its file when it is one from the SD card, unless asked for a new one (a built-in
    // theme's index, 0, makes a new file).
    char editing[64] = "";
    char asNew[4] = "";
    web_query_get(r->query, "editing", editing, sizeof(editing));
    web_query_get(r->query, "new", asNew, sizeof(asNew));
    web_theme.editing = 0;
    for(u32 i = 0; strcmp(asNew, "1") != 0 && i < theme_count(); i++) {
        if(strcmp(theme_get(i)->id, editing) == 0) {
            web_theme.editing = i;
        }
    }

    if(!web_theme_run(WEB_THEME_SAVE)) {
        web_send_error(r, 503, "the console did not answer in time");
        return;
    }

    if(!web_theme.ok) {
        web_send_error(r, 500, "the theme could not be written to the SD card");
        return;
    }

    web_send_json(r, 200, json_pack("{s:b,s:s}", "ok", 1, "theme", web_theme.id));
}

static void web_api_theme_delete(web_request* r) {
    if(web_theme.state == 1) {
        web_send_error(r, 409, "the console is still drawing the last one");
        return;
    }

    char id[64] = "";
    web_query_get(r->query, "id", id, sizeof(id));
    web_theme.editing = theme_count();
    for(u32 i = 0; i < theme_count(); i++) {
        if(theme_is_custom(i) && strcmp(theme_get(i)->id, id) == 0) {
            web_theme.editing = i;
        }
    }

    if(web_theme.editing == theme_count()) {
        web_send_error(r, 404, "no theme of the SD card with that id");
        return;
    }

    if(!web_theme_run(WEB_THEME_DELETE)) {
        web_send_error(r, 503, "the console did not answer in time");
        return;
    }

    if(!web_theme.ok) {
        web_send_error(r, 500, "the theme could not be deleted from the SD card");
        return;
    }

    web_send_json(r, 200, json_pack("{s:b,s:s}", "ok", 1, "theme", web_theme.id));
}

// Main thread.
static void web_theme_apply() {
    if(web_theme.kind == WEB_THEME_PREVIEW) {
        web_theme.def.id = "web";
        web_theme.def.name = web_theme.name;
        theme_preview(&web_theme.def, web_theme.night);
        web_theme.ok = true;
    } else if(web_theme.kind == WEB_THEME_END) {
        theme_preview_end();
        web_theme.ok = true;
    } else if(web_theme.kind == WEB_THEME_DELETE) {
        theme_preview_end();
        settings_data* settings = settings_get();
        bool inUse = settings->theme == web_theme.editing;
        char id[64];
        string_copy(id, theme_get(settings->theme)->id, sizeof(id));
        web_theme.ok = theme_delete_custom(web_theme.editing);
        // The theme in use stays, unless it was this one: then the first built-in one.
        settings->theme = inUse ? 0 : theme_find(id);
        settings_apply();
        settings_save();
        string_copy(web_theme.id, theme_get(settings->theme)->id, sizeof(web_theme.id));
    } else {
        theme_preview_end();
        char path[256];
        u32 saved = 0;
        web_theme.ok = theme_save_custom(&web_theme.def, web_theme.name, web_theme.editing, &saved, path, sizeof(path));
        if(web_theme.ok) {
            settings_get()->theme = saved;
            settings_apply();
            settings_save();
            string_copy(web_theme.id, theme_get(saved)->id, sizeof(web_theme.id));
        }
    }

    web_theme.state = 2;
}

static struct {
    volatile int state;    // 0 nothing, 1 asked, 2 applied.
    settings_data values;
} web_settings;

// What the page asks the main thread for (the download queue, the System details, web_main_call's jobs) goes through
// these states, handed over with compare-and-swap: when the page stops waiting while the main loop is at it (issue #76),
// the main loop must see it and drop the answer, not leave a "ready" one that nobody takes (every later request then got
// 409 until NSA restarted).
enum {
    WEB_MAIN_IDLE = 0,     // Nothing asked.
    WEB_MAIN_ASKED = 1,    // Asked, the main loop has not started it.
    WEB_MAIN_READY = 2,    // Answered, for the web thread to take.
    WEB_MAIN_LATE = 3,     // The web thread stopped waiting: the main loop runs it (if not yet) and drops the answer.
    WEB_MAIN_RUNNING = 4,  // The main loop is in `fn`.
};

static bool web_main_swap(volatile int* state, int from, int to) {
    return __atomic_compare_exchange_n(state, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

// The download queue (dlqueue.c) lives on the main thread: the page asks, the main loop does it and answers, as for the
// System details below.
static struct {
    volatile int state;    // WEB_MAIN_* (never late: one the main loop has not started is taken back).
    char command[16];
    char arg[16];
    u32 id;
    char* body;
    json_t* json;
    int status;
    char error[96];
} web_queue;

static void web_queue_call(web_request* r, const char* command, char* body) {
    if(web_queue.state != WEB_MAIN_IDLE) {
        free(body);
        web_send_error(r, 409, "the console is still answering the last one");
        return;
    }

    string_copy(web_queue.command, command, sizeof(web_queue.command));
    web_queue.arg[0] = '\0';
    if(!web_query_get(r->query, "when", web_queue.arg, sizeof(web_queue.arg))) {
        web_query_get(r->query, "action", web_queue.arg, sizeof(web_queue.arg));
    }

    char id[16] = "";
    web_query_get(r->query, "id", id, sizeof(id));
    web_queue.id = (u32) strtoul(id, NULL, 10);
    web_queue.body = body;
    web_queue.json = NULL;
    web_queue.error[0] = '\0';
    web_queue.state = WEB_MAIN_ASKED;
    for(int waited = 0; web_queue.state != WEB_MAIN_READY && web_run; waited += WEB_NAP_MS) {
        if(waited > 2000) {
            break;
        }

        svcSleepThread((s64) WEB_NAP_MS * 1000000);
    }

    // Not started: taken back (nothing done, the page may ask again). Being done: the main loop drops the answer.
    if(web_main_swap(&web_queue.state, WEB_MAIN_ASKED, WEB_MAIN_IDLE)) {
        free(web_queue.body);
        web_queue.body = NULL;
        web_send_error(r, 503, "the console did not answer in time");
        return;
    }

    if(web_main_swap(&web_queue.state, WEB_MAIN_RUNNING, WEB_MAIN_LATE)) {
        web_send_error(r, 503, "the console did not answer in time");
        return;
    }

    json_t* json = web_queue.json;
    web_queue.json = NULL;
    int status = web_queue.status;
    char error[96];
    string_copy(error, web_queue.error, sizeof(error));
    web_queue.state = WEB_MAIN_IDLE;
    if(json == NULL) {
        web_send_error(r, status, error);
        return;
    }

    json_object_set_new(json, "ok", json_true());
    web_send_json(r, 200, json);
}

// The body of a request: http(s) URLs, one per line (NULL, with the error sent, when it is not).
static char* web_read_urls(web_request* r) {
    if(r->contentLength == 0 || r->contentLength >= 4096) {
        web_send_error(r, 400, "send between 1 and 4000 bytes of URLs");
        return NULL;
    }

    char* urls = (char*) calloc(1, 4097);
    if(urls == NULL) {
        web_send_error(r, 500, "out of memory");
        return NULL;
    }

    u32 early = r->have - r->headLen;
    if(early > r->contentLength) {
        early = (u32) r->contentLength;
    }

    memcpy(urls, r->head + r->headLen, early);
    u32 got = early;
    bool ok = true;
    while(ok && got < r->contentLength) {
        if(!web_wait_fd(r->fd, POLLIN, WEB_IDLE_MS)) {
            ok = false;
            break;
        }

        ssize_t n = net_recv(r->fd, urls + got, (size_t) (r->contentLength - got), WEB_IDLE_MS);
        if(n <= 0) {
            ok = false;
            break;
        }

        got += (u32) n;
    }

    bool valid = ok && got > 0;
    bool any = false;
    for(char* c = urls; *c != '\0'; c++) {
        if(*c == '\r') {
            *c = '\n';
        }
    }

    for(char* line = urls; valid && *line != '\0'; ) {
        char* end = strchr(line, '\n');
        size_t len = end != NULL ? (size_t) (end - line) : strlen(line);
        if(len > 0) {
            any = true;
            if(!(strncmp(line, "http://", 7) == 0 || strncmp(line, "https://", 8) == 0)) {
                valid = false;
            }
        }

        line = end != NULL ? end + 1 : line + len;
    }

    if(!valid || !any) {
        free(urls);
        web_send_error(r, 400, "only http:// or https:// addresses, one per line");
        return NULL;
    }

    return urls;
}

bool webserver_query(const char* query, const char* key, char* out, size_t cap) {
    return web_query_get(query, key, out, cap);
}

// Anything else that lives on the main thread (remapweb.c...): the page asks, the main loop runs `fn` with the request's
// query and body and answers, as for the queue above. One at a time, handed over as the WEB_MAIN_* states say.
static struct {
    volatile int state;    // WEB_MAIN_*.
    web_main_fn fn;
    char command[24];
    char query[1024];
    char* body;
    json_t* json;
    int status;
    char error[160];
} web_main_job;

static void web_main_call(web_request* r, web_main_fn fn, const char* command, char* body, int waitMs) {
    if(web_main_job.state == WEB_MAIN_READY) {
        // An answer nobody took (only this thread takes them): drop it rather than refuse every request from now on.
        if(web_main_job.json != NULL) {
            json_decref(web_main_job.json);
            web_main_job.json = NULL;
        }

        web_main_job.state = WEB_MAIN_IDLE;
    }

    if(web_main_job.state != WEB_MAIN_IDLE) {
        free(body);
        web_send_error(r, 409, "the console is still answering the last one");
        return;
    }

    web_main_job.fn = fn;
    string_copy(web_main_job.command, command, sizeof(web_main_job.command));
    string_copy(web_main_job.query, r->query, sizeof(web_main_job.query));
    web_main_job.body = body;
    web_main_job.json = NULL;
    web_main_job.status = 200;
    web_main_job.error[0] = '\0';
    web_main_job.state = WEB_MAIN_ASKED;
    for(int waited = 0; web_main_job.state != WEB_MAIN_READY && web_run; waited += WEB_NAP_MS) {
        if(waited > waitMs) {
            break;
        }

        svcSleepThread((s64) WEB_NAP_MS * 1000000);
    }

    // Not answered: hand it over as late, whether the main loop has not started it or is in it. It frees the body once
    // it gets to it, and drops what it answers. If it answered in the meantime, the swaps fail and the answer is taken.
    if(web_main_swap(&web_main_job.state, WEB_MAIN_ASKED, WEB_MAIN_LATE) || web_main_swap(&web_main_job.state, WEB_MAIN_RUNNING, WEB_MAIN_LATE)) {
        web_send_error(r, 503, "the console did not answer in time");
        return;
    }

    json_t* json = web_main_job.json;
    web_main_job.json = NULL;
    int status = web_main_job.status;
    char error[160];
    string_copy(error, web_main_job.error, sizeof(error));
    web_main_job.state = WEB_MAIN_IDLE;
    if(json == NULL) {
        web_send_error(r, status, error[0] != '\0' ? error : "failed");
        return;
    }

    json_object_set_new(json, "ok", json_true());
    web_send_json(r, 200, json);
}

static void web_main_poll() {
    // Asked (it becomes running) or late (stays late): the web thread may turn running into late while `fn` runs.
    if(!web_main_swap(&web_main_job.state, WEB_MAIN_ASKED, WEB_MAIN_RUNNING) && web_main_job.state != WEB_MAIN_LATE) {
        return;
    }

    json_t* json = web_main_job.fn(web_main_job.command, web_main_job.query, web_main_job.body != NULL ? web_main_job.body : "", web_main_job.error,
                                   sizeof(web_main_job.error), &web_main_job.status);
    free(web_main_job.body);
    web_main_job.body = NULL;
    web_main_job.json = json;
    if(!web_main_swap(&web_main_job.state, WEB_MAIN_RUNNING, WEB_MAIN_READY)) {
        // The page stopped waiting (before or while `fn` ran): what was asked is done, the answer goes nowhere.
        web_main_job.json = NULL;
        if(json != NULL) {
            json_decref(json);
        }

        web_main_job.state = WEB_MAIN_IDLE;
    }
}

static void web_api_queue_add(web_request* r) {
    char* urls = web_read_urls(r);
    if(urls != NULL) {
        web_queue_call(r, "add", urls);
    }
}

// The System details are read on the main thread, like the screens do: the page asks, the main loop answers.
static struct {
    volatile int state;    // WEB_MAIN_*, as the download queue's.
    json_t* json;
} web_system;

static void web_api_system(web_request* r) {
    if(web_system.state != WEB_MAIN_IDLE) {
        web_send_error(r, 409, "the console is still answering the last one");
        return;
    }

    web_system.state = WEB_MAIN_ASKED;
    for(int waited = 0; web_system.state != WEB_MAIN_READY && web_run; waited += WEB_NAP_MS) {
        if(waited > 2000) {
            break;
        }

        svcSleepThread((s64) WEB_NAP_MS * 1000000);
    }

    if(web_main_swap(&web_system.state, WEB_MAIN_ASKED, WEB_MAIN_IDLE) || web_main_swap(&web_system.state, WEB_MAIN_RUNNING, WEB_MAIN_LATE)) {
        web_send_error(r, 503, "the console did not answer in time");
        return;
    }

    json_t* json = web_system.json;
    web_system.json = NULL;
    web_system.state = WEB_MAIN_IDLE;
    json_object_set_new(json, "ok", json_true());
    web_send_json(r, 200, json);
}

static json_t* web_settings_json() {
    settings_data* s = settings_get();

    json_t* themes = json_array();
    for(u32 i = 0; i < theme_count(); i++) {
        json_array_append_new(themes, json_pack("{s:s,s:s}", "id", theme_get(i)->id, "name", theme_get(i)->name));
    }

    json_t* accents = json_array();
    for(u32 i = 0; i < theme_accent_count(); i++) {
        const theme_accent* a = theme_accent_get(i);
        char day[8];
        char night[8];
        web_color(day, a->day);
        web_color(night, a->night);
        json_array_append_new(accents, json_pack("{s:s,s:s,s:s,s:s}", "id", a->id, "name", a->name, "day", day, "night", night));
    }

    // The user's songs in /nsa/music/ (read again: they may have just been copied there).
    json_t* songs = json_array();
    bgmusic_scan_songs();
    for(u32 i = 0; i < bgmusic_song_count(); i++) {
        char name[BGMUSIC_SONG_NAME_MAX];
        bgmusic_song_name(i, name, sizeof(name));
        json_array_append_new(songs, json_string(name));
    }

    json_t* ports = json_array();
    for(u32 i = 0; i < FTP_PORT_CHOICES; i++) {
        json_array_append_new(ports, json_integer(ftpserver_port_choice(i)));
    }

    json_t* out = json_pack("{s:b,s:s,s:o,s:s,s:o,s:s,s:s,s:i,s:i,s:i,s:i,s:s,s:o,s:b,s:b}", "ok", 1,
                            "theme", theme_get(s->theme)->id, "themes", themes,
                            "accent", theme_accent_get(s->accent)->id, "accents", accents,
                            "night", web_night_ids[s->night < 3 ? s->night : 0],
                            "language", i18n_language_code(s->language),
                            "sounds", (int) s->sounds, "soundVolume", (int) s->soundVolume,
                            "music", (int) s->music, "musicVolume", (int) s->musicVolume,
                            "musicSong", s->musicSong, "songs", songs,
                            "clock24", datefmt_clock24(), "monthFirst", datefmt_month_first());
    // The rest of the Settings screen (the web server's own options stay on the console: changing them here would cut
    // this page off), and the clock's formats (System -> Date and time).
    json_object_set_new(out, "backdrop", json_integer(s->backdrop));
    json_object_set_new(out, "backdrops", json_integer(BACKDROP_COUNT));
    json_object_set_new(out, "channel", json_string(s->channel == UPDATE_CHANNEL_BETA ? "beta" : "stable"));
    json_object_set_new(out, "autoUpdate", json_boolean(s->autoUpdate));
    json_object_set_new(out, "ftp", json_boolean(s->ftpServer));
    json_object_set_new(out, "ftpPort", json_integer(s->ftpPort));
    json_object_set_new(out, "ftpPorts", ports);
    json_object_set_new(out, "ftpPausesMusic", json_boolean(s->ftpPausesMusic));
    json_object_set_new(out, "links", json_boolean(s->linkServer));
    json_object_set_new(out, "serversAwake", json_boolean(s->serversAwake));
    json_object_set_new(out, "clock", json_integer(s->datetime.clock));
    json_object_set_new(out, "dateOrder", json_integer(s->datetime.order));
    json_object_set_new(out, "summer", json_integer(s->datetime.summer));
    json_object_set_new(out, "syncOnStart", json_boolean(s->datetime.syncOnStart));
    return out;
}

static void web_api_settings(web_request* r) {
    web_send_json(r, 200, web_settings_json());
}

// Only what the query names changes; an unknown value is refused before anything changes.
static void web_api_settings_set(web_request* r) {
    if(web_settings.state == 1) {
        web_send_error(r, 409, "the console is still applying the last change");
        return;
    }

    settings_data values = *settings_get();
    char text[32];

    if(web_query_get(r->query, "theme", text, sizeof(text))) {
        u32 i = 0;
        while(i < theme_count() && strcmp(theme_get(i)->id, text) != 0) {
            i++;
        }

        if(i == theme_count()) {
            web_send_error(r, 400, "unknown theme");
            return;
        }

        values.theme = i;
    }

    if(web_query_get(r->query, "accent", text, sizeof(text))) {
        u32 i = 0;
        while(i < theme_accent_count() && strcmp(theme_accent_get(i)->id, text) != 0) {
            i++;
        }

        if(i == theme_accent_count()) {
            web_send_error(r, 400, "unknown accent");
            return;
        }

        values.accent = i;
    }

    if(web_query_get(r->query, "night", text, sizeof(text))) {
        u32 i = 0;
        while(i < 3 && strcmp(web_night_ids[i], text) != 0) {
            i++;
        }

        if(i == 3) {
            web_send_error(r, 400, "night is off, on or auto");
            return;
        }

        values.night = (theme_night_mode) i;
    }

    if(web_query_get(r->query, "language", text, sizeof(text))) {
        language_id language = i18n_language_from_code(text);
        if(language == LANGUAGE_SYSTEM && strcmp(text, i18n_language_code(LANGUAGE_SYSTEM)) != 0) {
            web_send_error(r, 400, "unknown language");
            return;
        }

        values.language = language;
    }

    values.sounds = web_number(r, "sounds", values.sounds);
    values.soundVolume = web_number(r, "soundVolume", values.soundVolume);
    values.music = web_number(r, "music", values.music);
    values.musicVolume = web_number(r, "musicVolume", values.musicVolume);
    // One of the files of /nsa/music/ by its name, or "" for all of them (music 4).
    char song[BGMUSIC_SONG_NAME_MAX];
    if(web_query_get(r->query, "musicSong", song, sizeof(song))) {
        if(strchr(song, '/') != NULL || strchr(song, '\\') != NULL) {
            web_send_error(r, 400, "musicSong is a file name in /nsa/music/");
            return;
        }

        string_copy(values.musicSong, song, sizeof(values.musicSong));
    }

    if(values.sounds > SOUNDS_ALL || values.music >= BGMUSIC_COUNT || values.soundVolume > 100 || values.musicVolume > 100) {
        web_send_error(r, 400, "sounds 0-2, music 0-4, volumes 0-100");
        return;
    }

    // The rest of the Settings screen, and the clock's formats.
    values.backdrop = web_number(r, "backdrop", values.backdrop);
    values.autoUpdate = web_number(r, "autoUpdate", values.autoUpdate) != 0;
    values.ftpServer = web_number(r, "ftp", values.ftpServer) != 0;
    values.ftpPort = web_number(r, "ftpPort", values.ftpPort);
    values.ftpPausesMusic = web_number(r, "ftpPausesMusic", values.ftpPausesMusic) != 0;
    values.linkServer = web_number(r, "links", values.linkServer) != 0;
    values.serversAwake = web_number(r, "serversAwake", values.serversAwake) != 0;
    values.datetime.clock = web_number(r, "clock", values.datetime.clock);
    values.datetime.order = web_number(r, "dateOrder", values.datetime.order);
    values.datetime.summer = web_number(r, "summer", values.datetime.summer);
    values.datetime.syncOnStart = web_number(r, "syncOnStart", values.datetime.syncOnStart) != 0;
    if(web_query_get(r->query, "channel", text, sizeof(text))) {
        if(strcmp(text, "stable") != 0 && strcmp(text, "beta") != 0) {
            web_send_error(r, 400, "channel is stable or beta");
            return;
        }

        values.channel = strcmp(text, "beta") == 0 ? UPDATE_CHANNEL_BETA : UPDATE_CHANNEL_STABLE;
    }

    bool port = false;
    for(u32 i = 0; i < FTP_PORT_CHOICES; i++) {
        port = port || ftpserver_port_choice(i) == values.ftpPort;
    }

    if(values.backdrop >= BACKDROP_COUNT || !port || values.datetime.clock > 2 || values.datetime.order > 2 || values.datetime.summer > 2) {
        web_send_error(r, 400, "backdrop 0-(backdrops-1), ftpPort one of ftpPorts, clock/dateOrder/summer 0-2");
        return;
    }

    web_settings.values = values;
    web_settings.state = 1;
    for(int waited = 0; web_settings.state == 1 && web_run; waited += WEB_NAP_MS) {
        if(waited > 2000) {
            break;
        }

        svcSleepThread((s64) WEB_NAP_MS * 1000000);
    }

    web_send_json(r, 200, web_settings_json());
}

// Main thread.
static void web_settings_apply() {
    settings_data* s = settings_get();
    s->theme = web_settings.values.theme;
    s->accent = web_settings.values.accent;
    s->night = web_settings.values.night;
    s->language = web_settings.values.language;
    s->sounds = web_settings.values.sounds;
    s->soundVolume = web_settings.values.soundVolume;
    s->music = web_settings.values.music;
    s->musicVolume = web_settings.values.musicVolume;
    string_copy(s->musicSong, web_settings.values.musicSong, sizeof(s->musicSong));

    // What the Settings screen does when these change (settingsmenu.c).
    const settings_data* v = &web_settings.values;
    if(s->backdrop != v->backdrop) {
        s->backdrop = v->backdrop;
        backdrop_set((backdrop_style) s->backdrop);
    }

    s->channel = v->channel;
    s->autoUpdate = v->autoUpdate;
    s->ftpPausesMusic = v->ftpPausesMusic;
    s->serversAwake = v->serversAwake;
    bool ftpMoved = s->ftpPort != v->ftpPort;
    s->ftpPort = v->ftpPort;
    if(s->ftpServer != v->ftpServer || (ftpMoved && v->ftpServer)) {
        if(ftpserver_running() || ftpserver_waiting()) {
            ftpserver_stop();
        }

        if(v->ftpServer) {
            ftpserver_start_when_online();
        }

        s->ftpServer = v->ftpServer;
    }

    if(s->linkServer != v->linkServer) {
        if(v->linkServer) {
            linkserver_start_when_online();
        } else {
            linkserver_stop();
        }

        s->linkServer = v->linkServer;
    }

    s->datetime.clock = v->datetime.clock;
    s->datetime.order = v->datetime.order;
    s->datetime.summer = v->datetime.summer;
    s->datetime.syncOnStart = v->datetime.syncOnStart;
    datetime_apply();

    settings_apply();
    settings_save();
    web_settings.state = 2;
}

// ---- serving ----

// The question the console shows now, so the page can show it too (and answer it).
// The last titles deleted (webserver_title_deleted), each with a number that only grows: the page drops each one once.
// Written on the main thread, read on the server's: the number is written last.
#define WEB_DELETED_MAX 8

static struct {
    u64 titleId;
    FS_MediaType media;
    volatile u32 seq;   // 0: empty.
} web_deleted[WEB_DELETED_MAX];
static u32 web_deleted_count;

void webserver_title_deleted(u64 titleId, FS_MediaType media) {
    u32 seq = web_deleted_count + 1;
    u32 slot = web_deleted_count % WEB_DELETED_MAX;
    web_deleted[slot].seq = 0;
    web_deleted[slot].titleId = titleId;
    web_deleted[slot].media = media;
    __atomic_store_n(&web_deleted[slot].seq, seq, __ATOMIC_RELEASE);
    web_deleted_count = seq;
}

// [{id, media, seq}] of the last titles deleted.
static json_t* web_deleted_json() {
    json_t* list = json_array();
    for(u32 i = 0; i < WEB_DELETED_MAX; i++) {
        u32 seq = __atomic_load_n(&web_deleted[i].seq, __ATOMIC_ACQUIRE);
        if(seq == 0) {
            continue;
        }

        char id[17];
        snprintf(id, sizeof(id), "%016llX", (unsigned long long) web_deleted[i].titleId);
        FS_MediaType media = web_deleted[i].media;
        const char* where = media == MEDIATYPE_NAND ? "nand" : media == MEDIATYPE_GAME_CARD ? "card" : "sd";
        json_array_append_new(list, json_pack("{s:s,s:s,s:I}", "id", id, "media", where, "seq", (json_int_t) seq));
    }

    return list;
}

static void web_api_prompt(web_request* r) {
    prompt_web_info info;
    if(!prompt_web_get(&info)) {
        web_send_json(r, 200, json_pack("{s:b,s:n,s:o}", "ok", 1, "prompt", "deleted", web_deleted_json()));
        return;
    }

    json_t* options = json_array();
    for(u32 i = 0; i < info.numOptions; i++) {
        json_array_append_new(options, json_string(info.options[i]));
    }

    web_send_json(r, 200, json_pack("{s:b,s:{s:I,s:s,s:s,s:o,s:b,s:i},s:o}", "ok", 1, "prompt", "id", (json_int_t) info.id, "title", info.title, "text", info.text,
                                    "options", options, "danger", info.danger >= 0, "dangerOption", info.danger, "deleted", web_deleted_json()));
}

// Answers the question the console shows: the same as pressing that button there.
static void web_api_prompt_answer(web_request* r) {
    char text[16];
    if(!web_query_get(r->query, "id", text, sizeof(text))) {
        web_send_error(r, 400, "id and option");
        return;
    }

    u32 id = (u32) strtoul(text, NULL, 10);
    if(!web_query_get(r->query, "option", text, sizeof(text))) {
        web_send_error(r, 400, "id and option");
        return;
    }

    if(!prompt_web_answer(id, (u32) strtoul(text, NULL, 10))) {
        web_send_error(r, 409, "that question is not on the console any more");
        return;
    }

    web_send_ok(r);
}

static void web_handle(web_request* r) {
    if(!web_read_head(r)) {
        return;
    }

    web_parse_head(r);

    if(strcmp(r->path, "/") == 0 || strcmp(r->path, "/index.html") == 0 || strcmp(r->path, "/theme.json") == 0 || strcmp(r->path, "/font.ttf") == 0
       || strcmp(r->path, "/icons.png") == 0 || strcmp(r->path, "/icons.js") == 0) {
        if(strcmp(r->method, "GET") == 0) {
            if(strcmp(r->path, "/theme.json") == 0) {
                web_send_theme(r);
            } else if(strcmp(r->path, "/font.ttf") == 0) {
                web_send_romfs(r, "romfs:/web/PixelifySans.ttf", "font/ttf", true);
            } else if(strcmp(r->path, "/icons.png") == 0) {
                web_send_romfs(r, "romfs:/icons32.png", "image/png", true);
            } else if(strcmp(r->path, "/icons.js") == 0) {
                web_send_romfs(r, "romfs:/web/icons.js", "text/javascript; charset=utf-8", true);
            } else {
                web_send_romfs(r, "romfs:/web/index.html", "text/html; charset=utf-8", false);
            }
        } else {
            web_send_error(r, 405, "method not allowed");
        }

        return;
    }

    // The page's words in the console's other languages (public, as the page itself).
    if(strncmp(r->path, "/lang/", 6) == 0) {
        static const char* const langs[] = {"ca", "fr", "de", "it", "pt", "ru", "ja", "zh", "tw"};
        const char* code = r->path + 6;
        for(u32 i = 0; i < sizeof(langs) / sizeof(*langs); i++) {
            if(strncmp(code, langs[i], 2) == 0 && strcmp(code + 2, ".json") == 0 && strcmp(r->method, "GET") == 0) {
                char path[64];
                snprintf(path, sizeof(path), "romfs:/web/lang/%s.json", langs[i]);
                web_send_romfs(r, path, "application/json; charset=utf-8", true);
                return;
            }
        }

        web_send_error(r, 404, "not found");
        return;
    }

    if(strncmp(r->path, "/api/", 5) != 0) {
        web_send_error(r, 404, "not found");
        return;
    }

    // What the API is (remotehelp.c): free to read, so a client learns how to sign in before it has the PIN.
    if(strcmp(r->path, "/api/help") == 0) {
        if(strcmp(r->method, "GET") == 0) {
            web_send_text(r, 200, "text/plain; charset=utf-8", remote_help_text);
        } else {
            web_send_error(r, 405, "method not allowed");
        }

        return;
    }

    if(web_locked_until > osGetTime()) {
        web_send_error(r, 429, "too many wrong PINs: wait a minute");
        return;
    }

    if(!web_check_pin(r)) {
        web_send_error(r, 401, "wrong PIN");
        return;
    }

    const char* api = r->path + 5;
    bool get = strcmp(r->method, "GET") == 0;
    bool put = strcmp(r->method, "PUT") == 0;
    bool post = strcmp(r->method, "POST") == 0;
    bool del = strcmp(r->method, "DELETE") == 0;

    if(get && strcmp(api, "info") == 0) {
        web_api_info(r);
    } else if(get && strcmp(api, "list") == 0) {
        web_api_list(r);
    } else if(get && strcmp(api, "file") == 0) {
        web_api_get_file(r);
    } else if(put && strcmp(api, "file") == 0) {
        web_api_put_file(r);
    } else if(del && strcmp(api, "file") == 0) {
        web_api_delete_file(r);
    } else if(post && strcmp(api, "mkdir") == 0) {
        web_api_mkdir(r);
    } else if(post && strcmp(api, "rename") == 0) {
        web_api_rename(r);
    } else if(post && strcmp(api, "copy") == 0) {
        web_api_copy(r);
    } else if(post && strcmp(api, "install") == 0) {
        web_api_install(r);
    } else if(get && strcmp(api, "titles") == 0) {
        web_api_titles(r);
    } else if(get && strcmp(api, "title") == 0) {
        web_api_title(r);
    } else if(get && strcmp(api, "title/data") == 0) {
        web_api_title_data(r);
    } else if(get && strcmp(api, "tickets") == 0) {
        web_api_tickets(r);
    } else if(get && strcmp(api, "extdata") == 0) {
        web_api_extdata(r);
    } else if(get && strcmp(api, "extdata/info") == 0) {
        web_api_extdata_info(r);
    } else if(get && strcmp(api, "extdata/icon") == 0) {
        web_api_extdata_icon(r);
    } else if(get && strcmp(api, "icon") == 0) {
        web_api_icon(r);
    } else if(post && strcmp(api, "save/pack") == 0) {
        web_api_save_pack(r);
    } else if(get && strcmp(api, "save/pack/status") == 0) {
        web_api_save_pack_status(r);
    } else if(post && strcmp(api, "save/pack/cancel") == 0) {
        web_api_save_pack_cancel(r);
    } else if(post && strcmp(api, "save/receive") == 0) {
        web_api_save_receive(r);
    } else if(get && strcmp(api, "save/backups") == 0) {
        web_api_save_backups(r);
    } else if(post && strcmp(api, "save/backup/delete") == 0) {
        web_api_save_backup_delete(r);
    } else if(post && strcmp(api, "save/import") == 0) {
        web_api_save_import(r);
    } else if(post && strcmp(api, "title/launch") == 0) {
        web_api_title_launch(r);
    } else if(post && strcmp(api, "title/delete") == 0) {
        web_api_title_delete(r);
    } else if(post && strcmp(api, "title/action") == 0) {
        web_api_title_action(r);
    } else if(post && strcmp(api, "save/action") == 0) {
        web_api_save_action(r);
    } else if(post && strcmp(api, "file/action") == 0) {
        web_api_file_action(r);
    } else if(get && strcmp(api, "store/sources") == 0) {
        web_api_store_sources(r);
    } else if(get && strcmp(api, "store/icon") == 0) {
        web_api_store_icon(r);
    } else if(post && strcmp(api, "store/install") == 0) {
        web_api_store_install(r);
    } else if(get && strcmp(api, "dir/size") == 0) {
        web_api_dir_size(r);
    } else if(get && strcmp(api, "screens") == 0) {
        web_api_screens(r);
    } else if(post && strcmp(api, "input/press") == 0) {
        web_api_press(r);
    } else if(post && strcmp(api, "input/tap") == 0) {
        web_api_tap(r);
    } else if(post && strcmp(api, "input/drag") == 0) {
        web_api_drag(r);
    } else if(get && strcmp(api, "system") == 0) {
        web_api_system(r);
    } else if(get && strcmp(api, "settings") == 0) {
        web_api_settings(r);
    } else if(post && strcmp(api, "settings") == 0) {
        web_api_settings_set(r);
    } else if(get && strcmp(api, "theme/edit") == 0) {
        web_api_theme_edit(r);
    } else if(post && strcmp(api, "theme/preview") == 0) {
        web_api_theme_preview(r);
    } else if(post && strcmp(api, "theme/preview/end") == 0) {
        web_api_theme_preview_end(r);
    } else if(post && strcmp(api, "theme/save") == 0) {
        web_api_theme_save(r);
    } else if(post && strcmp(api, "theme/delete") == 0) {
        web_api_theme_delete(r);
    } else if(post && strcmp(api, "install-url") == 0) {
        web_api_install_url(r);
    } else if(get && strcmp(api, "prompt") == 0) {
        web_api_prompt(r);
    } else if(post && strcmp(api, "prompt/answer") == 0) {
        web_api_prompt_answer(r);
    } else if(get && strcmp(api, "queue") == 0) {
        web_queue_call(r, "list", NULL);
    } else if(post && strcmp(api, "queue/add") == 0) {
        web_api_queue_add(r);
    } else if(post && strcmp(api, "queue/pause") == 0) {
        web_queue_call(r, "pause", NULL);
    } else if(post && strcmp(api, "queue/resume") == 0) {
        web_queue_call(r, "resume", NULL);
    } else if(post && strcmp(api, "queue/clear") == 0) {
        web_queue_call(r, "clear", NULL);
    } else if(post && strcmp(api, "queue/item") == 0) {
        web_queue_call(r, "item", NULL);
    } else if(get && strcmp(api, "pending") == 0) {
        json_t* out = json_pack("{s:b,s:o}", "ok", true, "pending", webmanage_pending_json());
        web_send_json(r, 200, out);
    } else if(get && (strcmp(api, "brightness") == 0 || strcmp(api, "datetime") == 0 || strcmp(api, "wifi") == 0)) {
        web_main_call(r, websystem_main, api, NULL, 3000);
    } else if(post && (strcmp(api, "brightness/set") == 0 || strcmp(api, "datetime/zone") == 0 || strncmp(api, "wifi/", 5) == 0)) {
        web_main_call(r, websystem_main, api, NULL, 5000);
    } else if(post && strncmp(api, "titles/", 7) == 0) {
        char* body = web_read_body(r, 8192);
        if(body == NULL) {
            web_send_error(r, 400, "send the titles: one \"<title ID> <sd|nand|card>\" a line");
        } else {
            web_main_call(r, websystem_main, api, body, 10000);
        }
    } else if(post && strcmp(api, "datetime/sync") == 0) {
        // The Internet's time (NTP): on this thread, as it may take a few seconds.
        const char* problem = NULL;
        s64 changedBy = 0;
        if(datetime_sync_now(&problem, &changedBy)) {
            web_send_json(r, 200, json_pack("{s:b,s:I}", "ok", true, "changedBy", (json_int_t) changedBy));
        } else {
            web_send_error(r, 502, problem != NULL ? problem : "the clock could not be set");
        }
    } else if(get && strcmp(api, "utilities") == 0) {
        web_main_call(r, webmanage_main, "utilities", NULL, 3000);
    } else if(get && strcmp(api, "mods") == 0) {
        json_t* out = json_pack("{s:b,s:o}", "ok", true, "mods", webmanage_mods_json());
        web_send_json(r, 200, out);
    } else if(post && (strcmp(api, "ticket/delete") == 0 || strcmp(api, "tickets/unused") == 0 || strcmp(api, "extdata/delete") == 0
                       || strcmp(api, "pending/delete") == 0 || strcmp(api, "pending/all") == 0 || strcmp(api, "mods/delete") == 0
                       || strncmp(api, "utilities/", 10) == 0)) {
        // The console asks first (webmanage.c): the page answers through /api/prompt.
        web_main_call(r, webmanage_main, api, NULL, 3000);
    } else if(strncmp(api, "remap", 5) == 0 && (api[5] == '\0' || api[5] == '/')) {
        // Button remapping (remapweb.c): GET remap and remap/report, POST remap/save (a JSON body), remap/delete,
        // remap/off, remap/luma, remap/restart.
        const char* command = api[5] == '/' ? api + 6 : "get";
        bool write = strcmp(command, "save") == 0;
        bool reads = strcmp(command, "get") == 0 || strcmp(command, "report") == 0;
        if(get != reads || (!get && !post)) {
            web_send_error(r, 405, "method not allowed");
        } else {
            char* body = NULL;
            if(write && (body = web_read_body(r, 16384)) == NULL) {
                web_send_error(r, 400, "send the remapping (JSON, up to 16 KB)");
                return;
            }

            web_main_call(r, remap_web, command, body, 15000);
        }
    } else {
        web_send_error(r, 404, "unknown request");
    }
}

static void web_main(void* arg) {
    web_request* r = (web_request*) calloc(1, sizeof(web_request));
    if(r == NULL) {
        return;
    }

    while(web_run) {
        if(!web_wait_fd(web_listen, POLLIN, 0)) {
            svcSleepThread(50 * 1000000LL);
            continue;
        }

        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int fd = accept(web_listen, (struct sockaddr*) &peer, &len);
        if(fd < 0) {
            continue;
        }

        net_set_nonblocking(fd);
        web_client = fd;
        r->fd = fd;
        web_handle(r);
        web_client = -1;
        net_close_gently(fd);
    }

    free(r);
    // Here and not on the main thread, which the network service would hold if it is stuck (see ftp_shutdown).
    web_close_socket(&web_listen);
}

// ---- start and stop ----

static void web_shutdown();

// The server's thread has ended: what it used is freed.
static bool web_ended() {
    if(web_thread != NULL) {
        // Not R_SUCCEEDED: a timeout's code is a positive number.
        if(threadJoin(web_thread, 0) != 0) {
            return false;
        }

        threadFree(web_thread);
        web_thread = NULL;
    }

    free(web_io);
    web_io = NULL;
    free(web_frame);
    web_frame = NULL;
    web_frame_state = 0;
    return true;
}

void webserver_random_pin(char* out, size_t size) {
    // Not secret-grade randomness, but unpredictable enough for a PIN that locks after ten tries.
    u64 mix = osGetTime() ^ (svcGetSystemTick() * 2654435761ULL);
    mix ^= mix >> 17;
    snprintf(out, size, "%0*u", WEB_PIN_DIGITS, (unsigned) (mix % 1000000ULL));
}

static void web_make_pin() {
    settings_data* settings = settings_get();
    web_open = settings->webPinMode == WEB_PIN_NONE;
    web_asked_until = 0;
    if(web_open) {
        web_pin[0] = '\0';
    } else if(settings->webPinMode == WEB_PIN_FIXED && strlen(settings->webPin) == WEB_PIN_DIGITS) {
        snprintf(web_pin, sizeof(web_pin), "%s", settings->webPin);
    } else {
        webserver_random_pin(web_pin, sizeof(web_pin));
    }
}

void webserver_apply_pin() {
    if(web_run) {
        web_make_pin();
        web_fails = 0;
        web_locked_until = 0;
    }
}

bool webserver_notice(char* out, size_t size, float* progress) {
    if(!web_run || web_open || web_asked_until == 0 || (s32) (web_asked_until - (u32) osGetTime()) <= 0) {
        return false;
    }

    snprintf(out, size, "%s\n%s", _("A browser asks for the web PIN:"), web_pin);
    *progress = -1;
    return true;
}

bool webserver_start() {
    if(web_run) {
        return true;
    }

    web_paused = false;

    u32 wifi = 0;
    if(R_FAILED(ACU_GetWifiStatus(&wifi)) || wifi == 0) {
        snprintf(web_status, sizeof(web_status), "%s", _("No Wi-Fi"));
        return false;
    }

    if(net_held_ms() >= 500 || !web_ended()) {
        snprintf(web_status, sizeof(web_status), "%s", _("Not responding"));
        return false;
    }

    web_io = (char*) malloc(WEB_IO_SIZE);
    web_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if(web_listen >= 0) {
        int yes = 1;
        setsockopt(web_listen, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        // The listening socket's buffers, which the accepted connections inherit, as the FTP server's passive socket
        // (ftp_pasv_buffer_kb): the system's are small and each send()/recv() moved 5-6 KB.
        if(WEB_SOCKET_BUFFER > 0) {
            int size = WEB_SOCKET_BUFFER;
            setsockopt(web_listen, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
            setsockopt(web_listen, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        }
        net_set_nonblocking(web_listen);
    }

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(WEB_SERVER_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;
    if(web_io == NULL || web_listen < 0 || bind(web_listen, (struct sockaddr*) &addr, sizeof(addr)) != 0 || listen(web_listen, 4) != 0) {
        snprintf(web_status, sizeof(web_status), _("Port %d busy"), WEB_SERVER_PORT);
        web_close_socket(&web_listen);
        free(web_io);
        web_io = NULL;
        return false;
    }

    web_ip = net_host_id() != 0 ? net_host_id() : (u32) gethostid();
    web_make_pin();
    web_fails = 0;
    web_locked_until = 0;
    web_run = true;

    // For tests from a computer (tools/web_tests.py): a DEBUG build leaves the PIN where the FTP server can fetch it.
    if(NSA_DEBUG) {
        FILE* f = fopen("sdmc:" APP_DATA_DIR "web-pin.txt", "wb");
        if(f != NULL) {
            fputs(web_pin, f);
            fclose(f);
        }
    }

    web_thread = net_server_thread(web_main, 0x14000);
    if(web_thread == NULL) {
        web_shutdown();
        snprintf(web_status, sizeof(web_status), "%s", _("No thread"));
        return false;
    }

    return true;
}

static void web_shutdown() {
    web_run = false;

    // Never a socket call here, nor a wait with no end (see ftp_shutdown). An install under way is waited for.
    net_wait_begin();
    bool ended = web_ended();
    for(u32 waited = 0; !ended && net_wait_more(waited); ended = web_ended()) {
        svcSleepThread(10 * 1000000LL);
        waited = ftpserver_installing() ? 0 : waited + 10;
    }

    if(ended) {
        web_close_socket(&web_listen);   // Only when its thread could not be made: it closes it.
    }

    web_pin[0] = '\0';
    snprintf(web_status, sizeof(web_status), "%s", ended ? _("Off") : _("Not responding"));
}

// Started now, or as soon as there is Wi-Fi (NSA opened without it): it tries every couple of seconds, with no end.
void webserver_start_when_online() {
    if(webserver_start()) {
        return;
    }

    web_retry = true;
    web_retry_next = osGetTime() + 2000;
    web_retry_end = U64_MAX;
}

bool webserver_waiting() {
    return web_retry && !webserver_running();
}

void webserver_stop() {
    web_retry = false;
    web_paused = false;
    web_shutdown();
}

bool webserver_left_behind() {
    return !web_ended();
}

bool webserver_running() {
    return web_run;
}

void webserver_pause() {
    if(web_run || web_retry) {
        web_retry = false;
        web_shutdown();
        web_paused = true;
    }
}

void webserver_resume_later() {
    if(web_paused) {
        web_paused = false;
        web_retry = true;
        web_retry_next = osGetTime() + 3000;
        web_retry_end = osGetTime() + 120000;
    }
}

// The Wi-Fi gone while serving: the server kept looking on but could not serve (its sockets dead) until HOME. It stops,
// and starts again once the Wi-Fi is back (as webserver_start_when_online).
static u64 web_watch_next = 0;

static void web_watch_wifi() {
    if(!web_run || web_paused || osGetTime() < web_watch_next) {
        return;
    }

    web_watch_next = osGetTime() + 2000;
    u32 wifi = 0;
    if(R_FAILED(ACU_GetWifiStatus(&wifi)) || wifi == 0) {
        web_shutdown();
        web_retry = true;
        web_retry_next = osGetTime() + 2000;
        web_retry_end = U64_MAX;
    }
}

void webserver_poll_main() {
    web_watch_wifi();

    // A frame asked for by the page: both screens, now that this frame is drawn.
    if(web_frame_state == 1 && web_frame != NULL) {
        u32 w = 0;
        u32 h = 0;
        bool ok = screen_capture_rgb565(GFX_TOP, web_frame, &w, &h) && w == WEB_TOP_W && h == WEB_SCREEN_H
                  && screen_capture_rgb565(GFX_BOTTOM, web_frame + WEB_TOP_W * WEB_SCREEN_H, &w, &h) && w == WEB_BOTTOM_W && h == WEB_SCREEN_H;
        web_frame_state = ok ? 2 : 3;
    }

    // A package uploaded by the page: unpacked (and imported, behind the red question) like one that was sent.
    if(web_job.pending) {
        web_job_run();
    }

    if(web_main_swap(&web_system.state, WEB_MAIN_ASKED, WEB_MAIN_RUNNING)) {
        json_t* json = systeminfo_json();
        web_system.json = json;
        if(!web_main_swap(&web_system.state, WEB_MAIN_RUNNING, WEB_MAIN_READY)) {
            // The page stopped waiting: the answer goes nowhere.
            web_system.json = NULL;
            if(json != NULL) {
                json_decref(json);
            }

            web_system.state = WEB_MAIN_IDLE;
        }
    }

    // The download queue, asked from the page.
    if(web_main_swap(&web_queue.state, WEB_MAIN_ASKED, WEB_MAIN_RUNNING)) {
        json_t* json = dlqueue_web(web_queue.command, web_queue.arg, web_queue.id, web_queue.body != NULL ? web_queue.body : "", web_queue.error,
                                   sizeof(web_queue.error), &web_queue.status);
        free(web_queue.body);
        web_queue.body = NULL;
        web_queue.json = json;
        if(!web_main_swap(&web_queue.state, WEB_MAIN_RUNNING, WEB_MAIN_READY)) {
            // The page stopped waiting: what was asked is done, the answer goes nowhere.
            web_queue.json = NULL;
            if(json != NULL) {
                json_decref(json);
            }

            web_queue.state = WEB_MAIN_IDLE;
        }
    }

    web_main_poll();

    // Settings changed from the page.
    if(web_settings.state == 1) {
        web_settings_apply();
    }

    if(web_theme.state == 1) {
        web_theme_apply();
    }

    if(web_retry && osGetTime() >= web_retry_next) {
        if(webserver_start() || osGetTime() > web_retry_end) {
            web_retry = false;
        } else {
            web_retry_next = osGetTime() + 2000;
        }
    }
}

void webserver_address(char* out, size_t size) {
    if(!web_run) {
        snprintf(out, size, "%s", web_status);
        return;
    }

    struct in_addr addr = {.s_addr = web_ip};
    snprintf(out, size, "http://%s:%d", inet_ntoa(addr), WEB_SERVER_PORT);
}

void webserver_pin(char* out, size_t size) {
    snprintf(out, size, "%s", web_run ? web_pin : "");
}
