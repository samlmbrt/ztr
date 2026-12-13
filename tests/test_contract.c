/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Samuel Lambert */

/* Debug-build contract checks: a NULL ztr pointer or a broken invariant must stop
 * the program with an assert, not continue on corrupt state.
 *
 * Every case runs in a forked child, and passes only if the child is killed by
 * SIGABRT after printing an assertion message. A crash (SIGSEGV), a sanitizer
 * report (which on some platforms also ends in SIGABRT) or a normal return all
 * count as failures, so this distinguishes "asserted" from "happened to crash".
 * When the library is built with NDEBUG the checks are compiled out and the cases
 * are skipped; the control cases still run. POSIX only. */

#define _POSIX_C_SOURCE 200809L

#include "ztr.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define LONG_STR "this string is long enough to live on the heap, not inline"

/* Read through volatile so the compiler cannot see the NULL at the call site. */
static ztr *volatile null_ztr = NULL;
static void *volatile null_ptr = NULL;

/* ---- Cases that must assert ---- */

static void null_len(void) { (void)ztr_len(null_ztr); }
static void null_cstr(void) { (void)ztr_cstr(null_ztr); }
static void null_capacity(void) { (void)ztr_capacity(null_ztr); }
static void null_is_empty(void) { (void)ztr_is_empty(null_ztr); }
static void null_at(void) { (void)ztr_at(null_ztr, 0); }
static void null_data_mut(void) { (void)ztr_data_mut(null_ztr); }
static void null_append_byte(void) { (void)ztr_append_byte(null_ztr, 'x'); }
static void null_init(void) { ztr_init(null_ztr); }
static void null_append(void) { (void)ztr_append(null_ztr, "x"); }
static void null_find(void) { (void)ztr_find(null_ztr, "x", 0); }
static void null_clear(void) { ztr_clear(null_ztr); }
static void null_reserve(void) { (void)ztr_reserve(null_ztr, 100); }
static void null_is_ascii(void) { (void)ztr_is_ascii(null_ztr); }

static void null_eq_rhs(void) {
    ztr s;
    ztr_init(&s);
    (void)ztr_eq(&s, null_ztr);
}

static void null_clone_dst(void) {
    ztr s;
    ztr_init(&s);
    (void)ztr_clone(null_ztr, &s);
}

static void null_substr_out(void) {
    ztr s;
    ztr_init(&s);
    (void)ztr_substr(null_ztr, &s, 0, 1);
}

static void null_utf8_len_out(void) {
    ztr s;
    ztr_init(&s);
    (void)ztr_utf8_len((size_t *)null_ptr, &s);
}

static void null_detach_out(void) {
    ztr s;
    ztr_init(&s);
    (void)ztr_detach(&s, (char **)null_ptr);
}

static void null_split_next_part(void) {
    ztr s;
    ztr_split_iter it;
    size_t part_len;
    ztr_init(&s);
    ztr_split_begin(&it, &s, ",");
    (void)ztr_split_next(&it, (const char **)null_ptr, &part_len);
}

static void null_view_split_iter(void) {
    ztr_view tok;
    (void)ztr_view_split_next((ztr_view_split_iter *)null_ptr, &tok);
}

static void null_join_parts(void) {
    ztr out;
    (void)ztr_join(&out, (const ztr *)null_ptr, 2, ",");
}

static void missing_terminator_sso(void) {
    ztr s;
    (void)ztr_from(&s, "abc");
    ztr_data_mut(&s)[3] = 'x'; /* overwrite the terminator without ztr_set_len */
    (void)ztr_append(&s, "y");
}

static void missing_terminator_heap(void) {
    ztr s;
    (void)ztr_from(&s, LONG_STR);
    ztr_data_mut(&s)[ztr_len(&s)] = 'x';
    (void)ztr_find(&s, "x", 0);
}

static void length_beyond_capacity(void) {
    ztr s;
    ztr_init(&s);
    s.len = ZTR_SSO_CAP + 1; /* SSO mode with a length that cannot fit */
    (void)ztr_is_ascii(&s);
}

static void heap_mode_without_buffer(void) {
    ztr s;
    memset(&s, 0, sizeof(s));
    s.len = ZTR_HEAP_BIT; /* claims heap storage, data pointer is NULL */
    ztr_clear(&s);
}

/* ---- Controls: valid use must not assert ---- */

static void control_valid_use(void) {
    ztr s;
    ztr out;
    ztr_view_split_iter vit;
    ztr_view tok;
    size_t n = 0;
    (void)ztr_from(&s, "a,b");
    (void)ztr_append(&s, LONG_STR);
    (void)ztr_find(&s, NULL, 0); /* a NULL C string is the empty string */
    (void)ztr_replace_all(&s, ",", NULL);
    (void)ztr_utf8_len(&n, &s);
    (void)ztr_join(&out, NULL, 0, ","); /* no parts: NULL array is fine */
    ztr_view_split_begin_cstr(&vit, ztr_view_from_ztr(NULL), NULL);
    (void)ztr_view_split_next(&vit, &tok);
    ztr_free(&out);
    ztr_free(&s);
    ztr_free(NULL); /* documented no-op */
    ztr_split_free(NULL, 0);
}

static void control_set_len_restores_terminator(void) {
    /* The ztr_data_mut workflow: write past the old terminator, then ztr_set_len. */
    ztr s;
    (void)ztr_from(&s, "abc");
    memcpy(ztr_data_mut(&s) + 3, "defg", 4);
    if (ztr_set_len(&s, 7) != ZTR_OK || strcmp(ztr_cstr(&s), "abcdefg") != 0) {
        abort();
    }
    (void)ztr_append(&s, "h");
    ztr_free(&s);
}

/* ---- Runner ---- */

typedef enum { EXIT_CLEAN, EXIT_ASSERT, EXIT_OTHER } outcome;

/* Does the child's stderr output contain an assertion message? Every libc words it
   differently ("Assertion failed: (x)", "Assertion `x' failed."), but all of them
   say "ssertion"; sanitizer reports do not. */
static int is_assert_message(const char *text) { return strstr(text, "ssertion") != NULL; }

static outcome run_in_child(void (*fn)(void)) {
    int fds[2];
    if (pipe(fds) != 0) {
        perror("pipe");
        exit(2);
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(2);
    }
    if (pid == 0) {
        /* The child's stderr (assert message, sanitizer report) goes to the parent. */
        (void)close(fds[0]);
        (void)dup2(fds[1], STDERR_FILENO);
        (void)close(fds[1]);
        fn();
        _exit(0);
    }
    (void)close(fds[1]);

    /* Keep the first few kilobytes, drain the rest so the child never blocks. */
    char text[4096];
    size_t used = 0;
    for (;;) {
        char chunk[512];
        ssize_t got = read(fds[0], chunk, sizeof(chunk));
        if (got <= 0) {
            break;
        }
        size_t room = sizeof(text) - 1 - used;
        size_t keep = (size_t)got < room ? (size_t)got : room;
        memcpy(text + used, chunk, keep);
        used += keep;
    }
    text[used] = '\0';
    (void)close(fds[0]);

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        perror("waitpid");
        exit(2);
    }
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && is_assert_message(text)) {
        return EXIT_ASSERT;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return EXIT_CLEAN;
    }
    return EXIT_OTHER;
}

#define CASE(fn) {#fn, fn}

int main(void) {
    static const struct {
        const char *name;
        void (*fn)(void);
    } must_assert[] =
        {
            CASE(null_len),
            CASE(null_cstr),
            CASE(null_capacity),
            CASE(null_is_empty),
            CASE(null_at),
            CASE(null_data_mut),
            CASE(null_append_byte),
            CASE(null_init),
            CASE(null_append),
            CASE(null_find),
            CASE(null_clear),
            CASE(null_reserve),
            CASE(null_is_ascii),
            CASE(null_eq_rhs),
            CASE(null_clone_dst),
            CASE(null_substr_out),
            CASE(null_utf8_len_out),
            CASE(null_detach_out),
            CASE(null_split_next_part),
            CASE(null_view_split_iter),
            CASE(null_join_parts),
            CASE(missing_terminator_sso),
            CASE(missing_terminator_heap),
            CASE(length_beyond_capacity),
            CASE(heap_mode_without_buffer),
        },
      must_not_assert[] = {
          CASE(control_valid_use),
          CASE(control_set_len_restores_terminator),
      };
    int failures = 0;
    size_t ran = 0;

    for (size_t i = 0; i < sizeof(must_not_assert) / sizeof(must_not_assert[0]); i++) {
        if (run_in_child(must_not_assert[i].fn) != EXIT_CLEAN) {
            printf("FAIL %s: valid use did not return normally\n", must_not_assert[i].name);
            failures++;
        }
        ran++;
    }

#ifdef NDEBUG
    printf("contract checks are compiled out (NDEBUG): %zu assert cases skipped\n",
           sizeof(must_assert) / sizeof(must_assert[0]));
#else
    for (size_t i = 0; i < sizeof(must_assert) / sizeof(must_assert[0]); i++) {
        outcome got = run_in_child(must_assert[i].fn);
        if (got != EXIT_ASSERT) {
            printf("FAIL %s: expected an assert, got %s\n", must_assert[i].name,
                   got == EXIT_CLEAN ? "a normal return" : "a crash or another exit");
            failures++;
        }
        ran++;
    }
#endif

    printf("%zu contract cases, %d failed\n", ran, failures);
    return failures == 0 ? 0 : 1;
}
