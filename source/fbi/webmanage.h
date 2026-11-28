#pragma once

#include <stddef.h>

struct json_t;

// Cleaning up from the web page: tickets, extra data, pending titles and mods. The deletes run on the main thread
// (webserver.c's web_main_call) through the console's own actions, which ask there first: the page sees the question in
// /api/prompt, as for deleting a title. Commands (POST):
//   ticket/delete?id=           a ticket                    tickets/unused    every ticket of no installed title
//   extdata/delete?id=&media=   an extra data archive (sd|nand)
//   pending/delete?id=&media=   a title that did not finish installing      pending/all   all of them
//   mods/delete?id=             the mods folder of a title (/luma/titles/<id>)
//   utilities (GET: {dsp, luma}, the values Utilities shows), utilities/dsp-dump|dsp-opendsp|dsp-delete|luma|restart|poweroff
struct json_t* webmanage_main(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status);

// Lists, read on the server's thread (AM and the SD card only):
// [{id, media, version}] of the titles that did not finish installing.
struct json_t* webmanage_pending_json();
// [{id, state installed|related|none, media, files, size, contents[romfs|code|exheader|locale|other]}] of /luma/titles.
struct json_t* webmanage_mods_json();
