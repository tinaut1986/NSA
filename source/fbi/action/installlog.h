#pragma once

#include <3ds.h>

#include "../../core/data/cia.h"

// What an install finds and how it ends, in sdmc:/nsa/transfer-log.txt (udslink_log), for a user to send (#81). No
// console ID is written: only whether the ticket is tied to a console.

// The CIA's own ticket, TMD and certificates, from its first bytes.
void installlog_cia(const u8* cia, size_t size);
// What the console already has of the title (its version, its tickets), before anything is deleted.
void installlog_installed(FS_MediaType dest, u64 titleId);
// A step of the install and its result.
void installlog_step(u64 titleId, const char* step, Result res);
// Whether the installed title with this ID looks like another app than the CIA (installconflict.c), and from what.
void installlog_conflict(u64 titleId, const char* installedCode, const char* code, bool hasSmdh, bool other);
// How much of the CIA was given to the console and its CRC-32, then forgotten: two tries of the same file that fail at the
// same place with the same CRC got the same data, so the download or the card is not to blame.
void installlog_data(cia_seed_watch* watch);
// AM_FinishCiaInstall, with its result logged.
Result installlog_finish(u64 titleId, Handle handle);
