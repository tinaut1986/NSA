#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "installlog.h"
#include "../udslink.h"

#define SIGNED_HEADER 0x140   // An RSA-2048 SHA-256 signature (type 0x10004) and its padding.
#define TICKETS_MAX 4

static u32 installlog_be32(const u8* p) {
    return ((u32) p[0] << 24) | ((u32) p[1] << 16) | ((u32) p[2] << 8) | p[3];
}

static u32 installlog_align(u32 size) {
    return (size + 0x3F) & ~0x3F;
}

// "blank" when the signature is all zeros or one byte repeated, as homebrew tools leave it.
static const char* installlog_signature(const u8* data) {
    for(u32 i = 1; i < 0x100; i++) {
        if(data[4 + i] != data[4]) {
            return "present";
        }
    }

    return "blank";
}

void installlog_cia(const u8* cia, size_t size) {
    if(cia == NULL || size < 0x20) {
        return;
    }

    const u32* header = (const u32*) cia;
    u64 certs = installlog_align(header[0]);
    u64 ticket = certs + installlog_align(header[2]);
    u64 tmd = ticket + installlog_align(header[3]);
    if(header[2] == 0 || ticket + SIGNED_HEADER + 0xB2 > size || tmd + SIGNED_HEADER + 0xA0 > size) {
        udslink_log("install: CIA with sizes NSA cannot read: certs %lu, ticket %lu, tmd %lu\n", header[2], header[3], header[4]);
        return;
    }

    u8 hash[32] = {0};
    FSUSER_UpdateSha256Context(cia + certs, header[2], hash);

    const u8* t = cia + ticket + SIGNED_HEADER;
    const u8* m = cia + tmd + SIGNED_HEADER;
    udslink_log("install: CIA certs %lu bytes, sha256 %08lX\n", header[2], installlog_be32(hash));
    udslink_log("install: CIA ticket signature %08lX %s, issuer %.40s, ID %08lX%08lX, title %08lX%08lX, %s, key %u\n",
                installlog_be32(cia + ticket), installlog_signature(cia + ticket), (const char*) t, installlog_be32(t + 0x90),
                installlog_be32(t + 0x94), installlog_be32(t + 0x9C), installlog_be32(t + 0xA0),
                installlog_be32(t + 0x98) != 0 ? "for one console" : "for any console", t[0xB1]);
    udslink_log("install: CIA tmd signature %08lX %s, issuer %.40s, title %08lX%08lX v%u\n", installlog_be32(cia + tmd),
                installlog_signature(cia + tmd), (const char*) m, installlog_be32(m + 0x4C), installlog_be32(m + 0x50),
                (unsigned) ((m[0x9C] << 8) | m[0x9D]));
}

void installlog_installed(FS_MediaType dest, u64 titleId) {
    AM_TitleInfo info;
    u64 id = titleId;
    if(R_SUCCEEDED(AM_GetTitleInfo(dest, 1, &id, &info)) && info.titleID == titleId) {
        udslink_log("install: %016llX is on the console, v%u, %llu bytes\n", titleId, info.version, info.size);
    } else {
        udslink_log("install: %016llX is not on the console\n", titleId);
    }

    u32 count = 0;
    Result res = AMNET_GetTitleNumTickets(&count, titleId);
    udslink_log("install: %lu tickets for it on the console (%08lX)\n", count, res);
    if(R_FAILED(res) || count == 0) {
        return;
    }

    AM_TicketInfo tickets[TICKETS_MAX];
    memset(tickets, 0, sizeof(tickets));
    u32 read = 0;
    if(R_SUCCEEDED(res = AMNET_GetTicketInfos(&read, tickets, 0, count < TICKETS_MAX ? count : TICKETS_MAX, titleId))) {
        for(u32 i = 0; i < read && i < TICKETS_MAX; i++) {
            udslink_log("install: ticket ID %016llX, v%u, %lu bytes\n", tickets[i].ticketId, tickets[i].titleVersion, tickets[i].size);
        }
    } else {
        udslink_log("install: its tickets could not be read (%08lX)\n", res);
    }
}

void installlog_step(u64 titleId, const char* step, Result res) {
    udslink_log("install: %016llX %s: %08lX\n", titleId, step, res);
}

void installlog_conflict(u64 titleId, const char* installedCode, const char* code, bool hasSmdh, bool other) {
    udslink_log("install: %016llX is installed as %s, the CIA is %s (%s): %s\n", titleId, installedCode[0] != '\0' ? installedCode : "?",
                code[0] != '\0' ? code : "?", hasSmdh ? "with its icon data" : "no icon data", other ? "another app" : "the same app");
}

void installlog_data(cia_seed_watch* watch) {
    udslink_log("install: %llu bytes given to the console, crc32 %08lX\n", watch->bytes, watch->crc);
    watch->bytes = 0;
    watch->crc = 0;
}

Result installlog_finish(u64 titleId, Handle handle) {
    Result res = AM_FinishCiaInstall(handle);
    installlog_step(titleId, "finish", res);
    return res;
}
