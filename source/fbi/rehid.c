#include <dirent.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <3ds.h>
#include <jansson.h>

#include "rehid.h"
#include "section.h"
#include "../core/core.h"

// Rehid's files (rehid.h), read to move a remapping to NSA's own (remap.c). Nothing here draws.

#define REHID_FILE_MAX (64 * 1024)
#define REHID_LUMA_MODULES "enable_external_firm_and_modules"

#define COUNT_OF(a) (sizeof(a) / sizeof(*(a)))

static bool rehid_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// ---- the module ----

int rehid_luma_modules() {
    char value = 0;
    return utilities_luma_option_find(REHID_LUMA_MODULES, &value) < 0 ? -1 : value == '1';
}

bool rehid_set_luma_modules(bool on) {
    char value = 0;
    long offset = utilities_luma_option_find(REHID_LUMA_MODULES, &value);
    if(offset < 0) {
        return false;
    }

    return value == (on ? '1' : '0') || utilities_luma_option_set(offset, on ? '1' : '0');
}

static u8* rehid_read_file(const char* path, size_t max, size_t* size) {
    FILE* f = fopen(path, "rb");
    if(f == NULL) {
        return NULL;
    }

    u8* data = (u8*) malloc(max + 1);
    if(data != NULL) {
        *size = fread(data, 1, max + 1, f);
        if(*size > max || ferror(f)) {
            free(data);
            data = NULL;
        } else {
            data[*size] = '\0';
        }
    }

    fclose(f);
    return data;
}

// ---- key names ----

static const struct {
    const char* name;     // Rehid's.
    const char* label;    // People's (English, translated when shown).
    u32 key;
} rehid_key_names[] = {
        {"A", "A", KEY_A},
        {"B", "B", KEY_B},
        {"X", "X", KEY_X},
        {"Y", "Y", KEY_Y},
        {"L", "L", KEY_L},
        {"R", "R", KEY_R},
        {"ZL", "ZL", KEY_ZL},
        {"ZR", "ZR", KEY_ZR},
        {"START", "START", KEY_START},
        {"SELECT", "SELECT", KEY_SELECT},
        {"UP", "D-Pad Up", KEY_DUP},
        {"DOWN", "D-Pad Down", KEY_DDOWN},
        {"LEFT", "D-Pad Left", KEY_DLEFT},
        {"RIGHT", "D-Pad Right", KEY_DRIGHT},
        {"CUP", "Circle Pad Up", KEY_CPAD_UP},
        {"CDOWN", "Circle Pad Down", KEY_CPAD_DOWN},
        {"CLEFT", "Circle Pad Left", KEY_CPAD_LEFT},
        {"CRIGHT", "Circle Pad Right", KEY_CPAD_RIGHT},
        {"CSUP", "C-Stick Up", KEY_CSTICK_UP},
        {"CSDOWN", "C-Stick Down", KEY_CSTICK_DOWN},
        {"CSLEFT", "C-Stick Left", KEY_CSTICK_LEFT},
        {"CSRIGHT", "C-Stick Right", KEY_CSTICK_RIGHT},
};

static void rehid_keys_join(u32 keys, bool people, char* out, size_t size) {
    out[0] = '\0';
    size_t used = 0;
    for(u32 i = 0; i < COUNT_OF(rehid_key_names); i++) {
        if(!(keys & rehid_key_names[i].key)) {
            continue;
        }

        const char* name = people ? i18n_translate_text(rehid_key_names[i].label) : rehid_key_names[i].name;
        int written = snprintf(out + used, size - used, "%s%s", used > 0 ? (people ? " + " : "+") : "", name);
        if(written < 0 || (size_t) written >= size - used) {
            break;
        }

        used += (size_t) written;
    }
}

void rehid_keys_name(u32 keys, char* out, size_t size) {
    rehid_keys_join(keys, false, out, size);
}

void rehid_keys_label(u32 keys, char* out, size_t size) {
    rehid_keys_join(keys, true, out, size);
}

u32 rehid_keys_parse(const char* text) {
    u32 keys = 0;
    while(text != NULL && *text != '\0') {
        size_t length = strcspn(text, "+");
        for(u32 i = 0; i < COUNT_OF(rehid_key_names); i++) {
            if(strlen(rehid_key_names[i].name) == length && strncasecmp(rehid_key_names[i].name, text, length) == 0) {
                keys |= rehid_key_names[i].key;
            }
        }

        text += length;
        if(*text == '+') {
            text++;
        }
    }

    return keys;
}

// ---- remappings ----

void rehid_config_init(rehid_config* config) {
    memset(config, 0, sizeof(*config));
}

void rehid_config_free(rehid_config* config) {
    if(config->extra != NULL) {
        json_decref((json_t*) config->extra);
    }

    rehid_config_init(config);
}

bool rehid_config_empty(const rehid_config* config) {
    return config->keyCount == 0 && config->turboCount == 0 && config->touchCount == 0 && config->boxCount == 0 && config->cpadCount == 0
           && !config->cpadToDpad && !config->dpadToCpad && !config->overrideCpadPro && config->home == 0;
}

void rehid_config_path(u64 titleId, char* out, size_t size) {
    if(titleId == 0) {
        string_copy(out, REHID_GLOBAL_PATH, size);
    } else {
        snprintf(out, size, REHID_DIR "/%016llX/rehid.json", titleId);
    }
}

bool rehid_config_exists(u64 titleId) {
    char path[64];
    rehid_config_path(titleId, path, sizeof(path));
    return rehid_exists(path);
}

// An object of exactly the fields Rehid reads two of: "get" and "press".
static bool rehid_pair(json_t* entry, json_t** get, json_t** press) {
    if(!json_is_object(entry) || json_object_size(entry) != 2) {
        return false;
    }

    *get = json_object_get(entry, "get");
    *press = json_object_get(entry, "press");
    return *get != NULL && *press != NULL;
}

// [n, n] or [n, n, n, n]: whole numbers within Rehid's types.
static bool rehid_numbers(json_t* array, size_t count, int* out, int low, int high) {
    if(!json_is_array(array) || json_array_size(array) != count) {
        return false;
    }

    for(size_t i = 0; i < count; i++) {
        json_t* n = json_array_get(array, i);
        if(!json_is_integer(n) || json_integer_value(n) < low || json_integer_value(n) > high) {
            return false;
        }

        out[i] = (int) json_integer_value(n);
    }

    return true;
}

static u32 rehid_keys_of(json_t* value) {
    return json_is_string(value) ? rehid_keys_parse(json_string_value(value)) & REHID_KEYS_ALL : 0;
}

Result rehid_config_parse(const char* text, rehid_config* config, const char** why) {
    rehid_config_init(config);
    *why = NULL;

    json_error_t error;
    json_t* root = json_loads(text, 0, &error);
    if(!json_is_object(root)) {
        if(root != NULL) {
            json_decref(root);
        }

        *why = "This file is not JSON Rehid can read. Rehid stops the game with an error screen when it reads a game's file like this: delete it or fix it on a computer.";
        return R_APP_PARSE_FAILED;
    }

    json_t* extra = json_object();
    const char* name;
    json_t* value;
    json_object_foreach(root, name, value) {
        if(strcasecmp(name, "keys") == 0 || strcasecmp(name, "turbo") == 0 || strcasecmp(name, "touch") == 0 || strcasecmp(name, "touchtokeys") == 0
           || strcasecmp(name, "cpad") == 0) {
            if(!json_is_array(value)) {
                config->dropped++;
                continue;
            }

            for(size_t i = 0; i < json_array_size(value); i++) {
                json_t* entry = json_array_get(value, i);
                json_t* get = NULL;
                json_t* press = NULL;
                int n[4];
                bool ok = false;
                if(strcasecmp(name, "keys") == 0 && config->keyCount < REHID_ENTRIES_MAX && rehid_pair(entry, &get, &press)) {
                    rehid_key* k = &config->keys[config->keyCount];
                    k->press = rehid_keys_of(press);
                    k->get = rehid_keys_of(get);
                    ok = k->press != 0 && k->get != 0;
                    config->keyCount += ok;
                } else if(strcasecmp(name, "turbo") == 0 && config->turboCount < REHID_ENTRIES_MAX && json_is_object(entry)) {
                    rehid_turbo* t = &config->turbo[config->turboCount];
                    json_t* frames = json_object_get(entry, "framedelay");
                    t->press = rehid_keys_of(json_object_get(entry, "press"));
                    t->get = rehid_keys_of(json_object_get(entry, "get"));
                    t->frames = json_is_integer(frames) && json_integer_value(frames) > 0 && json_integer_value(frames) < 256 ? (u8) json_integer_value(frames) : 0;
                    ok = t->press != 0 && t->get != 0 && t->frames != 0;
                    config->turboCount += ok;
                } else if((strcasecmp(name, "touch") == 0 || strcasecmp(name, "cpad") == 0) && rehid_pair(entry, &get, &press)) {
                    bool touch = strcasecmp(name, "touch") == 0;
                    u32* count = touch ? &config->touchCount : &config->cpadCount;
                    rehid_point* p = touch ? &config->touch[*count] : &config->cpad[*count];
                    if(*count < REHID_ENTRIES_MAX && rehid_numbers(get, 2, n, touch ? 1 : -32768, touch ? 319 : 32767)) {
                        p->press = rehid_keys_of(press);
                        p->x = (s16) n[0];
                        p->y = (s16) n[1];
                        ok = p->press != 0 && (!touch || n[1] <= 239);
                        *count += ok;
                    }
                } else if(strcasecmp(name, "touchtokeys") == 0 && config->boxCount < REHID_ENTRIES_MAX && rehid_pair(entry, &get, &press)
                          && rehid_numbers(press, 4, n, 0, 320)) {
                    rehid_box* b = &config->boxes[config->boxCount];
                    b->get = rehid_keys_of(get);
                    b->x = (u16) n[0];
                    b->y = (u16) n[1];
                    b->h = (u16) n[2];
                    b->w = (u16) n[3];
                    ok = b->get != 0 && b->w > 0 && b->h > 0;
                    config->boxCount += ok;
                }

                if(!ok) {
                    config->dropped++;
                }
            }
        } else if(strcasecmp(name, "cpadtodpad") == 0 || strcasecmp(name, "dpadtocpad") == 0 || strcasecmp(name, "overridecpadpro") == 0) {
            if(!json_is_boolean(value)) {
                config->dropped++;
                continue;
            }

            bool on = json_is_true(value);
            if(strcasecmp(name, "cpadtodpad") == 0) {
                config->cpadToDpad = on;
            } else if(strcasecmp(name, "dpadtocpad") == 0) {
                config->dpadToCpad = on;
            } else {
                config->overrideCpadPro = on;
            }
        } else if(strcasecmp(name, "homebutton") == 0) {
            config->home = rehid_keys_of(value);
            if(config->home == 0) {
                config->dropped++;
            }
        } else {
            json_object_set(extra, name, value);
        }
    }

    json_decref(root);
    if(json_object_size(extra) == 0) {
        json_decref(extra);
    } else {
        config->extra = extra;
    }

    return 0;
}

Result rehid_config_load(u64 titleId, rehid_config* config, const char** why) {
    rehid_config_init(config);
    *why = NULL;

    char path[64];
    rehid_config_path(titleId, path, sizeof(path));
    if(!rehid_exists(path)) {
        return 0;
    }

    size_t size = 0;
    char* text = (char*) rehid_read_file(path, REHID_FILE_MAX, &size);
    if(text == NULL) {
        *why = "Could not read this remapping file (or it is too big for one).";
        return R_APP_IO_ERROR;
    }

    Result res = rehid_config_parse(text, config, why);
    free(text);
    return res;
}

u32 rehid_list_titles(u64* out, u32 max) {
    DIR* dir = opendir(REHID_DIR);
    if(dir == NULL) {
        return 0;
    }

    u32 count = 0;
    struct dirent* entry;
    while(count < max && (entry = readdir(dir)) != NULL) {
        const char* name = entry->d_name;
        if(strlen(name) != 16 || strspn(name, "0123456789abcdefABCDEF") != 16) {
            continue;
        }

        u64 titleId = strtoull(name, NULL, 16);
        if(titleId != 0 && rehid_config_exists(titleId)) {
            out[count++] = titleId;
        }
    }

    closedir(dir);
    return count;
}
