#pragma once

#include <stdbool.h>
#include <stddef.h>

struct json_t;

// A request run on the main thread (webserver.c's web_main_call): `query` is the request's, `body` its text ("" for none).
// Returns the answer (an object; "ok" is added), or NULL with `error` and `status` set.
typedef struct json_t* (*web_main_fn)(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status);

// A value of a request's query (URL-decoded); false when it is not there.
bool webserver_query(const char* query, const char* key, char* out, size_t cap);

// A small web server running in the background while NSA is open (and the owner turned it on in
// Settings): a page to manage the console from a computer's browser.
//
//   http://<console IP>:8080/   the page (romfs:/web/index.html), asks for the PIN shown in Settings.
//
// Everything under /api needs the PIN: the cookie `pin` or the header `X-Pin` (anything that
// changes something needs the header, which a page of another site cannot send). Settings choose the
// PIN: a new random one each time the server starts, a fixed one that stays, or none (then anything that changes
// something still needs the header, even empty). After 10 wrong ones in a row the server refuses for a minute.
// When the page asks and has no valid PIN, the console shows the PIN in a toast on the bottom screen.
// It is plain HTTP on the local network: anyone who can watch the Wi-Fi sees the PIN.
//
// Only the SD card is reachable ("/" is its root), never the NAND. One request at a time.
//
//   GET    /api/info                       {console, version, free, total, battery 0-5, charging}
//   GET    /api/list?path=/dir             [{name, dir, size, mtime}]
//   GET    /api/file?path=/f               the file (Range supported)
//   PUT    /api/file?path=/f               the body is the file (written as .part, then renamed)
//   DELETE /api/file?path=/f               a file, or a folder with everything in it
//   POST   /api/mkdir?path=/dir
//   POST   /api/rename?path=/a&to=/b
//   POST   /api/copy?path=/a&to=/b         copies a file or a folder tree
//   POST   /api/install?path=/f.cia        installs a CIA from the SD card (SD titles only)
//   GET    /theme.json                     (public) the console's theme, for the page to wear
//   GET    /font.ttf                       (public) the Pixel theme's font
//   GET    /icons.png, /icons.js           (public) the console's icon atlas (32 px cells) and the names in its order
//   GET    /api/titles                     [{id, media, kind, version, size}]: SD and NAND, no DSiWare
//   GET    /api/title?id=&media=           {name, publisher, description, code, save, ext, boss}
//                                          (data=0 leaves out save, ext, boss)
//   GET    /api/title/data?id=&media=      {save, ext, boss}: which kinds of data it has (slow: opens each archive)
//   GET    /api/tickets                    [{id, media: sd|nand|"" (where installed), kind}]
//   GET    /api/extdata                    [{id, media}]: extra data archives, SD and NAND
//   GET    /api/extdata/info?id=&media=    {name, publisher};  /api/extdata/icon?id=&media=  its icon as a BMP
//   GET    /api/icon?id=&media=            the 48x48 icon as a BMP
//   POST   /api/save/pack?id=&media=&kind=save|ext|boss&name=   the console starts making the .nsasave package (409 while one is made)
//   GET    /api/save/pack/status           {running, finished, counting, processed, total, path, size, error}: follow it, then download path
//   POST   /api/save/pack/cancel           stops it (B on the console does too)
//   POST   /api/save/receive?path=/nsa/received/x.nsasave&import=1   the console takes it like a sent one and asks there
//   GET    /api/save/backups?id=&media=&kind=   [{path, label, checkpoint, jksm, pksm}]: NSA's exports, Checkpoint's, JKSM's and PKSM's
//   POST   /api/save/import?id=&media=&kind=&path=&name=   the console asks (red) whether to replace the data with that backup
//   POST   /api/save/backup/delete?id=&media=&kind=&path=   deletes one of the backups listed (that kind's part of an NSA export)
//   POST   /api/title/launch?id=&media=    the console asks, then launches it
//   POST   /api/title/delete?id=&media=&ticket=0|1   the console asks, then deletes it
//   GET    /api/prompt                     {prompt: null | {id, title, text, options[], danger}}: the question the console shows now
//   POST   /api/prompt/answer?id=&option=  presses that button (0 is the first) of that question; 409 when it is not on the console any more
//   POST   /api/install-url                the body is http(s) URLs, one per line: the console asks, then installs (and notes them in Remote Install's history)
//   GET    /api/screens                    both screens as raw RGB565: the top 400x240, then the bottom 320x240
//   POST   /api/input/press?keys=A+R&frames=4   hold buttons (A B X Y L R ZL ZR START SELECT UP DOWN LEFT RIGHT)
//   POST   /api/input/tap?x=&y=&frames=    touch the bottom screen
//   POST   /api/input/drag?x=&y1=&y2=[&x2=]&frames=   slide a finger (x2: sideways too)
//   GET    /api/system                     {console{model,user,region,language,country,serial,deviceId,screens,system,kernel,mcu,luma,cia}, uptime, network{...}, storage{..., media[{id,free,total}]}, battery{percent,charging,samples[]...}}: what the console's System screens show
//   GET    /api/settings                   {theme, themes[{id,name}], accent, accents[{id,name,day,night}], night, language, sounds, soundVolume, music,
//                                           musicVolume, musicSong, songs[], clock24, monthFirst, backdrop, backdrops, channel, autoUpdate, ftp,
//                                           ftpPort, ftpPorts[], ftpPausesMusic, links, serversAwake, clock, dateOrder, summer, syncOnStart}
//   POST   /api/settings?theme=&accent=&night=off|on|auto&language=system|en|es|ca|fr|de|it|pt|ru|ja|zh|tw&sounds=0-2&soundVolume=0-100&music=0-4&musicVolume=0-100&musicSong=
//                                           &backdrop=&channel=stable|beta&autoUpdate=0|1&ftp=0|1&ftpPort=&ftpPausesMusic=0|1&links=0|1
//                                           &serversAwake=0|1&clock=0-2&dateOrder=0-2&summer=0-2&syncOnStart=0|1 (the web server's own: console only)
//                                           only the named ones change; applied and saved by the main thread, as the Settings screen does
//   GET    /api/theme/edit?id=             {id, custom, theme}: a theme (the one in use without id; id=blank the blank
//                                          template) as a theme file's JSON (docs/themes.md), named for saving: a built-in one "<Name> 2"
//   POST   /api/theme/preview?night=day|night   the body is a theme file's JSON: the console draws with it until the end
//   POST   /api/theme/preview/end          back to the theme in use
//   POST   /api/theme/save?editing=<id>&new=1   the body is a theme file's JSON (with its name): saved over the file of
//                                          `editing` when that is one from the SD card and new is not 1, else as a new file;
//                                          then in use. {theme: its id}
//   POST   /api/theme/delete?id=sd:<name>  deletes that theme's file (the first built-in one is used if it was in use)
//   GET    /api/queue, POST /api/queue/add|pause|resume|clear|item   the download queue (dlqueue.c's dlqueue_web)
//   GET    /api/remap, POST /api/remap/save|delete|off|luma|restart  button remapping (remapweb.h)
//   POST   /api/title/action?id=&media=&action=extract-icon|extract-exefs|export-cia|send-cia|import-seed|sv-import|sv-export|sv-delete
//   POST   /api/save/action?id=&media=&kind=&action=backup|send|send-backup[&path=][&name=]
//   POST   /api/file/action?path=&action=run|home|nds-home|extract|extract-here|view-archive|send|install-delete|ticket|ticket-delete|
//          delete-cias|delete-tickets|install-all|install-all-delete[&dir=1]   (each on the console, as Titles and Files run it)
//   GET    /api/dir/size?path=              {files, folders, size} under a folder of the SD card
//   GET    /api/brightness, /api/datetime, /api/wifi; POST /api/brightness/set, /api/datetime/zone, /api/datetime/sync,
//          /api/wifi/backup|restore|delete-backup, /api/titles/send|export|delete|delete-ticket   (websystem.h)
//   GET    /api/store/sources               {stores:[{key, title, author, description, url, cache, cacheTime, installed}]}
//   GET    /api/store/icon?source=&slug=    an app's 48x48 icon, raw (A B G R bytes per pixel)
//   POST   /api/store/install?source=&slug=&what=cia|3dsx|other[&index=]   the console asks, as the Store's sheet
//   GET    /api/pending, /api/mods; POST /api/ticket/delete, tickets/unused, extdata/delete, pending/delete, pending/all,
//          mods/delete   cleaning up (webmanage.h): the deletes ask on the console first
//   GET    /api/utilities, POST /api/utilities/dsp-dump|dsp-opendsp|dsp-delete|luma|restart|poweroff   (webmanage.h)
//   GET    /api/help                       (public) the whole reference, for people and AIs (remotehelp.c): kept up to date there
// What opens a question on the console runs on the main thread, one request at a time (409 while the last one is open).
//
// Port 8080 (the ports 5000-5085 are Remote Install, the transfers and the FTP server).

#define WEB_SERVER_PORT 8080

// False with a reason in webserver_address() (no Wi-Fi, port busy...).
bool webserver_start();
void webserver_stop();
bool webserver_running();
// Stopped, but a thread of it still waits for the network.
bool webserver_left_behind();
// As the FTP server's: starts now, or once there is Wi-Fi.
void webserver_start_when_online();
bool webserver_waiting();

// As the FTP server's: the radio is taken by the local wireless, and comes back later.
void webserver_pause();
void webserver_resume_later();

// Main thread, once per frame: brings the server back after a pause.
void webserver_poll_main();

// "http://192.168.1.50:8080", or why it is not serving.
void webserver_address(char* out, size_t size);

// The PIN to type in the page ("" when not serving, or when no PIN is asked).
void webserver_pin(char* out, size_t size);

// Six random digits (for a fixed PIN made by the owner's request).
void webserver_random_pin(char* out, size_t size);

// Settings changed the PIN mode or the fixed PIN: the running server takes it now (open pages must type it again).
void webserver_apply_pin();

// The bottom screen's toast while the page asks for the PIN: false for none.
bool webserver_notice(char* out, size_t size, float* progress);
// A title was deleted (deletetitle.c, from the console or the web page): GET /api/prompt, which the page asks every few
// seconds, names the last ones, and the page drops them from its list (issue #52).
void webserver_title_deleted(u64 titleId, FS_MediaType media);
