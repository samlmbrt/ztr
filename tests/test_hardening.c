/* Regression tests for hardening fixes. Each test here failed (wrong output,
 * a broken invariant, or a sanitizer report) before the corresponding fix. */

#include "greatest.h"
#include "test_helpers.h"
#include "ztr.h"

#include <string.h>

#ifndef ZTR_NO_FMT
/* ---- Format arguments that point into the destination ---- */

/* SSO destination; the result forces the SSO -> heap transition. */
TEST hardening_append_fmt_arg_aliases_sso(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "abcdefghij"));
    ASSERT_EQ(ZTR_OK, ztr_append_fmt(&s, "[%s]", ztr_cstr(&s)));
    ASSERT_STR_EQ("abcdefghij[abcdefghij]", ztr_cstr(&s));
    ASSERT_EQ((size_t)22, ztr_len(&s));
    ztr_free(&s);
    PASS();
}

/* Heap destination with cap == len: the append must reallocate, which used to
 * free the buffer the argument still pointed at. */
TEST hardening_append_fmt_arg_aliases_heap_realloc(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, LONG_STR));
    ASSERT_EQ(ztr_len(&s), ztr_capacity(&s));
    ASSERT_EQ(ZTR_OK, ztr_append_fmt(&s, "[%s]", ztr_cstr(&s)));
    ASSERT_STR_EQ(LONG_STR "[" LONG_STR "]", ztr_cstr(&s));
    ASSERT_EQ(2 * strlen(LONG_STR) + 2, ztr_len(&s));
    ztr_free(&s);
    PASS();
}

/* Spare capacity: no reallocation, but source and destination overlap. */
TEST hardening_append_fmt_arg_aliases_no_growth(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_with_cap(&s, 200));
    ASSERT_EQ(ZTR_OK, ztr_append(&s, "ab"));
    ASSERT_EQ(ZTR_OK, ztr_append_fmt(&s, "<%s|%s>", ztr_cstr(&s), ztr_cstr(&s)));
    ASSERT_STR_EQ("ab<ab|ab>", ztr_cstr(&s));
    ASSERT_EQ((size_t)9, ztr_len(&s));
    ztr_free(&s);
    PASS();
}

/* ztr_fmt over an SSO string whose own content is an argument: the length
 * must match what was actually written, and the terminator must be in place. */
TEST hardening_fmt_arg_aliases_sso_destination(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, SSO_STR));
    ASSERT_EQ(ZTR_OK, ztr_fmt(&s, "%s;session=0123456789abcdef0123", ztr_cstr(&s)));
    ASSERT_STR_EQ(SSO_STR ";session=0123456789abcdef0123", ztr_cstr(&s));
    ASSERT_EQ(strlen(ztr_cstr(&s)), ztr_len(&s));
    ztr_free(&s);
    PASS();
}

/* Output longer than the internal scratch buffer, and every length around its
 * boundary, through both formatting functions. */
TEST hardening_fmt_long_output(void) {
    char big[700];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';

    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_fmt(&s, "%s!", big));
    ASSERT_EQ(sizeof(big), ztr_len(&s)); /* 699 + 1 */
    ASSERT_EQ('!', ztr_at(&s, sizeof(big) - 1));
    ASSERT_EQ(ZTR_OK, ztr_append_fmt(&s, "%s%s", ztr_cstr(&s), "?"));
    ASSERT_EQ(2 * sizeof(big) + 1, ztr_len(&s));
    ASSERT_EQ('!', ztr_at(&s, 2 * sizeof(big) - 1));
    ASSERT_EQ('?', ztr_at(&s, 2 * sizeof(big)));
    ASSERT_EQ(strlen(ztr_cstr(&s)), ztr_len(&s));
    ztr_free(&s);

    for (int n = 250; n <= 260; n++) {
        ASSERT_EQ(ZTR_OK, ztr_fmt(&s, "%.*s", n, big));
        ASSERT_EQ((size_t)n, ztr_len(&s));
        ASSERT_EQ((size_t)n, strlen(ztr_cstr(&s)));
        ASSERT_EQ(ZTR_OK, ztr_append_fmt(&s, "%.*s", n, big));
        ASSERT_EQ((size_t)(2 * n), ztr_len(&s));
        ASSERT_EQ((size_t)(2 * n), strlen(ztr_cstr(&s)));
        ztr_free(&s);
    }
    PASS();
}

TEST hardening_append_fmt_empty_result_is_noop(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "keep"));
    ASSERT_EQ(ZTR_OK, ztr_append_fmt(&s, "%s", ""));
    ASSERT_STR_EQ("keep", ztr_cstr(&s));
    ASSERT_EQ((size_t)4, ztr_len(&s));
    ztr_free(&s);
    PASS();
}
#endif /* ZTR_NO_FMT */

/* ---- A failed constructor leaves a valid empty string ---- */

TEST hardening_ctor_error_leaves_valid_empty(void) {
    ztr s;
    memset(&s, 0xAA, sizeof(s)); /* stack garbage, heap bit set */
    ASSERT_EQ(ZTR_ERR_NULL_ARG, ztr_from_buf(&s, NULL, 5));
    ASSERT(ztr_is_empty(&s));
    ASSERT_EQ(ZTR_SSO_CAP, ztr_capacity(&s));
    ztr_free(&s); /* must be safe: used to free a garbage pointer */

    memset(&s, 0xAA, sizeof(s));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_from_buf(&s, "x", ZTR_MAX_LEN + 1));
    ASSERT(ztr_is_empty(&s));
    ASSERT_EQ(ZTR_SSO_CAP, ztr_capacity(&s));
    ztr_free(&s);

    memset(&s, 0xAA, sizeof(s));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_from_buf(&s, "x", SIZE_MAX));
    ASSERT(ztr_is_empty(&s));
    ztr_free(&s);
    PASS();
}

/* ---- Heap -> SSO transitions leave no pointer or capacity bytes behind ---- */

static bool hardening_sso_tail_is_zero(const ztr *s) {
    const char *raw = ztr_cstr(s);
    for (size_t i = ztr_len(s); i <= ZTR_SSO_CAP; i++) {
        if (raw[i] != '\0') {
            return false;
        }
    }
    return true;
}

TEST hardening_shrink_to_fit_clears_stale_heap_fields(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, LONG_STR));
    ztr_truncate(&s, 3);
    ztr_shrink_to_fit(&s);
    ASSERT_EQ(ZTR_SSO_CAP, ztr_capacity(&s)); /* back in SSO mode */
    ASSERT_STR_EQ("abc", ztr_cstr(&s));
    ASSERT(hardening_sso_tail_is_zero(&s));
    /* The bytes up to capacity are reachable through the public API. */
    ASSERT_EQ(ZTR_OK, ztr_set_len(&s, ZTR_SSO_CAP));
    ASSERT_EQ((size_t)3, strlen(ztr_cstr(&s)));
    ztr_free(&s);
    PASS();
}

TEST hardening_replace_all_clears_stale_heap_fields(void) {
    /* A growing replacement rebuilds the string; a short result moves back to SSO. */
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, LONG_STR));
    ASSERT(ztr_capacity(&s) > ZTR_SSO_CAP);
    ztr_truncate(&s, 3);
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "b", "--"));
    ASSERT_EQ(ZTR_SSO_CAP, ztr_capacity(&s));
    ASSERT_STR_EQ("a--c", ztr_cstr(&s));
    ASSERT(hardening_sso_tail_is_zero(&s));
    ztr_free(&s);
    PASS();
}

TEST hardening_replace_all_in_place_keeps_buffer_and_terminator(void) {
    /* A replacement no longer than the needle is written in place: no allocation,
       the capacity is kept and the shortened string is terminated. */
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab"));
    size_t cap = ztr_capacity(&s);
    ASSERT(cap > ZTR_SSO_CAP);
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "aaaa", ""));
    ASSERT_EQ(cap, ztr_capacity(&s));
    ASSERT_EQ((size_t)1, ztr_len(&s));
    ASSERT_STR_EQ("b", ztr_cstr(&s));
    ztr_free(&s);
    PASS();
}

/* ---- NULL C-string arguments are the empty string ---- */

TEST hardening_null_cstr_arguments_are_empty_strings(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "a,b,c"));

    /* Search and predicates: same answers as for "". */
    ASSERT_EQ(ztr_find(&s, "", 0), ztr_find(&s, NULL, 0));
    ASSERT_EQ(ztr_find(&s, "", 2), ztr_find(&s, NULL, 2));
    ASSERT_EQ(ztr_find(&s, "", 99), ztr_find(&s, NULL, 99));
    ASSERT_EQ(ztr_rfind(&s, "", ZTR_NPOS), ztr_rfind(&s, NULL, ZTR_NPOS));
    ASSERT_EQ(ztr_rfind(&s, "", 1), ztr_rfind(&s, NULL, 1));
    ASSERT_EQ(ztr_contains(&s, ""), ztr_contains(&s, NULL));
    ASSERT_EQ(ztr_starts_with(&s, ""), ztr_starts_with(&s, NULL));
    ASSERT_EQ(ztr_ends_with(&s, ""), ztr_ends_with(&s, NULL));
    ASSERT_EQ(ztr_count(&s, ""), ztr_count(&s, NULL));
    ASSERT(ztr_starts_with(&s, NULL));
    ASSERT(ztr_ends_with(&s, NULL));
    ASSERT_EQ((size_t)0, ztr_count(&s, NULL));

    /* Replace: a NULL needle changes nothing, a NULL replacement deletes. */
    ASSERT_EQ(ZTR_OK, ztr_replace_first(&s, NULL, "x"));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, NULL, "x"));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, NULL, NULL));
    ASSERT_STR_EQ("a,b,c", ztr_cstr(&s));
    ASSERT_EQ(ZTR_OK, ztr_replace_first(&s, ",", NULL));
    ASSERT_STR_EQ("ab,c", ztr_cstr(&s));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, ",", NULL));
    ASSERT_STR_EQ("abc", ztr_cstr(&s));

    /* Split: an empty delimiter yields the whole string as one part. */
    ztr_split_iter it;
    const char *part = NULL;
    size_t part_len = 0;
    ztr_split_begin(&it, &s, NULL);
    ASSERT(ztr_split_next(&it, &part, &part_len));
    ASSERT_EQ((size_t)3, part_len);
    ASSERT_EQ(ztr_cstr(&s), part);
    ASSERT_FALSE(ztr_split_next(&it, &part, &part_len));

    ztr *parts = NULL;
    size_t count = 0;
    ASSERT_EQ(ZTR_OK, ztr_split_alloc(&s, NULL, &parts, &count, 0));
    ASSERT_EQ((size_t)1, count);
    ASSERT_STR_EQ("abc", ztr_cstr(&parts[0]));
    ztr_split_free(parts, count);

    ztr_free(&s);
    PASS();
}

#ifndef ZTR_NO_FMT
TEST hardening_null_format_is_the_empty_format(void) {
    /* Called through plain function pointers: the format-checking attribute on the
       declarations would (rightly) reject a NULL format at compile time. */
    ztr_err (*fmt_fn)(ztr *, const char *, ...) = ztr_fmt;
    ztr_err (*append_fmt_fn)(ztr *, const char *, ...) = ztr_append_fmt;
    ztr s;
    ASSERT_EQ(ZTR_OK, fmt_fn(&s, NULL));
    ASSERT(ztr_is_empty(&s));
    ASSERT_EQ(ZTR_OK, ztr_append(&s, "kept"));
    ASSERT_EQ(ZTR_OK, append_fmt_fn(&s, NULL));
    ASSERT_STR_EQ("kept", ztr_cstr(&s));
    ztr_free(&s);
    PASS();
}
#endif

/* ---- Insert validates the position even when there is nothing to insert ---- */

TEST hardening_insert_validates_position_for_empty_input(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "abc"));

    ASSERT_EQ(ZTR_ERR_OUT_OF_RANGE, ztr_insert(&s, 4, ""));
    ASSERT_EQ(ZTR_ERR_OUT_OF_RANGE, ztr_insert(&s, 4, NULL));
    ASSERT_EQ(ZTR_ERR_OUT_OF_RANGE, ztr_insert(&s, ZTR_NPOS, NULL));
    ASSERT_EQ(ZTR_ERR_OUT_OF_RANGE, ztr_insert_buf(&s, 4, "x", 0));
    ASSERT_EQ(ZTR_ERR_OUT_OF_RANGE, ztr_insert_buf(&s, 4, NULL, 0));
    /* An out-of-range position is reported before a NULL buffer. */
    ASSERT_EQ(ZTR_ERR_OUT_OF_RANGE, ztr_insert_buf(&s, 4, NULL, 2));
    ASSERT_EQ(ZTR_ERR_NULL_ARG, ztr_insert_buf(&s, 3, NULL, 2));

    /* In range: inserting nothing is still a successful no-op. */
    ASSERT_EQ(ZTR_OK, ztr_insert(&s, 0, ""));
    ASSERT_EQ(ZTR_OK, ztr_insert(&s, 3, NULL));
    ASSERT_EQ(ZTR_OK, ztr_insert_buf(&s, 3, NULL, 0));
    ASSERT_STR_EQ("abc", ztr_cstr(&s));
    ztr_free(&s);
    PASS();
}

/* ---- ZTR_VIEW_LIT ---- */

TEST hardening_view_lit_counts_the_literal_not_a_strlen(void) {
    ASSERT_EQ((size_t)0, ZTR_VIEW_LIT("").len);
    ASSERT_EQ((size_t)3, ZTR_VIEW_LIT("a\0b").len); /* embedded NUL is part of the view */
    ASSERT_EQ((size_t)6, ZTR_VIEW_LIT("ab"
                                      "cd"
                                      "ef")
                             .len); /* adjacent literals concatenate */
    ASSERT(ztr_view_eq(ZTR_VIEW_LIT("abc"), ztr_view_from_cstr("abc")));
    ASSERT(ZTR_VIEW_LIT("").data != NULL);
    PASS();
}

/* ---- View split over a zero-initialised view yields non-NULL token data ---- */

TEST hardening_view_split_null_source_yields_non_null_token(void) {
    ztr_view zero;
    memset(&zero, 0, sizeof(zero)); /* {NULL, 0} */
    ztr_view_split_iter it;
    ztr_view tok;

    ztr_view_split_begin(&it, zero, ZTR_VIEW_LIT(","));
    ASSERT(ztr_view_split_next(&it, &tok));
    ASSERT(tok.data != NULL);
    ASSERT_EQ((size_t)0, tok.len);
    ASSERT_FALSE(ztr_view_split_next(&it, &tok));

    ztr_view_split_begin(&it, zero, ZTR_VIEW_EMPTY); /* empty delimiter path */
    ASSERT(ztr_view_split_next(&it, &tok));
    ASSERT(tok.data != NULL);
    ASSERT_EQ((size_t)0, tok.len);
    ASSERT_FALSE(ztr_view_split_next(&it, &tok));
    PASS();
}

SUITE(hardening) {
#ifndef ZTR_NO_FMT
    RUN_TEST(hardening_append_fmt_arg_aliases_sso);
    RUN_TEST(hardening_append_fmt_arg_aliases_heap_realloc);
    RUN_TEST(hardening_append_fmt_arg_aliases_no_growth);
    RUN_TEST(hardening_fmt_arg_aliases_sso_destination);
    RUN_TEST(hardening_fmt_long_output);
    RUN_TEST(hardening_append_fmt_empty_result_is_noop);
#endif
    RUN_TEST(hardening_ctor_error_leaves_valid_empty);
    RUN_TEST(hardening_shrink_to_fit_clears_stale_heap_fields);
    RUN_TEST(hardening_replace_all_clears_stale_heap_fields);
    RUN_TEST(hardening_replace_all_in_place_keeps_buffer_and_terminator);
    RUN_TEST(hardening_null_cstr_arguments_are_empty_strings);
#ifndef ZTR_NO_FMT
    RUN_TEST(hardening_null_format_is_the_empty_format);
#endif
    RUN_TEST(hardening_insert_validates_position_for_empty_input);
    RUN_TEST(hardening_view_lit_counts_the_literal_not_a_strlen);
    RUN_TEST(hardening_view_split_null_source_yields_non_null_token);
}
