/* Tests for paths the per-area suites do not reach: branches that coverage
 * reported as never executed, and planted-bug mutants that the other suites
 * did not kill. */

#include "greatest.h"
#include "test_helpers.h"
#include "ztr.h"

#include <string.h>
#include <wchar.h>

/* ---- ztr_rfind / ztr_view_rfind: single-byte needle fast path ---- */

TEST gaps_rfind_single_byte_needle(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "abcabc"));
    ASSERT_EQ((size_t)5, ztr_rfind(&s, "c", ZTR_NPOS));
    ASSERT_EQ((size_t)3, ztr_rfind(&s, "a", ZTR_NPOS));
    ASSERT_EQ((size_t)0, ztr_rfind(&s, "a", 2)); /* start limits the window */
    ASSERT_EQ((size_t)3, ztr_rfind(&s, "a", 3)); /* match exactly at start */
    ASSERT_EQ((size_t)0, ztr_rfind(&s, "a", 0)); /* match at index 0 */
    ASSERT_EQ(ZTR_NPOS, ztr_rfind(&s, "b", 0));  /* window excludes the match */
    ASSERT_EQ(ZTR_NPOS, ztr_rfind(&s, "z", ZTR_NPOS));
    ASSERT_EQ((size_t)5, ztr_rfind(&s, "c", 1000)); /* start past end == whole string */
    ztr_free(&s);

    ztr_init(&s);
    ASSERT_EQ(ZTR_NPOS, ztr_rfind(&s, "a", ZTR_NPOS)); /* empty haystack */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "x"));
    ASSERT_EQ((size_t)0, ztr_rfind(&s, "x", ZTR_NPOS)); /* length-1 haystack */
    ztr_free(&s);
    PASS();
}

TEST gaps_rfind_empty_needle_start_variants(void) {
    /* API.md 6.4: returns start if start <= len, otherwise ztr_len(s). */
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "hello"));
    ASSERT_EQ((size_t)0, ztr_rfind(&s, "", 0));
    ASSERT_EQ((size_t)3, ztr_rfind(&s, "", 3));
    ASSERT_EQ((size_t)5, ztr_rfind(&s, "", 5));
    ASSERT_EQ((size_t)5, ztr_rfind(&s, "", 6));
    ASSERT_EQ((size_t)3, ztr_view_rfind(ztr_view_from_ztr(&s), ZTR_VIEW_EMPTY, 3));
    ASSERT_EQ((size_t)5, ztr_view_rfind(ztr_view_from_ztr(&s), ZTR_VIEW_EMPTY, 99));
    ztr_free(&s);
    PASS();
}

TEST gaps_view_rfind_single_byte_needle(void) {
    ztr_view v = ZTR_VIEW_LIT("abcabc");
    ASSERT_EQ((size_t)5, ztr_view_rfind(v, ZTR_VIEW_LIT("c"), ZTR_NPOS));
    ASSERT_EQ((size_t)3, ztr_view_rfind(v, ZTR_VIEW_LIT("a"), ZTR_NPOS));
    ASSERT_EQ((size_t)0, ztr_view_rfind(v, ZTR_VIEW_LIT("a"), 2));
    ASSERT_EQ((size_t)3, ztr_view_rfind(v, ZTR_VIEW_LIT("a"), 3));
    ASSERT_EQ((size_t)0, ztr_view_rfind(v, ZTR_VIEW_LIT("a"), 0));
    ASSERT_EQ(ZTR_NPOS, ztr_view_rfind(v, ZTR_VIEW_LIT("b"), 0));
    ASSERT_EQ(ZTR_NPOS, ztr_view_rfind(v, ZTR_VIEW_LIT("z"), ZTR_NPOS));
    ASSERT_EQ((size_t)4, ztr_view_rfind_cstr(v, "b", ZTR_NPOS));
    ASSERT_EQ(ZTR_NPOS, ztr_view_rfind(ZTR_VIEW_EMPTY, ZTR_VIEW_LIT("a"), ZTR_NPOS));
    ASSERT_EQ(ZTR_NPOS, ztr_view_rfind_char(ZTR_VIEW_EMPTY, 'a', ZTR_NPOS));
    /* zero-length view over non-empty storage: a finite start must not read it */
    ASSERT_EQ(ZTR_NPOS, ztr_view_rfind_char(ztr_view_from_buf("aaaa", 0), 'a', 3));
    ASSERT_EQ(ZTR_NPOS, ztr_view_rfind(ztr_view_from_buf("aaaa", 0), ZTR_VIEW_LIT("a"), 3));
    ASSERT_EQ(ZTR_NPOS, ztr_view_find_char(ztr_view_from_buf("aaaa", 0), 'a', 0));
    ASSERT_EQ((size_t)0, ztr_view_rfind_char(v, 'a', 0));
    ASSERT_EQ(ZTR_NPOS, ztr_view_rfind_char(v, 'c', 1));
    PASS();
}

/* ---- substring search: candidate whose first byte matches but the rest does not ---- */

TEST gaps_find_partial_match_at_last_candidate(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "ab"));
    ASSERT_EQ(ZTR_NPOS, ztr_find(&s, "ac", 0)); /* first byte matches at the only candidate */
    ztr_free(&s);
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "aab"));
    ASSERT_EQ((size_t)1, ztr_find(&s, "ab", 0)); /* overlapping candidates must not be skipped */
    ASSERT_EQ((size_t)1, ztr_count(&s, "ab"));
    ztr_free(&s);
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "aaaaaaaaaaaaaaaaaaab")); /* heap, many false candidates */
    ASSERT_EQ((size_t)18, ztr_find(&s, "ab", 0));
    ASSERT_EQ((size_t)17, ztr_find(&s, "aab", 3));
    ASSERT_EQ(ZTR_NPOS, ztr_find(&s, "aac", 0));
    ztr_free(&s);
    PASS();
}

/* ---- word-at-a-time ASCII / UTF-8 fast paths ---- */

TEST gaps_is_ascii_high_bit_at_every_position(void) {
    /* Lengths 0..40 cover the 8-byte block loop, the scalar tail, and both. */
    char buf[41];
    for (size_t len = 0; len <= 40; len++) {
        memset(buf, 'a', len);
        ASSERT(ztr_view_is_ascii(ztr_view_from_buf(buf, len)));
        for (size_t bad = 0; bad < len; bad++) {
            buf[bad] = (char)0x80;
            ztr s;
            ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, buf, len));
            ASSERT_FALSE(ztr_is_ascii(&s));
            ASSERT_FALSE(ztr_view_is_ascii(ztr_view_from_buf(buf, len)));
            ztr_free(&s);
            buf[bad] = 'a';
        }
    }
    PASS();
}

TEST gaps_valid_utf8_long_ascii_and_multibyte_at_every_offset(void) {
    /* A 2-byte, 3-byte and 4-byte sequence placed at every offset of a 40-byte
     * ASCII string: exercises the 8-byte ASCII skip loop, its early exit, the
     * re-entry after a multi-byte sequence, and the "consumed everything" exit. */
    static const char *const seqs[] = {"\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80"};
    char buf[48];
    memset(buf, 'a', 40);
    ASSERT(ztr_view_is_valid_utf8(ztr_view_from_buf(buf, 40)));
    ASSERT(ztr_view_is_valid_utf8(ztr_view_from_buf(buf, 8)));
    ASSERT(ztr_view_is_valid_utf8(ztr_view_from_buf(buf, 16)));
    for (size_t k = 0; k < 3; k++) {
        size_t sl = strlen(seqs[k]);
        for (size_t off = 0; off + sl <= 40; off++) {
            memset(buf, 'a', 40);
            memcpy(buf + off, seqs[k], sl);
            ztr s;
            ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, buf, 40));
            ASSERT(ztr_is_valid_utf8(&s));
            size_t n = 0;
            ASSERT_EQ(ZTR_OK, ztr_utf8_len(&n, &s));
            ASSERT_EQ(40 - sl + 1, n);
            ztr_free(&s);
            /* Same sequence truncated by the end of the buffer must be rejected. */
            ASSERT_FALSE(ztr_view_is_valid_utf8(ztr_view_from_buf(buf, off + sl - 1)));
            /* A stray continuation byte anywhere must be rejected. */
            memset(buf, 'a', 40);
            buf[off] = (char)0x80;
            ASSERT_FALSE(ztr_view_is_valid_utf8(ztr_view_from_buf(buf, 40)));
        }
    }
    PASS();
}

TEST gaps_valid_utf8_rejects_malformed_sequences(void) {
    /* The validator shares no code with ztr_utf8_len/ztr_utf8_next in v1.3.0,
     * so each malformed class must be asserted against it directly. */
    static const struct {
        const char *bytes;
        size_t len;
    } bad[] = {
        {"\xC3\x28", 2},         /* bad continuation (2-byte) */
        {"\xE2\x28\xA1", 3},     /* bad 2nd byte (3-byte) */
        {"\xE2\x82\x28", 3},     /* bad 3rd byte (3-byte) */
        {"\xF0\x9F\x98\x28", 4}, /* bad 4th byte (4-byte) */
        {"\xC0\x80", 2},         /* overlong 2-byte */
        {"\xC1\xBF", 2},         /* overlong 2-byte */
        {"\xE0\x80\x80", 3},     /* overlong 3-byte */
        {"\xE0\x9F\xBF", 3},     /* overlong 3-byte (max) */
        {"\xF0\x80\x80\x80", 4}, /* overlong 4-byte */
        {"\xF0\x8F\xBF\xBF", 4}, /* overlong 4-byte (max) */
        {"\xED\xA0\x80", 3},     /* U+D800 */
        {"\xED\xBF\xBF", 3},     /* U+DFFF */
        {"\xF4\x90\x80\x80", 4}, /* U+110000 */
        {"\xF8\x88\x80\x80\x80", 5},
        {"\xFF", 1},
        {"\x80", 1},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        ztr s;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, bad[i].bytes, bad[i].len));
        ASSERT_FALSE(ztr_is_valid_utf8(&s));
        ASSERT_FALSE(ztr_view_is_valid_utf8(ztr_view_from_buf(bad[i].bytes, bad[i].len)));
        size_t n = 99;
        ASSERT_EQ(ZTR_ERR_INVALID_UTF8, ztr_utf8_len(&n, &s));
        ASSERT_EQ((size_t)99, n); /* output untouched on error */
        size_t pos = 0;
        uint32_t cp = 0;
        ASSERT_EQ(ZTR_ERR_INVALID_UTF8, ztr_utf8_next(&s, &pos, &cp));
        ASSERT_EQ((size_t)1, pos);
        ASSERT_EQ((uint32_t)0xFFFD, cp);
        ztr_free(&s);
    }
    /* Boundary scalar values that must be accepted. */
    static const char *const good[] = {"\xC2\x80",         "\xDF\xBF",        "\xE0\xA0\x80",
                                       "\xED\x9F\xBF",     "\xEE\x80\x80",    "\xEF\xBF\xBF",
                                       "\xF0\x90\x80\x80", "\xF4\x8F\xBF\xBF"};
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        ASSERT(ztr_view_is_valid_utf8(ztr_view_from_cstr(good[i])));
    }
    PASS();
}

/* ---- insert into / across the heap ---- */

TEST gaps_insert_into_heap_string(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, LONG_STR));
    ASSERT(ztr_p_is_heap(&s));
    size_t n = strlen(LONG_STR);
    ASSERT_EQ(ZTR_OK, ztr_insert(&s, 3, "---"));
    ASSERT_EQ(n + 3, ztr_len(&s));
    ASSERT_STRN_EQ("abc---defg", ztr_cstr(&s), 10);
    ASSERT_EQ('\0', ztr_cstr(&s)[n + 3]);
    ASSERT_EQ(strlen(ztr_cstr(&s)), ztr_len(&s));
    ztr_free(&s);
    PASS();
}

TEST gaps_insert_sso_to_heap_transition(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, SSO_STR));
    ASSERT_FALSE(ztr_p_is_heap(&s));
    ASSERT_EQ(ZTR_OK, ztr_insert(&s, 5, "XYZ"));
    ASSERT(ztr_p_is_heap(&s));
    ASSERT_STR_EQ("12345XYZ6789012345", ztr_cstr(&s));
    ASSERT_EQ((size_t)18, ztr_len(&s));
    ztr_free(&s);
    PASS();
}

TEST gaps_insert_self_referential_all_overlaps(void) {
    /* Source range before pos, after pos, and straddling pos; SSO and heap. */
    static const char *const bases[] = {"abcdef", "abcdefghijklmnopqrstuvwxyz0123456789"};
    for (size_t b = 0; b < 2; b++) {
        size_t n = strlen(bases[b]);
        for (size_t pos = 0; pos <= n; pos++) {
            for (size_t off = 0; off <= n; off++) {
                for (size_t len = 1; off + len <= n; len += 2) {
                    char expect[128];
                    memcpy(expect, bases[b], pos);
                    memcpy(expect + pos, bases[b] + off, len);
                    memcpy(expect + pos + len, bases[b] + pos, n - pos + 1);
                    ztr s;
                    ASSERT_EQ(ZTR_OK, ztr_from(&s, bases[b]));
                    ASSERT_EQ(ZTR_OK, ztr_insert_buf(&s, pos, ztr_cstr(&s) + off, len));
                    ASSERT_EQ(n + len, ztr_len(&s));
                    ASSERT_STR_EQ(expect, ztr_cstr(&s));
                    ztr_free(&s);
                }
            }
        }
    }
    PASS();
}

/* ---- replace with aliasing arguments (documented as safe) ---- */

TEST gaps_replace_first_replacement_aliases_s(void) {
    ztr s;
    /* shrink path: replacement is the suffix "c" of s */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "aaXXbbc"));
    ASSERT_EQ(ZTR_OK, ztr_replace_first(&s, "XX", ztr_cstr(&s) + 6));
    ASSERT_STR_EQ("aacbbc", ztr_cstr(&s));
    ztr_free(&s);
    /* grow path within SSO: replacement is the suffix "bbc" */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "aaXbbc"));
    ASSERT_EQ(ZTR_OK, ztr_replace_first(&s, "X", ztr_cstr(&s) + 3));
    ASSERT_STR_EQ("aabbcbbc", ztr_cstr(&s));
    ztr_free(&s);
    /* grow path that forces SSO -> heap: replacement points into the SSO buffer */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "X23456789012345"));
    ASSERT_EQ(ZTR_OK, ztr_replace_first(&s, "X", ztr_cstr(&s) + 1));
    ASSERT_STR_EQ("2345678901234523456789012345", ztr_cstr(&s));
    ASSERT_EQ((size_t)28, ztr_len(&s));
    ztr_free(&s);
    /* grow path that forces realloc of a heap buffer */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "X" LONG_STR));
    ASSERT_EQ(ZTR_OK, ztr_replace_first(&s, "X", ztr_cstr(&s) + 1));
    ASSERT_STR_EQ(LONG_STR LONG_STR, ztr_cstr(&s));
    ztr_free(&s);
    /* needle aliases s */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "abcabc"));
    ASSERT_EQ(ZTR_OK, ztr_replace_first(&s, ztr_cstr(&s) + 4, "ZZZZ")); /* needle "bc" */
    ASSERT_STR_EQ("aZZZZabc", ztr_cstr(&s));
    ztr_free(&s);
    PASS();
}

TEST gaps_replace_all_aliasing_and_trailing_text(void) {
    ztr s;
    /* text after the last occurrence that is at least as long as the needle */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "a--b--cdefgh"));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "--", "+"));
    ASSERT_STR_EQ("a+b+cdefgh", ztr_cstr(&s));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "+", "<=>"));
    ASSERT_STR_EQ("a<=>b<=>cdefgh", ztr_cstr(&s));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "<=>", "123"));
    ASSERT_STR_EQ("a123b123cdefgh", ztr_cstr(&s));
    ztr_free(&s);
    /* replacement and needle alias s */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "xaxbxc"));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "x", ztr_cstr(&s) + 4)); /* "xc" */
    ASSERT_STR_EQ("xcaxcbxcc", ztr_cstr(&s));
    ztr_free(&s);
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "abcabc"));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, ztr_cstr(&s) + 5, "<>")); /* needle "c" */
    ASSERT_STR_EQ("ab<>ab<>", ztr_cstr(&s));
    ztr_free(&s);
    /* heap -> SSO result, heap -> heap result */
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab"));
    ASSERT(ztr_p_is_heap(&s));
    ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "aaaa", ""));
    ASSERT_STR_EQ("b", ztr_cstr(&s));
    ASSERT_EQ((size_t)1, ztr_len(&s));
    ztr_free(&s);
    PASS();
}

/* ---- NULL / boundary arguments on constructors and assign ---- */

TEST gaps_from_buf_null_zero_is_empty(void) {
    ztr s;
    memset(&s, 0xAA, sizeof(s));
    ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, NULL, 0));
    ASSERT(ztr_is_empty(&s));
    ASSERT_FALSE(ztr_p_is_heap(&s));
    ASSERT_STR_EQ("", ztr_cstr(&s));
    PASS();
}

TEST gaps_assign_buf_null_and_overflow(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, LONG_STR));
    /* errors leave s untouched */
    ASSERT_EQ(ZTR_ERR_NULL_ARG, ztr_assign_buf(&s, NULL, 3));
    ASSERT_STR_EQ(LONG_STR, ztr_cstr(&s));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_assign_buf(&s, "x", ZTR_MAX_LEN + 1));
    ASSERT_STR_EQ(LONG_STR, ztr_cstr(&s));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_from_view(&s, ztr_view_from_buf("x", ZTR_MAX_LEN + 1)));
    ASSERT_STR_EQ(LONG_STR, ztr_cstr(&s));
    /* API.md: NULL buf with len == 0 clears the string */
    ASSERT_EQ(ZTR_OK, ztr_assign_buf(&s, NULL, 0));
    ASSERT(ztr_is_empty(&s));
    ASSERT_STR_EQ("", ztr_cstr(&s));
    ztr_free(&s);
    PASS();
}

TEST gaps_with_cap_overflow(void) {
    ztr s;
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_with_cap(&s, ZTR_MAX_LEN + 1));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_with_cap(&s, SIZE_MAX));
    ztr_init(&s);
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_reserve(&s, ZTR_MAX_LEN + 1));
    ASSERT(ztr_is_empty(&s));
    ASSERT_FALSE(ztr_p_is_heap(&s));
    PASS();
}

TEST gaps_split_free_null_is_noop(void) {
    ztr_split_free(NULL, 0);
    ztr_split_free(NULL, 5);
    PASS();
}

/* ---- view comparisons: length-only differences ---- */

TEST gaps_view_cmp_length_differences(void) {
    ztr_view abc = ZTR_VIEW_LIT("abc");
    ASSERT(ztr_view_cmp(abc, ZTR_VIEW_LIT("ab")) > 0);
    ASSERT(ztr_view_cmp(ZTR_VIEW_LIT("ab"), abc) < 0);
    ASSERT(ztr_view_cmp_cstr(abc, "ab") > 0);
    ASSERT(ztr_view_cmp_cstr(abc, "abcd") < 0);
    ASSERT(ztr_view_cmp_cstr(abc, "") > 0);
    ASSERT(ztr_view_cmp_cstr(ZTR_VIEW_EMPTY, "a") < 0);
    ASSERT_EQ(0, ztr_view_cmp_cstr(abc, "abc"));
    ASSERT_FALSE(ztr_view_eq_cstr(abc, "ab"));
    ASSERT_FALSE(ztr_view_eq_cstr(abc, "abcd"));
    ASSERT_FALSE(ztr_view_eq_cstr(abc, "abd"));
    /* prefix/suffix longer than the view must not read past the view */
    ztr_view ab = ztr_view_from_buf("abXXXX", 2);
    ASSERT_FALSE(ztr_view_starts_with(ab, ZTR_VIEW_LIT("abX")));
    ASSERT_FALSE(ztr_view_ends_with(ab, ZTR_VIEW_LIT("XXab")));
    ASSERT_FALSE(ztr_view_starts_with_cstr(ab, "abXXXX"));
    PASS();
}

/* ---- printf helper macros actually format the right bytes ---- */

#ifndef ZTR_NO_FMT
TEST gaps_fmt_macros_roundtrip(void) {
    ztr src, out;
    ASSERT_EQ(ZTR_OK, ztr_from(&src, "hello world"));
    ztr_view v = ztr_view_substr(ztr_view_from_ztr(&src), 6, 5); /* not NUL-terminated at len */
    ASSERT_EQ(ZTR_OK,
              ztr_fmt(&out, "<" ZTR_FMT "|" ZTR_VIEW_FMT ">", ZTR_ARG(&src), ZTR_VIEW_ARG(v)));
    ASSERT_STR_EQ("<hello world|world>", ztr_cstr(&out));
    ztr_free(&out);
    ztr_free(&src);
    PASS();
}
#endif

/* A length that cannot fit is rejected before the source buffer is touched. */
TEST gaps_huge_len_is_overflow_not_a_read(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "ab"));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_append_buf(&s, "x", ZTR_MAX_LEN));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_append_buf(&s, "x", ZTR_MAX_LEN - 1));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_insert_buf(&s, 1, "x", ZTR_MAX_LEN));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_insert_buf(&s, 0, "x", (size_t)-1));
    ASSERT_STR_EQ("ab", ztr_cstr(&s));
    ASSERT_EQ((size_t)2, ztr_len(&s));
    ztr_free(&s);
    PASS();
}

TEST gaps_insert_buf_null_with_length(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "ab"));
    ASSERT_EQ(ZTR_ERR_NULL_ARG, ztr_insert_buf(&s, 1, NULL, 3));
    ASSERT_EQ(ZTR_ERR_NULL_ARG, ztr_append_buf(&s, NULL, 3));
    ASSERT_EQ(ZTR_OK, ztr_insert_buf(&s, 1, NULL, 0));
    ASSERT_EQ(ZTR_OK, ztr_append_buf(&s, NULL, 0));
    ASSERT_STR_EQ("ab", ztr_cstr(&s));
    ztr_free(&s);
    PASS();
}

#ifndef ZTR_NO_FMT
/* vsnprintf reports an encoding error with a negative return value: a wide
 * character that the "C" locale cannot convert. Both functions must map that
 * to ZTR_ERR_OVERFLOW and leave an existing string untouched. */
TEST gaps_fmt_encoding_error(void) {
    static const wchar_t wide[] = {0x4E2D, 0x6587, 0};
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "keep"));
    ztr_err e = ztr_append_fmt(&s, "%ls", wide);
    if (e == ZTR_OK) {
        /* A libc that converts regardless of locale: nothing to test here. */
        ztr_free(&s);
        SKIP();
    }
    ASSERT_EQ(ZTR_ERR_OVERFLOW, e);
    ASSERT_STR_EQ("keep", ztr_cstr(&s));
    ASSERT_EQ((size_t)4, ztr_len(&s));
    ztr_free(&s);

    ztr t;
    ztr_init(&t);
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_fmt(&t, "%ls", wide));
    ztr_free(&t);
    PASS();
}
#endif

SUITE(gaps) {
    RUN_TEST(gaps_rfind_single_byte_needle);
    RUN_TEST(gaps_rfind_empty_needle_start_variants);
    RUN_TEST(gaps_view_rfind_single_byte_needle);
    RUN_TEST(gaps_find_partial_match_at_last_candidate);
    RUN_TEST(gaps_is_ascii_high_bit_at_every_position);
    RUN_TEST(gaps_valid_utf8_long_ascii_and_multibyte_at_every_offset);
    RUN_TEST(gaps_valid_utf8_rejects_malformed_sequences);
    RUN_TEST(gaps_insert_into_heap_string);
    RUN_TEST(gaps_insert_sso_to_heap_transition);
    RUN_TEST(gaps_insert_self_referential_all_overlaps);
    RUN_TEST(gaps_replace_first_replacement_aliases_s);
    RUN_TEST(gaps_replace_all_aliasing_and_trailing_text);
    RUN_TEST(gaps_from_buf_null_zero_is_empty);
    RUN_TEST(gaps_assign_buf_null_and_overflow);
    RUN_TEST(gaps_with_cap_overflow);
    RUN_TEST(gaps_split_free_null_is_noop);
    RUN_TEST(gaps_view_cmp_length_differences);
#ifndef ZTR_NO_FMT
    RUN_TEST(gaps_fmt_macros_roundtrip);
#endif
    RUN_TEST(gaps_huge_len_is_overflow_not_a_read);
    RUN_TEST(gaps_insert_buf_null_with_length);
#ifndef ZTR_NO_FMT
    RUN_TEST(gaps_fmt_encoding_error);
#endif
}
