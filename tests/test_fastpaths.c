/* Differential tests for the word-at-a-time and block fast paths in ztr.c. Every
 * result is compared with a byte-at-a-time reference defined in this file, over
 * lengths and positions that cross each block size the library uses (8-byte words,
 * 32/64/256-byte blocks, the 2048-byte dense counting block) and the limits of its
 * on-stack memo arrays. Inputs to view functions live in exact-size heap blocks so
 * that AddressSanitizer reports a read one byte past the end. */

#include "greatest.h"
#include "ztr.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* 62 distinct bytes. */
static const char fp_text[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
#define FP_TEXT_LEN (sizeof(fp_text) - 1)

/* ---- Helpers ---- */

static uint32_t fp_rng = 0x2545F491u;

static uint32_t fp_rand(void) {
    fp_rng ^= fp_rng << 13;
    fp_rng ^= fp_rng >> 17;
    fp_rng ^= fp_rng << 5;
    return fp_rng;
}

/* Uniform-enough value in [0, n). */
static size_t fp_below(size_t n) { return (size_t)(fp_rand() % (uint32_t)n); }

/* Exact-size heap block (one byte for n == 0, so the pointer is never NULL). */
static char *fp_alloc(size_t n) {
    char *p = (char *)malloc(n ? n : 1);
    if (!p) {
        abort();
    }
    return p;
}

/* ---- Reference implementations ---- */

static size_t ref_find(const char *h, size_t hl, const char *n, size_t nl, size_t start) {
    if (nl == 0) {
        return start <= hl ? start : ZTR_NPOS;
    }
    if (start > hl || nl > hl - start) {
        return ZTR_NPOS;
    }
    for (size_t i = start; i + nl <= hl; i++) {
        if (memcmp(h + i, n, nl) == 0) {
            return i;
        }
    }
    return ZTR_NPOS;
}

static size_t ref_rfind(const char *h, size_t hl, const char *n, size_t nl, size_t start) {
    if (nl == 0) {
        return (start == ZTR_NPOS || start > hl) ? hl : start;
    }
    if (nl > hl) {
        return ZTR_NPOS;
    }
    size_t i = hl - nl;
    if (start < i) {
        i = start;
    }
    for (;; i--) {
        if (memcmp(h + i, n, nl) == 0) {
            return i;
        }
        if (i == 0) {
            return ZTR_NPOS;
        }
    }
}

/* Non-overlapping occurrences, left to right. */
static size_t ref_count(const char *h, size_t hl, const char *n, size_t nl) {
    size_t total = 0;
    size_t i = 0;
    if (nl == 0) {
        return 0;
    }
    while (i + nl <= hl) {
        if (memcmp(h + i, n, nl) == 0) {
            total++;
            i += nl;
        } else {
            i++;
        }
    }
    return total;
}

static bool ref_eq_nocase(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char x = (unsigned char)a[i];
        unsigned char y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') {
            x = (unsigned char)(x + 32);
        }
        if (y >= 'A' && y <= 'Z') {
            y = (unsigned char)(y + 32);
        }
        if (x != y) {
            return false;
        }
    }
    return true;
}

/* Strict UTF-8 decoder (RFC 3629), written as decode-then-range-check so that it
   shares no structure with the library's validator. Returns the sequence length
   (1..4) and stores the code point, or returns 0 if p[0, n) does not start with a
   well-formed sequence. */
static size_t ref_utf8_decode(const unsigned char *p, size_t n, uint32_t *cp) {
    if (n == 0) {
        return 0;
    }
    unsigned char b = p[0];
    if (b < 0x80) {
        *cp = b;
        return 1;
    }
    size_t need;
    uint32_t c;
    uint32_t min;
    if (b >= 0xC0 && b <= 0xDF) {
        need = 2;
        c = b & 0x1Fu;
        min = 0x80;
    } else if (b >= 0xE0 && b <= 0xEF) {
        need = 3;
        c = b & 0x0Fu;
        min = 0x800;
    } else if (b >= 0xF0 && b <= 0xF7) {
        need = 4;
        c = b & 0x07u;
        min = 0x10000;
    } else {
        return 0;
    }
    if (n < need) {
        return 0;
    }
    for (size_t k = 1; k < need; k++) {
        if ((p[k] & 0xC0) != 0x80) {
            return 0;
        }
        c = (c << 6) | (p[k] & 0x3Fu);
    }
    if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) {
        return 0;
    }
    *cp = c;
    return need;
}

/* Number of code points, or ZTR_NPOS if p[0, n) is not well-formed UTF-8. */
static size_t ref_utf8_count(const unsigned char *p, size_t n) {
    size_t count = 0;
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        size_t k = ref_utf8_decode(p + i, n - i, &cp);
        if (k == 0) {
            return ZTR_NPOS;
        }
        i += k;
        count++;
    }
    return count;
}

/* Encode cp in the form its magnitude calls for, without checking validity, so that
   surrogates and values above U+10FFFF can be produced as well. */
static size_t fp_utf8_put(char *out, uint32_t cp) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | ((cp >> 18) & 0x07));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* ---- Small copies: ztr_from_buf / ztr_append_buf / ztr_assign_buf ---- */

TEST fastpaths_small_copies_every_length(void) {
    for (size_t len = 0; len <= 40; len++) {
        char *src = fp_alloc(len);
        memcpy(src, fp_text, len);

        ztr s;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, src, len));
        ASSERT_EQ(len, ztr_len(&s));
        ASSERT_EQ(0, memcmp(src, ztr_cstr(&s), len));
        ASSERT_EQ('\0', ztr_cstr(&s)[len]);
        ztr_free(&s);

        /* Append onto every starting length that stays in, or crosses out of, SSO. */
        for (size_t base = 0; base <= 20; base++) {
            ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, fp_text + 20, base));
            ASSERT_EQ(ZTR_OK, ztr_append_buf(&s, src, len));
            ASSERT_EQ(base + len, ztr_len(&s));
            ASSERT_EQ(0, memcmp(fp_text + 20, ztr_cstr(&s), base));
            ASSERT_EQ(0, memcmp(src, ztr_cstr(&s) + base, len));
            ASSERT_EQ('\0', ztr_cstr(&s)[base + len]);
            ztr_free(&s);
        }
        free(src);
    }
    PASS();
}

TEST fastpaths_append_own_bytes_within_capacity(void) {
    /* The appended range lies inside s and no reallocation happens. */
    char want[64];
    for (size_t base = 7; base <= 24; base += 17) { /* 7: stays SSO, 24: heap */
        for (size_t from = 0; from <= base; from++) {
            for (size_t n = 0; from + n <= base && base + n <= (base == 7 ? 15u : 60u); n++) {
                ztr s;
                ASSERT_EQ(ZTR_OK, ztr_with_cap(&s, base == 7 ? 0 : 60));
                ASSERT_EQ(ZTR_OK, ztr_append_buf(&s, fp_text, base));
                const char *before = ztr_cstr(&s);
                ASSERT_EQ(ZTR_OK, ztr_append_buf(&s, ztr_cstr(&s) + from, n));
                memcpy(want, fp_text, base);
                memcpy(want + base, fp_text + from, n);
                ASSERT_EQ(base + n, ztr_len(&s));
                ASSERT_EQ(0, memcmp(want, ztr_cstr(&s), base + n));
                ASSERT_EQ('\0', ztr_cstr(&s)[base + n]);
                ASSERT_EQ(before, ztr_cstr(&s));
                ztr_free(&s);
            }
        }
    }
    PASS();
}

TEST fastpaths_assign_buf_reuses_capacity(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_with_cap(&s, 100));
    size_t cap = ztr_capacity(&s);
    const char *data = ztr_cstr(&s);

    for (size_t len = 0; len <= 40; len++) {
        const char *src = fp_text + (len % 7);
        ASSERT_EQ(ZTR_OK, ztr_assign_buf(&s, src, len));
        ASSERT_EQ(len, ztr_len(&s));
        ASSERT_EQ(0, memcmp(src, ztr_cstr(&s), len));
        ASSERT_EQ('\0', ztr_cstr(&s)[len]);
        ASSERT_EQ(cap, ztr_capacity(&s));
        ASSERT_EQ(data, ztr_cstr(&s));
    }

    /* Self-referential: a sub-range of the string assigned to the string itself,
       directly and through a view. */
    for (size_t pos = 0; pos <= FP_TEXT_LEN; pos += 3) {
        for (size_t len = 0; pos + len <= FP_TEXT_LEN; len += 5) {
            ASSERT_EQ(ZTR_OK, ztr_assign(&s, fp_text));
            ASSERT_EQ(ZTR_OK, ztr_assign_buf(&s, ztr_cstr(&s) + pos, len));
            ASSERT_EQ(len, ztr_len(&s));
            ASSERT_EQ(0, memcmp(fp_text + pos, ztr_cstr(&s), len));
            ASSERT_EQ('\0', ztr_cstr(&s)[len]);

            ASSERT_EQ(ZTR_OK, ztr_assign(&s, fp_text));
            ztr_view sub = ztr_view_substr(ztr_view_from_ztr(&s), pos, len);
            ASSERT_EQ(ZTR_OK, ztr_from_view(&s, sub));
            ASSERT_EQ(len, ztr_len(&s));
            ASSERT_EQ(0, memcmp(fp_text + pos, ztr_cstr(&s), len));
            ASSERT_EQ('\0', ztr_cstr(&s)[len]);
            ASSERT_EQ(cap, ztr_capacity(&s));
        }
    }
    ztr_free(&s);
    PASS();
}

/* ---- Equality, prefixes and suffixes ---- */

TEST fastpaths_equality_every_length_and_position(void) {
    for (size_t len = 0; len <= 40; len++) {
        char *raw = fp_alloc(len);
        memcpy(raw, fp_text, len);
        ztr_view va = ztr_view_from_buf(raw, len);

        ztr a;
        ztr b;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&a, fp_text, len));
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&b, fp_text, len));
        ASSERT(ztr_eq(&a, &b));
        ASSERT(ztr_eq_cstr(&a, ztr_cstr(&b)));
        ASSERT(ztr_starts_with(&a, ztr_cstr(&b)));
        ASSERT(ztr_ends_with(&a, ztr_cstr(&b)));
        ASSERT(ztr_view_eq(va, ztr_view_from_ztr(&b)));
        ASSERT(ztr_view_eq_cstr(va, ztr_cstr(&b)));

        for (size_t p = 0; p < len; p++) {
            ztr_data_mut(&b)[p] = '#';
            ztr_view vb = ztr_view_from_ztr(&b);
            ASSERT_FALSE(ztr_eq(&a, &b));
            ASSERT_FALSE(ztr_eq_cstr(&a, ztr_cstr(&b)));
            ASSERT_FALSE(ztr_starts_with(&a, ztr_cstr(&b)));
            ASSERT_FALSE(ztr_ends_with(&a, ztr_cstr(&b)));
            ASSERT_FALSE(ztr_view_eq(va, vb));
            ASSERT_FALSE(ztr_view_eq_cstr(va, ztr_cstr(&b)));
            ASSERT_FALSE(ztr_view_starts_with(va, vb));
            ASSERT_FALSE(ztr_view_ends_with(va, vb));
            ztr_data_mut(&b)[p] = fp_text[p];
        }

        /* Every prefix and suffix length. */
        for (size_t k = 0; k <= len; k++) {
            ASSERT(ztr_view_starts_with(va, ztr_view_from_buf(fp_text, k)));
            ASSERT(ztr_view_ends_with(va, ztr_view_from_buf(fp_text + len - k, k)));
            if (k > 0 && k < len) {
                /* fp_text has no repeated byte, so a shifted range never matches. */
                ASSERT_FALSE(ztr_view_starts_with(va, ztr_view_from_buf(fp_text + 1, k)));
                ASSERT_FALSE(ztr_view_ends_with(va, ztr_view_from_buf(fp_text, k)));
            }
        }

        ztr_free(&a);
        ztr_free(&b);
        free(raw);
    }
    PASS();
}

/* ---- ASCII case-insensitive comparison ---- */

#define FP_NOCASE_LEN 41u /* one 32-byte block, one whole word, one overlapping word */

TEST fastpaths_eq_ascii_nocase_every_byte_pair(void) {
    char *a = fp_alloc(FP_NOCASE_LEN);
    char *b = fp_alloc(FP_NOCASE_LEN);
    for (unsigned x = 0; x < 256; x++) {
        for (unsigned y = 0; y < 256; y++) {
            size_t at = (x * 7u + y) % FP_NOCASE_LEN;
            memset(a, 'm', FP_NOCASE_LEN);
            memset(b, 'M', FP_NOCASE_LEN);
            a[at] = (char)x;
            b[at] = (char)y;
            bool want = ref_eq_nocase(a, b, FP_NOCASE_LEN);
            ASSERT_EQ(want, ztr_view_eq_ascii_nocase(ztr_view_from_buf(a, FP_NOCASE_LEN),
                                                     ztr_view_from_buf(b, FP_NOCASE_LEN)));
        }
    }
    free(a);
    free(b);
    PASS();
}

TEST fastpaths_eq_ascii_nocase_every_length_and_position(void) {
    static const char alphabet[] = "aZbYcXdW0189_-@[`{";
    for (size_t len = 0; len <= 80; len++) {
        char *a = fp_alloc(len);
        char *b = fp_alloc(len);
        for (size_t i = 0; i < len; i++) {
            char c = alphabet[(i * 5 + len) % (sizeof(alphabet) - 1)];
            a[i] = c;
            if (c >= 'a' && c <= 'z') {
                b[i] = (char)(c - 32);
            } else if (c >= 'A' && c <= 'Z') {
                b[i] = (char)(c + 32);
            } else {
                b[i] = c;
            }
        }

        ztr za;
        ztr zb;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&za, a, len));
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&zb, b, len));
        ASSERT(ztr_eq_ascii_nocase(&za, &zb));
        ASSERT(ztr_view_eq_ascii_nocase(ztr_view_from_buf(a, len), ztr_view_from_buf(b, len)));

        for (size_t p = 0; p < len; p++) {
            char saved = b[p];
            b[p] = '#';
            ASSERT_FALSE(
                ztr_view_eq_ascii_nocase(ztr_view_from_buf(a, len), ztr_view_from_buf(b, len)));
            ztr_data_mut(&zb)[p] = '#';
            ASSERT_FALSE(ztr_eq_ascii_nocase(&za, &zb));
            b[p] = saved;
            ztr_data_mut(&zb)[p] = saved;
        }

        ztr_free(&za);
        ztr_free(&zb);
        free(a);
        free(b);
    }
    PASS();
}

/* ---- ASCII case conversion ---- */

TEST fastpaths_case_conversion_every_byte_value(void) {
    /* The padding moves every byte value through each of the eight positions of a
       word, and the varying tail exercises the bytewise remainder. */
    for (size_t pad = 0; pad < 9; pad++) {
        size_t len = pad + 256 + (pad % 5);
        char *src = fp_alloc(len);
        char *want_upper = fp_alloc(len);
        char *want_lower = fp_alloc(len);
        for (size_t i = 0; i < len; i++) {
            unsigned char c = i < pad ? (unsigned char)'q' : (unsigned char)((i - pad) & 0xFF);
            src[i] = (char)c;
            want_upper[i] = (char)((c >= 'a' && c <= 'z') ? c - 32 : c);
            want_lower[i] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
        }

        ztr s;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, src, len));
        ztr_to_ascii_upper(&s);
        ASSERT_EQ(len, ztr_len(&s));
        ASSERT_EQ(0, memcmp(want_upper, ztr_cstr(&s), len));
        ASSERT_EQ('\0', ztr_cstr(&s)[len]);

        ASSERT_EQ(ZTR_OK, ztr_assign_buf(&s, src, len));
        ztr_to_ascii_lower(&s);
        ASSERT_EQ(len, ztr_len(&s));
        ASSERT_EQ(0, memcmp(want_lower, ztr_cstr(&s), len));
        ASSERT_EQ('\0', ztr_cstr(&s)[len]);

        ztr_free(&s);
        free(src);
        free(want_upper);
        free(want_lower);
    }

    /* Short strings: the neighbours of the letter ranges at every length. */
    static const char edges[] = "@AZ[`az{\x7f\x80\xc1\xe1\xff";
    for (size_t len = 0; len <= 24; len++) {
        char src[24];
        char want_upper[24];
        char want_lower[24];
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)edges[(i + len) % (sizeof(edges) - 1)];
            src[i] = (char)c;
            want_upper[i] = (char)((c >= 'a' && c <= 'z') ? c - 32 : c);
            want_lower[i] = (char)((c >= 'A' && c <= 'Z') ? c + 32 : c);
        }
        ztr s;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, src, len));
        ztr_to_ascii_upper(&s);
        ASSERT_EQ(0, memcmp(want_upper, ztr_cstr(&s), len));
        ASSERT_EQ(ZTR_OK, ztr_assign_buf(&s, src, len));
        ztr_to_ascii_lower(&s);
        ASSERT_EQ(0, memcmp(want_lower, ztr_cstr(&s), len));
        ASSERT_EQ(len, ztr_len(&s));
        ztr_free(&s);
    }
    PASS();
}

/* ---- ztr_is_ascii ---- */

static enum greatest_test_res fp_check_is_ascii(size_t len) {
    char *buf = fp_alloc(len);
    memset(buf, 0x7F, len); /* the largest ASCII value */
    ASSERT(ztr_view_is_ascii(ztr_view_from_buf(buf, len)));

    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, buf, len));
    ASSERT(ztr_is_ascii(&s));

    for (size_t p = 0; p < len; p++) {
        buf[p] = (char)0x80; /* the smallest non-ASCII value */
        ASSERT_FALSE(ztr_view_is_ascii(ztr_view_from_buf(buf, len)));
        buf[p] = 0x7F;
    }
    if (len > 0) {
        ztr_data_mut(&s)[len - 1] = (char)0xFF;
        ASSERT_FALSE(ztr_is_ascii(&s));
        ztr_data_mut(&s)[len - 1] = 'a';
        ztr_data_mut(&s)[0] = (char)0x80;
        ASSERT_FALSE(ztr_is_ascii(&s));
    }
    ztr_free(&s);
    free(buf);
    PASS();
}

TEST fastpaths_is_ascii_every_length_and_position(void) {
    for (size_t len = 0; len <= 70; len++) {
        CHECK_CALL(fp_check_is_ascii(len));
    }
    for (size_t len = 250; len <= 262; len++) {
        CHECK_CALL(fp_check_is_ascii(len));
    }
    for (size_t len = 510; len <= 514; len++) {
        CHECK_CALL(fp_check_is_ascii(len));
    }
    PASS();
}

/* ---- UTF-8 validation, counting and decoding ---- */

/* Compares ztr_is_valid_utf8, ztr_view_is_valid_utf8, ztr_utf8_len and every step of
   ztr_utf8_next with the reference decoder. buf must be an exact-size block. */
static enum greatest_test_res fp_check_utf8(const char *buf, size_t len) {
    const unsigned char *u = (const unsigned char *)buf;
    size_t want = ref_utf8_count(u, len);
    bool valid = want != ZTR_NPOS;

    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, buf, len));
    ASSERT_EQ(valid, ztr_view_is_valid_utf8(ztr_view_from_buf(buf, len)));
    ASSERT_EQ(valid, ztr_is_valid_utf8(&s));

    size_t got = 0;
    if (valid) {
        ASSERT_EQ(ZTR_OK, ztr_utf8_len(&got, &s));
        ASSERT_EQ(want, got);
    } else {
        ASSERT_EQ(ZTR_ERR_INVALID_UTF8, ztr_utf8_len(&got, &s));
    }

    size_t pos = 0;
    while (pos < len) {
        uint32_t want_cp = 0;
        uint32_t got_cp = 0;
        size_t before = pos;
        size_t k = ref_utf8_decode(u + pos, len - pos, &want_cp);
        ztr_err err = ztr_utf8_next(&s, &pos, &got_cp);
        if (k > 0) {
            ASSERT_EQ(ZTR_OK, err);
            ASSERT_EQ(want_cp, got_cp);
            ASSERT_EQ(before + k, pos);
        } else {
            ASSERT_EQ(ZTR_ERR_INVALID_UTF8, err);
            ASSERT_EQ((uint32_t)0xFFFD, got_cp);
            ASSERT_EQ(before + 1, pos);
        }
    }
    uint32_t end_cp = 0;
    ASSERT_EQ(ZTR_ERR_OUT_OF_RANGE, ztr_utf8_next(&s, &pos, &end_cp));
    ASSERT_EQ(len, pos);

    ztr_free(&s);
    PASS();
}

TEST fastpaths_utf8_ascii_runs_around_multibyte(void) {
    /* The first and last code point of every encoded length, both sides of the
       surrogate gap, and a few ordinary ones. */
    static const uint32_t cps[] = {0x80,   0xE9,   0x7FF,   0x800,   0x20AC,  0xD7FF,
                                   0xE000, 0xFFFF, 0x10000, 0x1F600, 0x10FFFF};
    static const size_t tails[] = {0, 1, 7, 8, 9, 70};

    for (size_t lead = 0; lead <= 140; lead++) {
        for (size_t c = 0; c < sizeof(cps) / sizeof(cps[0]); c++) {
            for (size_t t = 0; t < sizeof(tails) / sizeof(tails[0]); t++) {
                char enc[4];
                size_t enc_len = fp_utf8_put(enc, cps[c]);
                size_t len = lead + enc_len + tails[t];
                char *buf = fp_alloc(len);
                memset(buf, 'a', lead);
                memcpy(buf + lead, enc, enc_len);
                memset(buf + lead + enc_len, 'b', tails[t]);
                CHECK_CALL(fp_check_utf8(buf, len));
                free(buf);

                if (tails[t] == 0) {
                    /* The same text cut off inside its last sequence. */
                    char *cut = fp_alloc(len - 1);
                    memset(cut, 'a', lead);
                    memcpy(cut + lead, enc, enc_len - 1);
                    ASSERT_FALSE(ztr_view_is_valid_utf8(ztr_view_from_buf(cut, len - 1)));
                    CHECK_CALL(fp_check_utf8(cut, len - 1));
                    free(cut);
                }
            }
        }
    }
    PASS();
}

TEST fastpaths_utf8_random_matches_reference(void) {
    static const unsigned char odd[] = {0x00, 0x7F, 0x80, 0x8F, 0x90, 0x9F, 0xA0, 0xBF, 0xC0,
                                        0xC1, 0xC2, 0xDF, 0xE0, 0xE1, 0xEC, 0xED, 0xEE, 0xEF,
                                        0xF0, 0xF1, 0xF3, 0xF4, 0xF5, 0xF7, 0xF8, 0xFF};
    char tmp[12 * 96];
    size_t valid_seen = 0;
    size_t invalid_seen = 0;

    for (int iter = 0; iter < 6000; iter++) {
        size_t len = 0;
        size_t pieces = fp_below(12);
        for (size_t p = 0; p < pieces; p++) {
            switch (fp_below(9)) {
            case 0:
            case 1: { /* ASCII run, sometimes long enough for the block loop */
                size_t run = fp_below(fp_below(4) ? 12 : 90);
                memset(tmp + len, 'a', run);
                len += run;
                break;
            }
            case 2: /* two-byte sequence */
                len += fp_utf8_put(tmp + len, 0x80 + (uint32_t)fp_below(0x780));
                break;
            case 3: /* three-byte sequence, surrogates included */
                len += fp_utf8_put(tmp + len, 0x800 + (uint32_t)fp_below(0xF800));
                break;
            case 4: /* four-byte sequence, values above U+10FFFF included */
                len += fp_utf8_put(tmp + len, 0x10000 + (uint32_t)fp_below(0x130000));
                break;
            case 5: /* overlong two-byte form */
                tmp[len++] = (char)(0xC0 + fp_below(2));
                tmp[len++] = (char)(0x80 + fp_below(0x40));
                break;
            case 6: /* overlong three-byte form or a surrogate */
                tmp[len++] = (char)(fp_below(2) ? 0xE0 : 0xED);
                tmp[len++] = (char)(0x80 + fp_below(0x40));
                tmp[len++] = (char)(0x80 + fp_below(0x40));
                break;
            case 7: /* overlong four-byte form or beyond U+10FFFF */
                tmp[len++] = (char)(fp_below(2) ? 0xF0 : 0xF4);
                tmp[len++] = (char)(0x80 + fp_below(0x40));
                tmp[len++] = (char)(0x80 + fp_below(0x40));
                tmp[len++] = (char)(0x80 + fp_below(0x40));
                break;
            default: /* a single byte from the edges of the lead/continuation ranges */
                tmp[len++] = (char)odd[fp_below(sizeof(odd))];
                break;
            }
        }
        if (len > 0 && fp_below(4) == 0) {
            tmp[fp_below(len)] = (char)odd[fp_below(sizeof(odd))];
        }
        if (len > 0 && fp_below(5) == 0) {
            len -= 1 + fp_below(len < 3 ? len : 3);
        }

        char *buf = fp_alloc(len);
        memcpy(buf, tmp, len);
        if (ref_utf8_count((const unsigned char *)buf, len) == ZTR_NPOS) {
            invalid_seen++;
        } else {
            valid_seen++;
        }
        CHECK_CALL(fp_check_utf8(buf, len));
        free(buf);
    }
    /* The generator must keep producing both kinds, or the test proves little. */
    ASSERT(valid_seen > 500);
    ASSERT(invalid_seen > 500);
    PASS();
}

/* ---- Search: find / rfind / count ---- */

TEST fastpaths_search_matches_reference(void) {
    for (int iter = 0; iter < 4000; iter++) {
        /* Dense: a two-letter alphabet, so candidates and near-misses are everywhere.
           Sparse: long runs without any needle byte, so whole blocks are skipped. */
        bool sparse = fp_below(2) == 0;
        size_t hl = fp_below(sparse ? 220 : 97);
        char *h = fp_alloc(hl);
        for (size_t i = 0; i < hl; i++) {
            h[i] = (sparse && fp_below(40) != 0) ? 'x' : (char)('a' + fp_below(2));
        }

        size_t nl = 1 + fp_below(5);
        char *n = fp_alloc(nl);
        if (hl >= nl && fp_below(2) == 0) {
            /* Taken from the haystack, sometimes with the last byte spoiled. */
            memcpy(n, h + fp_below(hl - nl + 1), nl);
            if (fp_below(4) == 0) {
                n[nl - 1] = 'c';
            }
        } else {
            for (size_t i = 0; i < nl; i++) {
                n[i] = (char)('a' + fp_below(2));
            }
        }
        char needle_z[8]; /* NUL-terminated copy for the C-string API */
        memcpy(needle_z, n, nl);
        needle_z[nl] = '\0';

        ztr_view hv = ztr_view_from_buf(h, hl);
        ztr_view nv = ztr_view_from_buf(n, nl);
        ztr s;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, h, hl));

        const size_t starts[] = {0, 1, hl / 2, hl > 0 ? hl - 1 : 0, hl, hl + 3, ZTR_NPOS};
        for (size_t k = 0; k < sizeof(starts) / sizeof(starts[0]); k++) {
            size_t st = starts[k];
            size_t want_find = ref_find(h, hl, n, nl, st);
            size_t want_rfind = ref_rfind(h, hl, n, nl, st);
            ASSERT_EQ(want_find, ztr_view_find(hv, nv, st));
            ASSERT_EQ(want_find, ztr_find(&s, needle_z, st));
            ASSERT_EQ(want_rfind, ztr_view_rfind(hv, nv, st));
            ASSERT_EQ(want_rfind, ztr_rfind(&s, needle_z, st));
            ASSERT_EQ(ref_find(h, hl, n, 1, st), ztr_view_find_char(hv, n[0], st));
            ASSERT_EQ(ref_rfind(h, hl, n, 1, st), ztr_view_rfind_char(hv, n[0], st));
        }
        ASSERT_EQ(ref_count(h, hl, n, nl), ztr_view_count(hv, nv));
        ASSERT_EQ(ref_count(h, hl, n, nl), ztr_count(&s, needle_z));
        ASSERT_EQ(ref_find(h, hl, n, nl, 0) != ZTR_NPOS, ztr_view_contains(hv, nv));
        ASSERT_EQ(ref_find(h, hl, n, nl, 0) != ZTR_NPOS, ztr_contains(&s, needle_z));

        ztr_free(&s);
        free(n);
        free(h);
    }
    PASS();
}

TEST fastpaths_count_single_byte_dense_and_sparse(void) {
    static const size_t lens[] = {0,    1,    7,    8,    63,   64,   65,   66,  129,
                                  2047, 2048, 2049, 2112, 2113, 2114, 4200, 6007};
    static const size_t gaps[] = {1, 2, 3, 8, 63, 64, 65, 66, 300};

    for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        size_t len = lens[li];
        char *buf = fp_alloc(len);
        ztr_view v = ztr_view_from_buf(buf, len);

        for (size_t gi = 0; gi < sizeof(gaps) / sizeof(gaps[0]); gi++) {
            size_t gap = gaps[gi];
            for (size_t i = 0; i < len; i++) {
                buf[i] = (i % gap == gap - 1) ? ',' : 'x';
            }
            size_t want = ref_count(buf, len, ",", 1);
            ASSERT_EQ(want, ztr_view_count(v, ZTR_VIEW_LIT(",")));
            ASSERT_EQ(want, ztr_view_count_cstr(v, ","));
            ASSERT_EQ(len - want, ztr_view_count_cstr(v, "x"));
            ASSERT_EQ((size_t)0, ztr_view_count_cstr(v, "#"));

            ztr s;
            ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, buf, len));
            ASSERT_EQ(want, ztr_count(&s, ","));
            ztr_free(&s);
        }

        /* Bytes that differ only in their top bit or their low bits. */
        static const char quad[4] = {(char)0xFF, 0x7F, (char)0x80, 0x01};
        for (size_t i = 0; i < len; i++) {
            buf[i] = quad[(i * 7 + i / 5) % 4];
        }
        for (size_t q = 0; q < 4; q++) {
            ASSERT_EQ(ref_count(buf, len, &quad[q], 1),
                      ztr_view_count(v, ztr_view_from_buf(&quad[q], 1)));
        }
        free(buf);
    }
    PASS();
}

/* ---- Search: long, periodic and near-miss needles (the linear-time fallback) ---- */

/* Fill out[0, len) with one of several structured patterns over the alphabet {a, b}. */
static void fp_pattern(char *out, size_t len, unsigned kind) {
    size_t period = 2 + fp_below(5);

    if (kind % 8u == 7) {
        /* Fibonacci word: f(0) = "a", f(1) = "ab", f(n) = f(n-1) f(n-2). Aperiodic and
           full of repeated factors. Built in place: out[0, b) holds f(n), whose first a
           bytes are f(n-1). */
        size_t a = 1;
        size_t b = 2;
        if (len > 0) {
            out[0] = 'a';
        }
        if (len > 1) {
            out[1] = 'b';
        }
        while (b < len) {
            size_t take = a < len - b ? a : len - b;
            memcpy(out + b, out, take);
            size_t next = a + b;
            a = b;
            b = next;
        }
        return;
    }

    for (size_t i = 0; i < len; i++) {
        switch (kind % 8u) {
        case 0: /* a^k */
            out[i] = 'a';
            break;
        case 1: /* a^k b */
            out[i] = (i + 1 == len) ? 'b' : 'a';
            break;
        case 2: /* b a^k */
            out[i] = (i == 0) ? 'b' : 'a';
            break;
        case 3: /* (ab)^k, possibly cut mid-period */
            out[i] = (i % 2 == 0) ? 'a' : 'b';
            break;
        case 4: /* a^k b a^k */
            out[i] = (i == len / 2) ? 'b' : 'a';
            break;
        case 5: /* a^(p-1) b repeated */
            out[i] = (i % period == period - 1) ? 'b' : 'a';
            break;
        default: /* random */
            out[i] = (char)('a' + fp_below(2));
            break;
        }
    }
}

static enum greatest_test_res fp_check_search(const char *h, size_t hl, const char *n, size_t nl) {
    char *needle_z = fp_alloc(nl + 1);
    memcpy(needle_z, n, nl);
    needle_z[nl] = '\0';

    ztr_view hv = ztr_view_from_buf(h, hl);
    ztr_view nv = ztr_view_from_buf(n, nl);
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, h, hl));

    const size_t starts[] = {0, hl / 3, hl > nl ? hl - nl : 0, ZTR_NPOS};
    for (size_t k = 0; k < sizeof(starts) / sizeof(starts[0]); k++) {
        size_t st = starts[k];
        size_t want_find = ref_find(h, hl, n, nl, st);
        size_t want_rfind = ref_rfind(h, hl, n, nl, st);
        ASSERT_EQ(want_find, ztr_view_find(hv, nv, st));
        ASSERT_EQ(want_find, ztr_find(&s, needle_z, st));
        ASSERT_EQ(want_rfind, ztr_view_rfind(hv, nv, st));
        ASSERT_EQ(want_rfind, ztr_rfind(&s, needle_z, st));
    }
    size_t want_count = ref_count(h, hl, n, nl);
    ASSERT_EQ(want_count, ztr_view_count(hv, nv));
    ASSERT_EQ(want_count, ztr_count(&s, needle_z));

    /* Walking the matches with ztr_find visits every overlapping occurrence. */
    size_t at = 0;
    size_t seen = 0;
    for (;;) {
        size_t want = ref_find(h, hl, n, nl, at);
        ASSERT_EQ(want, ztr_view_find(hv, nv, at));
        if (want == ZTR_NPOS || ++seen > 40) {
            break;
        }
        at = want + 1;
    }

    ztr_free(&s);
    free(needle_z);
    PASS();
}

TEST fastpaths_search_long_and_periodic_needles(void) {
    static const size_t needle_lens[] = {2, 3, 7, 16, 17, 18, 19, 31, 33, 64, 255, 256, 257, 300};

    for (unsigned iter = 0; iter < 560; iter++) {
        size_t nl = needle_lens[iter % (sizeof(needle_lens) / sizeof(needle_lens[0]))];
        char *n = fp_alloc(nl);
        fp_pattern(n, nl, iter / 14u);

        /* Haystack: another structured pattern, with whole copies and near-misses of
           the needle dropped in, so matches sit behind long runs of false candidates. */
        size_t hl = nl + fp_below(900);
        char *h = fp_alloc(hl);
        fp_pattern(h, hl, fp_rand());
        size_t drops = fp_below(4);
        for (size_t d = 0; d < drops; d++) {
            size_t at = fp_below(hl - nl + 1);
            memcpy(h + at, n, nl);
            if (fp_below(3) == 0) {
                size_t spoil = at + fp_below(nl);
                h[spoil] = (char)(h[spoil] == 'a' ? 'b' : 'a'); /* one byte off */
            }
        }

        CHECK_CALL(fp_check_search(h, hl, n, nl));
        /* The needle's own prefix and suffix as haystacks: shorter than, and equal to, it. */
        CHECK_CALL(fp_check_search(n, nl, n, nl));
        CHECK_CALL(fp_check_search(n, nl - 1, n, nl));
        free(h);
        free(n);
    }
    PASS();
}

/* The classic quadratic inputs, at a size where every stage of the search is reached. */
static enum greatest_test_res fp_check_single_match(const char *h, size_t hl, const char *needle_z,
                                                    size_t at) {
    size_t nl = strlen(needle_z);
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, h, hl));
    if (at == ZTR_NPOS) {
        ASSERT_EQ(ZTR_NPOS, ztr_find(&s, needle_z, 0));
        ASSERT_EQ(ZTR_NPOS, ztr_rfind(&s, needle_z, ZTR_NPOS));
        ASSERT_EQ((size_t)0, ztr_count(&s, needle_z));
        ASSERT_FALSE(ztr_contains(&s, needle_z));
    } else {
        ASSERT_EQ(at, ztr_find(&s, needle_z, 0));
        ASSERT_EQ(at, ztr_find(&s, needle_z, at));
        ASSERT_EQ(ZTR_NPOS, ztr_find(&s, needle_z, at + 1));
        ASSERT_EQ(at, ztr_rfind(&s, needle_z, ZTR_NPOS));
        ASSERT_EQ(at, ztr_rfind(&s, needle_z, at));
        ASSERT_EQ(ZTR_NPOS, ztr_rfind(&s, needle_z, at - 1));
        ASSERT_EQ((size_t)1, ztr_count(&s, needle_z));
        /* Replacing goes through the same search. */
        ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, needle_z, "#"));
        ASSERT_EQ(hl - nl + 1, ztr_len(&s));
        ASSERT_EQ(at, ztr_find(&s, "#", 0));
        ASSERT_EQ(0, memcmp(ztr_cstr(&s), h, at));
        ASSERT_EQ(0, memcmp(ztr_cstr(&s) + at + 1, h + at + nl, hl - at - nl));
    }
    ztr_free(&s);
    PASS();
}

TEST fastpaths_search_pathological_inputs_stay_correct(void) {
    enum { HL = 60000, NL = 2000, AT = 55000 };
    char *h = fp_alloc(HL);
    char *n = fp_alloc(NL + 1);
    n[NL] = '\0';

    /* a^1999 b in a^60000: the first needle byte matches at every position. */
    memset(h, 'a', HL);
    memset(n, 'a', NL);
    n[NL - 1] = 'b';
    CHECK_CALL(fp_check_single_match(h, HL, n, ZTR_NPOS));
    h[AT + NL - 1] = 'b'; /* one real match behind 55000 false candidates */
    CHECK_CALL(fp_check_single_match(h, HL, n, AT));

    /* a^1000 b a^999 in a^60000: first and last bytes match everywhere and every long
       compare fails half-way. */
    memset(h, 'a', HL);
    memset(n, 'a', NL);
    n[NL / 2] = 'b';
    CHECK_CALL(fp_check_single_match(h, HL, n, ZTR_NPOS));
    h[AT + NL / 2] = 'b';
    CHECK_CALL(fp_check_single_match(h, HL, n, AT));

    /* (ab)^999 aa in (ab)^30000: no needle byte is rare in the haystack, so no byte
       prefilter helps. */
    for (size_t i = 0; i < HL; i++) {
        h[i] = (i % 2 == 0) ? 'a' : 'b';
    }
    for (size_t i = 0; i < NL; i++) {
        n[i] = (i % 2 == 0) ? 'a' : 'b';
    }
    n[NL - 1] = 'a';
    CHECK_CALL(fp_check_single_match(h, HL, n, ZTR_NPOS));
    h[AT + NL - 1] = 'a';
    CHECK_CALL(fp_check_single_match(h, HL, n, AT));

    /* x^6000 a^48000 x^6000: a long cheap skip from either end, then nothing but false
       candidates. The credit earned by the skip is capped, so it cannot pay for them. */
    memset(h, 'a', HL);
    memset(h, 'x', 6000);
    memset(h + HL - 6000, 'x', 6000);
    memset(n, 'a', NL);
    n[NL - 1] = 'b';
    CHECK_CALL(fp_check_single_match(h, HL, n, ZTR_NPOS));
    h[30000 + NL - 1] = 'b';
    CHECK_CALL(fp_check_single_match(h, HL, n, 30000));

    /* a^100 b a^100 c a^1798 in a^60000 with a 'b' every 5000 bytes and no 'c': the
       rare byte 'b' is a selective filter, yet every hit is a false candidate that
       costs a long compare. */
    memset(h, 'a', HL);
    for (size_t i = 4999; i < HL; i += 5000) {
        h[i] = 'b';
    }
    memset(n, 'a', NL);
    n[100] = 'b';
    n[201] = 'c';
    CHECK_CALL(fp_check_single_match(h, HL, n, ZTR_NPOS));
    h[54999 - 100 + 201] = 'c'; /* completes the candidate at the 'b' at 54999 */
    CHECK_CALL(fp_check_single_match(h, HL, n, 54999 - 100));

    free(n);
    free(h);
    PASS();
}

/* ---- Single-byte search: every position around the inline probe and its hand-off ---- */

TEST fastpaths_find_byte_every_length_and_position(void) {
    /* Fillers that differ from the target in one bit, in the top bit only, or by one. */
    static const unsigned char targets[] = {',', 0x00, 0x80, 0xFF, 0x7F, 0x01};
    static const unsigned char masks[] = {0x80, 0x01, 0xFF, 0x40};
    char buf[96];

    for (size_t ti = 0; ti < sizeof(targets); ti++) {
        unsigned char target = targets[ti];
        for (size_t mi = 0; mi < sizeof(masks); mi++) {
            unsigned char filler = (unsigned char)(target ^ masks[mi]);
            for (size_t len = 0; len <= 80; len++) {
                memset(buf, (char)filler, sizeof(buf));
                ztr_view v = ztr_view_from_buf(buf, len);
                ASSERT_EQ(ZTR_NPOS, ztr_view_find_char(v, (char)target, 0));
                ASSERT_EQ(ZTR_NPOS, ztr_view_rfind_char(v, (char)target, ZTR_NPOS));

                for (size_t pos = 0; pos < len; pos++) {
                    buf[pos] = (char)target;
                    ASSERT_EQ(pos, ztr_view_find_char(v, (char)target, 0));
                    ASSERT_EQ(pos, ztr_view_rfind_char(v, (char)target, ZTR_NPOS));
                    /* A second occurrence further on must not be reported first. */
                    if (pos + 9 < len) {
                        buf[pos + 9] = (char)target;
                        ASSERT_EQ(pos, ztr_view_find_char(v, (char)target, 0));
                        ASSERT_EQ(pos + 9, ztr_view_find_char(v, (char)target, pos + 1));
                        ASSERT_EQ(pos + 9, ztr_view_rfind_char(v, (char)target, ZTR_NPOS));
                        ASSERT_EQ((size_t)2, ztr_view_count(v, ztr_view_from_buf(&buf[pos], 1)));
                        buf[pos + 9] = (char)filler;
                    }
                    /* The byte just past the view is not part of it. */
                    buf[len] = (char)target;
                    ASSERT_EQ(ZTR_NPOS, ztr_view_find_char(v, (char)target, pos + 1));
                    buf[len] = (char)filler;
                    buf[pos] = (char)filler;
                }
            }
        }
    }
    PASS();
}

TEST fastpaths_split_fields_of_every_width(void) {
    /* Field widths on both sides of the 32-byte probe, with 1- and 2-byte delimiters. */
    static const char *const delims[] = {",", "\r\n", ", "};
    for (size_t di = 0; di < sizeof(delims) / sizeof(delims[0]); di++) {
        const char *delim = delims[di];
        size_t dl = strlen(delim);
        for (size_t width = 0; width <= 70; width++) {
            enum { FIELDS = 9 };
            ztr s;
            ztr_init(&s);
            for (size_t f = 0; f < FIELDS; f++) {
                if (f > 0) {
                    ASSERT_EQ(ZTR_OK, ztr_append(&s, delim));
                }
                for (size_t i = 0; i < width + (f % 2); i++) {
                    ASSERT_EQ(ZTR_OK, ztr_append_byte(&s, fp_text[(f + i) % FP_TEXT_LEN]));
                }
            }

            ztr_split_iter it;
            const char *part;
            size_t part_len;
            size_t f = 0;
            size_t offset = 0;
            ztr_split_begin(&it, &s, delim);
            while (ztr_split_next(&it, &part, &part_len)) {
                ASSERT_EQ(width + (f % 2), part_len);
                ASSERT_EQ(ztr_cstr(&s) + offset, part);
                offset += part_len + dl;
                f++;
            }
            ASSERT_EQ((size_t)FIELDS, f);

            ztr_view_split_iter vit;
            ztr_view tok;
            f = 0;
            ztr_view_split_begin_cstr(&vit, ztr_view_from_ztr(&s), delim);
            while (ztr_view_split_next(&vit, &tok)) {
                ASSERT_EQ(width + (f % 2), tok.len);
                f++;
            }
            ASSERT_EQ((size_t)FIELDS, f);
            ASSERT_EQ((size_t)(FIELDS - 1), ztr_count(&s, delim));
            ztr_free(&s);
        }
    }
    PASS();
}

/* ---- ztr_replace_all ---- */

TEST fastpaths_replace_all_more_matches_than_the_memo(void) {
    static const struct {
        const char *needle;
        const char *rep;
    } cases[] = {{",", ";;"}, {",", ""},  {",", ";"}, {"b,", "B"}, {"ab,", "0123456789abcdefXYZ"},
                 {"ab,", ""}, {"zz", "y"}};
    static const size_t repeats[] = {0, 1, 15, 16, 17, 18, 40};

    for (size_t ri = 0; ri < sizeof(repeats) / sizeof(repeats[0]); ri++) {
        for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
            const char *needle = cases[ci].needle;
            const char *rep = cases[ci].rep;
            size_t nl = strlen(needle);
            size_t rl = strlen(rep);

            ztr s;
            ztr_init(&s);
            for (size_t i = 0; i < repeats[ri]; i++) {
                ASSERT_EQ(ZTR_OK, ztr_append(&s, "ab,"));
            }
            ASSERT_EQ(ZTR_OK, ztr_append(&s, "tail"));

            size_t hl = ztr_len(&s);
            char *want = fp_alloc(hl + hl * rl + 1);
            size_t wl = 0;
            for (size_t i = 0; i < hl;) {
                if (i + nl <= hl && memcmp(ztr_cstr(&s) + i, needle, nl) == 0) {
                    memcpy(want + wl, rep, rl);
                    wl += rl;
                    i += nl;
                } else {
                    want[wl++] = ztr_cstr(&s)[i++];
                }
            }

            ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, needle, rep));
            ASSERT_EQ(wl, ztr_len(&s));
            ASSERT_EQ(0, memcmp(want, ztr_cstr(&s), wl));
            ASSERT_EQ('\0', ztr_cstr(&s)[wl]);

            free(want);
            ztr_free(&s);
        }
    }
    PASS();
}

/* Reference for ztr_replace_all: left to right, non-overlapping. Returns the length. */
static size_t fp_ref_replace(char *out, const char *h, size_t hl, const char *n, size_t nl,
                             const char *r, size_t rl) {
    size_t wl = 0;
    for (size_t i = 0; i < hl;) {
        if (nl > 0 && i + nl <= hl && memcmp(h + i, n, nl) == 0) {
            memcpy(out + wl, r, rl);
            wl += rl;
            i += nl;
        } else {
            out[wl++] = h[i++];
        }
    }
    return wl;
}

TEST fastpaths_replace_all_in_place_matches_reference(void) {
    for (int iter = 0; iter < 3000; iter++) {
        /* SSO, small heap and larger strings; dense and sparse matches. */
        static const size_t max_lens[] = {16, 40, 200, 700};
        size_t hl = fp_below(max_lens[iter % 4]);
        bool sparse = fp_below(2) == 0;
        char *h = fp_alloc(hl);
        for (size_t i = 0; i < hl; i++) {
            h[i] = (sparse && fp_below(30) != 0) ? 'x' : (char)('a' + fp_below(2));
        }

        char needle[6];
        char rep[6];
        size_t nl = 1 + fp_below(4);
        size_t rl = fp_below(nl + 1); /* never longer than the needle */
        for (size_t i = 0; i < nl; i++) {
            needle[i] = (char)('a' + fp_below(2));
        }
        needle[nl] = '\0';
        for (size_t i = 0; i < rl; i++) {
            rep[i] = (char)('a' + fp_below(3)); /* may recreate the needle: no rescan */
        }
        rep[rl] = '\0';

        char *want = fp_alloc(hl + 1);
        size_t wl = fp_ref_replace(want, h, hl, needle, nl, rep, rl);

        ztr s;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, h, hl));
        size_t cap_before = ztr_capacity(&s);
        const char *data_before = ztr_cstr(&s);
        ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, needle, rep));
        ASSERT_EQ(wl, ztr_len(&s));
        ASSERT_EQ(0, memcmp(want, ztr_cstr(&s), wl));
        ASSERT_EQ('\0', ztr_cstr(&s)[wl]);
        /* Rewritten in place: same buffer, same capacity. */
        ASSERT_EQ(cap_before, ztr_capacity(&s));
        ASSERT_EQ(data_before, ztr_cstr(&s));

        ztr_free(&s);
        free(want);
        free(h);
    }
    PASS();
}

TEST fastpaths_replace_all_single_byte_translation(void) {
    static const size_t lens[] = {0,  1,  7,  8,   9,    15,   16,   63,
                                  64, 65, 66, 129, 2047, 2048, 2113, 4200};
    static const size_t gaps[] = {1, 2, 3, 8, 63, 64, 65, 66, 300};
    /* Pairs that differ in every bit, in the top bit only, and in the low bit only. */
    static const char pairs[][2] = {{',', ';'},         {'a', (char)0x9E}, {0x7F, (char)0xFF},
                                    {(char)0xFF, 0x7F}, {0x02, 0x03},      {(char)0x80, 0x01}};

    for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        size_t len = lens[li];
        char *want = fp_alloc(len + 1);
        for (size_t gi = 0; gi < sizeof(gaps) / sizeof(gaps[0]); gi++) {
            size_t gap = gaps[gi];
            for (size_t pi = 0; pi < sizeof(pairs) / sizeof(pairs[0]); pi++) {
                char from = pairs[pi][0];
                char to = pairs[pi][1];
                /* Background bytes one bit away from `from`, so a sloppy mask would hit them. */
                char near = (char)(from ^ 0x40);
                ztr s;
                ASSERT_EQ(ZTR_OK, ztr_with_cap(&s, len));
                for (size_t i = 0; i < len; i++) {
                    char c = (i % gap == gap - 1) ? from : (i % 5 == 0 ? near : to);
                    ASSERT_EQ(ZTR_OK, ztr_append_byte(&s, c));
                    want[i] = (c == from) ? to : c;
                }
                const char needle[2] = {from, '\0'};
                const char rep[2] = {to, '\0'};
                ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, needle, rep));
                ASSERT_EQ(len, ztr_len(&s));
                ASSERT_EQ(0, memcmp(want, ztr_cstr(&s), len));
                ASSERT_EQ('\0', ztr_cstr(&s)[len]);
                ztr_free(&s);
            }
        }
        free(want);
    }
    PASS();
}

TEST fastpaths_replace_all_arguments_inside_the_string(void) {
    /* A needle or replacement that points into s cannot be rewritten in place; the
       result must still match the reference. */
    static const char *const texts[] = {"ab,ab,ab,ab", "aXbXcXdXeXfXgXhXiXjXkXlXmXnXoXpXqXrXsXtX",
                                        "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"};
    for (size_t ti = 0; ti < sizeof(texts) / sizeof(texts[0]); ti++) {
        const char *text = texts[ti];
        size_t hl = strlen(text);
        for (size_t off = 0; off < hl; off++) {
            size_t tail = hl - off;
            char *want = fp_alloc(hl + hl * tail + 1);
            ztr s;

            /* The tail of s as the needle: every occurrence of that tail is deleted. */
            ASSERT_EQ(ZTR_OK, ztr_from(&s, text));
            size_t wl = fp_ref_replace(want, text, hl, text + off, tail, "", 0);
            ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, ztr_cstr(&s) + off, ""));
            ASSERT_EQ(wl, ztr_len(&s));
            ASSERT_EQ(0, memcmp(want, ztr_cstr(&s), wl));
            ASSERT_EQ('\0', ztr_cstr(&s)[wl]);
            ztr_free(&s);

            /* The tail of s as the replacement for every "X". */
            ASSERT_EQ(ZTR_OK, ztr_from(&s, text));
            wl = fp_ref_replace(want, text, hl, "X", 1, text + off, tail);
            ASSERT_EQ(ZTR_OK, ztr_replace_all(&s, "X", ztr_cstr(&s) + off));
            ASSERT_EQ(wl, ztr_len(&s));
            ASSERT_EQ(0, memcmp(want, ztr_cstr(&s), wl));
            ASSERT_EQ('\0', ztr_cstr(&s)[wl]);
            ztr_free(&s);

            free(want);
        }
    }

    /* With an embedded NUL the argument can sit in the middle of s, with matches on
       both sides of it. An in-place rewrite would shift later bytes over the argument
       while it is still needed. */
    static const struct {
        const char *text; /* contains one embedded NUL */
        size_t len;
        size_t arg_off; /* the C string at this offset ends at the embedded NUL */
        bool arg_is_needle;
        const char *other; /* the replacement, or the needle */
    } mid[] = {
        {"ab-ab\0-----ab--ab--", 19, 3, true, "Z"}, /* "ab" -> "Z", needle inside s */
        {"XX-r\0---XX-XX", 13, 3, false, "XX"},     /* "XX" -> "r", replacement inside s */
        {"ab-ab\0-----ab--ab--", 19, 3, true, ""},  /* delete, needle inside s */
    };
    for (size_t mi = 0; mi < sizeof(mid) / sizeof(mid[0]); mi++) {
        size_t hl = mid[mi].len;
        const char *text = mid[mi].text;
        size_t arg_len = strlen(text + mid[mi].arg_off);
        size_t other_len = strlen(mid[mi].other);
        char want[64];
        size_t wl = mid[mi].arg_is_needle ? fp_ref_replace(want, text, hl, text + mid[mi].arg_off,
                                                           arg_len, mid[mi].other, other_len)
                                          : fp_ref_replace(want, text, hl, mid[mi].other, other_len,
                                                           text + mid[mi].arg_off, arg_len);
        ztr s;
        ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, text, hl));
        const char *inside = ztr_cstr(&s) + mid[mi].arg_off;
        ASSERT_EQ(ZTR_OK, mid[mi].arg_is_needle ? ztr_replace_all(&s, inside, mid[mi].other)
                                                : ztr_replace_all(&s, mid[mi].other, inside));
        ASSERT_EQ(wl, ztr_len(&s));
        ASSERT_EQ(0, memcmp(want, ztr_cstr(&s), wl));
        ASSERT_EQ('\0', ztr_cstr(&s)[wl]);
        ztr_free(&s);
    }
    PASS();
}

/* ---- ztr_substr ---- */

TEST fastpaths_substr_in_place_and_copy_match_reference(void) {
    static const size_t lens[] = {0, 5, 15, 16, 40};

    for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
        size_t len = lens[li];
        const size_t positions[] = {0, 1, len / 2, len, len + 3};
        const size_t counts[] = {0, 1, 3, len, SIZE_MAX};

        for (size_t pi = 0; pi < sizeof(positions) / sizeof(positions[0]); pi++) {
            for (size_t ki = 0; ki < sizeof(counts) / sizeof(counts[0]); ki++) {
                size_t pos = positions[pi];
                size_t count = counts[ki];
                size_t p = pos > len ? len : pos;
                size_t c = count > len - p ? len - p : count;

                ztr s;
                ztr out;
                ASSERT_EQ(ZTR_OK, ztr_from_buf(&s, fp_text, len));
                ASSERT_EQ(ZTR_OK, ztr_substr(&out, &s, pos, count));
                ASSERT_EQ(c, ztr_len(&out));
                ASSERT_EQ(0, memcmp(fp_text + p, ztr_cstr(&out), c));
                ASSERT_EQ('\0', ztr_cstr(&out)[c]);
                ASSERT_EQ(len, ztr_len(&s)); /* the source is untouched */
                ASSERT_EQ(0, memcmp(fp_text, ztr_cstr(&s), len));

                size_t cap = ztr_capacity(&s);
                ASSERT_EQ(ZTR_OK, ztr_substr(&s, &s, pos, count));
                ASSERT_EQ(c, ztr_len(&s));
                ASSERT_EQ(0, memcmp(fp_text + p, ztr_cstr(&s), c));
                ASSERT_EQ('\0', ztr_cstr(&s)[c]);
                ASSERT_EQ(cap, ztr_capacity(&s)); /* in place: nothing reallocated */

                ztr_free(&out);
                ztr_free(&s);
            }
        }
    }
    PASS();
}

/* ---- Split and join ---- */

TEST fastpaths_split_alloc_matches_reference(void) {
    static const struct {
        const char *text;
        const char *delim;
    } cases[] = {{"", ","},       {"a", ","},        {",", ","},          {"a,b", ","},
                 {",a,,b,", ","}, {"a--b--c", "--"}, {"---", "--"},       {"abc", ""},
                 {"", ""},        {"aaaa", "aa"},    {"x,y,z,w,v,u", ","}};

    for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
        for (size_t max_parts = 0; max_parts <= 7; max_parts++) {
            const char *text = cases[ci].text;
            const char *delim = cases[ci].delim;
            size_t tl = strlen(text);
            size_t dl = strlen(delim);

            /* Reference: split left to right; part number max_parts takes the rest. */
            const char *want_ptr[16];
            size_t want_len[16];
            size_t want_n = 0;
            size_t pos = 0;
            for (;;) {
                bool last = dl == 0 || (max_parts > 0 && want_n + 1 == max_parts);
                size_t hit = last ? ZTR_NPOS : ref_find(text, tl, delim, dl, pos);
                want_ptr[want_n] = text + pos;
                if (hit == ZTR_NPOS) {
                    want_len[want_n++] = tl - pos;
                    break;
                }
                want_len[want_n++] = hit - pos;
                pos = hit + dl;
            }

            ztr s;
            ztr *parts = NULL;
            size_t count = 0;
            ASSERT_EQ(ZTR_OK, ztr_from(&s, text));
            ASSERT_EQ(ZTR_OK, ztr_split_alloc(&s, delim, &parts, &count, max_parts));
            ASSERT_EQ(want_n, count);
            for (size_t i = 0; i < count; i++) {
                ASSERT_EQ(want_len[i], ztr_len(&parts[i]));
                ASSERT_EQ(0, memcmp(want_ptr[i], ztr_cstr(&parts[i]), want_len[i]));
            }
            ztr_split_free(parts, count);
            ztr_free(&s);
        }
    }
    PASS();
}

#define FP_JOIN_MAX 70u

static size_t fp_ref_join(char *out, const char *const *parts, size_t count, const char *sep) {
    size_t n = 0;
    size_t sl = sep ? strlen(sep) : 0;
    for (size_t i = 0; i < count; i++) {
        if (parts[i]) {
            size_t pl = strlen(parts[i]);
            memcpy(out + n, parts[i], pl);
            n += pl;
        }
        if (i + 1 < count && sl > 0) {
            memcpy(out + n, sep, sl);
            n += sl;
        }
    }
    return n;
}

TEST fastpaths_join_more_parts_than_the_length_cache(void) {
    static const size_t counts[] = {0, 1, 2, 31, 32, 33, FP_JOIN_MAX};
    static const char *const seps[] = {NULL, "", ",", "--"};
    static char text[FP_JOIN_MAX][32];
    const char *all[FP_JOIN_MAX];       /* every part present */
    const char *with_null[FP_JOIN_MAX]; /* every seventh part is NULL */
    ztr zparts[FP_JOIN_MAX];
    char want[FP_JOIN_MAX * 34 + 1];

    for (size_t i = 0; i < FP_JOIN_MAX; i++) {
        /* Lengths 0..3, and every fifth part long enough to live on the heap. */
        size_t plen = (i % 5 == 4) ? 30 : i % 4;
        memset(text[i], (char)('a' + (char)(i % 26)), plen);
        text[i][plen] = '\0';
        all[i] = text[i];
        with_null[i] = (i % 7 == 3) ? NULL : text[i];
        ASSERT_EQ(ZTR_OK, ztr_from(&zparts[i], text[i]));
    }

    for (size_t ci = 0; ci < sizeof(counts) / sizeof(counts[0]); ci++) {
        for (size_t si = 0; si < sizeof(seps) / sizeof(seps[0]); si++) {
            size_t count = counts[ci];
            const char *sep = seps[si];
            ztr out;

            size_t wl = fp_ref_join(want, with_null, count, sep);
            ASSERT_EQ(ZTR_OK, ztr_join_cstr(&out, with_null, count, sep));
            ASSERT_EQ(wl, ztr_len(&out));
            ASSERT_EQ(0, memcmp(want, ztr_cstr(&out), wl));
            ASSERT_EQ('\0', ztr_cstr(&out)[wl]);
            ztr_free(&out);

            wl = fp_ref_join(want, all, count, sep);
            ASSERT_EQ(ZTR_OK, ztr_join(&out, zparts, count, sep));
            ASSERT_EQ(wl, ztr_len(&out));
            ASSERT_EQ(0, memcmp(want, ztr_cstr(&out), wl));
            ASSERT_EQ('\0', ztr_cstr(&out)[wl]);
            ztr_free(&out);
        }
    }

    for (size_t i = 0; i < FP_JOIN_MAX; i++) {
        ztr_free(&zparts[i]);
    }
    PASS();
}

SUITE(fastpaths) {
    RUN_TEST(fastpaths_small_copies_every_length);
    RUN_TEST(fastpaths_append_own_bytes_within_capacity);
    RUN_TEST(fastpaths_assign_buf_reuses_capacity);
    RUN_TEST(fastpaths_equality_every_length_and_position);
    RUN_TEST(fastpaths_eq_ascii_nocase_every_byte_pair);
    RUN_TEST(fastpaths_eq_ascii_nocase_every_length_and_position);
    RUN_TEST(fastpaths_case_conversion_every_byte_value);
    RUN_TEST(fastpaths_is_ascii_every_length_and_position);
    RUN_TEST(fastpaths_utf8_ascii_runs_around_multibyte);
    RUN_TEST(fastpaths_utf8_random_matches_reference);
    RUN_TEST(fastpaths_search_matches_reference);
    RUN_TEST(fastpaths_search_long_and_periodic_needles);
    RUN_TEST(fastpaths_search_pathological_inputs_stay_correct);
    RUN_TEST(fastpaths_find_byte_every_length_and_position);
    RUN_TEST(fastpaths_split_fields_of_every_width);
    RUN_TEST(fastpaths_count_single_byte_dense_and_sparse);
    RUN_TEST(fastpaths_replace_all_more_matches_than_the_memo);
    RUN_TEST(fastpaths_replace_all_in_place_matches_reference);
    RUN_TEST(fastpaths_replace_all_single_byte_translation);
    RUN_TEST(fastpaths_replace_all_arguments_inside_the_string);
    RUN_TEST(fastpaths_substr_in_place_and_copy_match_reference);
    RUN_TEST(fastpaths_split_alloc_matches_reference);
    RUN_TEST(fastpaths_join_more_parts_than_the_length_cache);
}
