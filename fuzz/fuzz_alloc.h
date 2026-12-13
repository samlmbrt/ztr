/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Samuel Lambert */

/* Allocator for the model-based fuzz harness (fuzz_ops.c), force-included into the
 * harness's own build of ztr.c: fault injection, live-allocation accounting, a realloc
 * that always moves, and pattern-filled fresh memory. The functions are defined in
 * fuzz_ops.c. */
#ifndef ZTR_FUZZ_ALLOC_H
#define ZTR_FUZZ_ALLOC_H

#include <stddef.h>

void *fz_malloc(size_t n);
void *fz_realloc(void *p, size_t n);
void fz_free(void *p);

#define ZTR_MALLOC(size) fz_malloc(size)
#define ZTR_REALLOC(ptr, size) fz_realloc(ptr, size)
#define ZTR_FREE(ptr) fz_free(ptr)

#endif /* ZTR_FUZZ_ALLOC_H */
