#pragma once

#include "smdh.h"

// Whether a CIA and the installed title with its same title ID are the same app (an update, a reinstall) or two different
// ones that happen to share the ID (issue #78). Nothing in a CIA says it for sure, so what both say of themselves is
// compared. Pure C: tests/titlematch_test.c.

#define TITLE_PRODUCT_CODE_MAX 17

typedef struct {
    const SMDH* smdh;                        // NULL when it has none, or it could not be read.
    char productCode[TITLE_PRODUCT_CODE_MAX];   // Empty when not known.
} title_identity;

// The same app under another spelling, language or version: "Foo", "FOO!", "Foo v1.2", "Foo DX".
bool title_names_alike(const char* a, const char* b);
// `name` (UTF-8) is alike one of the names (one a language) of `smdh`.
bool title_name_in_smdh(const char* name, const SMDH* smdh);
// They look like two different apps. False when there is not enough to tell.
bool title_is_other_app(u64 titleId, const title_identity* installed, const title_identity* incoming);
