/* Allocation-failure injection tests.
 *
 * This file is its own executable. It compiles the library into this
 * translation unit with ZTR_MALLOC/ZTR_REALLOC/ZTR_FREE redirected to a
 * counting allocator that can be told to fail the k-th allocation. For every
 * fallible operation it then fails allocation 0, 1, 2, ... until the
 * operation succeeds, and checks after each failure that
 *   - the return code is ZTR_ERR_ALLOC,
 *   - the string being mutated is byte-for-byte unchanged (strong guarantee),
 *   - nothing leaked (live allocation count returns to the baseline).
 */

#include <stddef.h>
#include <stdlib.h>

static long oom_live = 0;       /* outstanding allocations */
static long oom_countdown = -1; /* <0: never fail; 0: fail next; >0: decrement */
static long oom_failures = 0;   /* number of injected failures */

static void *oom_malloc(size_t n) {
    if (oom_countdown == 0) {
        oom_failures++;
        return NULL;
    }
    if (oom_countdown > 0) {
        oom_countdown--;
    }
    void *p = malloc(n);
    if (p) {
        oom_live++;
    }
    return p;
}

static void *oom_realloc(void *old, size_t n) {
    if (oom_countdown == 0) {
        oom_failures++;
        return NULL;
    }
    if (oom_countdown > 0) {
        oom_countdown--;
    }
    void *p = realloc(old, n);
    if (p && !old) {
        oom_live++;
    }
    return p;
}

static void oom_free(void *p) {
    if (p) {
        oom_live--;
    }
    free(p);
}

#define ZTR_MALLOC(size) oom_malloc(size)
#define ZTR_REALLOC(ptr, size) oom_realloc(ptr, size)
#define ZTR_FREE(ptr) oom_free(ptr)

#include "../src/ztr.c"

#include "greatest.h"
#include "test_helpers.h"

/* Snapshot of a ztr's observable state. */
typedef struct {
    char data[256];
    size_t len;
    size_t cap;
    bool heap;
} snap;

static snap snap_of(const ztr *s) {
    snap p;
    p.len = ztr_len(s);
    p.cap = ztr_capacity(s);
    p.heap = ztr_p_is_heap(s);
    memcpy(p.data, ztr_cstr(s), p.len + 1);
    return p;
}

static bool snap_same(const snap *p, const ztr *s) {
    return p->len == ztr_len(s) && p->cap == ztr_capacity(s) && p->heap == ztr_p_is_heap(s) &&
           memcmp(p->data, ztr_cstr(s), p->len + 1) == 0;
}

/* Run OP (an expression yielding ztr_err that mutates `s`) under every
 * allocation-failure schedule. SETUP builds `s`; EXPECT is the expected
 * content after success. */
#define OOM_MUTATE(SETUP, OP, EXPECT)                                                              \
    do {                                                                                           \
        long base_ = oom_live;                                                                     \
        bool done_ = false;                                                                        \
        for (long k_ = 0; !done_ && k_ < 16; k_++) {                                               \
            ztr s;                                                                                 \
            ASSERT_EQ(ZTR_OK, (SETUP));                                                            \
            snap before_ = snap_of(&s);                                                            \
            long f0_ = oom_failures;                                                               \
            oom_countdown = k_;                                                                    \
            ztr_err e_ = (OP);                                                                     \
            oom_countdown = -1;                                                                    \
            if (oom_failures == f0_) {                                                             \
                ASSERT_EQ(ZTR_OK, e_);                                                             \
                ASSERT_STR_EQ((EXPECT), ztr_cstr(&s));                                             \
                ASSERT_EQ(strlen(EXPECT), ztr_len(&s));                                            \
                done_ = true;                                                                      \
            } else {                                                                               \
                ASSERT_EQ(ZTR_ERR_ALLOC, e_);                                                      \
                ASSERT(snap_same(&before_, &s));                                                   \
            }                                                                                      \
            ztr_free(&s);                                                                          \
            ASSERT_EQ(base_, oom_live);                                                            \
        }                                                                                          \
        ASSERT(done_);                                                                             \
    } while (0)

/* Same for constructors: `s` starts as garbage; after a failure it must be
 * safe to pass to ztr_free (v1.3.0 zeroes it on ZTR_ERR_ALLOC). */
#define OOM_CONSTRUCT(OP, EXPECT)                                                                  \
    do {                                                                                           \
        long base_ = oom_live;                                                                     \
        bool done_ = false;                                                                        \
        for (long k_ = 0; !done_ && k_ < 16; k_++) {                                               \
            ztr s;                                                                                 \
            memset(&s, 0xAA, sizeof(s));                                                           \
            long f0_ = oom_failures;                                                               \
            oom_countdown = k_;                                                                    \
            ztr_err e_ = (OP);                                                                     \
            oom_countdown = -1;                                                                    \
            if (oom_failures == f0_) {                                                             \
                ASSERT_EQ(ZTR_OK, e_);                                                             \
                ASSERT_STR_EQ((EXPECT), ztr_cstr(&s));                                             \
                done_ = true;                                                                      \
            } else {                                                                               \
                ASSERT_EQ(ZTR_ERR_ALLOC, e_);                                                      \
                ASSERT(ztr_is_empty(&s));                                                          \
                ASSERT_FALSE(ztr_p_is_heap(&s));                                                   \
            }                                                                                      \
            ztr_free(&s);                                                                          \
            ASSERT_EQ(base_, oom_live);                                                            \
        }                                                                                          \
        ASSERT(done_);                                                                             \
    } while (0)

#define S15 SSO_STR  /* exactly fills the SSO buffer */
#define H16 HEAP_STR /* one byte over: heap */

TEST oom_constructors(void) {
    ztr src;
    ASSERT_EQ(ZTR_OK, ztr_from(&src, LONG_STR));
    OOM_CONSTRUCT(ztr_from(&s, LONG_STR), LONG_STR);
    OOM_CONSTRUCT(ztr_from_buf(&s, LONG_STR, 20), "abcdefghijklmnopqrst");
    OOM_CONSTRUCT(ztr_with_cap(&s, 100), "");
    OOM_CONSTRUCT(ztr_clone(&s, &src), LONG_STR);
    OOM_CONSTRUCT(ztr_substr(&s, &src, 2, 30), "cdefghijklmnopqrstuvwxyzABCDEF");
#ifndef ZTR_NO_FMT
    OOM_CONSTRUCT(ztr_fmt(&s, "%s-%s", H16, H16), H16 "-" H16);
#endif
    ztr_free(&src);
    ASSERT_EQ(0L, oom_live);
    PASS();
}

TEST oom_assign(void) {
    OOM_MUTATE(ztr_from(&s, "short"), ztr_assign(&s, LONG_STR), LONG_STR);
    OOM_MUTATE(ztr_from(&s, H16), ztr_assign(&s, LONG_STR), LONG_STR);
    OOM_MUTATE(ztr_from(&s, "short"), ztr_assign_buf(&s, LONG_STR, 20), "abcdefghijklmnopqrst");
    OOM_MUTATE(ztr_from(&s, LONG_STR), ztr_assign(&s, ztr_cstr(&s) + 40), &LONG_STR[40]);
    OOM_MUTATE(ztr_from(&s, LONG_STR), ztr_assign(&s, ztr_cstr(&s) + 4), &LONG_STR[4]);
    OOM_MUTATE(ztr_from(&s, "short"), ztr_from_view(&s, ztr_view_from_cstr(LONG_STR)), LONG_STR);
    PASS();
}

TEST oom_append(void) {
    OOM_MUTATE(ztr_from(&s, S15), ztr_append(&s, "X"), S15 "X"); /* SSO -> heap */
    OOM_MUTATE(ztr_from(&s, H16), ztr_append(&s, "X"), H16 "X"); /* heap realloc */
    OOM_MUTATE(ztr_from(&s, S15), ztr_append_buf(&s, "XYZ", 2), S15 "XY");
    OOM_MUTATE(ztr_from(&s, S15), ztr_append_byte(&s, 'X'), S15 "X");
    OOM_MUTATE(ztr_from(&s, H16), ztr_append_byte(&s, 'X'), H16 "X");
    OOM_MUTATE(ztr_from(&s, S15), ztr_append_ztr(&s, &s), S15 S15);       /* self, SSO -> heap */
    OOM_MUTATE(ztr_from(&s, H16), ztr_append(&s, ztr_cstr(&s)), H16 H16); /* self, realloc */
    OOM_MUTATE(ztr_from(&s, S15), ztr_utf8_append(&s, 0x20AC), S15 "\xE2\x82\xAC");
#ifndef ZTR_NO_FMT
    OOM_MUTATE(ztr_from(&s, S15), ztr_append_fmt(&s, "%d", 42), S15 "42");
    OOM_MUTATE(ztr_from(&s, H16), ztr_append_fmt(&s, "%s", "tail"), H16 "tail");
#endif
    PASS();
}

TEST oom_insert_replace_reserve(void) {
    OOM_MUTATE(ztr_from(&s, S15), ztr_insert(&s, 5, "XY"), "12345XY6789012345");
    OOM_MUTATE(ztr_from(&s, H16), ztr_insert_buf(&s, 0, "XYZ", 2), "XY" H16);
    OOM_MUTATE(ztr_from(&s, S15), ztr_insert(&s, 2, ztr_cstr(&s)), "12" S15 "3456789012345");
    OOM_MUTATE(ztr_from(&s, S15), ztr_replace_first(&s, "5", "five"), "1234five6789012345");
    OOM_MUTATE(ztr_from(&s, H16), ztr_replace_first(&s, "6", "six"), "12345six7890123456");
    /* replacement aliases s: v1.3.0 snapshots it with one extra allocation */
    OOM_MUTATE(ztr_from(&s, "X23456789012345"), ztr_replace_first(&s, "X", ztr_cstr(&s) + 1),
               "2345678901234523456789012345");
    OOM_MUTATE(ztr_from(&s, "aXbXc"), ztr_replace_first(&s, "X", ztr_cstr(&s) + 4), "acbXc");
    OOM_MUTATE(ztr_from(&s, "a-b-c"), ztr_replace_all(&s, "-", "+"), "a+b+c");
    OOM_MUTATE(ztr_from(&s, "a-b-c"), ztr_replace_all(&s, "-", "<=======>"),
               "a<=======>b<=======>c");
    OOM_MUTATE(ztr_from(&s, "a--b--c" H16), ztr_replace_all(&s, "--", ""), "abc" H16);
    OOM_MUTATE(ztr_from(&s, "abc"), ztr_reserve(&s, 100), "abc");
    OOM_MUTATE(ztr_from(&s, H16), ztr_reserve(&s, 1000), H16);
    PASS();
}

TEST oom_shrink_to_fit_keeps_buffer_when_realloc_fails(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_with_cap(&s, 500));
    ASSERT_EQ(ZTR_OK, ztr_append(&s, LONG_STR));
    oom_countdown = 0;
    ztr_shrink_to_fit(&s); /* realloc fails: must keep the old buffer */
    oom_countdown = -1;
    ASSERT_EQ((size_t)500, ztr_capacity(&s));
    ASSERT_STR_EQ(LONG_STR, ztr_cstr(&s));
    ztr_shrink_to_fit(&s);
    ASSERT_EQ(strlen(LONG_STR), ztr_capacity(&s));
    ASSERT_STR_EQ(LONG_STR, ztr_cstr(&s));
    ztr_free(&s);
    ASSERT_EQ(0L, oom_live);
    PASS();
}

TEST oom_split_alloc(void) {
    ztr src;
    ASSERT_EQ(ZTR_OK, ztr_from(&src, H16 "," LONG_STR "," H16 ",tail"));
    for (size_t max_parts = 0; max_parts <= 3; max_parts += 3) {
        long base = oom_live;
        bool done = false;
        for (long k = 0; !done && k < 16; k++) {
            ztr *parts = (ztr *)(void *)&src; /* sentinel: must stay untouched on error */
            size_t count = 12345;
            long f0 = oom_failures;
            oom_countdown = k;
            ztr_err e = ztr_split_alloc(&src, ",", &parts, &count, max_parts);
            oom_countdown = -1;
            if (oom_failures == f0) {
                ASSERT_EQ(ZTR_OK, e);
                ASSERT_EQ(max_parts ? (size_t)3 : (size_t)4, count);
                ASSERT_STR_EQ(H16, ztr_cstr(&parts[0]));
                ASSERT_STR_EQ(LONG_STR, ztr_cstr(&parts[1]));
                ASSERT_STR_EQ(max_parts ? H16 ",tail" : H16, ztr_cstr(&parts[2]));
                ztr_split_free(parts, count);
                done = true;
            } else {
                ASSERT_EQ(ZTR_ERR_ALLOC, e);
                ASSERT_EQ((void *)&src, (void *)parts); /* outputs untouched */
                ASSERT_EQ((size_t)12345, count);
            }
            ASSERT_EQ(base, oom_live); /* partially built parts were released */
        }
        ASSERT(done);
    }
    ztr_free(&src);
    ASSERT_EQ(0L, oom_live);
    PASS();
}

TEST oom_join(void) {
    ztr parts[3];
    ASSERT_EQ(ZTR_OK, ztr_from(&parts[0], H16));
    ASSERT_EQ(ZTR_OK, ztr_from(&parts[1], "b"));
    ASSERT_EQ(ZTR_OK, ztr_from(&parts[2], H16));
    const char *cparts[3] = {H16, NULL, H16};
    OOM_CONSTRUCT(ztr_join(&s, parts, 3, ", "), H16 ", b, " H16);
    OOM_CONSTRUCT(ztr_join_cstr(&s, cparts, 3, ", "), H16 ", , " H16);
    for (int i = 0; i < 3; i++) {
        ztr_free(&parts[i]);
    }
    ASSERT_EQ(0L, oom_live);
    PASS();
}

TEST oom_detach_sso(void) {
    ztr s;
    ASSERT_EQ(ZTR_OK, ztr_from(&s, "short"));
    char *out = (char *)&s; /* sentinel */
    oom_countdown = 0;
    ASSERT_EQ(ZTR_ERR_ALLOC, ztr_detach(&s, &out));
    oom_countdown = -1;
    ASSERT_EQ((void *)&s, (void *)out);   /* untouched */
    ASSERT_STR_EQ("short", ztr_cstr(&s)); /* s unmodified */
    ASSERT_EQ(ZTR_OK, ztr_detach(&s, &out));
    ASSERT_STR_EQ("short", out);
    ASSERT(ztr_is_empty(&s));
    ZTR_FREE(out);
    ASSERT_EQ(0L, oom_live);
    PASS();
}

#ifndef ZTR_NO_FMT
/* Output longer than any on-stack scratch buffer. */
TEST oom_fmt_long_output(void) {
    static char big[600];
    static char expect[700];
    memset(big, 'q', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';

    OOM_CONSTRUCT(ztr_fmt(&s, "%s", big), big);

    memcpy(expect, H16, 16);
    memcpy(expect + 16, big, sizeof(big));
    OOM_MUTATE(ztr_from(&s, H16), ztr_append_fmt(&s, "%s", big), expect);
    ASSERT_EQ(0L, oom_live);
    PASS();
}
#endif

/* White box: lengths that cannot be reached with real allocations. The parts
 * are forged headers whose lengths sum past ZTR_MAX_LEN; ztr_join must reject
 * them from the lengths alone, before reading any data. */
TEST oom_join_total_length_overflow(void) {
    char dummy[1] = {0};
    ztr parts[2];
    for (int i = 0; i < 2; i++) {
        parts[i].heap.data = dummy;
        parts[i].heap.cap = ZTR_MAX_LEN;
        parts[i].len = (ZTR_MAX_LEN / 2 + 1) | ZTR_HEAP_BIT;
    }
    ztr out;
    memset(&out, 0xAA, sizeof(out));
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_join(&out, parts, 2, ""));
    /* separator contribution overflows: (count - 1) * sep_len */
    parts[0].len = (ZTR_MAX_LEN - 1) | ZTR_HEAP_BIT;
    parts[1].len = 0 | ZTR_HEAP_BIT;
    ASSERT_EQ(ZTR_ERR_OVERFLOW, ztr_join(&out, parts, 2, "--"));
    ASSERT_EQ(0L, oom_live);
    PASS();
}

SUITE(oom) {
    RUN_TEST(oom_constructors);
    RUN_TEST(oom_assign);
    RUN_TEST(oom_append);
    RUN_TEST(oom_insert_replace_reserve);
    RUN_TEST(oom_shrink_to_fit_keeps_buffer_when_realloc_fails);
    RUN_TEST(oom_split_alloc);
    RUN_TEST(oom_join);
    RUN_TEST(oom_detach_sso);
#ifndef ZTR_NO_FMT
    RUN_TEST(oom_fmt_long_output);
#endif
    RUN_TEST(oom_join_total_length_overflow);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(oom);
    GREATEST_MAIN_END();
}
