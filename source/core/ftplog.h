#pragma once

#include <3ds.h>

// A log of what the FTP server does, to find out where a slow folder or transfer loses its time (issue #36): a line for
// each command with how long each of its steps took, for each client that comes or goes, and for how the console was
// doing meanwhile. For a user to send, so no names of files or folders (a code instead, ftplog_path), no addresses and
// no passwords go in.
//
// The lines wait in memory; a thread of their own writes them to sdmc:/nsa/ftp-log.txt once the server has been quiet
// for a while (ftplog_busy), so that the log does not slow down what it measures. What does not fit in memory is counted
// and dropped, never waited for.
//
// On in builds made with FTPLOG=1, and in the others while sdmc:/nsa/ftplog.flag exists (looked at when the server starts).

#define FTPLOG_PATH "sdmc:/nsa/ftp-log.txt"

// With the server: start says whether the log is on, stop writes what is left and frees it.
void ftplog_start(const char* setup);
void ftplog_stop();
bool ftplog_on();

// One line, with the time in front.
void ftplog_line(const char* format, ...) __attribute__((format(printf, 1, 2)));
// The server is at work (a command, a transfer): the card is left alone for some seconds more.
void ftplog_busy();
// Writes what is in memory now (someone is about to read the file).
void ftplog_flush();

// `vpath` with each name turned into a code that is always the same on this console ("/3ds/~4f1a.3dsx"); a few folders
// everyone has and the extensions stay.
void ftplog_path(const char* vpath, char* out, size_t size);

static inline u32 ftplog_ms(u64 ticks) {
    return (u32) (ticks * 1000 / SYSCLOCK_ARM11);
}
