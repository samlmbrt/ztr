// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Samuel Lambert

// ztr.h must be usable from C++: this file includes it from a C++11 translation
// unit, uses the macros that expand differently there, and links against the C
// library. Built and run by `make cxx-check`; not part of the C test suite.

#include "ztr.h"

#include <cstdio>
#include <cstring>

int main() {
    bool ok = true;

    ztr s;
    ok = ok && ztr_from(&s, "hello") == ZTR_OK;
    ok = ok && ztr_append(&s, ", c++") == ZTR_OK;
    ok = ok && ztr_append_byte(&s, '!') == ZTR_OK;
    ok = ok && ztr_len(&s) == 11 && std::strcmp(ztr_cstr(&s), "hello, c++!") == 0;

    ztr_view lit = ZTR_VIEW_LIT("hello");
    ztr_view empty = ZTR_VIEW_EMPTY;
    ok = ok && lit.len == 5 && empty.len == 0 && empty.data != nullptr;
    ok = ok && ztr_view_starts_with(ztr_view_from_ztr(&s), lit);
    ok = ok && ztr_view_find_cstr(ztr_view_from_ztr(&s), "c++", 0) == 7;

    ztr_view_split_iter it;
    ztr_view tok;
    int parts = 0;
    ztr_view_split_begin(&it, ZTR_VIEW_LIT("a,b,c"), ZTR_VIEW_LIT(","));
    while (ztr_view_split_next(&it, &tok)) {
        parts++;
    }
    ok = ok && parts == 3;

    char line[64];
    std::snprintf(line, sizeof(line), ZTR_FMT "|" ZTR_VIEW_FMT, ZTR_ARG(&s), ZTR_VIEW_ARG(lit));
    ok = ok && std::strcmp(line, "hello, c++!|hello") == 0;

    char *raw = nullptr;
    ok = ok && ztr_detach(&s, &raw) == ZTR_OK;
    ZTR_FREE(raw);
    ztr_free(&s);

    std::printf("c++ header check: %s\n", ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
