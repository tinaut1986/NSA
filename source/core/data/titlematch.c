#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "titlematch.h"

#define MATCH_NAME_MAX 0x181   // A publisher or a short name (0x40 UTF-16 units) in UTF-8, or a file name.

static void titlematch_utf8(char* out, size_t size, const u16* in, u32 units) {
    size_t used = 0;
    for(u32 i = 0; i < units && in[i] != 0; i++) {
        u32 c = in[i];
        if(c >= 0xD800 && c < 0xDC00 && i + 1 < units && in[i + 1] >= 0xDC00 && in[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (in[++i] - 0xDC00);
        }

        u8 bytes[4];
        u32 count = 0;
        if(c < 0x80) {
            bytes[count++] = (u8) c;
        } else if(c < 0x800) {
            bytes[count++] = (u8) (0xC0 | (c >> 6));
            bytes[count++] = (u8) (0x80 | (c & 0x3F));
        } else if(c < 0x10000) {
            bytes[count++] = (u8) (0xE0 | (c >> 12));
            bytes[count++] = (u8) (0x80 | ((c >> 6) & 0x3F));
            bytes[count++] = (u8) (0x80 | (c & 0x3F));
        } else {
            bytes[count++] = (u8) (0xF0 | (c >> 18));
            bytes[count++] = (u8) (0x80 | ((c >> 12) & 0x3F));
            bytes[count++] = (u8) (0x80 | ((c >> 6) & 0x3F));
            bytes[count++] = (u8) (0x80 | (c & 0x3F));
        }

        if(used + count >= size) {
            break;
        }

        memcpy(out + used, bytes, count);
        used += count;
    }

    out[used] = '\0';
}

static bool titlematch_digit(char c) {
    return c >= '0' && c <= '9';
}

// Lower case, with no spaces or punctuation, and with no version ("v1.2", "1.2.3"): what is left to compare. A lone number
// stays: "Foo 2" is not "Foo 3". Bytes past ASCII stay as they are.
static void titlematch_plain(char* out, size_t size, const char* in) {
    size_t used = 0;
    bool wordStart = true;
    for(size_t i = 0; in[i] != '\0' && used + 1 < size;) {
        char c = in[i];
        if(wordStart) {
            size_t at = i + ((c == 'v' || c == 'V') ? 1 : 0);
            bool marked = at > i;
            size_t digits = at;
            u32 dots = 0;
            while(titlematch_digit(in[digits]) || (in[digits] == '.' && titlematch_digit(in[digits + 1]) && digits > at)) {
                dots += in[digits] == '.';
                digits++;
            }

            if(digits > at && (marked || dots > 0)) {
                i = digits;
                wordStart = false;
                continue;
            }
        }

        if(c >= 'A' && c <= 'Z') {
            c = (char) (c - 'A' + 'a');
        }

        bool letter = (c >= 'a' && c <= 'z') || titlematch_digit(c) || (c & 0x80) != 0;
        if(letter) {
            out[used++] = c;
        }

        wordStart = !letter && c != '\'';
        i++;
    }

    out[used] = '\0';
}

bool title_names_alike(const char* a, const char* b) {
    char plainA[MATCH_NAME_MAX];
    char plainB[MATCH_NAME_MAX];
    titlematch_plain(plainA, sizeof(plainA), a);
    titlematch_plain(plainB, sizeof(plainB), b);

    const char* shorter = plainA;
    const char* longer = plainB;
    if(strlen(shorter) > strlen(longer)) {
        shorter = plainB;
        longer = plainA;
    }

    size_t shortLen = strlen(shorter);
    size_t longLen = strlen(longer);
    if(shortLen == 0) {
        return false;
    }

    if(strcmp(shorter, longer) == 0) {
        return true;
    }

    // One starts with the other ("Foo", "Foo DX"), or holds it and little more ("The Foo").
    if(shortLen >= 3 && strncmp(longer, shorter, shortLen) == 0) {
        return true;
    }

    return shortLen >= 4 && shortLen * 10 >= longLen * 6 && strstr(longer, shorter) != NULL;
}

#define MATCH_LANGUAGES (sizeof(((SMDH*) NULL)->titles) / sizeof(SMDH_title))

bool title_name_in_smdh(const char* name, const SMDH* smdh) {
    for(u32 i = 0; i < MATCH_LANGUAGES; i++) {
        char other[MATCH_NAME_MAX];
        titlematch_utf8(other, sizeof(other), smdh->titles[i].shortDescription, 0x40);
        if(other[0] != '\0' && title_names_alike(name, other)) {
            return true;
        }
    }

    return false;
}

static bool titlematch_has_name(const SMDH* smdh) {
    for(u32 i = 0; i < MATCH_LANGUAGES; i++) {
        if(smdh->titles[i].shortDescription[0] != 0) {
            return true;
        }
    }

    return false;
}

// Most apps give the same texts for every language: each different one is compared once.
static bool titlematch_repeated(const SMDH* smdh, u32 index, bool publisher) {
    for(u32 i = 0; i < index; i++) {
        const u16* a = publisher ? smdh->titles[i].publisher : smdh->titles[i].shortDescription;
        const u16* b = publisher ? smdh->titles[index].publisher : smdh->titles[index].shortDescription;
        if(memcmp(a, b, 0x40 * sizeof(u16)) == 0) {
            return true;
        }
    }

    return false;
}

static bool titlematch_same_name(const SMDH* a, const SMDH* b) {
    for(u32 i = 0; i < MATCH_LANGUAGES; i++) {
        char name[MATCH_NAME_MAX];
        titlematch_utf8(name, sizeof(name), a->titles[i].shortDescription, 0x40);
        if(name[0] != '\0' && !titlematch_repeated(a, i, false) && title_name_in_smdh(name, b)) {
            return true;
        }
    }

    return false;
}

static bool titlematch_same_publisher(const SMDH* a, const SMDH* b) {
    for(u32 i = 0; i < MATCH_LANGUAGES; i++) {
        char publisher[MATCH_NAME_MAX];
        titlematch_utf8(publisher, sizeof(publisher), a->titles[i].publisher, 0x40);
        // devkitPro's template leaves "Unspecified Author": it is nobody's.
        if(publisher[0] == '\0' || titlematch_repeated(a, i, true) || title_names_alike(publisher, "Unspecified Author")) {
            continue;
        }

        for(u32 j = 0; j < MATCH_LANGUAGES; j++) {
            char other[MATCH_NAME_MAX];
            titlematch_utf8(other, sizeof(other), b->titles[j].publisher, 0x40);
            if(other[0] != '\0' && !titlematch_repeated(b, j, true) && title_names_alike(publisher, other)) {
                return true;
            }
        }
    }

    return false;
}

// Codes that say nothing of the app: the templates' own, which many homebrew never changed.
static bool titlematch_code_of_template(u64 titleId, const char* code) {
    u32 uniqueId = (u32) ((titleId >> 8) & 0xFFFFF);
    return uniqueId >= 0xF8000 || strcmp(code, "CTR-P-CTAP") == 0 || strncmp(code, "CTR-H-", 6) == 0;
}

bool title_is_other_app(u64 titleId, const title_identity* installed, const title_identity* incoming) {
    bool codes = installed->productCode[0] != '\0' && incoming->productCode[0] != '\0';
    bool sameCode = codes && strcmp(installed->productCode, incoming->productCode) == 0;

    if(installed->smdh != NULL && incoming->smdh != NULL && titlematch_has_name(installed->smdh) && titlematch_has_name(incoming->smdh)) {
        if(titlematch_same_name(installed->smdh, incoming->smdh)) {
            return false;
        }

        // Another name, but the game's own code and publisher: a translation, or a hack of it.
        return !(sameCode && !titlematch_code_of_template(titleId, incoming->productCode)
                 && titlematch_same_publisher(installed->smdh, incoming->smdh));
    }

    // No name on one side: only its code tells.
    return codes && !sameCode;
}
