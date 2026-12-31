// Two different apps with one title ID, against an app and its update (source/core/data/titlematch.c, issue #78).
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "3ds.h"
#include "../source/core/data/titlematch.h"

static int failed = 0;

#define CHECK(cond) do { if(!(cond)) { printf("titlematch_test: line %d: %s\n", __LINE__, #cond); failed++; } } while(0)

static void put(u16* out, const char* text) {
    for(size_t i = 0; i < 0x3F && text[i] != '\0'; i++) {
        out[i] = (u8) text[i];
    }
}

// The same texts in every language, as homebrew has them; or one language only.
static SMDH* smdh(const char* name, const char* publisher, int language) {
    SMDH* s = calloc(1, sizeof(SMDH));
    for(int i = 0; i < 16; i++) {
        if(language < 0 || language == i) {
            put(s->titles[i].shortDescription, name);
            put(s->titles[i].publisher, publisher);
        }
    }

    return s;
}

static bool other(u64 id, const char* nameA, const char* pubA, const char* codeA, const char* nameB, const char* pubB, const char* codeB) {
    title_identity a = {nameA != NULL ? smdh(nameA, pubA, -1) : NULL, ""};
    title_identity b = {nameB != NULL ? smdh(nameB, pubB, -1) : NULL, ""};
    strcpy(a.productCode, codeA);
    strcpy(b.productCode, codeB);
    bool ab = title_is_other_app(id, &a, &b);
    CHECK(ab == title_is_other_app(id, &b, &a));
    free((void*) a.smdh);
    free((void*) b.smdh);
    return ab;
}

int main(void) {
    const u64 HB = 0x000400000FF3FF00ULL;    // The templates' unique ID.
    const u64 HB2 = 0x0004000000123400ULL;   // Homebrew with an ID of a game's range.
    const u64 GAME = 0x0004000000055D00ULL;

    CHECK(title_names_alike("NSA", "NSA"));
    CHECK(title_names_alike("Universal-Updater", "Universal Updater"));
    CHECK(title_names_alike("Anemone3DS", "Anemone3DS v2.3.1"));
    CHECK(title_names_alike("Super Metroid", "Super Metroid 3DS"));
    CHECK(title_names_alike("The Foo Game", "Foo Game"));
    CHECK(title_names_alike("Foo 1.2", "foo"));
    CHECK(!title_names_alike("Foo Racer 2", "Foo Racer 3"));
    CHECK(!title_names_alike("Checkpoint", "Snake"));
    CHECK(!title_names_alike("", "Snake"));
    CHECK(!title_names_alike("Go", "Gomoku"));
    CHECK(!title_names_alike("1.0", "2.0"));

    // An update, a reinstall, a beta with another code.
    CHECK(!other(HB, "Foo", "Ann", "CTR-P-CTAP", "Foo", "Ann", "CTR-P-CTAP"));
    CHECK(!other(HB, "Foo", "Ann", "CTR-P-CTAP", "Foo v2.0", "Ann", "CTR-P-FOOO"));
    CHECK(!other(GAME, "Some Game", "Big Co", "CTR-P-ABCE", "Some Game", "Big Co", "CTR-P-ABCE"));
    // A game with its name translated or hacked.
    CHECK(!other(GAME, "Some Game", "Big Co", "CTR-P-ABCE", "Otro Nombre", "Big Co", "CTR-P-ABCE"));
    // Two apps left with the templates' values, even by one author.
    CHECK(other(HB, "Foo", "Ann", "CTR-P-CTAP", "Snake", "Bob", "CTR-P-CTAP"));
    CHECK(other(HB, "Foo", "Ann", "CTR-P-CTAP", "Snake", "Ann", "CTR-P-CTAP"));
    CHECK(other(HB2, "Foo", "Ann", "CTR-P-CTAP", "Snake", "Ann", "CTR-P-CTAP"));
    CHECK(other(HB2, "Foo", "Unspecified Author", "CTR-P-XXXX", "Snake", "Unspecified Author", "CTR-P-XXXX"));
    CHECK(other(GAME, "Some Game", "Big Co", "CTR-P-ABCE", "Homebrew", "Ann", "CTR-P-HBRW"));
    // No name on one side: the code, when both have it.
    CHECK(other(HB, "Foo", "Ann", "CTR-P-FOOO", NULL, "", "CTR-P-SNAK"));
    CHECK(!other(HB, "Foo", "Ann", "CTR-P-FOOO", NULL, "", "CTR-P-FOOO"));
    CHECK(!other(HB, "Foo", "Ann", "CTR-P-FOOO", NULL, "", ""));
    CHECK(!other(HB, "", "", "", "Foo", "Ann", "CTR-P-FOOO"));

    // Alike in one language is enough.
    title_identity a = {smdh("Juego", "Big Co", 5), "CTR-P-ABCP"};
    SMDH* many = smdh("Game", "Big Co", 1);
    put(many->titles[5].shortDescription, "Juego");
    title_identity b = {many, "CTR-P-ABCZ"};
    CHECK(!title_is_other_app(GAME, &a, &b));
    free((void*) a.smdh);

    // Not ASCII: kept, compared as they are.
    SMDH* ja = calloc(1, sizeof(SMDH));
    ja->titles[0].shortDescription[0] = 0x30B2;
    ja->titles[0].shortDescription[1] = 0x30FC;
    ja->titles[0].shortDescription[2] = 0x30E0;
    CHECK(title_name_in_smdh("\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0", ja));
    CHECK(!title_name_in_smdh("\xE3\x81\x82", ja));
    free(ja);
    free(many);

    printf(failed == 0 ? "titlematch_test: all passed\n" : "titlematch_test: %d failed\n", failed);
    return failed != 0;
}
