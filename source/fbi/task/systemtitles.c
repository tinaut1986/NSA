#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "systemtitles.h"
#include "../../core/core.h"

// The console's own titles by their fixed IDs (https://www.3dbrew.org/wiki/Title_list): most have no banner to read a
// name from, and a ticket without its title has none at all. What it is for, in the console's language, and the name
// the console's developers and 3dbrew give it, to look it up.

typedef struct {
    const char* name;
    const char* code;   // Not translated; NULL, none.
    u32 low[6];         // One per region; 0, none. Without the New 3DS bit, and with 02 for SAFE_MODE's 03.
} system_title;

#define COUNT_OF(a) (sizeof(a) / sizeof(*(a)))
#define NEW_3DS_BIT 0x20000000

static const system_title system_apps[] = {
    {"System Settings", "mset", {0x00020000, 0x00021000, 0x00022000, 0x00026000, 0x00027000, 0x00028000}},
    {"Download Play", NULL, {0x00020100, 0x00021100, 0x00022100, 0x00026100, 0x00027100, 0x00028100}},
    {"Activity Log", NULL, {0x00020200, 0x00021200, 0x00022200, 0x00026200, 0x00027200, 0x00028200}},
    {"Health and Safety Information", NULL, {0x00020300, 0x00021300, 0x00022300, 0x00026300, 0x00027300, 0x00028300}},
    {"Nintendo 3DS Camera", NULL, {0x00020400, 0x00021400, 0x00022400, 0x00026400, 0x00027400, 0x00028400}},
    {"Nintendo 3DS Sound", NULL, {0x00020500, 0x00021500, 0x00022500, 0x00026500, 0x00027500, 0x00028500}},
    {"Mii Maker", NULL, {0x00020700, 0x00021700, 0x00022700, 0x00026700, 0x00027700, 0x00028700}},
    {"StreetPass Mii Plaza", NULL, {0x00020800, 0x00021800, 0x00022800, 0x00026800, 0x00027800, 0x00028800}},
    {"Nintendo eShop", NULL, {0x00020900, 0x00021900, 0x00022900, 0x00027900, 0x00028900}},
    {"System Transfer", NULL, {0x00020A00, 0x00021A00, 0x00022A00, 0x00027A00, 0x00028A00}},
    {"Nintendo Zone", NULL, {0x00020B00, 0x00021B00, 0x00022B00}},
    {"Face Raiders", NULL, {0x00020D00, 0x00021D00, 0x00022D00, 0x00026D00, 0x00027D00, 0x00028D00}},
    {"AR Games", NULL, {0x00020E00, 0x00021E00, 0x00022E00, 0x00026E00, 0x00027E00, 0x00028E00}},
    {"Recovery system updater", "SAFE_MODE mset", {0x00020F00, 0x00021F00, 0x00022F00, 0x00026F00, 0x00027F00, 0x00028F00}},
    {"Promotional video", NULL, {0x00023000, 0x00024000, 0x00025000}},
    {"Nintendo Network ID Settings", "act", {0x0002BF00, 0x0002C000, 0x0002C100}},
    {"microSD Management", "mcopy", {0x00023100, 0x00024100, 0x00025100}},
    {"HOME Menu manual", NULL, {0x0002C800, 0x0002CF00, 0x0002D000, 0x0002D700}},
    {"Friend List manual", NULL, {0x0002C900, 0x0002D100, 0x0002D200, 0x0002D800}},
    {"Notifications manual", NULL, {0x0002CA00, 0x0002D300, 0x0002D400, 0x0002D900}},
    {"Game Notes manual", NULL, {0x0002CB00, 0x0002D500, 0x0002D600, 0x0002DA00}},
};

static const system_title system_applets[] = {
    {"Test Menu", NULL, {0x00008102}},
    {"HOME Menu", "menu", {0x00008202, 0x00008F02, 0x00009802, 0x0000A102, 0x0000A902, 0x0000B102}},
    {"HOME Menu camera", NULL, {0x00008402, 0x00009002, 0x00009902, 0x0000A202, 0x0000AA02, 0x0000B202}},
    {"Instruction manual viewer", NULL, {0x00008602, 0x00009202, 0x00009B02, 0x0000A402, 0x0000AC02, 0x0000B402}},
    {"Game Notes", "Cherry", {0x00008702, 0x00009302, 0x00009C02, 0x0000A502, 0x0000AD02, 0x0000B502}},
    {"Internet Browser", "spider/SKATER", {0x00008802, 0x00009402, 0x00009D02, 0x0000A602, 0x0000AE02, 0x0000B602}},
    {"Fatal error screen", "ErrDisp", {0x00008A02}},
    {"Friend List", "friend", {0x00008D02, 0x00009602, 0x00009F02, 0x0000A702, 0x0000AF02, 0x0000B702}},
    {"Notifications", "newslist", {0x00008E02, 0x00009702, 0x0000A002, 0x0000A802, 0x0000B002, 0x0000B802}},
    {"On-screen keyboard", "swkbd", {0x0000C002, 0x0000C802, 0x0000D002, 0x0000D802, 0x0000DE02, 0x0000E402}},
    {"Mii selector", "appletEd", {0x0000C102, 0x0000C902, 0x0000D102, 0x0000D902, 0x0000DF02, 0x0000E502}},
    {"Photo selector", "PNOTE_AP", {0x0000C302, 0x0000CB02, 0x0000D302, 0x0000DB02, 0x0000E102, 0x0000E702}},
    {"Sound recording selector", "SNOTE_AP", {0x0000C402, 0x0000CC02, 0x0000D402, 0x0000DC02, 0x0000E202, 0x0000E802}},
    {"Error messages", "error", {0x0000C502, 0x0000CF02}},
    {"Circle Pad Pro calibration", "extrapad", {0x0000CD02, 0x0000D502}},
    {"eShop inside games", NULL, {0x0000C602, 0x0000CE02, 0x0000D602, 0x0000E302, 0x0000E902}},
    {"Miiverse", "olv", {0x0000BC02, 0x0000BD02, 0x0000BE02}},
    {"Miiverse", "memolib", {0x0000F602}},
    {"Miiverse posts from games", "solv3", {0x00008302, 0x00008B02, 0x0000BA02}},
    {"amiibo Settings", "Cabinet", {0x00009502, 0x00009E02, 0x0000B902, 0x00008C02, 0x0000BF02}},
};

static const system_title system_modules[] = {
    {"Service manager", "sm", {0x00001002}},
    {"File access", "fs", {0x00001102}},
    {"Process manager", "pm", {0x00001202}},
    {"Program loader", "loader", {0x00001302}},
    {"Link between processors", "pxi", {0x00001402}},
    {"Title installation", "am", {0x00001502}},
    {"Camera", "cam", {0x00001602}},
    {"Console configuration", "cfg", {0x00001702}},
    {"Audio and touch screen", "codec", {0x00001802}},
    {"Sound processor", "dsp", {0x00001A02}},
    {"Hardware signals", "gpio", {0x00001B02}},
    {"Graphics and screens", "gsp", {0x00001C02}},
    {"Buttons and touch screen", "hid", {0x00001D02}},
    {"Internal communication", "i2c", {0x00001E02}},
    {"Power, LEDs and volume", "mcu", {0x00001F02}},
    {"Microphone", "mic", {0x00002002}},
    {"Hardware power", "pdn", {0x00002102}},
    {"Battery, clock and pedometer", "ptm", {0x00002202}},
    {"Internal communication", "spi", {0x00002302}},
    {"Internet connection", "ac", {0x00002402}},
    {"StreetPass", "cecd", {0x00002602}},
    {"Sound", "csnd", {0x00002702}},
    {"Download Play", "dlp", {0x00002802}},
    {"Web connections", "http", {0x00002902}},
    {"Local communication with DS", "mp", {0x00002A02}},
    {"Background network tasks", "ndm", {0x00002B02}},
    {"Downloads and updates", "nim", {0x00002C02}},
    {"Wi-Fi", "nwm", {0x00002D02}},
    {"Network connections", "socket", {0x00002E02}},
    {"Secure connections", "ssl", {0x00002F02}},
    {"Security processor", "Process9", {0x00003000}},
    {"Encryption and signatures", "ps", {0x00003102}},
    {"Friend List", "friends", {0x00003202}},
    {"Infrared", "ir", {0x00003302}},
    {"SpotPass", "boss", {0x00003402}},
    {"Notifications", "news", {0x00003502}},
    {"Game code libraries", "ro", {0x00003702}},
    {"Nintendo Network account", "act", {0x00003802}},
    {"NFC and amiibo", "nfc", {0x00004002}},
    {"Video playback", "mvd", {0x00004102}},
    {"Face tracking for 3D", "qtm", {0x00004202}},
    {"Launching of titles", "ns", {0x00008002}},
};

static const system_title system_firms[] = {
    {"Main firmware", "NATIVE_FIRM", {0x00000002}},
    {"DS and DSi mode", "TWL_FIRM", {0x00000102}},
    {"Game Boy Advance mode", "AGB_FIRM", {0x00000202}},
};

static const system_title system_archives[] = {   // 0004001B
    {"Certificates", "ClCertA", {0x00010002}},
    {"System data", "NS", {0x00010702}},
    {"System data", "dummy.txt", {0x00010802}},
    {"Internet Browser data", NULL, {0x00018002}},
    {"Miiverse data", NULL, {0x00018102, 0x00018202}},
    {"System data", "Fangate_updater", {0x00019002}},
};

static const system_title system_shared[] = {   // 0004009B
    {"Mii data", NULL, {0x00010202}},
    {"Region data", "area", {0x00010402}},
    {"Certificates", "TLS", {0x00010602}},
    {"Keyboard dictionary", "CHN", {0x00011002}},
    {"Keyboard dictionary", "TWN", {0x00011102}},
    {"Keyboard dictionary", "NL", {0x00011202}},
    {"Keyboard dictionary", "EN-GB", {0x00011302}},
    {"Keyboard dictionary", "EN-US", {0x00011402}},
    {"Keyboard dictionary", "FR", {0x00011502}},
    {"Keyboard dictionary", "FR-CA", {0x00011602}},
    {"Keyboard dictionary", "DE", {0x00011702}},
    {"Keyboard dictionary", "IT", {0x00011802}},
    {"Keyboard dictionary", "JA", {0x00011902}},
    {"Keyboard dictionary", "KO", {0x00011A02}},
    {"Keyboard dictionary", "PT", {0x00011B02}},
    {"Keyboard dictionary", "RU", {0x00011C02}},
    {"Keyboard dictionary", "ES", {0x00011D02}},
    {"Keyboard dictionary", "PT-BR", {0x00011E02}},
    {"Error texts", NULL, {0x00012202, 0x00012302, 0x00012102, 0x00012402, 0x00012502, 0x00012602}},
    {"User agreement", "eula", {0x00013202, 0x00013302, 0x00013102, 0x00013402, 0x00013502, 0x00013602}},
    {"System font", "JPN/EUR/USA", {0x00014002}},
    {"System font", "CHN", {0x00014102}},
    {"System font", "KOR", {0x00014202}},
    {"System font", "TWN", {0x00014302}},
    {"Age ratings", "rate", {0x00015202, 0x00015302, 0x00015102, 0x00015502, 0x00015602}},
};

static const system_title system_updated[] = {   // 000400DB
    {"Forbidden words list", "NGWord", {0x00010302}},
    {"Nintendo Zone hotspots", NULL, {0x00010502}},
    {"System version number", "NVer", {0x00016202, 0x00016302, 0x00016102, 0x00016402, 0x00016502, 0x00016602}},
    {"System version number", "CVer", {0x00017202, 0x00017302, 0x00017102, 0x00017402, 0x00017502, 0x00017602}},
};

static const system_title system_dsi_apps[] = {   // 00048005; the low half is four letters.
    {"DS Internet settings", NULL, {0x42383841}},
    {"Download Play", "DS", {0x484E4441, 0x484E4443, 0x484E444B}},
};

static const system_title system_dsi_data[] = {   // 0004800F
    {"DS game card list", NULL, {0x484E4841}},
    {"System version number", "DSi", {0x484E4C41}},
};

static const struct {
    u32 high;
    const system_title* titles;
    u32 count;
} system_groups[] = {
    {0x00040010, system_apps, COUNT_OF(system_apps)},
    {0x0004001B, system_archives, COUNT_OF(system_archives)},
    {0x00040030, system_applets, COUNT_OF(system_applets)},
    {0x0004009B, system_shared, COUNT_OF(system_shared)},
    {0x000400DB, system_updated, COUNT_OF(system_updated)},
    {0x00040130, system_modules, COUNT_OF(system_modules)},
    {0x00040138, system_firms, COUNT_OF(system_firms)},
    {0x00048005, system_dsi_apps, COUNT_OF(system_dsi_apps)},
    {0x0004800F, system_dsi_data, COUNT_OF(system_dsi_data)},
};

static const system_title* system_title_find(u64 titleId, bool* new3ds, bool* safeMode) {
    u32 high = (u32) (titleId >> 32);
    u32 low = (u32) titleId;

    *new3ds = false;
    *safeMode = false;
    if(high < 0x00048000) {
        *new3ds = (low & NEW_3DS_BIT) != 0;
        low &= ~NEW_3DS_BIT;

        if((high == 0x00040030 || high == 0x00040130 || high == 0x00040138) && (low & 0xFF) == 0x03) {
            *safeMode = true;
            low--;
        }
    }

    for(u32 g = 0; g < COUNT_OF(system_groups); g++) {
        if(system_groups[g].high != high) {
            continue;
        }

        for(u32 i = 0; i < system_groups[g].count; i++) {
            const system_title* title = &system_groups[g].titles[i];
            for(u32 r = 0; r < COUNT_OF(title->low) && title->low[r] != 0; r++) {
                if(title->low[r] == low) {
                    return title;
                }
            }
        }
    }

    return NULL;
}

bool task_system_title_name(u64 titleId, char* out, size_t size) {
    bool new3ds = false;
    bool safeMode = false;
    const system_title* title = system_title_find(titleId, &new3ds, &safeMode);
    if(title == NULL) {
        if(size > 0) {
            out[0] = '\0';
        }

        return false;
    }

    const char* notes[] = {title->code, safeMode ? "SAFE_MODE" : NULL, new3ds ? "New 3DS" : NULL};
    char note[64] = "";
    for(u32 i = 0; i < COUNT_OF(notes); i++) {
        if(notes[i] != NULL) {
            size_t len = strlen(note);
            snprintf(note + len, sizeof(note) - len, "%s%s", len > 0 ? ", " : "", notes[i]);
        }
    }

    if(note[0] != '\0') {
        snprintf(out, size, "%s (%s)", _(title->name), note);
    } else {
        snprintf(out, size, "%s", _(title->name));
    }

    return true;
}

bool task_system_title_rename(u64 titleId, char* name, size_t size) {
    for(const char* c = name; *c != '\0'; c++) {
        if(*c != '?' && *c != ' ') {
            return false;
        }
    }

    char known[128];
    if(!task_system_title_name(titleId, known, sizeof(known))) {
        return false;
    }

    string_copy(name, known, size);
    return true;
}
