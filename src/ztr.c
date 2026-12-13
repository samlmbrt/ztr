/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Samuel Lambert */

#include "ztr.h"

#include <stdlib.h>
#include <string.h>

#ifndef ZTR_NO_FMT
#include <stdarg.h>
#include <stdio.h>
#endif

/* A growth ratio below 1 makes the growth term wrap, so every reallocation asks
   for ZTR_MAX_LEN bytes and fails; a zero denominator divides by zero. */
_Static_assert((ZTR_GROWTH_DEN) > 0 && (ZTR_GROWTH_NUM) >= (ZTR_GROWTH_DEN),
               "ZTR_GROWTH_NUM / ZTR_GROWTH_DEN must be a ratio >= 1");

/* ---- Internal helpers ---- */

#if defined(__GNUC__) || defined(__clang__)
#define ZTR_P_LIKELY(x) __builtin_expect(!!(x), 1)
#define ZTR_P_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define ZTR_P_COLD __attribute__((cold, noinline))
#define ZTR_P_NOINLINE __attribute__((noinline))
#else
#define ZTR_P_LIKELY(x) (x)
#define ZTR_P_UNLIKELY(x) (x)
#define ZTR_P_COLD
#define ZTR_P_NOINLINE
#endif

static inline void ztr_p_set_len_sso(ztr *s, size_t len) {
    s->len = len; /* High bit clear = SSO mode. */
}

static inline void ztr_p_set_len_heap(ztr *s, size_t len) { s->len = len | ZTR_HEAP_BIT; }

/* Set the length without changing the storage mode (keeps the discriminator bit). */
static inline void ztr_p_set_len(ztr *s, size_t len) {
    ZTR_P_ASSERT(len <= ztr_capacity(s));
    s->len = (s->len & ZTR_HEAP_BIT) | len;
}

/* Grow the length by n without changing the storage mode. The caller guarantees the
   new length does not exceed the capacity, so it cannot carry into the discriminator
   bit. */
static inline void ztr_p_add_len(ztr *s, size_t n) {
    ZTR_P_ASSERT(n <= ztr_capacity(s) - ztr_len(s));
    s->len += n;
}

/* Structural invariants of an initialized ztr. */
static inline void ztr_p_check_struct(const ztr *s) {
    ZTR_P_ASSERT(s != NULL);
    ZTR_P_ASSERT(ztr_len(s) <= ztr_capacity(s));
    ZTR_P_ASSERT(!ztr_p_is_heap(s) || (s->heap.data != NULL && s->heap.cap <= ZTR_MAX_LEN));
    (void)s;
}

/* Structural invariants plus the null terminator. ztr_set_len and ztr_free use
   ztr_p_check_struct instead: in the ztr_data_mut workflow the caller may have
   overwritten the old terminator, and ztr_set_len is what restores it. */
static inline void ztr_p_check(const ztr *s) {
    ztr_p_check_struct(s);
    ZTR_P_ASSERT(ztr_cstr(s)[ztr_len(s)] == '\0');
}

/* A NULL C-string argument is treated as the empty string. */
static inline const char *ztr_p_str(const char *cstr) { return cstr ? cstr : ""; }

static inline char *ztr_p_buf(ztr *s) { return ztr_p_is_heap(s) ? s->heap.data : s->sso; }

/* True if p points into s's current buffer, terminator slot included. Used to
   detect self-referential arguments before the buffer may move. The addresses
   are compared as integers because a relational comparison of pointers into
   different objects is undefined behaviour in ISO C. */
static inline bool ztr_p_aliases(const ztr *s, const char *p) {
    uintptr_t base = (uintptr_t)ztr_cstr(s);
    uintptr_t addr = (uintptr_t)p;
    return addr >= base && addr - base <= ztr_capacity(s);
}

/* ---- SWAR helpers ----
   All word loads go through memcpy (no alignment assumption, no strict-aliasing
   violation) and never touch a byte outside the caller's [p, p + 8) range. The
   helpers below only use per-byte arithmetic that cannot carry between bytes, or
   only test "is any byte ...", so they are independent of endianness. */

#define ZTR_P_ONES UINT64_C(0x0101010101010101)
#define ZTR_P_HIGHS UINT64_C(0x8080808080808080)
#define ZTR_P_LOW7 UINT64_C(0x7f7f7f7f7f7f7f7f)

static inline uint64_t ztr_p_load64(const unsigned char *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint32_t ztr_p_load32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint16_t ztr_p_load16(const unsigned char *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* 0x80 in every byte of x that is zero, 0 in every other byte. Exact for each byte:
   no carry crosses a byte boundary and nothing wraps around. */
static inline uint64_t ztr_p_zero_bytes(uint64_t x) {
    return ~(((x & ZTR_P_LOW7) + ZTR_P_LOW7) | x) & ZTR_P_HIGHS;
}

/* Copy n <= 16 bytes without calling memcpy/memmove. Each branch loads everything
   before storing anything, so overlapping src/dst are fine (memmove semantics), and
   no byte outside [src, src + n) / [dst, dst + n) is touched. */
static inline void ztr_p_copy_small(char *dst, const char *src, size_t n) {
    if (n >= 8) {
        uint64_t a;
        uint64_t b;
        memcpy(&a, src, 8);
        memcpy(&b, src + n - 8, 8);
        memcpy(dst, &a, 8);
        memcpy(dst + n - 8, &b, 8);
    } else if (n >= 4) {
        uint32_t a;
        uint32_t b;
        memcpy(&a, src, 4);
        memcpy(&b, src + n - 4, 4);
        memcpy(dst, &a, 4);
        memcpy(dst + n - 4, &b, 4);
    } else if (n >= 2) {
        uint16_t a;
        uint16_t b;
        memcpy(&a, src, 2);
        memcpy(&b, src + n - 2, 2);
        memcpy(dst, &a, 2);
        memcpy(dst + n - 2, &b, 2);
    } else if (n == 1) {
        dst[0] = src[0];
    }
}

/* Fold ASCII 'A'..'Z' to lowercase in all 8 bytes of w; other bytes unchanged. */
static inline uint64_t ztr_p_lower64(uint64_t w) {
    uint64_t low = w & ZTR_P_LOW7;
    uint64_t ge_a = low + (uint64_t)(0x80 - 'A') * ZTR_P_ONES; /* bit 7 set iff low >= 'A' */
    uint64_t gt_z = low + (uint64_t)(0x7F - 'Z') * ZTR_P_ONES; /* bit 7 set iff low >  'Z' */
    uint64_t is_upper = ge_a & ~gt_z & ~w & ZTR_P_HIGHS;
    return w | (is_upper >> 2);
}

static inline bool ztr_p_eq_nocase64(uint64_t a, uint64_t b) {
    return a == b || ztr_p_lower64(a) == ztr_p_lower64(b);
}

static bool ztr_p_eq_ascii_nocase_buf(const unsigned char *a, const unsigned char *b, size_t len) {
    size_t i = 0;
    /* Four words per step, one branch: the differences are OR-ed together. */
    for (; i + 32 <= len; i += 32) {
        uint64_t diff = 0;
        for (size_t j = 0; j < 32; j += 8) {
            diff |= ztr_p_lower64(ztr_p_load64(a + i + j)) ^ ztr_p_lower64(ztr_p_load64(b + i + j));
        }
        if (diff) {
            return false;
        }
    }
    for (; i + 8 <= len; i += 8) {
        if (!ztr_p_eq_nocase64(ztr_p_load64(a + i), ztr_p_load64(b + i))) {
            return false;
        }
    }
    if (i == len) {
        return true;
    }
    if (len >= 8) {
        /* Overlapping final word: re-checks a few bytes instead of looping bytewise. */
        return ztr_p_eq_nocase64(ztr_p_load64(a + len - 8), ztr_p_load64(b + len - 8));
    }
    for (; i < len; i++) {
        unsigned char ac = a[i];
        unsigned char bc = b[i];
        ac = (unsigned char)(ac | (unsigned char)(((unsigned char)(ac - 'A') < 26u) << 5));
        bc = (unsigned char)(bc | (unsigned char)(((unsigned char)(bc - 'A') < 26u) << 5));
        if (ac != bc) {
            return false;
        }
    }
    return true;
}

/* ---- Substring search ----

   Stage 1  memchr on the first needle byte, then verify. This is the fast path: the
            platform memchr skips non-matching regions at SIMD speed.
   Stage 2  If false candidates arrive faster than the skipping pays for (see the work
            budget below), sample the upcoming haystack, pick the needle byte that is
            rarest there and memchr on that byte instead.
   Stage 3  If that is not selective either, fall back to Two-Way (Crochemore & Perrin,
            1991): O(n + m) time, O(1) extra space, no prefilter.

   Work budget: every false candidate costs ZTR_P_SEARCH_CAND (plus the needle length
   when a long memcmp was needed) and every byte skipped by memchr earns one unit, up
   to ZTR_P_SEARCH_CAP. A stage is abandoned when the budget is exhausted, so the
   verification work of stages 1 and 2 is bounded by a constant plus the number of
   haystack bytes scanned: the whole search is linear in the worst case. */

/* Inline SWAR probe length in front of memchr (0 disables it). */
#ifndef ZTR_P_PROBE_BYTES
#if (defined(__GNUC__) || defined(__clang__)) && defined(__BYTE_ORDER__) &&                        \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define ZTR_P_PROBE_BYTES 32
#else
#define ZTR_P_PROBE_BYTES 0
#endif
#endif

/* Overridable so tests can force the later stages (a budget of 0 abandons a stage at
   its first false candidate). */
#ifndef ZTR_P_SEARCH_SLACK
#define ZTR_P_SEARCH_SLACK 256u
#endif
#ifndef ZTR_P_SEARCH_CAND
#define ZTR_P_SEARCH_CAND 16u
#endif
#ifndef ZTR_P_SEARCH_CAP
#define ZTR_P_SEARCH_CAP 4096u
#endif

/* a[0, n) == b[0, n)? Inline for n <= 16 (two overlapping loads), memcmp beyond. */
static inline bool ztr_p_bytes_eq(const unsigned char *a, const unsigned char *b, size_t n) {
    if (n > 16) {
        return memcmp(a, b, n) == 0;
    }
    if (n >= 8) {
        return ztr_p_load64(a) == ztr_p_load64(b) &&
               ztr_p_load64(a + n - 8) == ztr_p_load64(b + n - 8);
    }
    if (n >= 4) {
        return ztr_p_load32(a) == ztr_p_load32(b) &&
               ztr_p_load32(a + n - 4) == ztr_p_load32(b + n - 4);
    }
    if (n >= 2) {
        return ztr_p_load16(a) == ztr_p_load16(b) &&
               ztr_p_load16(a + n - 2) == ztr_p_load16(b + n - 2);
    }
    return n == 0 || a[0] == b[0];
}

static inline bool ztr_p_mem_eq(const char *a, const char *b, size_t n) {
    return ztr_p_bytes_eq((const unsigned char *)a, (const unsigned char *)b, n);
}

/* Maximal suffix of n[0, l) for the order "<" (rev == false) or ">" (rev == true).
   Returns its start index and stores its period. */
static size_t ztr_p_max_suffix(const unsigned char *n, size_t l, size_t *period, bool rev) {
    size_t ms = 0; /* start of the best suffix found so far */
    size_t j = 0;  /* the candidate suffix starts at j + 1 */
    size_t k = 1;
    size_t p = 1;
    while (j + k < l) {
        unsigned char a = n[j + k];      /* candidate */
        unsigned char b = n[ms + k - 1]; /* best so far */
        if (a == b) {
            if (k == p) {
                j += p;
                k = 1;
            } else {
                k++;
            }
        } else if (rev ? (a > b) : (a < b)) {
            j += k;
            k = 1;
            p = j + 1 - ms;
        } else {
            ms = j + 1;
            j++;
            k = 1;
            p = 1;
        }
    }
    *period = p;
    return ms;
}

/* Two-Way string matching. Requires 2 <= l <= hl. Returns the first match, or the
   last one if want_last is set (used by the reverse search fallback). */
static const unsigned char *ztr_p_twoway(const unsigned char *h, size_t hl, const unsigned char *n,
                                         size_t l, bool want_last) {
    size_t p1;
    size_t p2;
    size_t s1 = ztr_p_max_suffix(n, l, &p1, false);
    size_t s2 = ztr_p_max_suffix(n, l, &p2, true);
    size_t ms = s1 > s2 ? s1 : s2; /* critical factorization: n = n[0, ms) n[ms, l) */
    size_t p = s1 > s2 ? p1 : p2;
    const unsigned char *best = NULL;
    size_t last = hl - l;
    size_t pos = 0;

    if (p <= l - ms && memcmp(n, n + p, ms) == 0) {
        /* Periodic needle: remember how much of the prefix is already known to match. */
        size_t mem = 0;
        while (pos <= last) {
            size_t i = ms > mem ? ms : mem;
            while (i < l && n[i] == h[pos + i]) {
                i++;
            }
            if (i < l) {
                pos += i - ms + 1;
                mem = 0;
                continue;
            }
            i = ms;
            while (i > mem && n[i - 1] == h[pos + i - 1]) {
                i--;
            }
            if (i <= mem) {
                if (!want_last) {
                    return h + pos;
                }
                best = h + pos;
            }
            pos += p;
            mem = l - p;
        }
    } else {
        p = (ms > l - ms ? ms : l - ms) + 1;
        while (pos <= last) {
            size_t i = ms;
            while (i < l && n[i] == h[pos + i]) {
                i++;
            }
            if (i < l) {
                pos += i - ms + 1;
                continue;
            }
            i = ms;
            while (i > 0 && n[i - 1] == h[pos + i - 1]) {
                i--;
            }
            if (i == 0) {
                if (!want_last) {
                    return h + pos;
                }
                best = h + pos;
            }
            pos += p;
        }
    }
    return best;
}

/* Stages 2 and 3. p is the first match start not yet ruled out; end is one past the
   last valid match start (p < end). */
static ZTR_P_COLD const void *ztr_p_memmem_slow(const unsigned char *p, const unsigned char *end,
                                                const unsigned char *n, size_t nl) {
    size_t rem = (size_t)(end - p) + nl - 1; /* haystack bytes from p to the end */

    /* Histogram of the next (at most) 255 haystack bytes; 255 so a count fits a byte. */
    unsigned char freq[256];
    size_t sample = rem < 255 ? rem : 255;
    memset(freq, 0, sizeof(freq));
    for (size_t i = 0; i < sample; i++) {
        freq[p[i]]++;
    }

    size_t klim = nl < 256 ? nl : 256;
    size_t k = 0;
    for (size_t i = 1; i < klim; i++) {
        if (freq[n[i]] < freq[n[k]]) {
            k = i;
        }
    }

    if ((size_t)freq[n[k]] * ZTR_P_SEARCH_CAND <= sample) {
        unsigned char probe = n[k];
        unsigned char first = n[0];
        unsigned char last = n[nl - 1];
        const unsigned char *q = p + k;      /* scan position of the probe byte */
        const unsigned char *qend = end + k; /* one past its last valid position */
        size_t credit = ZTR_P_SEARCH_SLACK;
        for (;;) {
            const unsigned char *c = (const unsigned char *)memchr(q, probe, (size_t)(qend - q));
            if (!c) {
                return NULL;
            }
            const unsigned char *cand = c - k;
            size_t cost = ZTR_P_SEARCH_CAND;
            if (cand[0] == first && cand[nl - 1] == last) {
                if (ztr_p_bytes_eq(cand + 1, n + 1, nl - 2)) {
                    return cand;
                }
                if (nl - 2 > 16) {
                    cost += nl;
                }
            }
            credit += (size_t)(c - q);
            if (credit > ZTR_P_SEARCH_CAP) {
                credit = ZTR_P_SEARCH_CAP;
            }
            q = c + 1;
            if (q >= qend) {
                return NULL;
            }
            if (credit < cost) {
                break;
            }
            credit -= cost;
        }
        p = q - k; /* every start before this has been ruled out */
        rem = (size_t)(end - p) + nl - 1;
    }

    return ztr_p_twoway(p, rem, n, nl, false);
}

/* First occurrence of c in p[0, n), or NULL. */
static inline const unsigned char *ztr_p_find_byte(const unsigned char *p, size_t n,
                                                   unsigned char c) {
#if ZTR_P_PROBE_BYTES > 0
    /* Delimiter-to-delimiter distances are usually short and a libc memchr call has a
       fixed cost of several nanoseconds, so look at the first words inline. Needs a
       count-trailing-zeros builtin and a little-endian target to turn the SWAR mask
       into a position; everywhere else this block is compiled out. */
    if (n >= ZTR_P_PROBE_BYTES) {
        uint64_t pat = ZTR_P_ONES * c;
        for (size_t i = 0; i < ZTR_P_PROBE_BYTES; i += 8) {
            uint64_t m = ztr_p_zero_bytes(ztr_p_load64(p + i) ^ pat);
            if (m) {
                /* Lowest set bit = first matching byte (little-endian). */
                return p + i + ((unsigned)__builtin_ctzll(m) >> 3);
            }
        }
        p += ZTR_P_PROBE_BYTES;
        n -= ZTR_P_PROBE_BYTES;
        if (n == 0) {
            return NULL;
        }
    }
#endif
    return (const unsigned char *)memchr(p, c, n);
}

/* Multi-byte needle (2 <= needlelen <= haystacklen). The last needle byte is checked
   before the rest, which rejects most false candidates without a compare call. */
static const void *ztr_p_memmem_multi(const unsigned char *h, size_t haystacklen,
                                      const unsigned char *n, size_t needlelen) {
    const unsigned char *end = h + (haystacklen - needlelen) + 1; /* one past last start */
    unsigned char first = n[0];
    unsigned char last = n[needlelen - 1];
    size_t mid = needlelen - 2;
    size_t credit = ZTR_P_SEARCH_SLACK;

    for (;;) {
        const unsigned char *c = ztr_p_find_byte(h, (size_t)(end - h), first);
        if (!c) {
            return NULL;
        }
        size_t cost = ZTR_P_SEARCH_CAND;
        if (c[needlelen - 1] == last) { /* in bounds: c < end */
            if (ztr_p_bytes_eq(c + 1, n + 1, mid)) {
                return c;
            }
            if (mid > 16) {
                cost += needlelen;
            }
        }
        credit += (size_t)(c - h);
        if (credit > ZTR_P_SEARCH_CAP) {
            credit = ZTR_P_SEARCH_CAP;
        }
        h = c + 1;
        if (h >= end) {
            return NULL;
        }
        if (ZTR_P_UNLIKELY(credit < cost)) {
            return ztr_p_memmem_slow(h, end, n, needlelen);
        }
        credit -= cost;
    }
}

/* Find needle in haystack. Returns NULL if not found. The trivial cases and the
   single-byte needle are inlined into every caller; real substring search is shared. */
static inline const void *ztr_p_memmem(const void *haystack, size_t haystacklen, const void *needle,
                                       size_t needlelen) {
    if (needlelen == 0) {
        return haystack;
    }
    if (needlelen > haystacklen) {
        return NULL;
    }
    if (needlelen == 1) {
        return ztr_p_find_byte((const unsigned char *)haystack, haystacklen,
                               *(const unsigned char *)needle);
    }
    return ztr_p_memmem_multi((const unsigned char *)haystack, haystacklen,
                              (const unsigned char *)needle, needlelen);
}

/* Ensure capacity for at least new_cap bytes of content. May transition SSO → heap.
   On failure, s is unmodified. */
static ztr_err ztr_p_grow(ztr *s, size_t new_cap) {
    ztr_p_check_struct(s);
    size_t cur_cap = ztr_capacity(s);
    if (new_cap <= cur_cap) {
        return ZTR_OK;
    }

    /* Overflow check: need new_cap + 1 for null terminator. */
    if (new_cap > ZTR_MAX_LEN) {
        return ZTR_ERR_OVERFLOW;
    }

    /* Apply growth factor. */
    size_t grown = cur_cap + cur_cap * (ZTR_GROWTH_NUM - ZTR_GROWTH_DEN) / ZTR_GROWTH_DEN;
    if (grown < new_cap) {
        grown = new_cap;
    }
    if (grown < ZTR_MIN_HEAP_CAP) {
        grown = ZTR_MIN_HEAP_CAP;
    }
    if (grown > ZTR_MAX_LEN) {
        grown = ZTR_MAX_LEN;
    }

    size_t alloc_size = grown + 1; /* +1 for null terminator */

    if (ztr_p_is_heap(s)) {
        char *new_data = (char *)ZTR_REALLOC(s->heap.data, alloc_size);
        if (!new_data) {
            return ZTR_ERR_ALLOC;
        }
        s->heap.data = new_data;
        s->heap.cap = grown;
    } else {
        /* SSO → heap transition. */
        char *new_data = (char *)ZTR_MALLOC(alloc_size);
        if (!new_data) {
            return ZTR_ERR_ALLOC;
        }
        size_t cur_len = ztr_len(s);
        memcpy(new_data, s->sso, cur_len + 1); /* Copy content + null terminator. */
        s->heap.data = new_data;
        s->heap.cap = grown;
        ztr_p_set_len_heap(s, cur_len);
    }

    return ZTR_OK;
}

static inline bool ztr_p_is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* Shared buffer-level helpers used by both ztr and ztr_view functions. */

static bool ztr_p_is_ascii_buf(const unsigned char *data, size_t len) {
    size_t i = 0;

    /* 256-byte blocks: branch-free OR-reduction (auto-vectorizes), with one early-exit
       test per block so a non-ASCII byte near the front stops the scan. */
    for (; i + 256 <= len; i += 256) {
        uint64_t acc = 0;
        for (size_t j = 0; j < 256; j += 8) {
            acc |= ztr_p_load64(data + i + j);
        }
        if (acc & ZTR_P_HIGHS) {
            return false;
        }
    }

    uint64_t acc = 0;
    for (; i + 8 <= len; i += 8) {
        acc |= ztr_p_load64(data + i);
    }
    if (i < len) {
        if (len >= 8) {
            acc |= ztr_p_load64(data + len - 8); /* overlapping final word */
        } else {
            for (; i < len; i++) {
                acc |= data[i];
            }
        }
    }
    return (acc & ZTR_P_HIGHS) == 0;
}

/* Validate UTF-8 (Unicode Table 3-7, "Well-Formed UTF-8 Byte Sequences"): rejects
   overlong forms, surrogates, code points above U+10FFFF and truncated sequences.
   On success, *cont_out (if non-NULL) receives the number of continuation bytes, so
   the code point count is len - *cont_out. */
static bool ztr_p_utf8_scan(const unsigned char *d, size_t len, size_t *cont_out) {
    size_t i = 0;
    size_t cont = 0;

    while (i < len) {
        if (i + 8 <= len) {
            if (!(ztr_p_load64(d + i) & ZTR_P_HIGHS)) {
                i += 8;
                /* Two clean words in a row: assume a long ASCII run and test 64 bytes
                   at a time. (Entering this loop after a single clean word wastes
                   loads on every ASCII word of mixed text.) */
                if (i + 8 <= len && !(ztr_p_load64(d + i) & ZTR_P_HIGHS)) {
                    i += 8;
                    while (i + 64 <= len) {
                        uint64_t acc = 0;
                        for (size_t j = 0; j < 64; j += 8) {
                            acc |= ztr_p_load64(d + i + j);
                        }
                        if (acc & ZTR_P_HIGHS) {
                            break;
                        }
                        i += 64;
                    }
                }
                continue;
            }
            /* A byte >= 0x80 exists in d[i, i + 8), so this loop is bounded. */
            while (d[i] < 0x80) {
                i++;
            }
        } else if (d[i] < 0x80) {
            i++;
            continue;
        }

        /* d[i] >= 0x80: decode consecutive multi-byte sequences without re-testing
           the 8-byte ASCII window between them. */
        do {
            unsigned char b = d[i];
            size_t rem = len - i;
            if (b < 0xE0) {
                /* 0x80..0xBF: stray continuation. 0xC0, 0xC1: overlong. */
                if (b < 0xC2 || rem < 2 || (d[i + 1] & 0xC0) != 0x80) {
                    return false;
                }
                i += 2;
                cont += 1;
            } else if (b < 0xF0) {
                if (rem < 3) {
                    return false;
                }
                unsigned char b1 = d[i + 1];
                if ((b1 & 0xC0) != 0x80 || (d[i + 2] & 0xC0) != 0x80) {
                    return false;
                }
                if (b == 0xE0 && b1 < 0xA0) { /* overlong */
                    return false;
                }
                if (b == 0xED && b1 >= 0xA0) { /* surrogate U+D800..U+DFFF */
                    return false;
                }
                i += 3;
                cont += 2;
            } else {
                if (b > 0xF4 || rem < 4) { /* 0xF5..0xFF can never appear */
                    return false;
                }
                unsigned char b1 = d[i + 1];
                if ((b1 & 0xC0) != 0x80 || (d[i + 2] & 0xC0) != 0x80 || (d[i + 3] & 0xC0) != 0x80) {
                    return false;
                }
                if (b == 0xF0 && b1 < 0x90) { /* overlong */
                    return false;
                }
                if (b == 0xF4 && b1 >= 0x90) { /* above U+10FFFF */
                    return false;
                }
                i += 4;
                cont += 3;
            }
        } while (i < len && d[i] >= 0x80);
    }

    if (cont_out) {
        *cont_out = cont;
    }
    return true;
}

/* Last occurrence of c in p[0, n), or NULL. Words are only tested for "contains c"
   (exact and endian-neutral); the position inside the hit word is found bytewise.
   (There is no portable memrchr to lean on.) */
static const unsigned char *ztr_p_memrchr(const unsigned char *p, size_t n, unsigned char c) {
    uint64_t pat = ZTR_P_ONES * c;
    while (n >= 32) {
        uint64_t m = ztr_p_zero_bytes(ztr_p_load64(p + n - 8) ^ pat) |
                     ztr_p_zero_bytes(ztr_p_load64(p + n - 16) ^ pat) |
                     ztr_p_zero_bytes(ztr_p_load64(p + n - 24) ^ pat) |
                     ztr_p_zero_bytes(ztr_p_load64(p + n - 32) ^ pat);
        if (m) {
            break;
        }
        n -= 32;
    }
    while (n >= 8) {
        if (ztr_p_zero_bytes(ztr_p_load64(p + n - 8) ^ pat)) {
            break;
        }
        n -= 8;
    }
    while (n > 0) {
        if (p[n - 1] == c) {
            return p + n - 1;
        }
        n--;
    }
    return NULL;
}

/* Shared by ztr_rfind and ztr_view_rfind. */
static size_t ztr_p_rfind_buf(const char *hay, size_t hlen, const char *needle, size_t nlen,
                              size_t start) {
    if (nlen == 0) {
        return (start == ZTR_NPOS || start > hlen) ? hlen : start;
    }
    if (nlen > hlen) {
        return ZTR_NPOS;
    }

    size_t last_possible = hlen - nlen;
    if (start < last_possible) { /* also false for ZTR_NPOS */
        last_possible = start;
    }

    const unsigned char *h = (const unsigned char *)hay;
    const unsigned char *n = (const unsigned char *)needle;
    size_t span = last_possible + 1; /* candidate match starts are h[0, span) */

    if (nlen == 1) {
        const unsigned char *f = ztr_p_memrchr(h, span, n[0]);
        return f ? (size_t)(f - h) : ZTR_NPOS;
    }

    unsigned char first = n[0];
    unsigned char last = n[nlen - 1];
    size_t credit = ZTR_P_SEARCH_SLACK; /* same work budget as the forward search */
    while (span > 0) {
        const unsigned char *f = ztr_p_memrchr(h, span, first);
        if (!f) {
            break;
        }
        size_t cost = ZTR_P_SEARCH_CAND;
        if (f[nlen - 1] == last) { /* in bounds: f - h <= last_possible */
            if (ztr_p_bytes_eq(f + 1, n + 1, nlen - 2)) {
                return (size_t)(f - h);
            }
            if (nlen - 2 > 16) {
                cost += nlen;
            }
        }
        credit += span - (size_t)(f - h) - 1;
        if (credit > ZTR_P_SEARCH_CAP) {
            credit = ZTR_P_SEARCH_CAP;
        }
        span = (size_t)(f - h);
        if (ZTR_P_UNLIKELY(credit < cost)) {
            /* Prefilter is not selective: finish with a linear-time forward scan of the
               remaining candidate range that keeps the last match. */
            if (span == 0) {
                break;
            }
            f = ztr_p_twoway(h, span - 1 + nlen, n, nlen, true);
            return f ? (size_t)(f - h) : ZTR_NPOS;
        }
        credit -= cost;
    }
    return ZTR_NPOS;
}

/* ---- Single-byte counting and translation ----
   memchr skips non-matching bytes at SIMD speed but costs several nanoseconds per call,
   so it only pays while matches are far apart. After a match that came within
   ZTR_P_DENSE_GAP bytes, the next ZTR_P_DENSE_BLOCK bytes are handled by a branch-free
   SWAR loop instead (8 bytes per step in portable C, independent of the compiler's
   vectorizer). Sparse input therefore runs at memchr speed and dense input at SWAR
   speed. */

#define ZTR_P_DENSE_GAP 64u
#define ZTR_P_DENSE_BLOCK 2048u

/* Number of bytes equal to c in p[0, n). */
static size_t ztr_p_count_block(const unsigned char *p, size_t n, unsigned char c) {
    uint64_t pat = ZTR_P_ONES * c;
    size_t total = 0;
    while (n >= 8) {
        /* At most 255 words per round, so the eight per-byte counters in acc (number of
           NON-matching bytes seen in each byte lane) cannot overflow. */
        size_t words = n / 8;
        if (words > 255) {
            words = 255;
        }
        uint64_t acc = 0;
        for (size_t i = 0; i < words; i++) {
            uint64_t x = ztr_p_load64(p + 8 * i) ^ pat;
            /* Bit 7 of every byte: set iff that byte of x is non-zero. No carry crosses
               a byte boundary, so the test is exact for every byte. */
            uint64_t nz = (((x & ZTR_P_LOW7) + ZTR_P_LOW7) | x) & ZTR_P_HIGHS;
            acc += nz >> 7;
        }
        /* Horizontal sum of the eight counters (each <= 255, total <= 2040): pairs of
           bytes into four 16-bit lanes, then lanes 0+1 and 2+3, then both halves. */
        uint64_t pair =
            (acc & UINT64_C(0x00ff00ff00ff00ff)) + ((acc >> 8) & UINT64_C(0x00ff00ff00ff00ff));
        uint64_t quad = pair + (pair >> 16);
        size_t nonmatch = (size_t)((quad + (quad >> 32)) & 0xffffu);
        total += words * 8 - nonmatch;
        p += words * 8;
        n -= words * 8;
    }
    for (size_t i = 0; i < n; i++) {
        total += (p[i] == c);
    }
    return total;
}

static size_t ztr_p_count_byte(const unsigned char *p, size_t n, unsigned char c) {
    if (n <= ZTR_P_DENSE_GAP) {
        return ztr_p_count_block(p, n, c);
    }
    size_t total = 0;
    while (n > 0) {
        const unsigned char *q = (const unsigned char *)memchr(p, c, n);
        if (!q) {
            break;
        }
        size_t skip = (size_t)(q - p) + 1;
        total++;
        p += skip;
        n -= skip;
        if (skip <= ZTR_P_DENSE_GAP) {
            size_t blk = n < ZTR_P_DENSE_BLOCK ? n : ZTR_P_DENSE_BLOCK;
            total += ztr_p_count_block(p, blk, c);
            p += blk;
            n -= blk;
        }
    }
    return total;
}

/* Replace every byte equal to from by to in p[0, n). */
static void ztr_p_translate_block(unsigned char *p, size_t n, unsigned char from,
                                  unsigned char to) {
    uint64_t pf = ZTR_P_ONES * from;
    uint64_t px = ZTR_P_ONES * (unsigned char)(from ^ to);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w = ztr_p_load64(p + i);
        /* 0x80 in every byte equal to from ... */
        uint64_t m = ztr_p_zero_bytes(w ^ pf);
        /* ... widened to 0xFF and used to flip exactly those bytes to `to`. */
        w ^= ((m - (m >> 7)) | m) & px;
        memcpy(p + i, &w, sizeof(w));
    }
    for (; i < n; i++) {
        if (p[i] == from) {
            p[i] = to;
        }
    }
}

static void ztr_p_translate(unsigned char *p, size_t n, unsigned char from, unsigned char to) {
    if (n <= ZTR_P_DENSE_GAP) {
        ztr_p_translate_block(p, n, from, to);
        return;
    }
    while (n > 0) {
        unsigned char *q = (unsigned char *)memchr(p, from, n);
        if (!q) {
            return;
        }
        *q = to;
        size_t skip = (size_t)(q - p) + 1;
        p += skip;
        n -= skip;
        if (skip <= ZTR_P_DENSE_GAP) {
            size_t blk = n < ZTR_P_DENSE_BLOCK ? n : ZTR_P_DENSE_BLOCK;
            ztr_p_translate_block(p, blk, from, to);
            p += blk;
            n -= blk;
        }
    }
}

/* Non-overlapping occurrences, left to right. Shared by ztr_count and ztr_view_count. */
static ZTR_P_NOINLINE size_t ztr_p_count_buf(const char *hay, size_t hlen, const char *needle,
                                             size_t nlen) {
    if (nlen == 0) {
        return 0; /* Spec: empty needle returns 0. */
    }
    if (nlen == 1) {
        return ztr_p_count_byte((const unsigned char *)hay, hlen, (unsigned char)needle[0]);
    }
    size_t total = 0;
    const char *p = hay;
    size_t rem = hlen;
    while (rem >= nlen) {
        const char *found = (const char *)ztr_p_memmem(p, rem, needle, nlen);
        if (!found) {
            break;
        }
        total++;
        rem -= (size_t)(found - p) + nlen;
        p = found + nlen;
    }
    return total;
}

/* ---- Lifecycle ---- */

void ztr_init(ztr *s) {
    ZTR_P_ASSERT(s != NULL);
    memset(s, 0, sizeof(*s));
}

ztr_err ztr_from(ztr *s, const char *cstr) {
    if (!cstr) {
        ztr_init(s);
        return ZTR_OK;
    }
    return ztr_from_buf(s, cstr, strlen(cstr));
}

ztr_err ztr_from_buf(ztr *s, const char *buf, size_t len) {
    /* Initialise first so that *s is a valid empty string on every return path,
       including the error returns: callers routinely ztr_free() after a failure.
       It also provides the null terminator for the SSO case. */
    ztr_init(s);

    if (!buf) {
        if (len == 0) {
            return ZTR_OK;
        }
        return len > ZTR_MAX_LEN ? ZTR_ERR_OVERFLOW : ZTR_ERR_NULL_ARG;
    }

    if (len <= ZTR_SSO_CAP) {
        ztr_p_copy_small(s->sso, buf, len);
        ztr_p_set_len_sso(s, len);
        return ZTR_OK;
    }

    if (len > ZTR_MAX_LEN) {
        return ZTR_ERR_OVERFLOW;
    }

    char *data = (char *)ZTR_MALLOC(len + 1);
    if (!data) {
        return ZTR_ERR_ALLOC;
    }
    memcpy(data, buf, len);
    data[len] = '\0';
    s->heap.data = data;
    s->heap.cap = len;
    ztr_p_set_len_heap(s, len);
    return ZTR_OK;
}

ztr_err ztr_with_cap(ztr *s, size_t cap) {
    ztr_init(s);

    if (cap <= ZTR_SSO_CAP) {
        return ZTR_OK; /* SSO already provides enough capacity. */
    }

    if (cap > ZTR_MAX_LEN) {
        return ZTR_ERR_OVERFLOW;
    }

    char *data = (char *)ZTR_MALLOC(cap + 1);
    if (!data) {
        return ZTR_ERR_ALLOC;
    }
    data[0] = '\0';
    s->heap.data = data;
    s->heap.cap = cap;
    ztr_p_set_len_heap(s, 0);

    return ZTR_OK;
}

ztr_err ztr_clone(ztr *dst, const ztr *src) {
    ZTR_P_ASSERT(dst != NULL);
    ztr_p_check(src);
    if (dst == src) {
        return ZTR_OK;
    }
    return ztr_from_buf(dst, ztr_cstr(src), ztr_len(src));
}

ztr_err ztr_assign(ztr *s, const char *cstr) {
    if (!cstr) {
        ztr_free(s);
        return ZTR_OK;
    }
    return ztr_assign_buf(s, cstr, strlen(cstr));
}

ztr_err ztr_assign_buf(ztr *s, const char *buf, size_t len) {
    ztr_p_check(s);
    if (len > ZTR_MAX_LEN) {
        return ZTR_ERR_OVERFLOW;
    }

    if (!buf) {
        if (len == 0) {
            ztr_free(s); /* Match ztr_assign(s, NULL) behavior: clear the string. */
            return ZTR_OK;
        }
        return ZTR_ERR_NULL_ARG;
    }

    /* If the current buffer has enough capacity, reuse it. This is also the right thing
       when buf points into s's own buffer: the small copy loads every byte before it
       stores any and memmove handles overlap, so the bytes just slide into place. No
       allocation, cannot fail, capacity is kept. */
    size_t cur_cap = ztr_capacity(s);
    if (len <= cur_cap) {
        char *dst = ztr_p_buf(s);
        if (len <= 16) {
            ztr_p_copy_small(dst, buf, len);
        } else {
            memmove(dst, buf, len);
        }
        dst[len] = '\0';
        ztr_p_set_len(s, len);
        return ZTR_OK;
    }

    /* Need more space: build the new string first, then swap. buf may still point into
       s (a self-referential assign that is longer than the capacity cannot happen for a
       valid range, but the old buffer is only released after the copy either way). */
    ztr tmp;
    ztr_err err = ztr_from_buf(&tmp, buf, len);
    if (err) {
        return err;
    }
    ztr_free(s);
    *s = tmp;
    return ZTR_OK;
}

void ztr_move(ztr *dst, ztr *src) {
    ztr_p_check(dst);
    ztr_p_check(src);
    if (dst == src) {
        return;
    }
    ztr_free(dst);
    *dst = *src;
    ztr_init(src);
}

void ztr_free(ztr *s) {
    if (!s) {
        return;
    }
    ztr_p_check_struct(s);
    if (ztr_p_is_heap(s)) {
        ZTR_FREE(s->heap.data);
    }
    memset(s, 0, sizeof(*s));
}

#ifndef ZTR_NO_FMT
/* The formatting functions never write into the destination while the variadic
   arguments are still live: an argument may point into *s (for example
   ztr_append_fmt(&s, "%s", ztr_cstr(&s))), and growing, re-initialising or
   overwriting s underneath vsnprintf leaves it reading freed or half-written
   memory. Short results are formatted once into a stack buffer, longer ones into
   a scratch heap block; either way s is only touched after the last vsnprintf
   has returned. */
#define ZTR_P_FMT_STACK_BUF 256

ztr_err ztr_fmt(ztr *s, const char *fmt, ...) {
    ZTR_P_ASSERT(s != NULL);
    if (!fmt) {
        fmt = ""; /* a NULL C string is the empty string */
    }

    char stack_buf[ZTR_P_FMT_STACK_BUF];
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    va_end(ap);

    if (n < 0) {
        ztr_init(s);
        return ZTR_ERR_OVERFLOW;
    }

    size_t len = (size_t)n;
    if (len < sizeof(stack_buf)) {
        /* Complete in stack_buf; the arguments are no longer needed. */
        return ztr_from_buf(s, stack_buf, len);
    }

    char *data = (char *)ZTR_MALLOC(len + 1);
    if (!data) {
        ztr_init(s);
        return ZTR_ERR_ALLOC;
    }
    va_start(ap, fmt);
    int m = vsnprintf(data, len + 1, fmt, ap);
    va_end(ap);
    if (m < 0) {
        ZTR_FREE(data);
        ztr_init(s);
        return ZTR_ERR_OVERFLOW;
    }
    /* If an argument changed between the two passes, trust what was written:
       the length must never cover bytes vsnprintf did not produce. */
    size_t written = (size_t)m < len ? (size_t)m : len;

    ztr_init(s);
    s->heap.data = data;
    s->heap.cap = len;
    ztr_p_set_len_heap(s, written);
    return ZTR_OK;
}
#endif

/* ---- Comparison ---- */

bool ztr_eq(const ztr *a, const ztr *b) {
    ztr_p_check(a);
    ztr_p_check(b);
    size_t alen = ztr_len(a);
    size_t blen = ztr_len(b);
    if (alen != blen) {
        return false;
    }
    return ztr_p_mem_eq(ztr_cstr(a), ztr_cstr(b), alen);
}

bool ztr_eq_cstr(const ztr *s, const char *cstr) {
    ztr_p_check(s);
    if (!cstr) {
        return ztr_is_empty(s);
    }
    size_t slen = ztr_len(s);
    const char *data = ztr_cstr(s);
    size_t clen = strlen(cstr);
    if (slen != clen) {
        return false;
    }
    return ztr_p_mem_eq(data, cstr, slen);
}

int ztr_cmp(const ztr *a, const ztr *b) {
    ztr_p_check(a);
    ztr_p_check(b);
    size_t alen = ztr_len(a);
    size_t blen = ztr_len(b);
    size_t min_len = alen < blen ? alen : blen;
    int r = memcmp(ztr_cstr(a), ztr_cstr(b), min_len);
    if (r != 0) {
        return r;
    }
    if (alen < blen) {
        return -1;
    }
    if (alen > blen) {
        return 1;
    }
    return 0;
}

int ztr_cmp_cstr(const ztr *s, const char *cstr) {
    ztr_p_check(s);
    if (!cstr) {
        return ztr_is_empty(s) ? 0 : 1;
    }
    const char *sdata = ztr_cstr(s);
    size_t slen = ztr_len(s);
    size_t clen = strlen(cstr);
    size_t min_len = slen < clen ? slen : clen;
    int r = memcmp(sdata, cstr, min_len);
    if (r != 0) {
        return r;
    }
    if (slen < clen) {
        return -1;
    }
    if (slen > clen) {
        return 1;
    }
    return 0;
}

bool ztr_eq_ascii_nocase(const ztr *a, const ztr *b) {
    ztr_p_check(a);
    ztr_p_check(b);
    size_t alen = ztr_len(a);
    size_t blen = ztr_len(b);
    if (alen != blen) {
        return false;
    }
    return ztr_p_eq_ascii_nocase_buf((const unsigned char *)ztr_cstr(a),
                                     (const unsigned char *)ztr_cstr(b), alen);
}

/* ---- Search ---- */

size_t ztr_find(const ztr *s, const char *needle, size_t start) {
    ztr_p_check(s);
    needle = ztr_p_str(needle);
    size_t slen = ztr_len(s);
    size_t nlen = strlen(needle);

    if (nlen == 0) {
        return start <= slen ? start : ZTR_NPOS;
    }
    if (start > slen || nlen > slen - start) {
        return ZTR_NPOS;
    }

    const char *haystack = ztr_cstr(s);
    const char *found = (const char *)ztr_p_memmem(haystack + start, slen - start, needle, nlen);
    if (!found) {
        return ZTR_NPOS;
    }
    return (size_t)(found - haystack);
}

size_t ztr_rfind(const ztr *s, const char *needle, size_t start) {
    ztr_p_check(s);
    needle = ztr_p_str(needle);
    return ztr_p_rfind_buf(ztr_cstr(s), ztr_len(s), needle, strlen(needle), start);
}

bool ztr_contains(const ztr *s, const char *needle) { return ztr_find(s, needle, 0) != ZTR_NPOS; }

bool ztr_starts_with(const ztr *s, const char *prefix) {
    ztr_p_check(s);
    prefix = ztr_p_str(prefix);
    size_t plen = strlen(prefix);
    if (plen == 0) {
        return true;
    }
    size_t slen = ztr_len(s);
    if (plen > slen) {
        return false;
    }
    return ztr_p_mem_eq(ztr_cstr(s), prefix, plen);
}

bool ztr_ends_with(const ztr *s, const char *suffix) {
    ztr_p_check(s);
    suffix = ztr_p_str(suffix);
    size_t xlen = strlen(suffix);
    if (xlen == 0) {
        return true;
    }
    size_t slen = ztr_len(s);
    if (xlen > slen) {
        return false;
    }
    return ztr_p_mem_eq(ztr_cstr(s) + slen - xlen, suffix, xlen);
}

size_t ztr_count(const ztr *s, const char *needle) {
    ztr_p_check(s);
    needle = ztr_p_str(needle);
    return ztr_p_count_buf(ztr_cstr(s), ztr_len(s), needle, strlen(needle));
}

/* ---- Mutation ---- */

/* Slow path of ztr_append_buf: the buffer must grow. Kept out of line so the fast
   path needs no callee-saved registers beyond what the memmove call requires. */
static ZTR_P_COLD ztr_err ztr_p_append_grow(ztr *s, const char *buf, size_t len) {
    size_t cur_len = ztr_len(s);

    /* Overflow check. */
    if (len > ZTR_MAX_LEN - cur_len) {
        return ZTR_ERR_OVERFLOW;
    }

    size_t new_len = cur_len + len;

    /* Handle self-referential input: buf might point into our buffer.
       If grow triggers realloc, buf would dangle. Record the offset instead. */
    bool self_ref = ztr_p_aliases(s, buf);
    size_t self_offset = self_ref ? (size_t)(buf - ztr_cstr(s)) : 0;

    ztr_err err = ztr_p_grow(s, new_len);
    if (err) {
        return err;
    }

    char *dst = ztr_p_buf(s);
    const char *src = self_ref ? dst + self_offset : buf;
    memmove(dst + cur_len, src, len);
    dst[new_len] = '\0';
    ztr_p_set_len_heap(s, new_len); /* growing always ends in heap mode */
    return ZTR_OK;
}

ztr_err ztr_append_buf(ztr *s, const char *buf, size_t len) {
    ztr_p_check(s);
    if (len == 0) {
        return ZTR_OK;
    }
    if (!buf) {
        return ZTR_ERR_NULL_ARG;
    }

    size_t cur_len = ztr_len(s);
    if (ZTR_P_LIKELY(len <= ztr_capacity(s) - cur_len)) {
        /* Fits. buf may alias our own buffer; without a reallocation it stays valid
           and the load-before-store copy / memmove handles any overlap. */
        char *dst = ztr_p_buf(s) + cur_len;
        if (len <= 16) {
            ztr_p_copy_small(dst, buf, len);
        } else {
            memmove(dst, buf, len);
        }
        dst[len] = '\0';
        ztr_p_add_len(s, len);
        return ZTR_OK;
    }
    return ztr_p_append_grow(s, buf, len);
}

ztr_err ztr_append(ztr *s, const char *cstr) {
    if (!cstr) {
        return ZTR_OK;
    }
    return ztr_append_buf(s, cstr, strlen(cstr));
}

ztr_err ztr_append_ztr(ztr *s, const ztr *other) {
    ztr_p_check(other);
    return ztr_append_buf(s, ztr_cstr(other), ztr_len(other));
}

ztr_err ztr_p_append_byte_slow(ztr *s, char c) { return ztr_append_buf(s, &c, 1); }

ztr_err ztr_insert_buf(ztr *s, size_t pos, const char *buf, size_t len) {
    ztr_p_check(s);

    /* Validate pos first: an out-of-range position is an error even when there is
       nothing to insert. */
    size_t cur_len = ztr_len(s);
    if (pos > cur_len) {
        return ZTR_ERR_OUT_OF_RANGE;
    }

    if (len == 0) {
        return ZTR_OK;
    }

    if (!buf) {
        return ZTR_ERR_NULL_ARG;
    }

    if (len > ZTR_MAX_LEN - cur_len) {
        return ZTR_ERR_OVERFLOW;
    }

    size_t new_len = cur_len + len;

    /* Handle self-referential input: record offset before potential realloc. */
    bool self_ref = ztr_p_aliases(s, buf);
    size_t self_offset = self_ref ? (size_t)(buf - ztr_cstr(s)) : 0;

    ztr_err err = ztr_p_grow(s, new_len);
    if (err) {
        return err;
    }

    char *dst = ztr_p_buf(s);
    /* Shift tail right to make room. */
    memmove(dst + pos + len, dst + pos, cur_len - pos + 1); /* +1 for null terminator */
    /* Source may have shifted due to the memmove above if self-referential. */
    const char *src = self_ref ? dst + self_offset : buf;
    /* If src starts in the shifted region (at or after pos), it moved right by
       len. If it starts before pos and runs past it, the part beyond pos is
       still intact in the gap [pos, pos + len) that the shift left behind, so
       reading from the original offset is correct. */
    if (self_ref && self_offset >= pos) {
        src += len;
    }
    memmove(dst + pos, src, len);
    ztr_p_set_len(s, new_len);

    return ZTR_OK;
}

ztr_err ztr_insert(ztr *s, size_t pos, const char *cstr) {
    /* NULL inserts nothing, but pos is still validated. */
    return ztr_insert_buf(s, pos, cstr, cstr ? strlen(cstr) : 0);
}

void ztr_erase(ztr *s, size_t pos, size_t count) {
    ztr_p_check(s);
    size_t cur_len = ztr_len(s);
    if (pos >= cur_len) {
        return;
    }

    /* Clamp count. */
    if (count > cur_len - pos) {
        count = cur_len - pos;
    }

    char *buf = ztr_p_buf(s);
    size_t tail = cur_len - pos - count;
    memmove(buf + pos, buf + pos + count, tail + 1); /* +1 for null terminator */
    ztr_p_set_len(s, cur_len - count);
}

ztr_err ztr_replace_first(ztr *s, const char *needle, const char *replacement) {
    ztr_p_check(s);
    needle = ztr_p_str(needle);
    replacement = ztr_p_str(replacement);
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return ZTR_OK; /* Empty needle: no-op. */
    }

    size_t cur_len = ztr_len(s);
    const char *hay = ztr_cstr(s);
    const char *hit = (const char *)ztr_p_memmem(hay, cur_len, needle, nlen);
    if (!hit) {
        return ZTR_OK;
    }
    size_t pos = (size_t)(hit - hay);

    size_t rlen = strlen(replacement);

    /* Snapshot replacement if it points into our buffer (may be invalidated by grow). */
    char *rep_copy = NULL;
    if (ztr_p_aliases(s, replacement)) {
        rep_copy = (char *)ZTR_MALLOC(rlen + 1);
        if (!rep_copy) {
            return ZTR_ERR_ALLOC;
        }
        memcpy(rep_copy, replacement, rlen + 1);
        replacement = rep_copy;
    }

    if (rlen <= nlen) {
        /* Replacement fits in place — shrink or same size. */
        char *buf = ztr_p_buf(s);
        memcpy(buf + pos, replacement, rlen);
        if (rlen < nlen) {
            size_t tail = cur_len - pos - nlen;
            memmove(buf + pos + rlen, buf + pos + nlen, tail + 1);
            ztr_p_set_len(s, cur_len - (nlen - rlen));
        }
        ZTR_FREE(rep_copy);
        return ZTR_OK;
    }

    /* Replacement is longer — need to grow. */
    size_t growth = rlen - nlen; /* safe: rlen > nlen guaranteed by the if branch above */
    if (growth > ZTR_MAX_LEN - cur_len) {
        ZTR_FREE(rep_copy);
        return ZTR_ERR_OVERFLOW;
    }
    size_t new_len = cur_len + growth;

    ztr_err err = ztr_p_grow(s, new_len);
    if (err) {
        ZTR_FREE(rep_copy);
        return err;
    }

    char *buf = ztr_p_buf(s);
    size_t tail = cur_len - pos - nlen;
    memmove(buf + pos + rlen, buf + pos + nlen, tail + 1);
    memcpy(buf + pos, replacement, rlen);
    ztr_p_set_len(s, new_len);

    ZTR_FREE(rep_copy);
    return ZTR_OK;
}

/* Number of match offsets remembered from the counting pass of ztr_replace_all, so the
   common few-matches case does not search the string a second time. */
#define ZTR_P_REPLACE_MEMO 16

ztr_err ztr_replace_all(ztr *s, const char *needle, const char *replacement) {
    ztr_p_check(s);
    needle = ztr_p_str(needle);
    replacement = ztr_p_str(replacement);
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return ZTR_OK; /* Empty needle: no-op. */
    }

    size_t rlen = strlen(replacement);
    size_t cur_len = ztr_len(s);

    /* Replacement not longer than the needle, and neither argument aliases s: rewrite
       in place in a single pass. No allocation, cannot fail, capacity is kept. */
    if (rlen <= nlen && !ztr_p_aliases(s, needle) && !ztr_p_aliases(s, replacement)) {
        char *buf = ztr_p_buf(s);

        if (nlen == 1 && rlen == 1) {
            /* Byte-for-byte translation. */
            ztr_p_translate((unsigned char *)buf, cur_len, (unsigned char)needle[0],
                            (unsigned char)replacement[0]);
            return ZTR_OK;
        }

        const char *hit = (const char *)ztr_p_memmem(buf, cur_len, needle, nlen);
        if (!hit) {
            return ZTR_OK;
        }
        size_t w = (size_t)(hit - buf); /* write offset: never ahead of the read offset */
        size_t r = w;                   /* read offset */
        do {
            memcpy(buf + w, replacement, rlen);
            w += rlen;
            r += nlen;
            hit = (const char *)ztr_p_memmem(buf + r, cur_len - r, needle, nlen);
            size_t next = hit ? (size_t)(hit - buf) : cur_len;
            if (w != r) {
                memmove(buf + w, buf + r, next - r);
            }
            w += next - r;
            r = next;
        } while (hit);
        buf[w] = '\0';
        ztr_p_set_len(s, w);
        return ZTR_OK;
    }

    const char *src = ztr_cstr(s);

    /* Two passes: count occurrences to compute the final size, then build. The first
       ZTR_P_REPLACE_MEMO match offsets are remembered so the second pass does not
       search for them again. */
    size_t memo[ZTR_P_REPLACE_MEMO];
    size_t occ_count = 0;
    size_t scan = 0;
    while (scan + nlen <= cur_len) {
        const char *found = (const char *)ztr_p_memmem(src + scan, cur_len - scan, needle, nlen);
        if (!found) {
            break;
        }
        if (occ_count < ZTR_P_REPLACE_MEMO) {
            memo[occ_count] = (size_t)(found - src);
        }
        occ_count++;
        scan = (size_t)(found - src) + nlen;
    }

    if (occ_count == 0) {
        return ZTR_OK;
    }

    /* Compute new length with overflow checks. */
    size_t new_len;
    if (rlen >= nlen) {
        size_t growth = rlen - nlen;
        if (growth > 0 && occ_count > (ZTR_MAX_LEN - cur_len) / growth) {
            return ZTR_ERR_OVERFLOW;
        }
        new_len = cur_len + occ_count * growth;
    } else {
        size_t shrink = nlen - rlen;
        new_len = cur_len - occ_count * shrink;
    }

    /* Build new content in a temporary buffer. */
    char *new_data = (char *)ZTR_MALLOC(new_len + 1);
    if (!new_data) {
        return ZTR_ERR_ALLOC;
    }

    size_t read_pos = 0;
    size_t write_pos = 0;
    for (size_t k = 0; k < occ_count; k++) {
        size_t at;
        if (k < ZTR_P_REPLACE_MEMO) {
            at = memo[k];
        } else {
            const char *found =
                (const char *)ztr_p_memmem(src + read_pos, cur_len - read_pos, needle, nlen);
            at = (size_t)(found - src); /* found != NULL: the counting pass saw this match */
        }
        size_t chunk = at - read_pos;
        memcpy(new_data + write_pos, src + read_pos, chunk);
        write_pos += chunk;
        memcpy(new_data + write_pos, replacement, rlen);
        write_pos += rlen;
        read_pos = at + nlen;
    }
    /* Copy remaining tail. */
    size_t tail = cur_len - read_pos;
    memcpy(new_data + write_pos, src + read_pos, tail);
    write_pos += tail;
    ZTR_P_ASSERT(write_pos == new_len);
    new_data[write_pos] = '\0';

    /* Swap in the new buffer. */
    if (ztr_p_is_heap(s)) {
        ZTR_FREE(s->heap.data);
    }

    if (new_len <= ZTR_SSO_CAP) {
        memset(s->sso, 0, sizeof(s->sso)); /* Don't leave pointer/capacity bytes behind. */
        memcpy(s->sso, new_data, new_len + 1);
        ztr_p_set_len_sso(s, new_len);
        ZTR_FREE(new_data);
    } else {
        s->heap.data = new_data;
        s->heap.cap = new_len;
        ztr_p_set_len_heap(s, new_len);
    }

    return ZTR_OK;
}

void ztr_clear(ztr *s) {
    ztr_p_check(s);
    ztr_p_buf(s)[0] = '\0';
    ztr_p_set_len(s, 0);
}

void ztr_truncate(ztr *s, size_t new_len) {
    ztr_p_check(s);
    size_t cur_len = ztr_len(s);
    if (new_len >= cur_len) {
        return;
    }
    ztr_p_buf(s)[new_len] = '\0';
    ztr_p_set_len(s, new_len);
}

ztr_err ztr_reserve(ztr *s, size_t cap) { return ztr_p_grow(s, cap); }

void ztr_shrink_to_fit(ztr *s) {
    ztr_p_check(s);
    if (!ztr_p_is_heap(s)) {
        return;
    }

    size_t cur_len = ztr_len(s);
    size_t cur_cap = s->heap.cap;

    /* Don't bother if slack is small. */
    if (cur_cap - cur_len < 16) {
        return;
    }

    /* Transition back to SSO if possible. */
    if (cur_len <= ZTR_SSO_CAP) {
        char *old_data = s->heap.data;
        memset(s->sso, 0, sizeof(s->sso)); /* Don't leave pointer/capacity bytes behind. */
        memcpy(s->sso, old_data, cur_len + 1);
        ztr_p_set_len_sso(s, cur_len);
        ZTR_FREE(old_data);
        return;
    }

    /* Try to shrink the heap allocation. */
    char *new_data = (char *)ZTR_REALLOC(s->heap.data, cur_len + 1);
    if (new_data) {
        s->heap.data = new_data;
        s->heap.cap = cur_len;
    }
    /* If realloc fails, keep the old (larger) buffer — that's fine. */
}

#ifndef ZTR_NO_FMT
ztr_err ztr_append_fmt(ztr *s, const char *fmt, ...) {
    ztr_p_check(s);
    if (!fmt) {
        fmt = ""; /* a NULL C string is the empty string */
    }

    char stack_buf[ZTR_P_FMT_STACK_BUF];
    va_list ap;

    /* See the note above ztr_fmt: s is not touched until formatting is finished. */
    va_start(ap, fmt);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    va_end(ap);

    if (n < 0) {
        return ZTR_ERR_OVERFLOW;
    }

    size_t add_len = (size_t)n;
    if (add_len < sizeof(stack_buf)) {
        return ztr_append_buf(s, stack_buf, add_len);
    }

    if (add_len > ZTR_MAX_LEN - ztr_len(s)) {
        return ZTR_ERR_OVERFLOW;
    }
    char *tmp = (char *)ZTR_MALLOC(add_len + 1);
    if (!tmp) {
        return ZTR_ERR_ALLOC;
    }
    va_start(ap, fmt);
    int m = vsnprintf(tmp, add_len + 1, fmt, ap);
    va_end(ap);
    if (m < 0) {
        ZTR_FREE(tmp);
        return ZTR_ERR_OVERFLOW;
    }
    if ((size_t)m < add_len) {
        add_len = (size_t)m;
    }
    ztr_err err = ztr_append_buf(s, tmp, add_len);
    ZTR_FREE(tmp);
    return err;
}
#endif

/* ---- Transformation ---- */

void ztr_trim_start(ztr *s) {
    ztr_p_check(s);
    size_t len = ztr_len(s);
    const char *data = ztr_cstr(s);
    size_t i = 0;
    while (i < len && ztr_p_is_ascii_space(data[i])) {
        i++;
    }
    if (i > 0) {
        ztr_erase(s, 0, i);
    }
}

void ztr_trim_end(ztr *s) {
    ztr_p_check(s);
    size_t len = ztr_len(s);
    const char *data = ztr_cstr(s);
    while (len > 0 && ztr_p_is_ascii_space(data[len - 1])) {
        len--;
    }
    ztr_truncate(s, len);
}

void ztr_trim(ztr *s) {
    ztr_trim_end(s);
    ztr_trim_start(s);
}

/* Flip bit 5 of every byte of w that lies in [lo, lo + 25]; lo is 'a' or 'A'. All
   arithmetic stays inside its byte (the operands are at most 0x7F + 0x3F), so every byte
   is classified exactly and independently. */
static inline uint64_t ztr_p_flip_case64(uint64_t w, unsigned char lo) {
    uint64_t low = w & ZTR_P_LOW7;
    uint64_t ge = low + (uint64_t)(0x80 - lo) * ZTR_P_ONES;        /* bit 7: low >= lo */
    uint64_t gt = low + (uint64_t)(0x7F - (lo + 25)) * ZTR_P_ONES; /* bit 7: low > lo + 25 */
    uint64_t hit = ge & ~gt & ~w & ZTR_P_HIGHS;
    return w ^ (hit >> 2);
}

static void ztr_p_flip_case(char *buf, size_t len, unsigned char lo) {
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t w = ztr_p_flip_case64(ztr_p_load64((const unsigned char *)buf + i), lo);
        memcpy(buf + i, &w, sizeof(w));
    }
    for (; i < len; i++) {
        unsigned char c = (unsigned char)buf[i];
        unsigned char hit = (unsigned char)((unsigned char)(c - lo) < 26u);
        buf[i] = (char)(c ^ (unsigned char)(hit << 5));
    }
}

void ztr_to_ascii_upper(ztr *s) {
    ztr_p_check(s);
    ztr_p_flip_case(ztr_p_buf(s), ztr_len(s), 'a');
}

void ztr_to_ascii_lower(ztr *s) {
    ztr_p_check(s);
    ztr_p_flip_case(ztr_p_buf(s), ztr_len(s), 'A');
}

/* ---- Extraction ---- */

ztr_err ztr_substr(ztr *out, const ztr *s, size_t pos, size_t count) {
    ZTR_P_ASSERT(out != NULL);
    ztr_p_check(s);
    size_t slen = ztr_len(s);
    if (pos > slen) {
        pos = slen;
    }
    if (count > slen - pos) {
        count = slen - pos;
    }

    if (out == s) {
        /* In place: one move of the kept range to the front. Never allocates. */
        char *buf = ztr_p_buf(out);
        memmove(buf, buf + pos, count);
        buf[count] = '\0';
        ztr_p_set_len(out, count);
        return ZTR_OK;
    }

    return ztr_from_buf(out, ztr_cstr(s) + pos, count);
}

/* ---- Split and join ---- */

void ztr_split_begin(ztr_split_iter *it, const ztr *s, const char *delim) {
    ZTR_P_ASSERT(it != NULL);
    ztr_p_check(s);
    delim = ztr_p_str(delim);
    it->ztr_p_src = ztr_cstr(s);
    it->ztr_p_src_len = ztr_len(s);
    it->ztr_p_delim = delim;
    it->ztr_p_delim_len = strlen(delim);
    it->ztr_p_pos = 0;
    it->ztr_p_done = false;
}

bool ztr_split_next(ztr_split_iter *it, const char **part, size_t *part_len) {
    ZTR_P_ASSERT(it != NULL && part != NULL && part_len != NULL);
    if (it->ztr_p_done) {
        return false;
    }

    size_t dlen = it->ztr_p_delim_len;
    size_t remaining = it->ztr_p_src_len - it->ztr_p_pos;

    /* Empty delimiter or no delimiter: yield entire remainder. */
    if (dlen == 0) {
        *part = it->ztr_p_src + it->ztr_p_pos;
        *part_len = remaining;
        it->ztr_p_done = true;
        return true;
    }

    const char *haystack = it->ztr_p_src + it->ztr_p_pos;
    const char *found = (const char *)ztr_p_memmem(haystack, remaining, it->ztr_p_delim, dlen);

    if (!found) {
        /* No more delimiters — yield the rest. */
        *part = haystack;
        *part_len = remaining;
        it->ztr_p_done = true;
        return true;
    }

    *part = haystack;
    *part_len = (size_t)(found - haystack);
    it->ztr_p_pos = (size_t)(found - it->ztr_p_src) + dlen;

    /* If we just consumed to the end, the next call should yield an empty trailing part. */
    return true;
}

ztr_err ztr_split_alloc(const ztr *s, const char *delim, ztr **parts, size_t *count,
                        size_t max_parts) {
    /* First pass: count parts (delimiter occurrences + 1, capped by max_parts; the
       last part then takes the remainder). */
    ZTR_P_ASSERT(parts != NULL && count != NULL);
    ztr_p_check(s);
    delim = ztr_p_str(delim);

    ztr_split_iter it;
    const char *p;
    size_t plen;
    size_t n = ztr_p_count_buf(ztr_cstr(s), ztr_len(s), delim, strlen(delim)) + 1;
    if (max_parts > 0 && n > max_parts) {
        n = max_parts;
    }

    if (n > SIZE_MAX / sizeof(ztr)) {
        return ZTR_ERR_OVERFLOW;
    }

    ztr *arr = (ztr *)ZTR_MALLOC(n * sizeof(ztr));
    if (!arr) {
        return ZTR_ERR_ALLOC;
    }

    /* Second pass: build parts. */
    ztr_split_begin(&it, s, delim);
    for (size_t i = 0; i < n; i++) {
        ztr_err err;
        if (i == n - 1 && max_parts > 0 && n == max_parts) {
            /* Last part gets the entire remainder. */
            size_t rem_start = it.ztr_p_pos;
            err = ztr_from_buf(&arr[i], it.ztr_p_src + rem_start, it.ztr_p_src_len - rem_start);
        } else {
            ztr_split_next(&it, &p, &plen);
            err = ztr_from_buf(&arr[i], p, plen);
        }
        if (err) {
            ztr_split_free(arr, i); /* Releases the i parts built so far and the array. */
            return err;
        }
    }

    *parts = arr;
    *count = n;
    return ZTR_OK;
}

void ztr_split_free(ztr *parts, size_t count) {
    if (!parts) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        ztr_free(&parts[i]);
    }
    ZTR_FREE(parts);
}

ztr_err ztr_join(ztr *out, const ztr *parts, size_t count, const char *sep) {
    ZTR_P_ASSERT(out != NULL && (parts != NULL || count == 0));
    ztr_init(out);
    if (count == 0) {
        return ZTR_OK;
    }

    size_t sep_len = sep ? strlen(sep) : 0;

    /* Compute total length. */
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        size_t plen = ztr_len(&parts[i]);
        if (total > ZTR_MAX_LEN - plen) {
            return ZTR_ERR_OVERFLOW;
        }
        total += plen;
        if (i < count - 1 && sep_len > 0) {
            if (total > ZTR_MAX_LEN - sep_len) {
                return ZTR_ERR_OVERFLOW;
            }
            total += sep_len;
        }
    }

    ztr_err err = ztr_with_cap(out, total);
    if (err) {
        return err;
    }

    /* Capacity for `total` bytes is reserved: copy straight into the buffer. */
    char *dst = ztr_p_buf(out);
    for (size_t i = 0; i < count; i++) {
        size_t plen = ztr_len(&parts[i]);
        memcpy(dst, ztr_cstr(&parts[i]), plen);
        dst += plen;
        if (i < count - 1 && sep_len > 0) {
            memcpy(dst, sep, sep_len);
            dst += sep_len;
        }
    }
    *dst = '\0';
    ztr_p_set_len(out, total);

    return ZTR_OK;
}

/* Number of part lengths ztr_join_cstr remembers between its sizing pass and its copy
   pass (one size_t each, on the stack). Parts beyond that are measured twice. */
#define ZTR_P_JOIN_LENS 32

ztr_err ztr_join_cstr(ztr *out, const char *const *parts, size_t count, const char *sep) {
    ZTR_P_ASSERT(out != NULL && (parts != NULL || count == 0));
    ztr_init(out);
    if (count == 0) {
        return ZTR_OK;
    }

    size_t sep_len = sep ? strlen(sep) : 0;
    size_t lens[ZTR_P_JOIN_LENS];

    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        size_t plen = parts[i] ? strlen(parts[i]) : 0;
        if (i < ZTR_P_JOIN_LENS) {
            lens[i] = plen;
        }
        if (total > ZTR_MAX_LEN - plen) {
            return ZTR_ERR_OVERFLOW;
        }
        total += plen;
        if (i < count - 1 && sep_len > 0) {
            if (total > ZTR_MAX_LEN - sep_len) {
                return ZTR_ERR_OVERFLOW;
            }
            total += sep_len;
        }
    }

    ztr_err err = ztr_with_cap(out, total);
    if (err) {
        return err;
    }

    for (size_t i = 0; i < count; i++) {
        if (parts[i]) {
            size_t plen = i < ZTR_P_JOIN_LENS ? lens[i] : strlen(parts[i]);
            ztr_err err2 = ztr_append_buf(out, parts[i], plen);
            if (err2) {
                ztr_free(out);
                return err2;
            }
        }
        if (i < count - 1 && sep_len > 0) {
            ztr_err err2 = ztr_append_buf(out, sep, sep_len);
            if (err2) {
                ztr_free(out);
                return err2;
            }
        }
    }

    return ZTR_OK;
}

/* ---- UTF-8 ---- */

bool ztr_is_valid_utf8(const ztr *s) {
    ztr_p_check(s);
    return ztr_p_utf8_scan((const unsigned char *)ztr_cstr(s), ztr_len(s), NULL);
}

ztr_err ztr_utf8_len(size_t *out, const ztr *s) {
    ZTR_P_ASSERT(out != NULL);
    ztr_p_check(s);
    size_t len = ztr_len(s);
    size_t cont;
    if (!ztr_p_utf8_scan((const unsigned char *)ztr_cstr(s), len, &cont)) {
        return ZTR_ERR_INVALID_UTF8;
    }
    *out = len - cont; /* every byte that is not a continuation byte starts a code point */
    return ZTR_OK;
}

ztr_err ztr_utf8_next(const ztr *s, size_t *pos, uint32_t *cp) {
    ZTR_P_ASSERT(pos != NULL && cp != NULL);
    ztr_p_check(s);
    size_t len = ztr_len(s);
    size_t i = *pos; /* read once, written once: keeps *pos out of the dependency chain */
    if (i >= len) {
        return ZTR_ERR_OUT_OF_RANGE;
    }

    const unsigned char *d = (const unsigned char *)ztr_cstr(s) + i;
    uint32_t b = d[0];

    if (b < 0x80) {
        *cp = b;
        *pos = i + 1;
        return ZTR_OK;
    }

    size_t rem = len - i;
    if (b < 0xE0) {
        /* 0x80..0xBF: stray continuation; 0xC0, 0xC1: overlong. */
        if (b >= 0xC2 && rem >= 2 && (d[1] & 0xC0) == 0x80) {
            *cp = ((b & 0x1F) << 6) | (d[1] & 0x3Fu);
            *pos = i + 2;
            return ZTR_OK;
        }
    } else if (b < 0xF0) {
        if (rem >= 3 && (d[1] & 0xC0) == 0x80 && (d[2] & 0xC0) == 0x80) {
            uint32_t c = ((b & 0x0F) << 12) | ((d[1] & 0x3Fu) << 6) | (d[2] & 0x3Fu);
            /* Reject overlong forms and surrogates. */
            if (c >= 0x800 && (c < 0xD800 || c > 0xDFFF)) {
                *cp = c;
                *pos = i + 3;
                return ZTR_OK;
            }
        }
    } else if (b <= 0xF4) {
        if (rem >= 4 && (d[1] & 0xC0) == 0x80 && (d[2] & 0xC0) == 0x80 && (d[3] & 0xC0) == 0x80) {
            uint32_t c = ((b & 0x07) << 18) | ((d[1] & 0x3Fu) << 12) | ((d[2] & 0x3Fu) << 6) |
                         (d[3] & 0x3Fu);
            /* Reject overlong forms and code points above U+10FFFF. */
            if (c >= 0x10000 && c <= 0x10FFFF) {
                *cp = c;
                *pos = i + 4;
                return ZTR_OK;
            }
        }
    }

    *cp = 0xFFFD; /* Replacement character. */
    *pos = i + 1; /* Advance by 1 to prevent infinite loops. */
    return ZTR_ERR_INVALID_UTF8;
}

ztr_err ztr_utf8_append(ztr *s, uint32_t codepoint) {
    ztr_p_check(s);
    /* Reject surrogates and out-of-range. */
    if (codepoint >= 0xD800 && codepoint <= 0xDFFF) {
        return ZTR_ERR_INVALID_UTF8;
    }
    if (codepoint > 0x10FFFF) {
        return ZTR_ERR_INVALID_UTF8;
    }

    char buf[4];
    size_t len;

    if (codepoint <= 0x7F) {
        buf[0] = (char)codepoint;
        len = 1;
    } else if (codepoint <= 0x7FF) {
        buf[0] = (char)(0xC0 | (codepoint >> 6));
        buf[1] = (char)(0x80 | (codepoint & 0x3F));
        len = 2;
    } else if (codepoint <= 0xFFFF) {
        buf[0] = (char)(0xE0 | (codepoint >> 12));
        buf[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (codepoint & 0x3F));
        len = 3;
    } else {
        buf[0] = (char)(0xF0 | (codepoint >> 18));
        buf[1] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (codepoint & 0x3F));
        len = 4;
    }

    return ztr_append_buf(s, buf, len);
}

/* ---- Interop ---- */

ztr_err ztr_set_len(ztr *s, size_t len) {
    ztr_p_check_struct(s); /* not ztr_p_check: the caller may have overwritten the terminator */
    if (len > ZTR_MAX_LEN) {
        return ZTR_ERR_OVERFLOW;
    }
    if (len > ztr_capacity(s)) {
        return ZTR_ERR_OUT_OF_RANGE;
    }
    ztr_p_buf(s)[len] = '\0';
    ztr_p_set_len(s, len);
    return ZTR_OK;
}

ztr_err ztr_detach(ztr *s, char **out) {
    ZTR_P_ASSERT(out != NULL);
    ztr_p_check(s);
    size_t len = ztr_len(s);

    if (ztr_p_is_heap(s)) {
        /* Transfer ownership directly. */
        *out = s->heap.data;
        ztr_init(s);
    } else {
        /* SSO: must allocate a copy. */
        char *copy = (char *)ZTR_MALLOC(len + 1);
        if (!copy) {
            return ZTR_ERR_ALLOC;
        }
        memcpy(copy, s->sso, len + 1);
        *out = copy;
        ztr_init(s);
    }

    return ZTR_OK;
}

void ztr_swap(ztr *a, ztr *b) {
    ztr_p_check(a);
    ztr_p_check(b);
    ztr tmp = *a;
    *a = *b;
    *b = tmp;
}

/* ---- Utility ---- */

bool ztr_is_ascii(const ztr *s) {
    ztr_p_check(s);
    return ztr_p_is_ascii_buf((const unsigned char *)ztr_cstr(s), ztr_len(s));
}

const char *ztr_err_str(ztr_err err) {
    switch (err) {
    case ZTR_OK:
        return "ok";
    case ZTR_ERR_ALLOC:
        return "allocation failed";
    case ZTR_ERR_NULL_ARG:
        return "null argument";
    case ZTR_ERR_OUT_OF_RANGE:
        return "out of range";
    case ZTR_ERR_INVALID_UTF8:
        return "invalid UTF-8";
    case ZTR_ERR_OVERFLOW:
        return "size overflow";
    }
    return "unknown error";
}

/* ======================================================================== */
/* ---- String View ----                                                    */
/* ======================================================================== */

/* ---- View: Comparison ---- */

bool ztr_view_eq(ztr_view a, ztr_view b) {
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    return ztr_p_mem_eq(a.data, b.data, a.len);
}

bool ztr_view_eq_cstr(ztr_view v, const char *cstr) {
    if (!cstr) {
        return v.len == 0;
    }
    size_t clen = strlen(cstr);
    if (v.len != clen) {
        return false;
    }
    if (v.len == 0) {
        return true;
    }
    return ztr_p_mem_eq(v.data, cstr, v.len);
}

int ztr_view_cmp(ztr_view a, ztr_view b) {
    size_t min_len = a.len < b.len ? a.len : b.len;
    int r = min_len > 0 ? memcmp(a.data, b.data, min_len) : 0;
    if (r != 0) {
        return r;
    }
    if (a.len < b.len) {
        return -1;
    }
    if (a.len > b.len) {
        return 1;
    }
    return 0;
}

int ztr_view_cmp_cstr(ztr_view v, const char *cstr) {
    if (!cstr) {
        return v.len == 0 ? 0 : 1;
    }
    size_t clen = strlen(cstr);
    size_t min_len = v.len < clen ? v.len : clen;
    int r = min_len > 0 ? memcmp(v.data, cstr, min_len) : 0;
    if (r != 0) {
        return r;
    }
    if (v.len < clen) {
        return -1;
    }
    if (v.len > clen) {
        return 1;
    }
    return 0;
}

bool ztr_view_eq_ascii_nocase(ztr_view a, ztr_view b) {
    if (a.len != b.len) {
        return false;
    }
    return ztr_p_eq_ascii_nocase_buf((const unsigned char *)a.data, (const unsigned char *)b.data,
                                     a.len);
}

/* ---- View: Search (view needle) ---- */

size_t ztr_view_find(ztr_view v, ztr_view needle, size_t start) {
    if (needle.len == 0) {
        return start <= v.len ? start : ZTR_NPOS;
    }
    if (start > v.len || needle.len > v.len - start) {
        return ZTR_NPOS;
    }

    const char *found =
        (const char *)ztr_p_memmem(v.data + start, v.len - start, needle.data, needle.len);
    if (!found) {
        return ZTR_NPOS;
    }
    return (size_t)(found - v.data);
}

size_t ztr_view_rfind(ztr_view v, ztr_view needle, size_t start) {
    return ztr_p_rfind_buf(v.data, v.len, needle.data, needle.len, start);
}

bool ztr_view_contains(ztr_view v, ztr_view needle) {
    return ztr_view_find(v, needle, 0) != ZTR_NPOS;
}

bool ztr_view_starts_with(ztr_view v, ztr_view prefix) {
    if (prefix.len == 0) {
        return true;
    }
    if (prefix.len > v.len) {
        return false;
    }
    return ztr_p_mem_eq(v.data, prefix.data, prefix.len);
}

bool ztr_view_ends_with(ztr_view v, ztr_view suffix) {
    if (suffix.len == 0) {
        return true;
    }
    if (suffix.len > v.len) {
        return false;
    }
    return ztr_p_mem_eq(v.data + v.len - suffix.len, suffix.data, suffix.len);
}

size_t ztr_view_count(ztr_view v, ztr_view needle) {
    return ztr_p_count_buf(v.data, v.len, needle.data, needle.len);
}

/* ---- View: Search (single character) ---- */

size_t ztr_view_find_char(ztr_view v, char c, size_t start) {
    if (start >= v.len) {
        return ZTR_NPOS;
    }
    const char *found = (const char *)memchr(v.data + start, (unsigned char)c, v.len - start);
    if (!found) {
        return ZTR_NPOS;
    }
    return (size_t)(found - v.data);
}

size_t ztr_view_rfind_char(ztr_view v, char c, size_t start) {
    if (v.len == 0) {
        return ZTR_NPOS;
    }
    size_t last = v.len - 1;
    if (start < last) { /* ZTR_NPOS is never below last */
        last = start;
    }
    const unsigned char *h = (const unsigned char *)v.data;
    const unsigned char *f = ztr_p_memrchr(h, last + 1, (unsigned char)c);
    return f ? (size_t)(f - h) : ZTR_NPOS;
}

bool ztr_view_contains_char(ztr_view v, char c) {
    if (v.len == 0) {
        return false;
    }
    return memchr(v.data, (unsigned char)c, v.len) != NULL;
}

/* ---- View: Trimming ---- */

ztr_view ztr_view_trim_start(ztr_view v) {
    if (v.len == 0) {
        return ZTR_VIEW_EMPTY;
    }
    size_t i = 0;
    while (i < v.len && ztr_p_is_ascii_space(v.data[i])) {
        i++;
    }
    ztr_view out;
    out.data = v.data + i;
    out.len = v.len - i;
    return out;
}

ztr_view ztr_view_trim_end(ztr_view v) {
    if (v.len == 0) {
        return ZTR_VIEW_EMPTY;
    }
    size_t len = v.len;
    while (len > 0 && ztr_p_is_ascii_space(v.data[len - 1])) {
        len--;
    }
    ztr_view out;
    out.data = v.data;
    out.len = len;
    return out;
}

ztr_view ztr_view_trim(ztr_view v) { return ztr_view_trim_start(ztr_view_trim_end(v)); }

/* ---- View: Split iterator ---- */

void ztr_view_split_begin(ztr_view_split_iter *it, ztr_view s, ztr_view delim) {
    ZTR_P_ASSERT(it != NULL);
    /* Tokens are documented to have non-NULL data, also for a zero-initialised source. */
    it->ztr_p_remaining = s.data ? s : ZTR_VIEW_EMPTY;
    it->ztr_p_delim = delim;
    it->ztr_p_done = false;
}

void ztr_view_split_begin_cstr(ztr_view_split_iter *it, ztr_view s, const char *delim) {
    ztr_view_split_begin(it, s, ztr_view_from_cstr(delim));
}

bool ztr_view_split_next(ztr_view_split_iter *it, ztr_view *token) {
    ZTR_P_ASSERT(it != NULL && token != NULL);
    if (it->ztr_p_done) {
        return false;
    }

    ztr_view rem = it->ztr_p_remaining;
    size_t dlen = it->ztr_p_delim.len;

    /* Empty delimiter: yield entire remainder. */
    if (dlen == 0) {
        *token = rem;
        it->ztr_p_done = true;
        return true;
    }

    const char *found = (const char *)ztr_p_memmem(rem.data, rem.len, it->ztr_p_delim.data, dlen);

    if (!found) {
        /* No more delimiters — yield the rest. */
        *token = rem;
        it->ztr_p_done = true;
        return true;
    }

    size_t token_len = (size_t)(found - rem.data);
    token->data = rem.data;
    token->len = token_len;

    /* Advance past token + delimiter. */
    size_t consumed = token_len + dlen;
    it->ztr_p_remaining.data = rem.data + consumed;
    it->ztr_p_remaining.len = rem.len - consumed;

    return true;
}

/* ---- View: Utility ---- */

bool ztr_view_is_ascii(ztr_view v) {
    return ztr_p_is_ascii_buf((const unsigned char *)v.data, v.len);
}

bool ztr_view_is_valid_utf8(ztr_view v) {
    return ztr_p_utf8_scan((const unsigned char *)v.data, v.len, NULL);
}

/* ---- View: Interop ---- */

ztr_err ztr_from_view(ztr *s, ztr_view v) {
    ztr_p_check(s);
    /* Delegate to ztr_assign_buf which handles self-referential input
       (v.data may point into s's buffer) and existing content in s. */
    return ztr_assign_buf(s, v.data, v.len);
}
