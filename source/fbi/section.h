#pragma once

void mainmenu_open();

void dumpnand_open();
// Utilities (utilities.c). The DSP firmware and game patching are on or off: their value ("On", "Off"...) and the change.
void utilities_refresh();
const char* utilities_dsp_value();
void utilities_dsp_toggle();
// The same choices without the sheet (the web page's): 0 dump the console's, 1 OpenDSP, 2 delete.
void utilities_dsp_do(u32 which);
const char* utilities_luma_value();
void utilities_luma_toggle();
// An option of Luma3DS's /luma/config.ini that is 0 or 1 ("enable_game_patching"): the offset of its value and the
// value, or -1; and writing that one character.
long utilities_luma_option_find(const char* key, char* value);
bool utilities_luma_option_set(long offset, char value);
void utilities_restart_open();
// Utilities -> Button remapping (remapview.c): NSA's own remapping, and moving away from Rehid.
void remapview_open();
// A game's own remapping, from its sheet in Titles.
void remapview_open_title(u64 titleId);
// The remapping was changed from elsewhere (the web page): the list reads it again when shown.
void remapview_changed_elsewhere();
// The console asks whether to restart now (the remapping changes with it).
void remapview_ask_restart();
void utilities_power_off_open();
void wificonnections_open();
// System -> Console settings -> Screen brightness (brightnessview.c).
void brightnessview_open();
// System -> Hardware tests (hwtest.c).
void hwtest_buttons_open();
void hwtest_motion_open();
// The microphone and the speakers (hwsound.c). While open NSA makes no sound of its own (hwsound_quiet).
void hwtest_sound_open();
bool hwsound_quiet();
// The LEDs (hwled.c).
void hwtest_leds_open();
// NSA leaves: the microphone and the LEDs go back to how the console had them.
void hwsound_exit();
void hwled_exit();
void extsavedata_open();
void files_open(FS_ArchiveID archiveId, FS_Path archivePath);
void files_open_sd();
void files_open_ctr_nand();
void files_open_twl_nand();
void files_open_twl_photo();
void files_open_twl_sound();
// Files from `dir` of the SD card to pick a picture: `picked` gets its path, then the list closes (B at the root: nothing).
void files_pick_picture(const char* dir, void (*picked)(void* data, const char* path), void* data);
// A .3dsx made a title of its own in the HOME Menu (homeiconview.c): its banner, then the install.
void homeicon_open(const char* path);
// A .nds as an icon in the HOME Menu that starts it with nds-bootstrap (ndsfwdview.c, ndsfwd.h).
void ndsfwd_open(const char* path);
// The folders of /luma/titles (mods.c).
void mods_open();
void pendingtitles_open();
void remoteinstall_open();
// Adds URLs to the history of Remote Install (the web page installs through the same screens).
void remoteinstall_note_urls(const char* urls);
void store_open();
// The camera reads QR codes until one comes out: `found` gets its text (the scanner already closed). `title` and `hint`
// (what to point it at; NULL: links to CIAs) are English, translated when drawn.
void qr_scan(const char* title, const char* hint, void* data, void (*found)(void* data, const char* text));
// NSA is leaving (a restart after an install, or the exit) with the Store maybe open: stops its threads first, so none
// is left running on memory that is going away.
void store_exit();
void systemsavedata_open();
void tickets_open();
void titles_open();
// Titles as a picker of one game (or demo): the same rows or grid, search, storage and region filters and sort; A calls
// `chosen` with the game's ID, storage and name once the screen has closed, B leaves without it.
void titles_choose(const char* title, void* data, void (*chosen)(void* data, u64 titleId, FS_MediaType mediaType, const char* name));
void startup_run();
void settingsmenu_open();
// The web page's address and PIN as a QR code in a square of `side` pixels (Settings, and Remote install's web button).
void settingsmenu_draw_web_qr(float x, float y, float side);
void languagemenu_open();
void systeminfo_draw_top(float x1, float y1, float x2, float y2);
void systeminfo_draw_console(float x1, float y1, float x2, float y2);
void systeminfo_draw_network(float x1, float y1, float x2, float y2);
void systeminfo_draw_storage(float x1, float y1, float x2, float y2);
void systeminfo_draw_battery(float x1, float y1, float x2, float y2);
// The System details as JSON for the web page (main thread only: it reads what the System screens read).
struct json_t;
struct json_t* systeminfo_json();
