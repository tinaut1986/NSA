#pragma once

#include <stddef.h>

struct json_t;

// Button remapping from the web page (webserver.c sends /api/remap... here, on the main thread). Commands:
//   get                      {mode, luma, pending, hid{ok, why}, ir{ok, why}, limits{...}, global, games[{id, config, damaged}]}
//   save?id=<16 hex>|0       the body is a remapping (remapweb.c's JSON): a game's, or the global one (0: turns it on)
//   delete?id=<16 hex>       a game's own remapping goes (it uses the global one again)
//   off                      the global remapping is moved aside (the console's own buttons from the next start)
//   luma                     turns on Luma3DS's "Enable loading external FIRMs and modules"
//   restart                  the console asks whether to restart now
struct json_t* remap_web(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status);
