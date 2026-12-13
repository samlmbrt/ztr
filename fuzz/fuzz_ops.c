/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Samuel Lambert */

/* Model-based (differential) fuzz harness for ztr.
 *
 * The input byte stream is interpreted as a sequence of operations on NS ztr slots.
 * Every operation is mirrored on a trivial reference model (a malloc'd byte vector),
 * and after every operation the harness checks:
 *   - content and length equal the model, NUL terminator at [len]
 *   - representation invariants (SSO/heap, capacity)
 *   - live allocation count == number of heap-mode slots (immediate leak detection)
 *   - under injected allocation failure: ZTR_ERR_ALLOC and state unchanged (strong
 *     guarantee)
 * Read-only calls run with the capacity slack ASan-poisoned, and views and needles live
 * in exact-size heap blocks, so any read past the logical length is reported.
 * Arguments regularly point into the string being modified, and NULL C strings are
 * passed wherever the API accepts them.
 *
 * The library is compiled with the allocator in fuzz_alloc.h: fault injection,
 * allocation accounting, a realloc that always moves, and fresh memory filled with
 * 0xA5 so that "uninitialised" bytes are recognisable.
 *
 * Build and run (clang):  make fuzz  &&  ./build/fuzz/ztr_fuzz_ops corpus_ops/
 * Without libFuzzer:      compile with -DFZ_STANDALONE; ./a.out [inputs] [seed]
 */
#include "ztr.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define FZ_ASAN 1
#endif
#endif
#ifndef FZ_ASAN
#define ASAN_POISON_MEMORY_REGION(a, n) ((void)(a), (void)(n))
#define ASAN_UNPOISON_MEMORY_REGION(a, n) ((void)(a), (void)(n))
#endif

/* ------------------------------------------------------------------ allocator shim */

/* Size of a live malloc block: at least the size requested, exactly that under ASan. */
#if defined(__APPLE__)
#include <malloc/malloc.h>
#define FZ_BLOCK_SIZE(p) malloc_size(p)
#else
#include <malloc.h>
#define FZ_BLOCK_SIZE(p) malloc_usable_size(p)
#endif

/* Larger requests are refused (-> ZTR_ERR_ALLOC, state must be unchanged). Keeps strings
   below 64 KiB so self-append doubling cannot blow up memory or the naive reference. */
#define FZ_MAX_ALLOC ((size_t)64 << 10)
static long fz_live;
static long fz_fail_in = -1;
static int fz_fired, fz_refused;
static unsigned long fz_allocs;

static int fz_should_fail(size_t n) {
    if (n == 0) {
        fprintf(stderr, "FZ: zero-size allocation requested\n");
        abort();
    }
    if (n > FZ_MAX_ALLOC) {
        fz_refused = 1;
        return 1;
    }
    if (fz_fail_in >= 0) {
        if (fz_fail_in == 0) {
            fz_fail_in = -1;
            fz_fired = 1;
            return 1;
        }
        fz_fail_in--;
    }
    return 0;
}
void *fz_malloc(size_t n) {
    if (fz_should_fail(n)) {
        return NULL;
    }
    void *p = malloc(n);
    if (!p) {
        abort();
    }
    memset(p, 0xA5, n);
    fz_live++;
    fz_allocs++;
    return p;
}
void *fz_realloc(void *p, size_t n) {
    if (!p) {
        return fz_malloc(n);
    }
    if (fz_should_fail(n)) {
        return NULL;
    }
    size_t old = FZ_BLOCK_SIZE(p);
    void *q = malloc(n);
    if (!q) {
        abort();
    }
    memset(q, 0xA5, n);
    memcpy(q, p, old < n ? old : n);
    free(p); /* always moves: any stale pointer into the old block is a UAF */
    fz_allocs++;
    return q;
}
void fz_free(void *p) {
    if (p) {
        fz_live--;
    }
    free(p);
}

/* ------------------------------------------------------------------ plumbing */

static const char *cur_op = "?";
static unsigned long n_ops;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            fprintf(stderr, "CHECK FAILED %s:%d: %s   (op=%s, op#%lu)\n", __FILE__, __LINE__, #c,  \
                    cur_op, n_ops);                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

static void *xmalloc(size_t n) {
    void *p = malloc(n); /* n == 0 is fine: zero-size block, any access is an ASan error */
    if (!p) {
        abort();
    }
    return p;
}

static const uint8_t *ip;
static size_t in;
static unsigned u8(void) {
    if (!in) {
        return 0;
    }
    in--;
    return *ip++;
}
static size_t usz(void) {
    unsigned b = u8();
    if (b < 224) {
        return b % 56;
    }
    return (size_t)(b - 224) * 61 + u8();
}
static uint32_t u32(void) {
    uint32_t v = u8();
    v = (v << 8) | u8();
    v = (v << 8) | u8();
    v = (v << 8) | u8();
    return v;
}

#define NS 3
/* Each slot lives in its own exact-size heap block: an overflow of the inline (SSO)
   buffer past the end of the struct hits an ASan redzone instead of the next slot. */
static ztr *ZP[NS];
typedef struct {
    uint8_t *d; /* n + 1 bytes, d[n] == 0 */
    size_t n;
} mstr;
static mstr M[NS];

static void m_set(mstr *m, const void *p, size_t n) {
    uint8_t *d = xmalloc(n + 1);
    if (n) {
        memcpy(d, p, n);
    }
    d[n] = 0;
    free(m->d);
    m->d = d;
    m->n = n;
}
static void m_splice(mstr *m, size_t pos, size_t del, const void *ins, size_t ins_n) {
    /* replace m[pos, pos+del) with ins */
    size_t nn = m->n - del + ins_n;
    uint8_t *d = xmalloc(nn + 1);
    memcpy(d, m->d, pos);
    if (ins_n) {
        memcpy(d + pos, ins, ins_n);
    }
    memcpy(d + pos + ins_n, m->d + pos + del, m->n - pos - del);
    d[nn] = 0;
    free(m->d);
    m->d = d;
    m->n = nn;
}

static int pick(void) { return (int)(u8() % NS); }

static void chk(int i) {
    const ztr *z = ZP[i];
    const mstr *m = &M[i];
    size_t len = ztr_len(z);
    CHECK(len == m->n);
    const char *d = ztr_cstr(z);
    CHECK(d != NULL);
    CHECK(memcmp(d, m->d, len) == 0);
    CHECK(d[len] == '\0');
    CHECK(ztr_capacity(z) >= len);
    CHECK(ztr_is_empty(z) == (len == 0));
    if (ztr_p_is_heap(z)) {
        CHECK(z->heap.data != NULL);
        CHECK(z->heap.cap <= ZTR_MAX_LEN);
    } else {
        CHECK(len <= ZTR_SSO_CAP);
        CHECK(ztr_capacity(z) == ZTR_SSO_CAP);
    }
}
static void chk_all(void) {
    long heap = 0;
    for (int i = 0; i < NS; i++) {
        chk(i);
        heap += ztr_p_is_heap(ZP[i]) ? 1 : 0;
    }
    CHECK(fz_live == heap);
}

static int failed_alloc(ztr_err e) {
    if (e == ZTR_ERR_ALLOC) {
        CHECK(fz_fired || fz_refused);
        return 1;
    }
    return 0;
}

/* Poison the capacity slack of slot i for the duration of read-only calls. */
static void slack(int i, int poison) {
    ztr *z = ZP[i];
    size_t len = ztr_len(z), cap = ztr_capacity(z);
    char *b = ztr_data_mut(z);
    if (cap > len) {
        if (poison) {
            ASAN_POISON_MEMORY_REGION(b + len + 1, cap - len);
        } else {
            ASAN_UNPOISON_MEMORY_REGION(b + len + 1, cap - len);
        }
    }
}
static void slack_all(int poison) {
    for (int i = 0; i < NS; i++) {
        slack(i, poison);
    }
}

/* Reset a slot to "uninitialised" before a constructor (docs: s must be uninitialised or freed). */
static void slot_reset(int i) {
    ztr_free(ZP[i]);
    m_set(&M[i], "", 0);
    memset(ZP[i], 0xAA, sizeof(ztr));
}
/* After a failed constructor the slot must be a valid empty string for the harness to go on.
   (All ZTR_ERR_ALLOC paths in the constructors do ztr_init first.) */

/* ------------------------------------------------------------------ arguments */

typedef struct {
    const char *p; /* pointer handed to ztr */
    size_t n;      /* effective length (strlen for cstr args) */
    uint8_t *copy; /* private copy of the effective bytes (n + 1, NUL-terminated) */
    void *owned;   /* block to free, or NULL when p aliases a slot */
    int self;
} arg_t;

/* self_slot >= 0: the argument may alias that slot's buffer. */
static arg_t mk_arg(int self_slot, int cstr) {
    arg_t a;
    memset(&a, 0, sizeof a);
    unsigned mode = u8();
    if (self_slot >= 0 && (mode & 3) == 0) {
        const ztr *z = ZP[self_slot];
        size_t L = ztr_len(z);
        size_t off = usz() % (L + 1);
        a.p = ztr_cstr(z) + off;
        if (cstr) {
            a.n = strlen(a.p);
        } else {
            /* may include the terminator byte itself (offset L) */
            a.n = usz() % (L - off + 2);
        }
        a.self = 1;
    } else {
        size_t n = usz();
        if (n > in) {
            n = in;
        }
        if (cstr) {
            char *b = xmalloc(n + 1);
            for (size_t k = 0; k < n; k++) {
                b[k] = (char)u8();
            }
            b[n] = '\0';
            a.p = b;
            a.n = strlen(b);
            a.owned = b;
        } else {
            char *b = xmalloc(n);
            for (size_t k = 0; k < n; k++) {
                b[k] = (char)u8();
            }
            a.p = b;
            a.n = n;
            a.owned = b;
        }
    }
    a.copy = xmalloc(a.n + 1);
    if (a.n) {
        memcpy(a.copy, a.p, a.n);
    }
    a.copy[a.n] = 0;
    return a;
}
static void arg_free(arg_t *a) {
    free(a->owned);
    free(a->copy);
}

/* ------------------------------------------------------------------ reference implementations */

static size_t n_find(const uint8_t *h, size_t hn, const uint8_t *nd, size_t nn, size_t start) {
    if (nn == 0) {
        return start <= hn ? start : ZTR_NPOS;
    }
    if (start > hn || nn > hn - start) {
        return ZTR_NPOS;
    }
    for (size_t i = start; i + nn <= hn; i++) {
        if (memcmp(h + i, nd, nn) == 0) {
            return i;
        }
    }
    return ZTR_NPOS;
}
static size_t n_rfind(const uint8_t *h, size_t hn, const uint8_t *nd, size_t nn, size_t start) {
    if (nn == 0) {
        return (start == ZTR_NPOS || start > hn) ? hn : start;
    }
    if (nn > hn) {
        return ZTR_NPOS;
    }
    size_t last = hn - nn;
    if (start != ZTR_NPOS && start < last) {
        last = start;
    }
    for (size_t i = last + 1; i-- > 0;) {
        if (memcmp(h + i, nd, nn) == 0) {
            return i;
        }
    }
    return ZTR_NPOS;
}
static size_t n_count(const uint8_t *h, size_t hn, const uint8_t *nd, size_t nn) {
    if (nn == 0) {
        return 0;
    }
    size_t c = 0, i = 0;
    while (i + nn <= hn) {
        if (memcmp(h + i, nd, nn) == 0) {
            c++;
            i += nn;
        } else {
            i++;
        }
    }
    return c;
}
static int n_starts(const uint8_t *h, size_t hn, const uint8_t *nd, size_t nn) {
    return nn <= hn && memcmp(h, nd, nn) == 0;
}
static int n_ends(const uint8_t *h, size_t hn, const uint8_t *nd, size_t nn) {
    return nn <= hn && memcmp(h + hn - nn, nd, nn) == 0;
}
static int n_cmp(const uint8_t *a, size_t an, const uint8_t *b, size_t bn) {
    size_t m = an < bn ? an : bn;
    for (size_t i = 0; i < m; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return an < bn ? -1 : an > bn ? 1 : 0;
}
static int sgn(int v) { return v < 0 ? -1 : v > 0 ? 1 : 0; }
static uint8_t lo(uint8_t c) { return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32) : c; }
static int n_eq_nocase(const uint8_t *a, size_t an, const uint8_t *b, size_t bn) {
    if (an != bn) {
        return 0;
    }
    for (size_t i = 0; i < an; i++) {
        if (lo(a[i]) != lo(b[i])) {
            return 0;
        }
    }
    return 1;
}
static int is_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}
/* Strict UTF-8 (Unicode table 3-7). Returns sequence length or 0 when ill-formed. */
static int ref_utf8(const uint8_t *p, size_t n, uint32_t *cp) {
    if (n == 0) {
        return 0;
    }
    uint8_t b0 = p[0];
    if (b0 < 0x80) {
        *cp = b0;
        return 1;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if (n < 2 || (p[1] & 0xC0) != 0x80) {
            return 0;
        }
        *cp = ((uint32_t)(b0 & 0x1F) << 6) | (p[1] & 0x3F);
        return 2;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
        if (n < 3) {
            return 0;
        }
        uint8_t l = 0x80, h = 0xBF;
        if (b0 == 0xE0) {
            l = 0xA0;
        }
        if (b0 == 0xED) {
            h = 0x9F;
        }
        if (p[1] < l || p[1] > h || (p[2] & 0xC0) != 0x80) {
            return 0;
        }
        *cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        return 3;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
        if (n < 4) {
            return 0;
        }
        uint8_t l = 0x80, h = 0xBF;
        if (b0 == 0xF0) {
            l = 0x90;
        }
        if (b0 == 0xF4) {
            h = 0x8F;
        }
        if (p[1] < l || p[1] > h || (p[2] & 0xC0) != 0x80 || (p[3] & 0xC0) != 0x80) {
            return 0;
        }
        *cp = ((uint32_t)(b0 & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
              ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
        return 4;
    }
    return 0;
}
static int ref_utf8_valid(const uint8_t *p, size_t n, size_t *count) {
    size_t i = 0, c = 0;
    while (i < n) {
        uint32_t cp;
        int k = ref_utf8(p + i, n - i, &cp);
        if (!k) {
            return 0;
        }
        i += (size_t)k;
        c++;
    }
    *count = c;
    return 1;
}
static int ref_ascii(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] & 0x80) {
            return 0;
        }
    }
    return 1;
}
/* Naive split. offs/lens must hold hn + 2 entries. */
static size_t n_split(const uint8_t *h, size_t hn, const uint8_t *d, size_t dn, size_t max_parts,
                      size_t *offs, size_t *lens) {
    size_t k = 0, pos = 0;
    if (dn == 0) {
        offs[0] = 0;
        lens[0] = hn;
        return 1;
    }
    for (;;) {
        size_t f = (max_parts && k == max_parts - 1) ? ZTR_NPOS : n_find(h, hn, d, dn, pos);
        if (f == ZTR_NPOS) {
            offs[k] = pos;
            lens[k] = hn - pos;
            return k + 1;
        }
        offs[k] = pos;
        lens[k] = f - pos;
        k++;
        pos = f + dn;
    }
}

/* ------------------------------------------------------------------ operations */

static void op_assign_buf(void) {
    int i = pick();
    if ((u8() & 15) == 0) { /* NULL, 0 clears; NULL, n>0 is an error */
        size_t n = u8() & 1;
        ztr_err e = ztr_assign_buf(ZP[i], NULL, n);
        if (n) {
            CHECK(e == ZTR_ERR_NULL_ARG);
        } else {
            CHECK(e == ZTR_OK);
            m_set(&M[i], "", 0);
        }
        return;
    }
    arg_t a = mk_arg(i, 0);
    ztr_err e = ztr_assign_buf(ZP[i], a.p, a.n);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[i], a.copy, a.n);
    }
    arg_free(&a);
}
static void op_assign(void) {
    int i = pick();
    if ((u8() & 15) == 0) {
        CHECK(ztr_assign(ZP[i], NULL) == ZTR_OK);
        m_set(&M[i], "", 0);
        return;
    }
    arg_t a = mk_arg(i, 1);
    ztr_err e = ztr_assign(ZP[i], a.p);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[i], a.copy, a.n);
    }
    arg_free(&a);
}
static void op_append_buf(void) {
    int i = pick();
    if ((u8() & 15) == 0) {
        size_t n = u8() & 1;
        ztr_err e = ztr_append_buf(ZP[i], NULL, n);
        CHECK(e == (n ? ZTR_ERR_NULL_ARG : ZTR_OK));
        return;
    }
    arg_t a = mk_arg(i, 0);
    ztr_err e = ztr_append_buf(ZP[i], a.p, a.n);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_splice(&M[i], M[i].n, 0, a.copy, a.n);
    }
    arg_free(&a);
}
static void op_append(void) {
    int i = pick();
    if ((u8() & 15) == 0) {
        CHECK(ztr_append(ZP[i], NULL) == ZTR_OK);
        return;
    }
    arg_t a = mk_arg(i, 1);
    ztr_err e = ztr_append(ZP[i], a.p);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_splice(&M[i], M[i].n, 0, a.copy, a.n);
    }
    arg_free(&a);
}
static void op_append_ztr(void) {
    int i = pick(), j = pick();
    size_t n = M[j].n;
    uint8_t *c = xmalloc(n + 1);
    memcpy(c, M[j].d, n + 1);
    ztr_err e = ztr_append_ztr(ZP[i], ZP[j]);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_splice(&M[i], M[i].n, 0, c, n);
    }
    free(c);
}
static void op_append_byte(void) {
    int i = pick();
    unsigned reps = 1 + (u8() % 20);
    for (unsigned r = 0; r < reps; r++) {
        char c = (char)u8();
        ztr_err e = ztr_append_byte(ZP[i], c);
        if (failed_alloc(e)) {
            break;
        }
        CHECK(e == ZTR_OK);
        m_splice(&M[i], M[i].n, 0, &c, 1);
    }
}
static void op_insert_buf(void) {
    int i = pick();
    size_t pos = usz() % (M[i].n + 2);
    arg_t a = mk_arg(i, 0);
    ztr_err e = ztr_insert_buf(ZP[i], pos, a.p, a.n);
    if (!failed_alloc(e)) {
        if (pos > M[i].n) {
            CHECK(e == ZTR_ERR_OUT_OF_RANGE); /* also when there is nothing to insert */
        } else if (a.n == 0) {
            CHECK(e == ZTR_OK);
        } else {
            CHECK(e == ZTR_OK);
            m_splice(&M[i], pos, 0, a.copy, a.n);
        }
    }
    arg_free(&a);
}
static void op_insert(void) {
    int i = pick();
    size_t pos = usz() % (M[i].n + 2);
    if ((u8() & 15) == 0) {
        CHECK(ztr_insert(ZP[i], pos, NULL) == (pos > M[i].n ? ZTR_ERR_OUT_OF_RANGE : ZTR_OK));
        return;
    }
    arg_t a = mk_arg(i, 1);
    ztr_err e = ztr_insert(ZP[i], pos, a.p);
    if (!failed_alloc(e)) {
        if (pos > M[i].n) {
            CHECK(e == ZTR_ERR_OUT_OF_RANGE);
        } else if (a.n == 0) {
            CHECK(e == ZTR_OK);
        } else {
            CHECK(e == ZTR_OK);
            m_splice(&M[i], pos, 0, a.copy, a.n);
        }
    }
    arg_free(&a);
}
static size_t big_or(size_t v) {
    unsigned b = u8();
    if (b < 8) {
        return (size_t)-1 - b;
    }
    if (b < 12) {
        return ZTR_MAX_LEN + (size_t)(b - 9);
    }
    return v;
}
static void op_erase(void) {
    int i = pick();
    size_t pos = big_or(usz());
    size_t cnt = big_or(usz());
    ztr_erase(ZP[i], pos, cnt);
    if (pos < M[i].n) {
        if (cnt > M[i].n - pos) {
            cnt = M[i].n - pos;
        }
        m_splice(&M[i], pos, cnt, NULL, 0);
    }
}
static void op_replace(int all) {
    int i = pick();
    arg_t nd, rp;
    /* bias the needle towards something that occurs: take it from the model */
    if (M[i].n && (u8() & 1)) {
        memset(&nd, 0, sizeof nd);
        size_t off = usz() % M[i].n;
        size_t n = 1 + usz() % 3;
        if (n > M[i].n - off) {
            n = M[i].n - off;
        }
        char *b = xmalloc(n + 1);
        memcpy(b, M[i].d + off, n);
        b[n] = 0;
        nd.p = b;
        nd.owned = b;
        nd.n = strlen(b);
        nd.copy = xmalloc(nd.n + 1);
        memcpy(nd.copy, b, nd.n + 1);
    } else {
        nd = mk_arg(i, 1);
    }
    rp = mk_arg(i, 1);
    /* An empty needle or replacement is sometimes passed as NULL: same meaning. */
    const char *nd_p = (nd.n == 0 && (u8() & 1)) ? NULL : nd.p;
    const char *rp_p = (rp.n == 0 && (u8() & 1)) ? NULL : rp.p;
    unsigned long allocs_before = fz_allocs;
    /* ztr_replace_all with a replacement no longer than the needle, neither of them
       inside the string, rewrites in place: no allocation, so it cannot fail. */
    int in_place = all && nd.n > 0 && rp.n <= nd.n && !nd.self && !rp.self;
    ztr_err e = all ? ztr_replace_all(ZP[i], nd_p, rp_p) : ztr_replace_first(ZP[i], nd_p, rp_p);
    if (in_place) {
        CHECK(e == ZTR_OK);
        CHECK(fz_allocs == allocs_before);
    }
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        if (nd.n) {
            /* single pass over the old content (non-overlapping, left to right) */
            const uint8_t *src = M[i].d;
            size_t sn = M[i].n, r = 0, w = 0, hits = n_count(src, sn, nd.copy, nd.n);
            if (!all && hits > 1) {
                hits = 1;
            }
            uint8_t *out = xmalloc(sn + hits * rp.n + 1);
            size_t done = 0;
            while (r < sn) {
                if (done < hits && r + nd.n <= sn && memcmp(src + r, nd.copy, nd.n) == 0) {
                    if (rp.n) {
                        memcpy(out + w, rp.copy, rp.n);
                    }
                    w += rp.n;
                    r += nd.n;
                    done++;
                } else {
                    out[w++] = src[r++];
                }
            }
            m_set(&M[i], out, w);
            free(out);
        }
    }
    arg_free(&nd);
    arg_free(&rp);
}
static void op_clear(void) {
    int i = pick();
    ztr_clear(ZP[i]);
    m_set(&M[i], "", 0);
}
static void op_truncate(void) {
    int i = pick();
    size_t nl = big_or(usz());
    ztr_truncate(ZP[i], nl);
    if (nl < M[i].n) {
        m_splice(&M[i], nl, M[i].n - nl, NULL, 0);
    }
}
static void op_reserve(void) {
    int i = pick();
    size_t cap = usz() * (1 + (u8() & 3));
    ztr_err e = ztr_reserve(ZP[i], cap);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        CHECK(ztr_capacity(ZP[i]) >= cap);
    }
}
static void op_shrink(void) {
    int i = pick();
    int armed = fz_fail_in >= 0;
    ztr_shrink_to_fit(ZP[i]);
    if (!armed && ztr_p_is_heap(ZP[i])) {
        CHECK(ztr_capacity(ZP[i]) - ztr_len(ZP[i]) < 16);
        CHECK(ztr_len(ZP[i]) > ZTR_SSO_CAP || ztr_capacity(ZP[i]) - ztr_len(ZP[i]) < 16);
    }
}
static void op_trim(void) {
    int i = pick();
    unsigned w = u8() % 3;
    size_t a = 0, b = M[i].n;
    if (w == 0 || w == 1) {
        while (a < b && is_ws(M[i].d[a])) {
            a++;
        }
    }
    if (w == 0 || w == 2) {
        while (b > a && is_ws(M[i].d[b - 1])) {
            b--;
        }
    }
    if (w == 0) {
        ztr_trim(ZP[i]);
    } else if (w == 1) {
        ztr_trim_start(ZP[i]);
    } else {
        ztr_trim_end(ZP[i]);
    }
    uint8_t *c = xmalloc(b - a + 1);
    memcpy(c, M[i].d + a, b - a);
    m_set(&M[i], c, b - a);
    free(c);
}
static void op_case(void) {
    int i = pick();
    int up = u8() & 1;
    if (up) {
        ztr_to_ascii_upper(ZP[i]);
    } else {
        ztr_to_ascii_lower(ZP[i]);
    }
    for (size_t k = 0; k < M[i].n; k++) {
        uint8_t c = M[i].d[k];
        if (up && c >= 'a' && c <= 'z') {
            c = (uint8_t)(c - 32);
        }
        if (!up && c >= 'A' && c <= 'Z') {
            c = (uint8_t)(c + 32);
        }
        M[i].d[k] = c;
    }
}
static void op_substr(void) {
    int i = pick(), j = pick();
    size_t pos = big_or(usz()), cnt = big_or(usz());
    size_t sn = M[i].n;
    size_t rp = pos >= sn ? sn : pos;
    size_t rc = pos >= sn ? 0 : (cnt > sn - pos ? sn - pos : cnt);
    uint8_t *c = xmalloc(rc + 1);
    memcpy(c, M[i].d + rp, rc);
    if (j != i) {
        slot_reset(j);
    }
    ztr_err e = ztr_substr(ZP[j], ZP[i], pos, cnt);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[j], c, rc);
    }
    free(c);
}
static void op_from_buf(void) {
    int i = pick();
    int other = (i + 1 + (int)(u8() % (NS - 1))) % NS;
    arg_t a = mk_arg(other, 0); /* may alias another slot, never the destination */
    slot_reset(i);
    ztr_err e = ztr_from_buf(ZP[i], a.p, a.n);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[i], a.copy, a.n);
    }
    arg_free(&a);
}
static void op_from(void) {
    int i = pick();
    if ((u8() & 15) == 0) {
        slot_reset(i);
        CHECK(ztr_from(ZP[i], NULL) == ZTR_OK);
        return;
    }
    int other = (i + 1 + (int)(u8() % (NS - 1))) % NS;
    arg_t a = mk_arg(other, 1);
    slot_reset(i);
    ztr_err e = ztr_from(ZP[i], a.p);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[i], a.copy, a.n);
    }
    arg_free(&a);
}
static void op_with_cap(void) {
    int i = pick();
    size_t cap = usz() * (1 + (u8() & 3));
    slot_reset(i);
    ztr_err e = ztr_with_cap(ZP[i], cap);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        CHECK(ztr_capacity(ZP[i]) >= cap);
        CHECK(ztr_len(ZP[i]) == 0);
    }
}
static void op_clone(void) {
    int i = pick(), j = pick();
    if (i == j) {
        CHECK(ztr_clone(ZP[j], ZP[i]) == ZTR_OK);
        return;
    }
    slot_reset(j);
    ztr_err e = ztr_clone(ZP[j], ZP[i]);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[j], M[i].d, M[i].n);
    }
}
static void op_move(void) {
    int i = pick(), j = pick();
    ztr_move(ZP[j], ZP[i]);
    if (i != j) {
        m_set(&M[j], M[i].d, M[i].n);
        m_set(&M[i], "", 0);
        CHECK(!ztr_p_is_heap(ZP[i]) && ztr_len(ZP[i]) == 0);
    }
}
static void op_swap(void) {
    int i = pick(), j = pick();
    ztr_swap(ZP[i], ZP[j]);
    mstr t = M[i];
    M[i] = M[j];
    M[j] = t;
}
static void op_free(void) {
    int i = pick();
    ztr_free(ZP[i]);
    ztr_free(ZP[i]); /* documented: double free is safe */
    ztr_free(NULL);
    m_set(&M[i], "", 0);
    static const ztr zero;
    CHECK(memcmp(ZP[i], &zero, sizeof zero) == 0);
}
static void op_set_len(void) {
    int i = pick();
    size_t cap = ztr_capacity(ZP[i]);
    size_t nl = usz() % (cap + 2);
    if (nl > cap) {
        ztr_err e = ztr_set_len(ZP[i], (u8() & 1) ? nl : big_or(nl + 7));
        CHECK(e == ZTR_ERR_OUT_OF_RANGE || e == ZTR_ERR_OVERFLOW);
        return;
    }
    char *b = ztr_data_mut(ZP[i]);
    uint8_t *c = xmalloc(nl + 1);
    for (size_t k = 0; k < nl; k++) {
        c[k] = (uint8_t)u8();
        b[k] = (char)c[k];
    }
    CHECK(ztr_set_len(ZP[i], nl) == ZTR_OK);
    m_set(&M[i], c, nl);
    free(c);
}
static void op_detach(void) {
    int i = pick();
    char *sentinel = (char *)(uintptr_t)0x1;
    char *out = sentinel;
    ztr_err e = ztr_detach(ZP[i], &out);
    if (failed_alloc(e)) {
        CHECK(out == sentinel); /* docs: *out untouched on failure */
        return;
    }
    CHECK(e == ZTR_OK);
    CHECK(out != NULL && out != sentinel);
    CHECK(memcmp(out, M[i].d, M[i].n + 1) == 0);
    fz_free(out);
    m_set(&M[i], "", 0);
    CHECK(!ztr_p_is_heap(ZP[i]) && ztr_len(ZP[i]) == 0);
}
static size_t ref_encode(uint32_t cp, uint8_t *o) {
    if (cp <= 0x7F) {
        o[0] = (uint8_t)cp;
        return 1;
    }
    if (cp <= 0x7FF) {
        o[0] = (uint8_t)(0xC0 | (cp >> 6));
        o[1] = (uint8_t)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp <= 0xFFFF) {
        o[0] = (uint8_t)(0xE0 | (cp >> 12));
        o[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (uint8_t)(0xF0 | (cp >> 18));
    o[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}
static void op_utf8_append(void) {
    int i = pick();
    uint32_t r = u32(), cp;
    switch (u8() % 8) {
    case 0:
        cp = r % 0x80;
        break;
    case 1:
        cp = 0x80 + r % (0x800 - 0x80);
        break;
    case 2:
        cp = 0x800 + r % (0xD800 - 0x800);
        break;
    case 3:
        cp = 0xD800 + r % 0x800;
        break; /* surrogates */
    case 4:
        cp = 0xE000 + r % 0x2000;
        break;
    case 5:
        cp = 0x10000 + r % 0x100000;
        break;
    case 6:
        cp = 0x110000 + r % 0x1000;
        break; /* out of range */
    default:
        cp = r;
        break;
    }
    ztr_err e = ztr_utf8_append(ZP[i], cp);
    if (failed_alloc(e)) {
        return;
    }
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
        CHECK(e == ZTR_ERR_INVALID_UTF8);
        return;
    }
    CHECK(e == ZTR_OK);
    uint8_t enc[4];
    size_t n = ref_encode(cp, enc);
    uint32_t back;
    CHECK(ref_utf8(enc, n, &back) == (int)n && back == cp);
    m_splice(&M[i], M[i].n, 0, enc, n);
}
#ifndef ZTR_NO_FMT
static void op_fmt(int append) {
    int i = pick();
    int alias = -1;
    /* ztr_fmt on a live heap string would leak by contract; only alias live SSO strings there */
    if ((u8() & 1) && (append || !ztr_p_is_heap(ZP[i]))) {
        alias = i;
    }
    arg_t a = mk_arg(alias, 1);
    arg_t b = mk_arg(-1, 0);
    int num = (int)u32();
    int prec = (int)(usz() % (b.n + 1));
    int ch = (int)(u8() % 3 == 0 ? u8() : 'x');
    static const char *const fmts[] = {"%s", "%s|%d", "<%.*s>",       "%s|%d|%.*s|%c", "%-40s|%08x",
                                       "",   "%c",    "literal only", "%s%s"};
    unsigned f = u8() % (sizeof fmts / sizeof fmts[0]);
    /* reference output: sized for the worst format ("%s%s", or both arguments plus padding) */
    size_t exp_cap = 2 * a.n + b.n + 256;
    char *exp = xmalloc(exp_cap);
    int en;
    ztr_err e;
    size_t base = 0;
    uint8_t *old = NULL;
    if (append) {
        base = M[i].n;
        old = xmalloc(base + 1);
        memcpy(old, M[i].d, base + 1);
    } else {
        if (alias < 0) {
            slot_reset(i);
        }
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#pragma clang diagnostic ignored "-Wformat-security"
    switch (f) {
    case 0:
        en = snprintf(exp, exp_cap, fmts[f], (char *)a.copy);
        break;
    case 1:
        en = snprintf(exp, exp_cap, fmts[f], (char *)a.copy, num);
        break;
    case 2:
        en = snprintf(exp, exp_cap, fmts[f], prec, (char *)b.copy);
        break;
    case 3:
        en = snprintf(exp, exp_cap, fmts[f], (char *)a.copy, num, prec, (char *)b.copy, ch);
        break;
    case 4:
        en = snprintf(exp, exp_cap, fmts[f], (char *)a.copy, (unsigned)num);
        break;
    case 6:
        en = snprintf(exp, exp_cap, fmts[f], ch);
        break;
    case 8:
        en = snprintf(exp, exp_cap, fmts[f], (char *)a.copy, (char *)a.copy);
        break;
    default:
        en = snprintf(exp, exp_cap, "%s", fmts[f]);
        break;
    }
    CHECK(en >= 0 && (size_t)en < exp_cap);
    ztr *z = ZP[i];
    switch (f) {
    case 0:
        e = append ? ztr_append_fmt(z, fmts[f], a.p) : ztr_fmt(z, fmts[f], a.p);
        break;
    case 1:
        e = append ? ztr_append_fmt(z, fmts[f], a.p, num) : ztr_fmt(z, fmts[f], a.p, num);
        break;
    case 2:
        e = append ? ztr_append_fmt(z, fmts[f], prec, b.p) : ztr_fmt(z, fmts[f], prec, b.p);
        break;
    case 3:
        e = append ? ztr_append_fmt(z, fmts[f], a.p, num, prec, b.p, ch)
                   : ztr_fmt(z, fmts[f], a.p, num, prec, b.p, ch);
        break;
    case 4:
        e = append ? ztr_append_fmt(z, fmts[f], a.p, (unsigned)num)
                   : ztr_fmt(z, fmts[f], a.p, (unsigned)num);
        break;
    case 6:
        e = append ? ztr_append_fmt(z, fmts[f], ch) : ztr_fmt(z, fmts[f], ch);
        break;
    case 8:
        e = append ? ztr_append_fmt(z, fmts[f], a.p, a.p) : ztr_fmt(z, fmts[f], a.p, a.p);
        break;
    default:
        e = append ? ztr_append_fmt(z, fmts[f]) : ztr_fmt(z, fmts[f]);
        break;
    }
#pragma clang diagnostic pop
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        if (append) {
            uint8_t *c = xmalloc(base + (size_t)en + 1);
            memcpy(c, old, base);
            memcpy(c + base, exp, (size_t)en);
            m_set(&M[i], c, base + (size_t)en);
            free(c);
        } else {
            m_set(&M[i], exp, (size_t)en);
        }
    } else if (!append && alias >= 0) {
        /* aliasing ztr_fmt on a live string: nothing sensible to model on failure */
        ztr_free(ZP[i]);
        m_set(&M[i], "", 0);
    }
    free(old);
    free(exp);
    arg_free(&a);
    arg_free(&b);
}
#endif
static void op_query(void) {
    int i = pick();
    arg_t nd;
    if (M[i].n && (u8() & 1)) { /* needle taken from the haystack so that it occurs */
        memset(&nd, 0, sizeof nd);
        size_t off = usz() % M[i].n;
        size_t n = 1 + usz() % 5;
        if (n > M[i].n - off) {
            n = M[i].n - off;
        }
        char *b = xmalloc(n + 1);
        memcpy(b, M[i].d + off, n);
        b[n] = 0;
        nd.p = b;
        nd.owned = b;
        nd.n = strlen(b);
        nd.copy = xmalloc(nd.n + 1);
        memcpy(nd.copy, b, nd.n + 1);
    } else {
        nd = mk_arg(i, 1);
    }
    size_t start = big_or(usz() % (M[i].n + 3));
    const uint8_t *h = M[i].d;
    size_t hn = M[i].n;
    const ztr *z = ZP[i];
    slack_all(1);
    CHECK(ztr_find(z, nd.p, start) == n_find(h, hn, nd.copy, nd.n, start));
    CHECK(ztr_find(z, nd.p, 0) == n_find(h, hn, nd.copy, nd.n, 0));
    CHECK(ztr_rfind(z, nd.p, start) == n_rfind(h, hn, nd.copy, nd.n, start));
    CHECK(ztr_rfind(z, nd.p, ZTR_NPOS) == n_rfind(h, hn, nd.copy, nd.n, ZTR_NPOS));
    CHECK(ztr_contains(z, nd.p) == (n_find(h, hn, nd.copy, nd.n, 0) != ZTR_NPOS));
    CHECK(ztr_starts_with(z, nd.p) == (bool)n_starts(h, hn, nd.copy, nd.n));
    CHECK(ztr_ends_with(z, nd.p) == (bool)n_ends(h, hn, nd.copy, nd.n));
    CHECK(ztr_count(z, nd.p) == n_count(h, hn, nd.copy, nd.n));
    size_t idx = big_or(usz());
    CHECK(ztr_at(z, idx) == (idx < hn ? (char)h[idx] : '\0'));
    CHECK(ztr_is_ascii(z) == (bool)ref_ascii(h, hn));
    slack_all(0);
    /* A NULL C string is the empty string. */
    CHECK(ztr_find(z, NULL, start) == n_find(h, hn, (const uint8_t *)"", 0, start));
    CHECK(ztr_rfind(z, NULL, start) == n_rfind(h, hn, (const uint8_t *)"", 0, start));
    CHECK(ztr_contains(z, NULL) == true);
    CHECK(ztr_starts_with(z, NULL) == true);
    CHECK(ztr_ends_with(z, NULL) == true);
    CHECK(ztr_count(z, NULL) == 0);
    CHECK(ztr_replace_first(ZP[i], NULL, "x") == ZTR_OK);
    CHECK(ztr_replace_all(ZP[i], NULL, "x") == ZTR_OK);
    {
        ztr_split_iter it;
        const char *p;
        size_t pl;
        ztr_split_begin(&it, z, NULL);
        CHECK(ztr_split_next(&it, &p, &pl) && p == ztr_cstr(z) && pl == hn);
        CHECK(!ztr_split_next(&it, &p, &pl));
    }
    arg_free(&nd);
}
static void op_compare(void) {
    int i = pick(), j = pick();
    arg_t c = mk_arg(-1, 1);
    slack_all(1);
    CHECK(ztr_eq(ZP[i], ZP[j]) == (M[i].n == M[j].n && memcmp(M[i].d, M[j].d, M[i].n) == 0));
    CHECK(sgn(ztr_cmp(ZP[i], ZP[j])) == n_cmp(M[i].d, M[i].n, M[j].d, M[j].n));
    CHECK(ztr_eq_ascii_nocase(ZP[i], ZP[j]) == (bool)n_eq_nocase(M[i].d, M[i].n, M[j].d, M[j].n));
    CHECK(ztr_eq_cstr(ZP[i], c.p) == (M[i].n == c.n && memcmp(M[i].d, c.copy, c.n) == 0));
    CHECK(sgn(ztr_cmp_cstr(ZP[i], c.p)) == n_cmp(M[i].d, M[i].n, c.copy, c.n));
    /* against its own bytes as a C string (stops at the first embedded NUL) */
    size_t sl = strlen((const char *)M[j].d);
    CHECK(ztr_eq_cstr(ZP[i], (const char *)M[j].d) ==
          (M[i].n == sl && memcmp(M[i].d, M[j].d, sl) == 0));
    CHECK(sgn(ztr_cmp_cstr(ZP[i], (const char *)M[j].d)) == n_cmp(M[i].d, M[i].n, M[j].d, sl));
    CHECK(ztr_eq_cstr(ZP[i], NULL) == (M[i].n == 0));
    CHECK(ztr_cmp_cstr(ZP[i], NULL) == (M[i].n == 0 ? 0 : 1));
    slack_all(0);
    arg_free(&c);
}
static void op_split(void) {
    int i = pick();
    size_t hn = M[i].n;
    const uint8_t *h = M[i].d;
    /* delimiter: short, usually drawn from the content */
    char delim[8];
    size_t dn = u8() % 4;
    for (size_t k = 0; k < dn; k++) {
        delim[k] = (hn && (u8() & 3)) ? (char)h[usz() % hn] : (char)u8();
    }
    delim[dn] = 0;
    dn = strlen(delim);
    char *dheap = xmalloc(dn + 1); /* exact-size, NUL-terminated */
    memcpy(dheap, delim, dn + 1);
    size_t max_parts = u8() % 6;
    size_t *offs = xmalloc((hn + 2) * sizeof(size_t)), *lens = xmalloc((hn + 2) * sizeof(size_t));

    /* iterator */
    size_t nt = n_split(h, hn, (const uint8_t *)delim, dn, 0, offs, lens);
    ztr_split_iter it;
    const char *p;
    size_t pl;
    slack_all(1);
    ztr_split_begin(&it, ZP[i], dheap);
    const char *base = ztr_cstr(ZP[i]);
    for (size_t k = 0; k < nt; k++) {
        CHECK(ztr_split_next(&it, &p, &pl));
        CHECK(p == base + offs[k] && pl == lens[k]);
    }
    CHECK(!ztr_split_next(&it, &p, &pl));
    CHECK(!ztr_split_next(&it, &p, &pl));
    slack_all(0);

    /* allocating split + join round trip */
    nt = n_split(h, hn, (const uint8_t *)delim, dn, max_parts, offs, lens);
    ztr *parts = (ztr *)(uintptr_t)0x1;
    size_t count = 12345;
    ztr_err e = ztr_split_alloc(ZP[i], dheap, &parts, &count, max_parts);
    if (failed_alloc(e)) {
        CHECK(parts == (ztr *)(uintptr_t)0x1 && count == 12345); /* outputs untouched */
    } else {
        CHECK(e == ZTR_OK);
        CHECK(count == nt);
        for (size_t k = 0; k < nt; k++) {
            CHECK(ztr_len(&parts[k]) == lens[k]);
            CHECK(memcmp(ztr_cstr(&parts[k]), h + offs[k], lens[k]) == 0);
            CHECK(ztr_cstr(&parts[k])[lens[k]] == 0);
        }
        ztr out;
        memset(&out, 0xAA, sizeof out);
        e = ztr_join(&out, parts, count, (u8() & 7) == 0 && dn == 0 ? NULL : dheap);
        if (!failed_alloc(e)) {
            CHECK(e == ZTR_OK);
            CHECK(ztr_len(&out) == hn && memcmp(ztr_cstr(&out), h, hn) == 0);
            CHECK(ztr_cstr(&out)[hn] == 0);
        } else {
            CHECK(ztr_len(&out) == 0 && !ztr_p_is_heap(&out));
        }
        ztr_free(&out);

        /* join_cstr: strlen semantics per part, with a NULL entry thrown in */
        const char **cs = xmalloc((count + 1) * sizeof(char *));
        size_t exp_n = 0;
        for (size_t k = 0; k < count; k++) {
            cs[k] = ztr_cstr(&parts[k]);
            exp_n += strlen(cs[k]) + (k + 1 < count + 1 ? dn : 0);
        }
        cs[count] = NULL; /* trailing NULL part == empty */
        memset(&out, 0xAA, sizeof out);
        e = ztr_join_cstr(&out, cs, count + 1, dheap);
        if (!failed_alloc(e)) {
            CHECK(e == ZTR_OK);
            CHECK(ztr_len(&out) == exp_n);
            size_t w = 0;
            const char *o = ztr_cstr(&out);
            for (size_t k = 0; k < count; k++) {
                size_t l = strlen(cs[k]);
                CHECK(memcmp(o + w, cs[k], l) == 0);
                w += l;
                CHECK(memcmp(o + w, dheap, dn) == 0);
                w += dn;
            }
            CHECK(w == exp_n && o[w] == 0);
        }
        ztr_free(&out);
        free(cs);
        ztr_split_free(parts, count);
    }
    ztr_split_free(NULL, 0);
    fz_fail_in = -1;
    fz_fired = fz_refused = 0;
    if (nt <= 24) {
        /* fail the k-th allocation for every k until the call succeeds untouched */
        long live0 = fz_live;
        ztr *pp = NULL;
        size_t cc = 0;
        for (long k = 0;; k++) {
            CHECK(k < 64);
            pp = (ztr *)(uintptr_t)0x1;
            cc = 12345;
            fz_fail_in = k;
            fz_fired = 0;
            ztr_err e2 = ztr_split_alloc(ZP[i], dheap, &pp, &cc, max_parts);
            int fired = fz_fired;
            fz_fail_in = -1;
            fz_fired = 0;
            if (e2 == ZTR_ERR_ALLOC) {
                CHECK(fired);
                CHECK(pp == (ztr *)(uintptr_t)0x1 && cc == 12345);
                CHECK(fz_live == live0); /* nothing leaked on the error path */
                continue;
            }
            CHECK(e2 == ZTR_OK && !fired && cc == nt);
            break;
        }
        for (long k = 0;; k++) {
            CHECK(k < 8);
            ztr out;
            memset(&out, 0xAA, sizeof out);
            fz_fail_in = k;
            fz_fired = 0;
            ztr_err e2 = (k & 1) || 1 ? ztr_join(&out, pp, cc, dheap) : ZTR_OK;
            int fired = fz_fired;
            fz_fail_in = -1;
            fz_fired = 0;
            if (e2 == ZTR_ERR_ALLOC) {
                CHECK(fired && ztr_len(&out) == 0 && !ztr_p_is_heap(&out));
                continue;
            }
            CHECK(e2 == ZTR_OK && !fired);
            CHECK(ztr_len(&out) == hn && memcmp(ztr_cstr(&out), h, hn) == 0 &&
                  ztr_cstr(&out)[hn] == 0);
            ztr_free(&out);
            break;
        }
        ztr_split_free(pp, cc);
        CHECK(fz_live == live0);
    }
    {
        ztr out;
        memset(&out, 0xAA, sizeof out);
        CHECK(ztr_join(&out, NULL, 0, ",") == ZTR_OK && ztr_len(&out) == 0);
        memset(&out, 0xAA, sizeof out);
        CHECK(ztr_join_cstr(&out, NULL, 0, ",") == ZTR_OK && ztr_len(&out) == 0);
    }
    free(offs);
    free(lens);
    free(dheap);
}
static void utf8_check(int i) {
    const uint8_t *h = M[i].d;
    size_t hn = M[i].n;
    size_t rc = 0;
    int rv = ref_utf8_valid(h, hn, &rc);
    slack_all(1);
    CHECK(ztr_is_valid_utf8(ZP[i]) == (bool)rv);
    size_t cnt = 777;
    ztr_err e = ztr_utf8_len(&cnt, ZP[i]);
    if (rv) {
        CHECK(e == ZTR_OK && cnt == rc);
    } else {
        CHECK(e == ZTR_ERR_INVALID_UTF8 && cnt == 777);
    }
    size_t pos = 0;
    while (pos < hn) {
        uint32_t cp = 0x12345678, rcp = 0;
        size_t before = pos;
        int k = ref_utf8(h + pos, hn - pos, &rcp);
        e = ztr_utf8_next(ZP[i], &pos, &cp);
        if (k) {
            CHECK(e == ZTR_OK && cp == rcp && pos == before + (size_t)k);
        } else {
            CHECK(e == ZTR_ERR_INVALID_UTF8 && cp == 0xFFFD && pos == before + 1);
        }
    }
    {
        uint32_t cp = 42;
        size_t p2 = big_or(hn + (u8() % 3));
        size_t keep = p2;
        CHECK(ztr_utf8_next(ZP[i], &p2, &cp) == ZTR_ERR_OUT_OF_RANGE && p2 == keep && cp == 42);
    }
    slack_all(0);
    /* same bytes through the view validator, in an exact-size block (no terminator to lean on) */
    {
        char *blk = xmalloc(hn);
        if (hn) {
            memcpy(blk, h, hn);
        }
        ztr_view v;
        v.data = blk;
        v.len = hn;
        CHECK(ztr_view_is_valid_utf8(v) == (bool)rv);
        CHECK(ztr_view_is_ascii(v) == (bool)ref_ascii(h, hn));
        /* every truncation of the buffer must also agree (truncated sequences at the end) */
        if (hn <= 48) {
            for (size_t cut = 0; cut < hn; cut++) {
                char *b2 = xmalloc(cut);
                if (cut) {
                    memcpy(b2, h, cut);
                }
                ztr_view v2;
                v2.data = b2;
                v2.len = cut;
                size_t c2 = 0;
                CHECK(ztr_view_is_valid_utf8(v2) == (bool)ref_utf8_valid(h, cut, &c2));
                free(b2);
            }
        }
        free(blk);
    }
}
static void op_utf8_query(void) { utf8_check(pick()); }
/* Build a string out of boundary-case UTF-8 sequences (mostly well-formed, with the odd
   ill-formed one) and run the validators/decoder against the strict reference. */
static void op_utf8_build(void) {
    int i = pick();
#define E(x) {x, sizeof(x) - 1}
    static const struct {
        const char *b;
        size_t n;
    } S[] = {
        /* well-formed */
        E("a"),
        E("\x00"),
        E("\x7F"),
        E("\xC2\x80"),
        E("\xDF\xBF"),
        E("\xE0\xA0\x80"),
        E("\xE1\x80\x80"),
        E("\xEC\xBF\xBF"),
        E("\xED\x80\x80"),
        E("\xED\x9F\xBF"),
        E("\xEE\x80\x80"),
        E("\xEF\xBF\xBF"),
        E("\xF0\x90\x80\x80"),
        E("\xF1\x80\x80\x80"),
        E("\xF3\xBF\xBF\xBF"),
        E("\xF4\x80\x80\x80"),
        E("\xF4\x8F\xBF\xBF"),
        E("zz"),
        /* ill-formed */
        E("\xC0\x80"),
        E("\xC1\xBF"),
        E("\xE0\x80\x80"),
        E("\xE0\x9F\xBF"),
        E("\xED\xA0\x80"),
        E("\xED\xBF\xBF"),
        E("\xF0\x80\x80\x80"),
        E("\xF0\x8F\xBF\xBF"),
        E("\xF4\x90\x80\x80"),
        E("\xF5\x80\x80\x80"),
        E("\xF7\xBF\xBF\xBF"),
        E("\xF8\x88\x80\x80\x80"),
        E("\xFF"),
        E("\xFE"),
        E("\x80"),
        E("\xBF"),
        E("\xC2"),
        E("\xE0\xA0"),
        E("\xF0\x90\x80"),
        E("\xF0\x90"),
        E("\xC2\x41"),
        E("\xE1\x80\x41"),
        E("\xF1\x80\x80\x41"),
        E("\xE1\x41\x80"),
    };
#undef E
    enum { NVALID = 18, NTOTAL = (int)(sizeof S / sizeof S[0]) };
    uint8_t buf[256];
    size_t n = 0;
    unsigned cnt = 1 + u8() % 14;
    for (unsigned k = 0; k < cnt; k++) {
        unsigned r = u8();
        unsigned idx = (r & 0xC0) ? (r % NVALID) : (r % NTOTAL);
        memcpy(buf + n, S[idx].b, S[idx].n);
        n += S[idx].n;
    }
    char *blk = xmalloc(n);
    memcpy(blk, buf, n);
    ztr_err e = ztr_assign_buf(ZP[i], blk, n);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[i], buf, n);
    }
    free(blk);
    fz_fail_in = -1;
    utf8_check(i);
}
static ztr_view exact_view(const uint8_t *src, size_t n, void **blk) {
    char *b = xmalloc(n); /* exact size, not NUL-terminated */
    if (n) {
        memcpy(b, src, n);
    }
    *blk = b;
    ztr_view v;
    v.data = b;
    v.len = n;
    return v;
}
static void op_view(void) {
    int i = pick();
    size_t off = usz() % (M[i].n + 1);
    size_t hn = (u8() & 1) ? M[i].n - off : usz() % (M[i].n - off + 1);
    void *hb, *nb;
    ztr_view v = exact_view(M[i].d + off, hn, &hb);
    const uint8_t *h = (const uint8_t *)v.data;

    /* needle */
    uint8_t ntmp[64];
    size_t nn;
    if (hn && (u8() & 1)) {
        size_t o2 = usz() % hn;
        nn = 1 + usz() % 5;
        if (nn > hn - o2) {
            nn = hn - o2;
        }
        memcpy(ntmp, h + o2, nn);
    } else {
        nn = u8() % 6;
        for (size_t k = 0; k < nn; k++) {
            ntmp[k] = (uint8_t)u8();
        }
    }
    ztr_view nv = exact_view(ntmp, nn, &nb);
    char *ncs = xmalloc(nn + 1); /* C-string needle */
    memcpy(ncs, ntmp, nn);
    ncs[nn] = 0;
    size_t cn = strlen(ncs);
    size_t start = big_or(usz() % (hn + 3));

    CHECK(ztr_view_len(v) == hn && ztr_view_data(v) == v.data && ztr_view_is_empty(v) == (hn == 0));
    size_t idx = big_or(usz());
    CHECK(ztr_view_at(v, idx) == (idx < hn ? (char)h[idx] : '\0'));

    CHECK(ztr_view_eq(v, nv) == (hn == nn && memcmp(h, ntmp, nn) == 0));
    CHECK(ztr_view_eq(v, v));
    CHECK(sgn(ztr_view_cmp(v, nv)) == n_cmp(h, hn, ntmp, nn));
    CHECK(ztr_view_eq_cstr(v, ncs) == (hn == cn && memcmp(h, ncs, cn) == 0));
    CHECK(ztr_view_eq_cstr(v, NULL) == (hn == 0));
    CHECK(sgn(ztr_view_cmp_cstr(v, ncs)) == n_cmp(h, hn, (const uint8_t *)ncs, cn));
    CHECK(ztr_view_cmp_cstr(v, NULL) == (hn == 0 ? 0 : 1));
    CHECK(ztr_view_eq_ascii_nocase(v, nv) == (bool)n_eq_nocase(h, hn, ntmp, nn));
    CHECK(ztr_view_eq_ascii_nocase_cstr(v, ncs) ==
          (bool)n_eq_nocase(h, hn, (const uint8_t *)ncs, cn));
    CHECK(ztr_view_eq_ascii_nocase_cstr(v, NULL) == (hn == 0));

    CHECK(ztr_view_find(v, nv, start) == n_find(h, hn, ntmp, nn, start));
    CHECK(ztr_view_rfind(v, nv, start) == n_rfind(h, hn, ntmp, nn, start));
    CHECK(ztr_view_rfind(v, nv, ZTR_NPOS) == n_rfind(h, hn, ntmp, nn, ZTR_NPOS));
    CHECK(ztr_view_contains(v, nv) == (n_find(h, hn, ntmp, nn, 0) != ZTR_NPOS));
    CHECK(ztr_view_starts_with(v, nv) == (bool)n_starts(h, hn, ntmp, nn));
    CHECK(ztr_view_ends_with(v, nv) == (bool)n_ends(h, hn, ntmp, nn));
    CHECK(ztr_view_count(v, nv) == n_count(h, hn, ntmp, nn));

    const uint8_t *cu = (const uint8_t *)ncs;
    CHECK(ztr_view_find_cstr(v, ncs, start) == n_find(h, hn, cu, cn, start));
    CHECK(ztr_view_rfind_cstr(v, ncs, start) == n_rfind(h, hn, cu, cn, start));
    CHECK(ztr_view_contains_cstr(v, ncs) == (n_find(h, hn, cu, cn, 0) != ZTR_NPOS));
    CHECK(ztr_view_starts_with_cstr(v, ncs) == (bool)n_starts(h, hn, cu, cn));
    CHECK(ztr_view_ends_with_cstr(v, ncs) == (bool)n_ends(h, hn, cu, cn));
    CHECK(ztr_view_count_cstr(v, ncs) == n_count(h, hn, cu, cn));
    CHECK(ztr_view_find_cstr(v, NULL, start) == n_find(h, hn, cu, 0, start));
    CHECK(ztr_view_rfind_cstr(v, NULL, start) == n_rfind(h, hn, cu, 0, start));
    CHECK(ztr_view_contains_cstr(v, NULL) && ztr_view_starts_with_cstr(v, NULL) &&
          ztr_view_ends_with_cstr(v, NULL) && ztr_view_count_cstr(v, NULL) == 0);

    uint8_t ch = nn ? ntmp[0] : (uint8_t)u8();
    CHECK(ztr_view_find_char(v, (char)ch, start) == n_find(h, hn, &ch, 1, start));
    CHECK(ztr_view_rfind_char(v, (char)ch, start) == n_rfind(h, hn, &ch, 1, start));
    CHECK(ztr_view_contains_char(v, (char)ch) == (n_find(h, hn, &ch, 1, 0) != ZTR_NPOS));

    size_t a = 0, b = hn;
    while (a < b && is_ws(h[a])) {
        a++;
    }
    while (b > a && is_ws(h[b - 1])) {
        b--;
    }
    ztr_view t = ztr_view_trim(v);
    CHECK(t.len == b - a && t.data != NULL && (t.len == 0 || t.data == v.data + a));
    t = ztr_view_trim_start(v);
    CHECK(t.len == hn - a && t.data != NULL && (t.len == 0 || t.data == v.data + a));
    size_t b2 = hn;
    while (b2 > 0 && is_ws(h[b2 - 1])) {
        b2--;
    }
    t = ztr_view_trim_end(v);
    CHECK(t.len == b2 && t.data != NULL && (t.len == 0 || t.data == v.data));

    size_t sp = big_or(usz()), sc = big_or(usz());
    t = ztr_view_substr(v, sp, sc);
    if (sp >= hn) {
        CHECK(t.len == 0 && t.data != NULL);
    } else {
        CHECK(t.data == v.data + sp && t.len == (sc > hn - sp ? hn - sp : sc));
    }
    t = ztr_view_remove_prefix(v, sp);
    CHECK(sp >= hn ? (t.len == 0 && t.data != NULL) : (t.data == v.data + sp && t.len == hn - sp));
    t = ztr_view_remove_suffix(v, sp);
    CHECK(sp >= hn ? (t.len == 0 && t.data != NULL) : (t.data == v.data && t.len == hn - sp));

    size_t rc = 0;
    CHECK(ztr_view_is_ascii(v) == (bool)ref_ascii(h, hn));
    CHECK(ztr_view_is_valid_utf8(v) == (bool)ref_utf8_valid(h, hn, &rc));

    /* split */
    size_t *offs = xmalloc((hn + 2) * sizeof(size_t)), *lens = xmalloc((hn + 2) * sizeof(size_t));
    for (int pass = 0; pass < 2; pass++) {
        const uint8_t *d = pass ? cu : ntmp;
        size_t dn = pass ? cn : nn;
        size_t nt = n_split(h, hn, d, dn, 0, offs, lens);
        ztr_view_split_iter it;
        if (pass) {
            ztr_view_split_begin_cstr(&it, v, ncs);
        } else {
            ztr_view_split_begin(&it, v, nv);
        }
        ztr_view tok;
        for (size_t k = 0; k < nt; k++) {
            CHECK(ztr_view_split_next(&it, &tok));
            CHECK(tok.len == lens[k] && tok.data == v.data + offs[k]);
        }
        CHECK(!ztr_view_split_next(&it, &tok));
    }
    {
        ztr_view_split_iter it;
        ztr_view tok;
        ztr_view_split_begin_cstr(&it, v, NULL);
        CHECK(ztr_view_split_next(&it, &tok) && tok.len == hn && tok.data == v.data);
        CHECK(!ztr_view_split_next(&it, &tok));
    }
    free(offs);
    free(lens);

    /* zero-initialised view {NULL, 0} through everything */
    if ((u8() & 7) == 0) {
        ztr_view z0;
        memset(&z0, 0, sizeof z0);
        ztr_view_split_iter it;
        ztr_view tok;
        CHECK(ztr_view_eq(z0, z0) && ztr_view_cmp(z0, z0) == 0 && ztr_view_eq_ascii_nocase(z0, z0));
        CHECK(ztr_view_eq(z0, ZTR_VIEW_EMPTY) && ztr_view_eq_cstr(z0, "") &&
              ztr_view_cmp_cstr(z0, "") == 0);
        CHECK(ztr_view_find(z0, z0, 0) == 0 && ztr_view_rfind(z0, z0, ZTR_NPOS) == 0);
        CHECK(ztr_view_find(z0, nv, 0) == (nn ? ZTR_NPOS : 0));
        CHECK(ztr_view_find(v, z0, 0) == 0 && ztr_view_count(v, z0) == 0 &&
              ztr_view_count(z0, nv) == 0);
        CHECK(ztr_view_starts_with(z0, z0) && ztr_view_ends_with(z0, z0) &&
              ztr_view_contains(v, z0));
        CHECK(ztr_view_find_char(z0, 'a', 0) == ZTR_NPOS &&
              ztr_view_rfind_char(z0, 'a', ZTR_NPOS) == ZTR_NPOS);
        CHECK(!ztr_view_contains_char(z0, 'a'));
        CHECK(ztr_view_trim(z0).data != NULL && ztr_view_trim_start(z0).data != NULL &&
              ztr_view_trim_end(z0).data != NULL);
        CHECK(ztr_view_substr(z0, 0, 5).data != NULL &&
              ztr_view_remove_prefix(z0, 0).data != NULL &&
              ztr_view_remove_suffix(z0, 0).data != NULL);
        CHECK(ztr_view_is_ascii(z0) && ztr_view_is_valid_utf8(z0) && ztr_view_at(z0, 0) == 0);
        ztr_view_split_begin(&it, z0, nv);
        CHECK(ztr_view_split_next(&it, &tok) && tok.len == 0);
        CHECK(!ztr_view_split_next(&it, &tok));
        ztr_view_split_begin(&it, v, z0);
        CHECK(ztr_view_split_next(&it, &tok) && tok.len == hn);
        CHECK(!ztr_view_split_next(&it, &tok));
        CHECK(ztr_view_from_buf(NULL, 7).len == 0 && ztr_view_from_buf(NULL, 7).data != NULL);
        CHECK(ztr_view_from_cstr(NULL).len == 0 && ztr_view_from_ztr(NULL).len == 0);
    }

    free(ncs);
    free(nb);
    free(hb);
}
static void op_from_view(void) {
    int j = pick(), i = pick();
    unsigned mode = u8() % 8;
    if (mode == 0) { /* zero view clears */
        ztr_view z0;
        memset(&z0, 0, sizeof z0);
        CHECK(ztr_from_view(ZP[j], z0) == ZTR_OK);
        m_set(&M[j], "", 0);
        return;
    }
    if (mode == 1) { /* foreign exact-size buffer */
        arg_t a = mk_arg(-1, 0);
        ztr_view v = ztr_view_from_buf(a.p, a.n);
        ztr_err e = ztr_from_view(ZP[j], v);
        if (!failed_alloc(e)) {
            CHECK(e == ZTR_OK);
            m_set(&M[j], a.copy, a.n);
        }
        arg_free(&a);
        return;
    }
    /* view derived from slot i (i == j: self-referential), narrowed through the view API */
    ztr_view v = ztr_view_from_ztr(ZP[i]);
    size_t off = usz() % (M[i].n + 1);
    size_t n = usz() % (M[i].n - off + 1);
    if (mode & 1) {
        v = ztr_view_substr(v, off, n);
    } else {
        v = ztr_view_remove_suffix(ztr_view_remove_prefix(v, off), (M[i].n - off) - n);
    }
    if (mode == 7) {
        v = ztr_view_trim(v);
    }
    uint8_t *c = xmalloc(v.len + 1);
    if (v.len) {
        memcpy(c, v.data, v.len);
    }
    size_t cn = v.len;
    ztr_err e = ztr_from_view(ZP[j], v);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[j], c, cn);
    }
    free(c);
}
static void op_extreme(void) {
    int i = pick();
    ztr *z = ZP[i];
    size_t huge = big_or((size_t)-1);
    if (huge <= ZTR_MAX_LEN) {
        huge = ZTR_MAX_LEN + 1;
    }
    ztr_err e;
    e = ztr_reserve(z, huge);
    CHECK(e == ZTR_ERR_OVERFLOW);
    e = ztr_reserve(z, ZTR_MAX_LEN);
    CHECK(e == ZTR_ERR_ALLOC);
    e = ztr_reserve(z, ZTR_MAX_LEN - 1);
    CHECK(e == ZTR_ERR_ALLOC);
    e = ztr_append_buf(z, "x", huge);
    CHECK(e == ZTR_ERR_OVERFLOW);
    e = ztr_append_buf(z, "x", ZTR_MAX_LEN - ztr_len(z) + 1);
    CHECK(e == ZTR_ERR_OVERFLOW);
    if (ztr_len(z) < ztr_capacity(z) + 1 && ztr_len(z) + ((size_t)64 << 21) > ztr_len(z)) {
        /* largest non-overflowing request: must fail in the allocator, not wrap */
        size_t big = ZTR_MAX_LEN - ztr_len(z);
        if (big > ztr_capacity(z) - ztr_len(z)) {
            e = ztr_append_buf(z, "x", big);
            CHECK(e == ZTR_ERR_ALLOC);
            e = ztr_insert_buf(z, 0, "x", big);
            CHECK(e == ZTR_ERR_ALLOC);
        }
    }
    e = ztr_insert_buf(z, 0, "x", huge);
    CHECK(e == ZTR_ERR_OVERFLOW);
    e = ztr_insert_buf(z, ztr_len(z) + 1, "x", 1);
    CHECK(e == ZTR_ERR_OUT_OF_RANGE);
    e = ztr_insert_buf(z, (size_t)-1, "x", 1);
    CHECK(e == ZTR_ERR_OUT_OF_RANGE);
    e = ztr_set_len(z, huge);
    CHECK(e == ZTR_ERR_OVERFLOW);
    e = ztr_set_len(z, ZTR_MAX_LEN);
    CHECK(e == ZTR_ERR_OUT_OF_RANGE);
    e = ztr_assign_buf(z, "x", huge);
    CHECK(e == ZTR_ERR_OVERFLOW);
    e = ztr_assign_buf(z, "x", ZTR_MAX_LEN);
    CHECK(e == ZTR_ERR_ALLOC);
    {
        ztr t = {0};
        e = ztr_from_buf(&t, "x", huge);
        CHECK(e == ZTR_ERR_OVERFLOW);
        e = ztr_from_buf(&t, "x", ZTR_MAX_LEN);
        CHECK(e == ZTR_ERR_ALLOC && ztr_len(&t) == 0 && !ztr_p_is_heap(&t));
        e = ztr_with_cap(&t, huge);
        CHECK(e == ZTR_ERR_OVERFLOW && ztr_len(&t) == 0 && !ztr_p_is_heap(&t));
        e = ztr_with_cap(&t, ZTR_MAX_LEN);
        CHECK(e == ZTR_ERR_ALLOC && ztr_len(&t) == 0 && !ztr_p_is_heap(&t));
        e = ztr_from_view(&t, ztr_view_from_buf("x", huge));
        CHECK(e == ZTR_ERR_OVERFLOW);
    }
    fz_refused = 0;
    CHECK(ztr_find(z, "a", huge) == ZTR_NPOS);
    CHECK(ztr_find(z, "", huge) == ZTR_NPOS);
    CHECK(ztr_rfind(z, "", huge) == ztr_len(z));
    (void)ztr_rfind(z, "a", huge);
    CHECK(ztr_at(z, huge) == '\0');
    ztr_view v = ztr_view_from_ztr(z);
    CHECK(ztr_view_find(v, ZTR_VIEW_LIT("a"), huge) == ZTR_NPOS);
    CHECK(ztr_view_find_char(v, 'a', huge) == ZTR_NPOS);
    (void)ztr_view_rfind(v, ZTR_VIEW_LIT("a"), huge);
    (void)ztr_view_rfind_char(v, 'a', huge);
    CHECK(ztr_view_substr(v, huge, huge).len == 0);
    CHECK(ztr_view_remove_prefix(v, huge).len == 0 && ztr_view_remove_suffix(v, huge).len == 0);
    for (int k = 0; k <= ZTR_ERR_OVERFLOW + 2; k++) {
        CHECK(ztr_err_str((ztr_err)k) != NULL);
    }
}
/* Low-entropy periodic content ("aaaa", "ababab", ...) so that needles drawn from the
   haystack overlap themselves: exercises non-overlapping count/replace/split semantics. */
static void op_fill_periodic(void) {
    int i = pick();
    size_t period = 1 + u8() % 3;
    size_t n = usz() % 120;
    uint8_t pat[3];
    for (size_t k = 0; k < period; k++) {
        pat[k] = (u8() & 1) ? 'a' : 'b';
    }
    uint8_t *b = xmalloc(n);
    for (size_t k = 0; k < n; k++) {
        b[k] = pat[k % period];
    }
    if (n && (u8() & 1)) {
        b[usz() % n] = (u8() & 1) ? 'b' : ' ';
    }
    ztr_err e = ztr_assign_buf(ZP[i], (const char *)b, n);
    if (!failed_alloc(e)) {
        CHECK(e == ZTR_OK);
        m_set(&M[i], b, n);
    }
    free(b);
}
static void op_arm(void) {
    unsigned b = u8();
    fz_fail_in = (b & 7) < 5 ? (long)((b & 7) % 3) : (long)((b >> 3) % 8);
    fz_fired = 0;
}

/* ------------------------------------------------------------------ driver */

typedef void (*opfn)(void);
static void op_replace_first(void) { op_replace(0); }
static void op_replace_all(void) { op_replace(1); }
#ifndef ZTR_NO_FMT
static void op_fmt_new(void) { op_fmt(0); }
static void op_fmt_append(void) { op_fmt(1); }
#endif
static const struct {
    const char *name;
    opfn fn;
} OPS[] = {
    {"assign_buf", op_assign_buf},
    {"assign", op_assign},
    {"append_buf", op_append_buf},
    {"append", op_append},
    {"append_ztr", op_append_ztr},
    {"append_byte", op_append_byte},
    {"insert_buf", op_insert_buf},
    {"insert", op_insert},
    {"erase", op_erase},
    {"replace_first", op_replace_first},
    {"replace_all", op_replace_all},
    {"clear", op_clear},
    {"truncate", op_truncate},
    {"reserve", op_reserve},
    {"shrink", op_shrink},
    {"trim", op_trim},
    {"case", op_case},
    {"substr", op_substr},
    {"from_buf", op_from_buf},
    {"from", op_from},
    {"with_cap", op_with_cap},
    {"clone", op_clone},
    {"move", op_move},
    {"swap", op_swap},
    {"free", op_free},
    {"set_len", op_set_len},
    {"detach", op_detach},
    {"utf8_append", op_utf8_append},
    {"query", op_query},
    {"compare", op_compare},
    {"split_join", op_split},
    {"utf8_query", op_utf8_query},
    {"view", op_view},
    {"from_view", op_from_view},
    {"extreme", op_extreme},
    {"utf8_build", op_utf8_build},
    {"fill_periodic", op_fill_periodic},
#ifndef ZTR_NO_FMT
    {"fmt", op_fmt_new},
    {"append_fmt", op_fmt_append},
#endif
    /* weight the aliasing-heavy mutators */
    {"insert_buf", op_insert_buf},
    {"append_buf", op_append_buf},
    {"replace_first", op_replace_first},
    {"replace_all", op_replace_all},
    {"from_view", op_from_view},
    {"assign_buf", op_assign_buf},
};
#define NOPS (sizeof OPS / sizeof OPS[0])
static unsigned long op_hist[NOPS];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ip = data;
    in = size;
    for (int i = 0; i < NS; i++) {
        if (!ZP[i]) {
            ZP[i] = xmalloc(sizeof(ztr));
        }
        ztr_init(ZP[i]);
        m_set(&M[i], "", 0);
    }
    fz_live = 0;
    fz_fail_in = -1;
    fz_fired = fz_refused = 0;
    while (in > 0) {
        unsigned b = u8();
        if (b >= 240) { /* arm fault injection for the next operation */
            op_arm();
            continue;
        }
        unsigned k = b % NOPS;
        cur_op = OPS[k].name;
        op_hist[k]++;
        n_ops++;
        OPS[k].fn();
        fz_fail_in = -1;
        fz_fired = fz_refused = 0;
        chk_all();
    }
    cur_op = "teardown";
    for (int i = 0; i < NS; i++) {
        ztr_free(ZP[i]);
        free(M[i].d);
        M[i].d = NULL;
        M[i].n = 0;
    }
    CHECK(fz_live == 0);
    return 0;
}

#ifdef FZ_STANDALONE
static uint64_t rs;
static uint64_t rnd(void) {
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}
int main(int argc, char **argv) {
    unsigned long iters = argc > 1 ? strtoul(argv[1], NULL, 0) : 20000;
    rs = argc > 2 ? strtoull(argv[2], NULL, 0) : 0x9E3779B97F4A7C15ull;
    if (!rs) {
        rs = 1;
    }
    static uint8_t buf[8192];
    for (unsigned long it = 0; it < iters; it++) {
        size_t n = 16 + (size_t)(rnd() % (it % 7 == 0 ? sizeof buf - 16 : 600));
        unsigned style = (unsigned)(rnd() % 4);
        for (size_t k = 0; k < n; k++) {
            uint64_t r = rnd();
            uint8_t c = (uint8_t)r;
            /* skew towards small values, whitespace, a tiny alphabet and UTF-8 lead bytes so that
               needles occur, trims trim and the UTF-8 decoder sees plausible sequences */
            if (style == 1 && (r >> 8) % 3 == 0) {
                c = (uint8_t)("ab \t\n,;AB\0aa"[(r >> 16) % 12]);
            }
            if (style == 2 && (r >> 8) % 2 == 0) {
                c = (uint8_t)((r >> 16) % 24);
            }
            if (style == 3 && (r >> 8) % 3 == 0) {
                c = (uint8_t)(0x80 + (r >> 16) % 0x78);
            }
            buf[k] = c;
        }
        LLVMFuzzerTestOneInput(buf, n);
    }
    printf("standalone run: %lu inputs, %lu operations, %lu ztr allocations, 0 failures\n", iters,
           n_ops, fz_allocs);
    for (size_t k = 0; k < NOPS; k++) {
        printf("  %-14s %lu\n", OPS[k].name, op_hist[k]);
    }
    return 0;
}
#endif
