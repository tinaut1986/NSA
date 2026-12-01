#pragma once

#include <stddef.h>

struct json_t;

// The System screens' settings from the web page: brightness, date and time, Wi-Fi connections, and several titles at
// once. Run on the main thread (webserver.c's web_main_call). Commands:
//   brightness                       GET {supported, custom, lowest, highest, now, min, max}
//   brightness/set?custom=0|1&lowest=&highest=&save=0|1   custom=0: the console's own levels again (saved)
//   datetime                         GET {zone, zoneAuto, zones[{id, offset, places}], summer, syncOnStart, clock24, monthFirst}
//   datetime/zone?id=                a zone of `zones`, or "" for the country's
//   wifi                             GET {slots[{index, empty, name, security, inUse, dhcp, ip}], backups[{file, alias, saved,
//                                    name, security}]} (no passwords)
//   wifi/backup?slot=                a copy of the connection on the SD card (/3ds/WifiManager, as WifiManager)
//   wifi/restore?file=&slot=         the console asks, then writes the copy into that connection
//   wifi/delete-backup?file=         the console asks, then deletes the copy
//   titles/send|export|delete|delete-ticket   body = "id media" lines: what Titles does with the marked ones (the
//                                    console asks first)
struct json_t* websystem_main(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status);
