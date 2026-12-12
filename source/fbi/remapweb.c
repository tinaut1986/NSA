#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>
#include <jansson.h>

#include "remap.h"
#include "remapweb.h"
#include "section.h"
#include "webserver.h"
#include "../core/core.h"

#define COUNT_OF(a) (sizeof(a) / sizeof(*(a)))

// A remapping as JSON, the page's way (buttons as libctru's KEY_* bits, as remapips.h):
//   {keys:[{press, get, turbo}], touch:[{press, x, y}], boxes:[{get, x, y, w, h}], sticks:[{press, x, y}],
//    deadzone, cdeadzone, outer, couter, stick}   (outer, couter: the sticks' full reach, 0 = off)
// Reading it back takes the same; what is missing is 0. remap_config_valid decides the rest, as on the console.

static json_t* rw_config_json(const remap_config* c) {
    json_t* keys = json_array();
    for(u32 i = 0; i < c->keyCount; i++) {
        json_array_append_new(keys, json_pack("{s:I,s:I,s:i}", "press", (json_int_t) c->keys[i].press, "get", (json_int_t) c->keys[i].get, "turbo", c->keys[i].turbo));
    }

    json_t* touch = json_array();
    for(u32 i = 0; i < c->touchCount; i++) {
        json_array_append_new(touch, json_pack("{s:I,s:i,s:i}", "press", (json_int_t) c->touch[i].press, "x", c->touch[i].x, "y", c->touch[i].y));
    }

    json_t* boxes = json_array();
    for(u32 i = 0; i < c->boxCount; i++) {
        const remap_box* b = &c->boxes[i];
        json_array_append_new(boxes, json_pack("{s:I,s:i,s:i,s:i,s:i}", "get", (json_int_t) b->get, "x", b->x, "y", b->y, "w", b->w, "h", b->h));
    }

    json_t* sticks = json_array();
    for(u32 i = 0; i < c->stickCount; i++) {
        json_array_append_new(sticks, json_pack("{s:I,s:i,s:i}", "press", (json_int_t) c->sticks[i].press, "x", c->sticks[i].x, "y", c->sticks[i].y));
    }

    return json_pack("{s:o,s:o,s:o,s:o,s:i,s:i,s:i,s:i,s:i}", "keys", keys, "touch", touch, "boxes", boxes, "sticks", sticks, "deadzone", c->deadzone,
                     "cdeadzone", c->cdeadzone, "outer", c->outer, "couter", c->couter, "stick", c->stick);
}

static json_int_t rw_int(json_t* o, const char* key) {
    json_t* v = json_object_get(o, key);
    return json_is_integer(v) ? json_integer_value(v) : 0;
}

// A field of a list's entry, kept within `lo`..`hi` (outside it: the whole remapping is refused).
static bool rw_field(json_t* o, const char* key, json_int_t lo, json_int_t hi, json_int_t* out) {
    *out = rw_int(o, key);
    return *out >= lo && *out <= hi;
}

static bool rw_config_parse(const char* text, remap_config* c, const char** why) {
    remap_config_init(c);
    json_error_t err;
    json_t* root = json_loads(text, 0, &err);
    if(!json_is_object(root)) {
        json_decref(root);
        *why = "the body is not a remapping (JSON)";
        return false;
    }

    bool ok = true;
    json_int_t a = 0, b = 0, x = 0, y = 0, w = 0, h = 0, f = 0;
    size_t i = 0;
    json_t* e = NULL;

    json_t* keys = json_object_get(root, "keys");
    if(json_array_size(keys) > REMAP_KEYS_MAX) ok = false;
    json_array_foreach(keys, i, e) {
        if(ok && i < REMAP_KEYS_MAX && rw_field(e, "press", 0, 0xFFFFFFFF, &a) && rw_field(e, "get", 0, 0xFFFFFFFF, &b) && rw_field(e, "turbo", 0, 255, &x)) {
            c->keys[c->keyCount++] = (remap_key) {(u32) a, (u32) b, (u8) x};
        } else {
            ok = false;
        }
    }

    json_t* touch = json_object_get(root, "touch");
    if(json_array_size(touch) > REMAP_TOUCH_MAX) ok = false;
    json_array_foreach(touch, i, e) {
        if(ok && i < REMAP_TOUCH_MAX && rw_field(e, "press", 0, 0xFFFFFFFF, &a) && rw_field(e, "x", 0, 319, &x) && rw_field(e, "y", 0, 239, &y)) {
            c->touch[c->touchCount++] = (remap_touch) {(u32) a, (u16) x, (u16) y};
        } else {
            ok = false;
        }
    }

    json_t* boxes = json_object_get(root, "boxes");
    if(json_array_size(boxes) > REMAP_BOXES_MAX) ok = false;
    json_array_foreach(boxes, i, e) {
        if(ok && i < REMAP_BOXES_MAX && rw_field(e, "get", 0, 0xFFFFFFFF, &b) && rw_field(e, "x", 0, 319, &x) && rw_field(e, "y", 0, 239, &y)
           && rw_field(e, "w", 1, 320, &w) && rw_field(e, "h", 1, 240, &h)) {
            c->boxes[c->boxCount++] = (remap_box) {(u32) b, (u16) x, (u16) y, (u16) w, (u16) h};
        } else {
            ok = false;
        }
    }

    json_t* sticks = json_object_get(root, "sticks");
    if(json_array_size(sticks) > REMAP_STICKS_MAX) ok = false;
    json_array_foreach(sticks, i, e) {
        if(ok && i < REMAP_STICKS_MAX && rw_field(e, "press", 0, 0xFFFFFFFF, &a) && rw_field(e, "x", -REMAP_STICK_RANGE, REMAP_STICK_RANGE, &x)
           && rw_field(e, "y", -REMAP_STICK_RANGE, REMAP_STICK_RANGE, &y)) {
            c->sticks[c->stickCount++] = (remap_stickpos) {(u32) a, (s16) x, (s16) y};
        } else {
            ok = false;
        }
    }

    if(ok && rw_field(root, "deadzone", 0, REMAP_DEADZONE_MAX, &a) && rw_field(root, "cdeadzone", 0, REMAP_DEADZONE_MAX, &b)
       && rw_field(root, "stick", REMAP_STICK_NONE, REMAP_STICK_SWAP, &x) && rw_field(root, "outer", 0, REMAP_STICK_RANGE - 1, &y)
       && rw_field(root, "couter", 0, REMAP_STICK_RANGE - 1, &f)) {
        c->deadzone = (u8) a;
        c->cdeadzone = (u8) b;
        c->stick = (u8) x;
        c->outer = (u8) y;
        c->couter = (u8) f;
    } else {
        ok = false;
    }

    json_decref(root);
    if(!ok) {
        *why = "a value of the remapping is out of range";
        return false;
    }

    return remap_config_valid(c, why);
}

static const char* rw_mode_name(remap_mode mode) {
    switch(mode) {
        case REMAP_MODE_NSA: return "nsa";
        case REMAP_MODE_REHID: return "rehid";
        case REMAP_MODE_OTHER: return "other";
        default: return "off";
    }
}

static json_t* rw_get() {
    remap_mode mode = remap_get_mode();
    const char* hidWhy = NULL;
    const char* irWhy = NULL;
    bool hid = remap_hid_supported(&hidWhy);
    bool ir = remap_ir_supported(&irWhy);

    json_t* out = json_pack("{s:s,s:i,s:b}", "mode", rw_mode_name(mode), "luma", remap_luma_modules(), "pending", remap_restart_pending());
    json_object_set_new(out, "hid", json_pack("{s:b,s:s?}", "ok", hid, "why", hid || hidWhy == NULL ? NULL : i18n_translate_text(hidWhy)));
    json_object_set_new(out, "ir", json_pack("{s:b,s:s?}", "ok", ir, "why", ir || irWhy == NULL ? NULL : i18n_translate_text(irWhy)));
    json_object_set_new(out, "limits", json_pack("{s:i,s:i,s:i,s:i,s:i,s:i,s:i}", "keys", REMAP_KEYS_MAX, "touch", REMAP_TOUCH_MAX, "boxes", REMAP_BOXES_MAX,
                                                 "sticks", REMAP_STICKS_MAX, "turbo", REMAP_TURBO_MAX, "deadzone", REMAP_DEADZONE_MAX, "range", REMAP_STICK_RANGE));

    // The global remapping: the patch's (or the one kept aside while off). Rehid's or another patch: none of NSA's.
    remap_config global;
    if(mode == REMAP_MODE_NSA || mode == REMAP_MODE_OFF) {
        remap_load(&global, NULL);
        json_object_set_new(out, "global", rw_config_json(&global));
    } else {
        json_object_set_new(out, "global", json_null());
    }

    json_t* games = json_array();
    u64 titles[256];
    u32 count = remap_game_list(titles, COUNT_OF(titles));
    for(u32 i = 0; i < count; i++) {
        remap_config game;
        bool damaged = R_FAILED(remap_game_load(titles[i], &game));
        char id[24];
        snprintf(id, sizeof(id), "%016llX", titles[i]);
        json_array_append_new(games, json_pack("{s:s,s:o,s:b}", "id", id, "config", rw_config_json(&game), "damaged", damaged));
    }

    json_object_set_new(out, "games", games);
    return out;
}

// ?id=: a game's title ID (16 hex), or 0 for the global remapping. False when it is not one.
static bool rw_title(const char* query, u64* titleId) {
    char text[24] = "";
    if(!webserver_query(query, "id", text, sizeof(text))) {
        return false;
    }

    char* end = NULL;
    *titleId = strtoull(text, &end, 16);
    return end != text && *end == '\0';
}

static json_t* rw_fail(int code, const char* text, char* error, size_t errorSize, int* status) {
    *status = code;
    string_copy(error, text, errorSize);
    return NULL;
}

json_t* remap_web(const char* command, const char* query, const char* body, char* error, size_t errorSize, int* status) {
    *status = 200;
    if(strcmp(command, "get") == 0) {
        return rw_get();
    }

    if(strcmp(command, "save") == 0) {
        u64 titleId = 0;
        if(!rw_title(query, &titleId)) {
            return rw_fail(400, "id: a title ID (16 hex digits), or 0 for the global remapping", error, errorSize, status);
        }

        remap_config c;
        const char* why = NULL;
        if(!rw_config_parse(body, &c, &why)) {
            return rw_fail(400, why != NULL ? why : "not a valid remapping", error, errorSize, status);
        }

        Result res = 0;
        if(titleId == 0) {
            remap_mode mode = remap_get_mode();
            if(mode == REMAP_MODE_REHID || mode == REMAP_MODE_OTHER) {
                return rw_fail(409, mode == REMAP_MODE_REHID ? "Rehid is installed: move its remapping to NSA on the console first"
                                                             : "another patch of the HID module is in /luma/sysmodules: set it aside on the console first",
                               error, errorSize, status);
            }

            res = remap_save(&c, &why);
        } else {
            res = remap_game_save(titleId, &c, &why);
        }

        if(R_FAILED(res)) {
            return rw_fail(res == R_APP_SKIPPED ? 409 : 500, why != NULL ? why : "failed to save the remapping", error, errorSize, status);
        }

        remapview_changed_elsewhere();
        // A game's own one waits for a restart only when the hooks themselves are new since the console started.
        return json_pack("{s:b}", "restart", titleId == 0 ? remap_restart_pending() : remap_hooks_pending());
    }

    if(strcmp(command, "delete") == 0) {
        u64 titleId = 0;
        if(!rw_title(query, &titleId) || titleId == 0) {
            return rw_fail(400, "id: the game's title ID (16 hex digits)", error, errorSize, status);
        }

        if(!remap_game_delete(titleId)) {
            return rw_fail(500, "failed to delete the game's remapping", error, errorSize, status);
        }

        remapview_changed_elsewhere();
        return json_object();
    }

    if(strcmp(command, "off") == 0) {
        if(!remap_turn_off()) {
            return rw_fail(409, "the patch on the SD card is not NSA's", error, errorSize, status);
        }

        remapview_changed_elsewhere();
        return json_pack("{s:b}", "restart", true);
    }

    if(strcmp(command, "luma") == 0) {
        if(!remap_set_luma_modules(true)) {
            return rw_fail(500, "Luma3DS's options were not found (/luma/config.ini)", error, errorSize, status);
        }

        remapview_changed_elsewhere();
        return json_pack("{s:b}", "restart", true);
    }

    if(strcmp(command, "restart") == 0) {
        remapview_ask_restart();
        return json_object();
    }

    // The same report Check the remapping writes (this runs on the UI's thread: ir:rst may be opened).
    if(strcmp(command, "report") == 0) {
        char* text = (char*) malloc(8192);
        if(text == NULL) {
            return rw_fail(500, "out of memory", error, errorSize, status);
        }

        const char* verdict = NULL;
        remap_report(text, 8192, true, &verdict);
        json_t* out = json_pack("{s:s,s:s}", "verdict", verdict != NULL ? verdict : "", "text", text);
        free(text);
        return out;
    }

    return rw_fail(404, "unknown request", error, errorSize, status);
}
