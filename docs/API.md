# ZTR v1.4 API Reference

## 1. Overview

`ztr` is a modern, ergonomic, secure string library for C. It provides a mutable, owning string type with small string optimization (SSO), UTF-8 awareness, and safe-by-default error handling.

### Design Goals

- Modern ergonomics inspired by C++ `std::string`, Rust `String`, Kotlin `String`
- Small and focused — two files, ~1800 lines of implementation
- Performant enough for embedded and constrained devices (Cortex-M4+)
- Secure by default — safe APIs, no hidden undefined behavior
- Seamless interop with `const char*` / existing C APIs
- General purpose

### Target

- **Language:** C11 (requires `_Static_assert`, anonymous unions)
- **Platforms:** Any with standard user-space virtual memory
- **Dependencies:** C11 standard library only (`<string.h>`, `<stdlib.h>`, `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`, `<limits.h>`, `<assert.h>`)
- **Optional dependencies:** `<stdio.h>` and `<stdarg.h>` (only when `ZTR_NO_FMT` is not defined)

### Library Structure

- `ztr.h` — public API, struct definition, and `static inline` hot accessors
- `ztr.c` — implementation

The following functions are inlined in the header for performance: `ztr_len`, `ztr_cstr`, `ztr_is_empty`, `ztr_capacity`, `ztr_at`, `ztr_append_byte` (fast path only), and `ztr_data_mut`.

---

## 2. Compile-Time Configuration

```c
// Custom allocator (default: malloc/realloc/free)
#ifndef ZTR_MALLOC
  #define ZTR_MALLOC(size)           malloc(size)
#endif
#ifndef ZTR_REALLOC
  #define ZTR_REALLOC(ptr, size)     realloc(ptr, size)
#endif
#ifndef ZTR_FREE
  #define ZTR_FREE(ptr)              free(ptr)
#endif

// Growth factor (default: 1.5x = 3/2)
#ifndef ZTR_GROWTH_NUM
  #define ZTR_GROWTH_NUM  3
#endif
#ifndef ZTR_GROWTH_DEN
  #define ZTR_GROWTH_DEN  2
#endif

// Minimum heap allocation (default: 64 bytes)
#ifndef ZTR_MIN_HEAP_CAP
  #define ZTR_MIN_HEAP_CAP  64
#endif

// Feature gates
// Define ZTR_NO_FMT to EXCLUDE printf-based functions (ztr_fmt, ztr_append_fmt).
// When not defined, formatting functions are available (default).
// This saves 8-20KB of flash on embedded toolchains that link printf eagerly.
// #define ZTR_NO_FMT
```

---

## 3. Data Structure

### Layout

```c
#include <limits.h>

#define ZTR_HEAP_BIT   ((size_t)1 << (sizeof(size_t) * CHAR_BIT - 1))
#define ZTR_MAX_LEN    (SIZE_MAX >> 1)                      // max representable length
#define ZTR_SSO_CAP    (sizeof(char*) + sizeof(size_t) - 1)
// 15 on 64-bit (LP64), 7 on 32-bit (ILP32)

_Static_assert(sizeof(size_t) >= 2, "ztr requires size_t of at least 16 bits");

typedef struct ztr {
    size_t len;   // High bit: 1 = heap mode, 0 = SSO mode. Remaining bits: byte length.
    union {
        struct {
            char   *data;   // heap-allocated buffer (always null-terminated)
            size_t  cap;    // capacity in bytes (excludes null terminator)
        } heap;
        char sso[sizeof(char*) + sizeof(size_t)];
        // SSO inline buffer. 16 bytes on 64-bit, 8 on 32-bit.
    };
} ztr;

_Static_assert(sizeof(ztr) == sizeof(size_t) * 3, "unexpected ztr struct size");
```

### Properties

| Property              | Value                                                                |
| --------------------- | -------------------------------------------------------------------- |
| `sizeof(ztr)`         | 24 on 64-bit, 12 on 32-bit                                           |
| SSO capacity          | 15 bytes (64-bit), 7 bytes (32-bit), excluding null terminator       |
| Maximum string length | `ZTR_MAX_LEN` = `SIZE_MAX >> 1` (~4.6 EB on 64-bit, ~1 GB on 32-bit) |
| Zero-initialized      | `ztr s = {0}` is a valid empty SSO string                            |
| `ztr_len` cost        | 1 load + 1 AND, zero branches                                        |
| Pointer assumptions   | `sizeof(char *) == sizeof(size_t)`, checked by a static assert       |
| Endianness concerns   | None                                                                 |

### Discriminator

The high bit of the `len` field serves as the mode discriminator:

- `len & ZTR_HEAP_BIT` is set: **heap mode**. String data lives at `heap.data`, capacity is tracked in `heap.cap`.
- `len & ZTR_HEAP_BIT` is clear: **SSO mode**. String data lives inline in `sso[]`.

The actual byte length is always `len & ~ZTR_HEAP_BIT`.

### SSO Details

- SSO buffer: `sso[0]` through `sso[sizeof(char*) + sizeof(size_t) - 1]`
- String content occupies `sso[0]` through `sso[len - 1]`
- Null terminator at `sso[len]`
- Maximum SSO string length: `ZTR_SSO_CAP` (15 bytes on 64-bit, 7 bytes on 32-bit). This is the buffer size minus one byte reserved for the null terminator.

### Invariants

1. **Always null-terminated.** In SSO mode: `sso[len] == '\0'`. In heap mode: `data[len] == '\0'`.
2. **`ztr_free()` resets to `{0}`.** A freed `ztr` is a valid empty SSO string. Double-free is safe. Use-after-free reads an empty string.
3. **Strong error guarantee.** On error, the `ztr` is unmodified.
4. **Null terminator maintained.** Every public API call preserves the null terminator invariant.

### Internal Helpers

```c
static inline bool ztr_p_is_heap(const ztr *s) {
    return (s->len & ZTR_HEAP_BIT) != 0;
}
```

---

## 4. Error Handling

```c
typedef enum {
    ZTR_OK = 0,           // success
    ZTR_ERR_ALLOC,        // malloc/realloc failed
    ZTR_ERR_NULL_ARG,     // NULL passed where non-NULL required
    ZTR_ERR_OUT_OF_RANGE, // index or range out of bounds
    ZTR_ERR_INVALID_UTF8, // byte sequence is not valid UTF-8
    ZTR_ERR_OVERFLOW,     // size computation would overflow
} ztr_err;
```

### Rules

- Functions that **cannot fail** return their value directly (`size_t`, `bool`, `const char*`, `void`).
- Functions that **can fail** return `ztr_err`. Output goes through pointer parameters.
- On error, output parameters are untouched and the `ztr` being mutated is unmodified (strong guarantee). Two exceptions: a function that constructs a string (`ztr_from`, `ztr_from_buf`, `ztr_with_cap`, `ztr_fmt`, `ztr_clone`, `ztr_substr` into a different object, `ztr_join`, `ztr_join_cstr`) leaves its destination as a valid empty string on error, so `ztr_free` on it is always safe; and `ztr_utf8_next` reports a malformed sequence through `*cp` and advances `*pos` (see 6.9).
- `ZTR_OK == 0`, so `if (ztr_func(...))` checks for error.

### NULL arguments

- **A NULL C string is the empty string.** Wherever a function takes a `const char *` C string (the needle of `ztr_find`, `ztr_rfind`, `ztr_contains`, `ztr_count`; the prefix, suffix, delimiter, replacement and separator arguments; the format of `ztr_fmt` / `ztr_append_fmt`; the string given to `ztr_from`, `ztr_append`, `ztr_insert`, `ztr_eq_cstr`, `ztr_cmp_cstr`), `NULL` behaves exactly like `""`, in every build. `ztr_assign(s, NULL)` additionally releases the heap buffer, like `ztr_free`.
- **A NULL buffer with a length** (`ztr_from_buf`, `ztr_assign_buf`, `ztr_append_buf`, `ztr_insert_buf`) is the empty string when the length is 0 and `ZTR_ERR_NULL_ARG` otherwise.
- **Everything else must not be NULL:** pointers to a `ztr`, iterators and output parameters. The exceptions are `ztr_free(NULL)` and `ztr_split_free(NULL, n)`, which do nothing, `ztr_view_from_ztr(NULL)`, which returns `ZTR_VIEW_EMPTY`, and the `parts` array of `ztr_join` / `ztr_join_cstr` when `count` is 0. Passing NULL anywhere else is a contract violation. Debug builds (`NDEBUG` not defined) stop with an `assert`; with `NDEBUG` the check is compiled out and the behaviour is undefined. See "Debug Invariant Checks" in section 11.

---

## 5. Constants

```c
#define ZTR_SSO_CAP     (sizeof(char*) + sizeof(size_t) - 1)  // 15 or 7
#define ZTR_MAX_LEN     (SIZE_MAX >> 1)                        // max representable string length
#define ZTR_NPOS        ((size_t)-1)                           // "not found" sentinel

// Printf helpers for ztr (mirrors ZTR_VIEW_FMT/ZTR_VIEW_ARG).
// len is clamped to INT_MAX to prevent sign-change UB in printf.
// ZTR_ARG evaluates its argument more than once: pass a plain pointer, not an
// expression with side effects.
#define ZTR_FMT         "%.*s"
#define ZTR_ARG(s)      (int)(ztr_len(s) > (size_t)INT_MAX             \
                              ? (size_t)INT_MAX : ztr_len(s)),          \
                         ztr_cstr(s)
```

---

## 6. Complete API Surface

### 6.1 Lifecycle

```c
// Initialize to empty string (SSO, no allocation). Equivalent to = {0}.
void ztr_init(ztr *s);
```

```c
// Construct from null-terminated C string. Copies data.
// Precondition: s must be uninitialized or freed. cstr must be null-terminated or NULL.
// NULL cstr produces empty string.
ztr_err ztr_from(ztr *s, const char *cstr);
```

```c
// Construct from a byte buffer with explicit length. Copies data.
// The buffer need not be null-terminated.
// Precondition: s must be uninitialized or freed.
// NULL buf with len == 0 produces an empty string; NULL buf with len > 0
// returns ZTR_ERR_NULL_ARG.
// Returns ZTR_ERR_OVERFLOW if len > ZTR_MAX_LEN.
ztr_err ztr_from_buf(ztr *s, const char *buf, size_t len);
```

```c
// Construct with pre-allocated capacity. String is empty but can hold cap bytes
// without reallocation.
// Precondition: s must be uninitialized or freed.
// Returns ZTR_ERR_OVERFLOW if cap > ZTR_MAX_LEN.
ztr_err ztr_with_cap(ztr *s, size_t cap);
```

```c
// Construct via printf-style formatting.
// Only available when ZTR_NO_FMT is not defined.
// Requires __attribute__((format(printf, 2, 3))) for compile-time format checking.
// Precondition: s must be uninitialized or freed.
// Output shorter than 256 bytes is formatted once, into a 256-byte stack buffer;
// longer output is formatted a second time, straight into its heap buffer.
// Returns ZTR_ERR_OVERFLOW if vsnprintf reports an error (an encoding error, or
// output longer than INT_MAX).
ztr_err ztr_fmt(ztr *s, const char *fmt, ...);
```

```c
// Deep copy. Precondition: dst must be uninitialized or freed.
// Aliasing: dst == src is allowed (no-op).
ztr_err ztr_clone(ztr *dst, const ztr *src);
```

```c
// Overwrite contents of an already-initialized ztr. Frees old content if needed.
// This is the safe way to reassign a string to a new value.
// Safe when cstr points into s (self-assignment).
// NULL cstr clears the string and releases its heap buffer (like ztr_free).
ztr_err ztr_assign(ztr *s, const char *cstr);
```

```c
// Overwrite contents from a byte buffer with explicit length. Frees old content if needed.
// When the new content fits the current capacity it is copied in place: no
// allocation, the capacity is kept, and the call cannot fail.
// Safe when buf points into s (self-assignment).
// NULL buf with len == 0 clears the string (matches ztr_assign(s, NULL) behavior).
// NULL buf with len > 0 returns ZTR_ERR_NULL_ARG.
ztr_err ztr_assign_buf(ztr *s, const char *buf, size_t len);
```

```c
// Transfer ownership from src to dst. Frees any existing content in dst.
// After the call, src is reset to empty. If dst == src, this is a no-op.
void ztr_move(ztr *dst, ztr *src);
```

```c
// Free heap memory (if any). Reset to valid empty SSO state.
// Safe on NULL (no-op). Safe on zero-initialized. Safe to call multiple times.
void ztr_free(ztr *s);
```

### 6.2 Accessors (static inline, infallible)

```c
// Byte length, excluding null terminator. O(1), zero branches.
static inline size_t ztr_len(const ztr *s) {
    return s->len & ~ZTR_HEAP_BIT;
}
```

```c
// Pointer to null-terminated string data. O(1).
// Returned pointer valid until next mutating call on s.
static inline const char *ztr_cstr(const ztr *s) {
    return ztr_p_is_heap(s) ? s->heap.data : s->sso;
}
```

```c
// Is the string empty (length == 0)?
static inline bool ztr_is_empty(const ztr *s) {
    return ztr_len(s) == 0;
}
```

```c
// Current capacity in bytes (excludes null terminator). O(1).
// For SSO strings, returns ZTR_SSO_CAP.
static inline size_t ztr_capacity(const ztr *s) {
    return ztr_p_is_heap(s) ? s->heap.cap : ZTR_SSO_CAP;
}
```

```c
// Byte at index i. Returns '\0' if i >= len.
// Note: indistinguishable from an embedded null at position i. Use ztr_len for bounds.
static inline char ztr_at(const ztr *s, size_t i) {
    return (i < ztr_len(s)) ? ztr_cstr(s)[i] : '\0';
}
```

```c
// Human-readable error description. Returns a static string literal. Never NULL.
const char *ztr_err_str(ztr_err err);
```

### 6.3 Comparison

```c
// Content equality. Checks length first, then memcmp. Not constant-time.
bool ztr_eq(const ztr *a, const ztr *b);

// Content equality against a null-terminated C string.
bool ztr_eq_cstr(const ztr *s, const char *cstr);

// Lexicographic comparison. Returns <0, 0, or >0 (like strcmp).
int ztr_cmp(const ztr *a, const ztr *b);

// Lexicographic comparison against a null-terminated C string.
int ztr_cmp_cstr(const ztr *s, const char *cstr);

// ASCII case-insensitive equality. Folds only A-Z and a-z; non-ASCII bytes
// are compared as-is.
bool ztr_eq_ascii_nocase(const ztr *a, const ztr *b);
```

### 6.4 Search

All search functions use byte offsets and return `ZTR_NPOS` (`(size_t)-1`) when not found.

**Empty needle behavior:** Passing an empty string `""` (or `NULL`, which means the same) as needle:

- `ztr_find`: returns `start` if `start <= len`, otherwise `ZTR_NPOS`.
- `ztr_rfind`: returns `start` if `start <= len`, otherwise `ztr_len(s)`.
- `ztr_contains`: returns `true`.
- `ztr_starts_with` / `ztr_ends_with`: returns `true`.
- `ztr_count`: returns `0` (no meaningful occurrences to count).
- `ztr_replace_first` / `ztr_replace_all` with empty needle: no-op, returns `ZTR_OK`.
- `ztr_split_begin` with empty delimiter: yields the entire string as a single token.

```c
// Find first occurrence of needle starting at byte offset start.
// Returns byte index or ZTR_NPOS.
// Algorithm: memchr to skip to candidate positions, then verify. When false
// candidates pile up (periodic or adversarial input), the search switches to a
// rarest-byte filter and then to Two-Way string matching, so the worst case is
// O(n + m) time with O(1) extra space. The same bound holds for every function
// built on it (rfind, contains, count, replace, split).
size_t ztr_find(const ztr *s, const char *needle, size_t start);

// Find last occurrence of needle at or before byte offset start.
// start is the rightmost byte position to consider as a match start.
// Pass ZTR_NPOS to search the entire string from the end.
size_t ztr_rfind(const ztr *s, const char *needle, size_t start);

// Does the string contain needle?
bool ztr_contains(const ztr *s, const char *needle);

// Does the string start with prefix?
bool ztr_starts_with(const ztr *s, const char *prefix);

// Does the string end with suffix?
bool ztr_ends_with(const ztr *s, const char *suffix);

// Count non-overlapping occurrences of needle (left-to-right).
size_t ztr_count(const ztr *s, const char *needle);
```

### 6.5 Mutation

Mutation functions that can fail return `ztr_err`. On error, `s` is unmodified (strong guarantee). Operations that cannot fail (`ztr_erase`, `ztr_clear`, `ztr_truncate`, `ztr_shrink_to_fit`) return `void`: the first three never allocate, and `ztr_shrink_to_fit` may call `ZTR_REALLOC` to give memory back but ignores a failure. All mutation functions are safe when their input arguments point into the string being mutated (e.g., appending a string to itself).

```c
// Append a null-terminated C string. Safe when cstr points into s.
ztr_err ztr_append(ztr *s, const char *cstr);

// Append a byte buffer with explicit length. Safe when buf points into s.
ztr_err ztr_append_buf(ztr *s, const char *buf, size_t len);

// Append another ztr. Safe when s and other are the same object.
ztr_err ztr_append_ztr(ztr *s, const ztr *other);

// Append a single byte.
ztr_err ztr_append_byte(ztr *s, char c);

// Append via printf-style formatting.
// Only available when ZTR_NO_FMT is not defined.
// Requires __attribute__((format(printf, 2, 3))) for compile-time format checking.
// Safe when an argument points into s, e.g. ztr_append_fmt(&s, "%s", ztr_cstr(&s)):
// s is not touched until formatting has finished. Output shorter than 256 bytes
// is formatted once, into a 256-byte stack buffer; longer output goes through a
// temporary heap block.
// Returns ZTR_ERR_OVERFLOW if vsnprintf reports an error.
ztr_err ztr_append_fmt(ztr *s, const char *fmt, ...);

// Insert a C string at byte position pos. Safe when cstr points into s.
// Returns ZTR_ERR_OUT_OF_RANGE if pos > ztr_len(s), also when cstr is empty or
// NULL: the position is validated before anything else.
ztr_err ztr_insert(ztr *s, size_t pos, const char *cstr);

// Insert a byte buffer with explicit length at byte position pos. Safe when buf
// points into s. Errors, in this order: ZTR_ERR_OUT_OF_RANGE if pos > ztr_len(s)
// (also when len is 0); ZTR_ERR_NULL_ARG if buf is NULL and len > 0.
ztr_err ztr_insert_buf(ztr *s, size_t pos, const char *buf, size_t len);

// Remove count bytes starting at byte position pos.
// Clamps: if pos >= len, no-op. If pos + count > len, removes to end.
void ztr_erase(ztr *s, size_t pos, size_t count);

// Replace the first occurrence of needle with replacement.
// Safe when needle or replacement point into s.
// Returns ZTR_OK if needle is not found (no-op).
ztr_err ztr_replace_first(ztr *s, const char *needle, const char *replacement);

// Replace all non-overlapping occurrences of needle (left-to-right) with
// replacement.
// - Replacement not longer than the needle: the string is rewritten in place in
//   one pass. No allocation, so it cannot fail, and the capacity is kept (call
//   ztr_shrink_to_fit to give memory back).
// - Replacement longer than the needle (or an argument that points into s): two
//   passes (count, then build) and one allocation. When at least one match is
//   found the result is built in a new exact-fit buffer, so reserved capacity is
//   not kept and ZTR_ERR_ALLOC is possible.
// Safe when needle or replacement point into s.
// Empty needle is a no-op (returns ZTR_OK).
ztr_err ztr_replace_all(ztr *s, const char *needle, const char *replacement);

// Set length to 0. Does not free memory (preserves capacity). Never fails.
void ztr_clear(ztr *s);

// Truncate to new_len bytes. No-op if new_len >= current length. Never fails.
void ztr_truncate(ztr *s, size_t new_len);

// Ensure capacity for at least cap bytes of content (excluding null terminator).
ztr_err ztr_reserve(ztr *s, size_t cap);

// Reduce capacity to fit current length. May transition from heap to SSO.
// No-op if already in SSO mode or if the current slack is less than 16 bytes.
void ztr_shrink_to_fit(ztr *s);
```

**Why some mutation functions return `void`:** `ztr_erase`, `ztr_clear`, and `ztr_truncate` are shrinking operations that never allocate and therefore cannot fail. `ztr_shrink_to_fit` is `void` because a failed `realloc` when shrinking leaves the original allocation intact — silently keeping the excess capacity is the correct behavior.

### 6.6 Transformation (in-place, never allocate)

```c
// Remove leading and trailing ASCII whitespace.
// ASCII whitespace: ' ', '\t', '\n', '\r', '\v', '\f'.
void ztr_trim(ztr *s);

// Remove leading ASCII whitespace.
void ztr_trim_start(ztr *s);

// Remove trailing ASCII whitespace.
void ztr_trim_end(ztr *s);

// Convert ASCII a-z to A-Z in place. Non-ASCII bytes are untouched.
void ztr_to_ascii_upper(ztr *s);

// Convert ASCII A-Z to a-z in place. Non-ASCII bytes are untouched.
void ztr_to_ascii_lower(ztr *s);
```

### 6.7 Extraction

Output parameters use output-first convention.

```c
// Extract substring. out receives bytes s[pos..pos+count).
// Clamps: if pos+count > len, takes to end. If pos >= len, out is empty.
// Precondition: out must be uninitialized or freed, or be s itself;
// ztr_substr(&s, &s, pos, count) narrows s in place without allocating.
ztr_err ztr_substr(ztr *out, const ztr *s, size_t pos, size_t count);
```

### 6.8 Split and Join

#### Zero-allocation split iterator (primary API)

**Lifetime contract:** The source `ztr` passed to `ztr_split_begin` must not be modified or freed for the lifetime of the iterator. The `const char*` pointers returned by `ztr_split_next` point directly into the source string's buffer — they are invalidated if the source is mutated, freed, or goes out of scope. The iterator is a value type (48 bytes on 64-bit) and can be stack-allocated.

```c
typedef struct {
    const char *ztr_p_src;
    size_t      ztr_p_src_len;
    const char *ztr_p_delim;
    size_t      ztr_p_delim_len;
    size_t      ztr_p_pos;
    bool        ztr_p_done;
} ztr_split_iter;

_Static_assert(sizeof(ztr_split_iter) <= 48, "ztr_split_iter size check");

// Initialize a split iterator.
void ztr_split_begin(ztr_split_iter *it, const ztr *s, const char *delim);

// Get next token. Returns false when done.
// *part points into the original string (not a copy). *part_len is the token length.
bool ztr_split_next(ztr_split_iter *it, const char **part, size_t *part_len);
```

#### Allocating split (convenience wrapper)

```c
// Split into array of ztr. Library allocates the array.
// max_parts: maximum number of parts to produce. 0 means unlimited (split on
//   every occurrence). The last part contains the remainder of the string.
// Returns count through *count. Caller must call ztr_split_free.
// The array costs sizeof(ztr) (24 bytes on 64-bit) per part, so a string of n
// delimiters needs about 24 * n bytes: for untrusted input pass max_parts or
// use the iterator.
ztr_err ztr_split_alloc(const ztr *s, const char *delim,
                         ztr **parts, size_t *count, size_t max_parts);

// Free array returned by ztr_split_alloc.
void ztr_split_free(ztr *parts, size_t count);
```

#### Join

```c
// Join count strings with separator. Output-first convention.
// Precondition: out must be uninitialized or freed, and must not be one of parts.
// NULL sep means no separator.
ztr_err ztr_join(ztr *out, const ztr *parts, size_t count, const char *sep);

// Join C string array with separator. Same precondition on out. A NULL entry in
// parts is treated as an empty string.
ztr_err ztr_join_cstr(ztr *out, const char *const *parts, size_t count, const char *sep);
```

### 6.9 UTF-8

```c
// Validate that contents are well-formed UTF-8.
// Rejects: overlong encodings, surrogate halves (U+D800-U+DFFF),
// codepoints > U+10FFFF.
bool ztr_is_valid_utf8(const ztr *s);

// Count UTF-8 codepoints. O(n).
// Returns ZTR_ERR_INVALID_UTF8 if not valid UTF-8.
ztr_err ztr_utf8_len(size_t *out, const ztr *s);

// Decode one codepoint starting at byte position *pos. Advances *pos past it.
// On success: *cp is the codepoint, *pos advanced by 1-4 bytes.
// On error (malformed): *cp is U+FFFD, *pos advanced by 1 byte
//   (prevents infinite loops in iteration).
// Returns ZTR_ERR_OUT_OF_RANGE if *pos >= len.
// Returns ZTR_ERR_INVALID_UTF8 on malformed sequence.
ztr_err ztr_utf8_next(const ztr *s, size_t *pos, uint32_t *cp);

// Encode one codepoint as UTF-8 and append it.
// Returns ZTR_ERR_INVALID_UTF8 for surrogates or codepoints > U+10FFFF.
ztr_err ztr_utf8_append(ztr *s, uint32_t codepoint);
```

### 6.10 Interop and Advanced

```c
// Mutable pointer to internal buffer. O(1).
//
// WARNING — ADVANCED/UNSAFE:
//   - Caller must not write past ztr_capacity(s) bytes.
//   - Caller must not corrupt the null terminator.
//   - Caller MUST call ztr_set_len() after writing to update the length.
//   - The returned pointer is INVALIDATED by ANY mutating call on s
//     (including ztr_append, ztr_reserve, etc.). This is because mutations
//     may trigger an SSO-to-heap transition or reallocation, making the
//     old pointer dangling. Hold the pointer only for the duration of
//     the direct write, then call ztr_set_len and discard the pointer.
//   - For SSO strings, the pointer points into the ztr struct itself.
//     An SSO-to-heap transition makes this pointer point at reinterpreted
//     heap metadata — using it after transition is a memory corruption bug.
static inline char *ztr_data_mut(ztr *s) {
    return ztr_p_is_heap(s) ? s->heap.data : s->sso;
}
```

```c
// Update length after external mutation via ztr_data_mut.
// Validates: len must be <= capacity AND len must be <= ZTR_MAX_LEN.
// Writes null terminator at buf[len] on success.
// Returns ZTR_ERR_OUT_OF_RANGE if len > capacity.
// Returns ZTR_ERR_OVERFLOW if len > ZTR_MAX_LEN (high bit set — would corrupt
//   the discriminator and cause memory corruption).
ztr_err ztr_set_len(ztr *s, size_t len);
```

```c
// Transfer ownership of internal buffer to caller via out-parameter.
// For heap strings: transfers the existing heap pointer (no copy, no allocation).
// For SSO strings: allocates a new buffer and copies (may fail with ZTR_ERR_ALLOC).
// On success: *out receives a malloc'd, null-terminated pointer. Caller must
//   free it with ZTR_FREE (or free() by default). s is reset to empty.
// On failure: *out is untouched, s is unmodified.
ztr_err ztr_detach(ztr *s, char **out);
```

```c
// Swap contents of two strings. Never fails, never allocates.
void ztr_swap(ztr *a, ztr *b);
```

### 6.11 Utility

```c
// True if all bytes are in the ASCII range (0x00-0x7F).
bool ztr_is_ascii(const ztr *s);
```

---

## 7. API Summary Table

| Function              | Returns       | Can Allocate?  | Category       |
| --------------------- | ------------- | -------------- | -------------- |
| `ztr_init`            | `void`        | No             | Lifecycle      |
| `ztr_from`            | `ztr_err`     | Yes            | Lifecycle      |
| `ztr_from_buf`        | `ztr_err`     | Yes            | Lifecycle      |
| `ztr_with_cap`        | `ztr_err`     | Yes            | Lifecycle      |
| `ztr_fmt`             | `ztr_err`     | Yes            | Lifecycle      |
| `ztr_clone`           | `ztr_err`     | Yes            | Lifecycle      |
| `ztr_assign`          | `ztr_err`     | Yes            | Lifecycle      |
| `ztr_assign_buf`      | `ztr_err`     | Yes            | Lifecycle      |
| `ztr_move`            | `void`        | No             | Lifecycle      |
| `ztr_free`            | `void`        | No (frees)     | Lifecycle      |
| `ztr_len`             | `size_t`      | No             | Accessor       |
| `ztr_cstr`            | `const char*` | No             | Accessor       |
| `ztr_is_empty`        | `bool`        | No             | Accessor       |
| `ztr_capacity`        | `size_t`      | No             | Accessor       |
| `ztr_at`              | `char`        | No             | Accessor       |
| `ztr_err_str`         | `const char*` | No             | Error handling |
| `ztr_eq`              | `bool`        | No             | Comparison     |
| `ztr_eq_cstr`         | `bool`        | No             | Comparison     |
| `ztr_cmp`             | `int`         | No             | Comparison     |
| `ztr_cmp_cstr`        | `int`         | No             | Comparison     |
| `ztr_eq_ascii_nocase` | `bool`        | No             | Comparison     |
| `ztr_find`            | `size_t`      | No             | Search         |
| `ztr_rfind`           | `size_t`      | No             | Search         |
| `ztr_contains`        | `bool`        | No             | Search         |
| `ztr_starts_with`     | `bool`        | No             | Search         |
| `ztr_ends_with`       | `bool`        | No             | Search         |
| `ztr_count`           | `size_t`      | No             | Search         |
| `ztr_append`          | `ztr_err`     | Yes            | Mutation       |
| `ztr_append_buf`      | `ztr_err`     | Yes            | Mutation       |
| `ztr_append_ztr`      | `ztr_err`     | Yes            | Mutation       |
| `ztr_append_byte`     | `ztr_err`     | Yes            | Mutation       |
| `ztr_append_fmt`      | `ztr_err`     | Yes            | Mutation       |
| `ztr_insert`          | `ztr_err`     | Yes            | Mutation       |
| `ztr_insert_buf`      | `ztr_err`     | Yes            | Mutation       |
| `ztr_erase`           | `void`        | No             | Mutation       |
| `ztr_replace_first`   | `ztr_err`     | Yes            | Mutation       |
| `ztr_replace_all`     | `ztr_err`     | Yes            | Mutation       |
| `ztr_clear`           | `void`        | No             | Mutation       |
| `ztr_truncate`        | `void`        | No             | Mutation       |
| `ztr_reserve`         | `ztr_err`     | Yes            | Mutation       |
| `ztr_shrink_to_fit`   | `void`        | Realloc only   | Mutation       |
| `ztr_trim`            | `void`        | No             | Transformation |
| `ztr_trim_start`      | `void`        | No             | Transformation |
| `ztr_trim_end`        | `void`        | No             | Transformation |
| `ztr_to_ascii_upper`  | `void`        | No             | Transformation |
| `ztr_to_ascii_lower`  | `void`        | No             | Transformation |
| `ztr_substr`          | `ztr_err`     | Yes            | Extraction     |
| `ztr_split_begin`     | `void`        | No             | Split/Join     |
| `ztr_split_next`      | `bool`        | No             | Split/Join     |
| `ztr_split_alloc`     | `ztr_err`     | Yes            | Split/Join     |
| `ztr_split_free`      | `void`        | No (frees)     | Split/Join     |
| `ztr_join`            | `ztr_err`     | Yes            | Split/Join     |
| `ztr_join_cstr`       | `ztr_err`     | Yes            | Split/Join     |
| `ztr_is_valid_utf8`   | `bool`        | No             | UTF-8          |
| `ztr_utf8_len`        | `ztr_err`     | No             | UTF-8          |
| `ztr_utf8_next`       | `ztr_err`     | No             | UTF-8          |
| `ztr_utf8_append`     | `ztr_err`     | Yes            | UTF-8          |
| `ztr_data_mut`        | `char*`       | No             | Interop        |
| `ztr_set_len`         | `ztr_err`     | No             | Interop        |
| `ztr_detach`          | `ztr_err`     | Yes (SSO case) | Interop        |
| `ztr_swap`            | `void`        | No             | Interop        |
| `ztr_is_ascii`        | `bool`        | No             | Utility        |

**Total: 62 `ztr` functions** (7 `static inline` in header, 55 in `ztr.c`). See section 14 for 40 additional `ztr_view` functions.

---

## 8. Growth Strategy

When heap capacity is exceeded:

```c
new_cap = old_cap + old_cap * (ZTR_GROWTH_NUM - ZTR_GROWTH_DEN) / ZTR_GROWTH_DEN;
if (new_cap < required)        new_cap = required;
if (new_cap < ZTR_MIN_HEAP_CAP) new_cap = ZTR_MIN_HEAP_CAP;  // default: 64
```

The `ZTR_MIN_HEAP_CAP` floor avoids repeated small reallocations when a string slightly exceeds SSO capacity and continues to grow.

---

## 9. Thread Safety

- **Concurrent reads** of the same `ztr` from multiple threads are safe.
- **Concurrent read and write**, or concurrent writes, to the same `ztr` are undefined behavior. The caller must provide external synchronization.
- **Distinct `ztr` instances** are fully independent. No shared global state exists, and no synchronization is needed between threads operating on different strings.
- **Signal safety:** No `ztr` function is safe to call from a signal handler (because `malloc`, `realloc`, and `free` are not async-signal-safe).

---

## 10. Embedded Null Bytes

`ztr` can contain embedded null bytes when constructed via `ztr_from_buf`. The library tracks length explicitly and does not rely on null termination for internal operations. However, there are important interop implications:

- `ztr_cstr()` returns a pointer to the internal buffer. Standard C functions that use `strlen` (such as `printf("%s", ...)`, `strcmp`, etc.) will see the string as truncated at the first embedded null.
- `ztr_append(s, cstr)` uses `strlen(cstr)` to determine the input length. To append data that may contain embedded nulls, use `ztr_append_buf`.
- `ztr_append_ztr` correctly handles embedded nulls because it uses the tracked length rather than `strlen`.
- The null terminator maintained by the library is always at position `buf[len]`, even if earlier bytes are also null.

---

## 11. Security Notes

### Memory Zeroing

`ztr_free()` does **not** zero the buffer contents before freeing. For security-sensitive data (passwords, tokens, keys), the old buffer contents persist in freed memory. Applications handling sensitive data should overwrite the buffer before freeing:

```c
// Manual secure erase before free. Zero the whole capacity, not just the current
// length: bytes past the length can still hold earlier, longer contents.
char *buf = ztr_data_mut(&secret);
explicit_bzero(buf, ztr_capacity(&secret));  // or memset_s, SecureZeroMemory
ztr_free(&secret);
```

Growing a string reallocates, which can leave earlier copies of the data in memory the allocator has already taken back. For secrets, reserve the final capacity up front with `ztr_with_cap` so the buffer never moves.

A dedicated `ztr_free_secure()` using `explicit_bzero` / `memset_s` is planned for v2.

### Debug Invariant Checks

When `NDEBUG` is not defined, contract violations stop the program with an `assert` instead of continuing on corrupt state:

- Every function in `ztr.c` that takes a `ztr` checks it on entry: the pointer is not NULL, the length does not exceed the capacity, a heap-mode string has a buffer, and the byte at `[ztr_len(s)]` is the null terminator. Output parameters and iterators are checked for NULL.
- `ztr_set_len`, `ztr_reserve` and `ztr_free` skip the terminator check. They are part of the `ztr_data_mut` workflow, where the caller may have written over the old terminator and `ztr_set_len` is the call that restores it.
- The inline accessors in `ztr.h` (`ztr_len`, `ztr_cstr`, `ztr_capacity`, `ztr_is_empty`, `ztr_at`, `ztr_data_mut`, `ztr_append_byte`) check only that the pointer is not NULL, so they stay cheap. They follow the `NDEBUG` setting of the file that includes the header; the checks in `ztr.c` follow the setting `ztr.c` was compiled with.

Defining `NDEBUG` removes every check: none of them is a security boundary, and release builds should define it (CMake's `Release` build type does). `tests/test_contract.c` verifies that each kind of violation is caught.

### Discriminator Safety

Any function that writes the `len` field must ensure the high bit is set correctly for the current mode. `ztr_set_len()` rejects lengths >= `ZTR_HEAP_BIT` to prevent discriminator corruption. Internally, `ztr.c` writes the length only through a few helpers (`ztr_p_set_len_sso()`, `ztr_p_set_len_heap()`, and `ztr_p_set_len()` / `ztr_p_add_len()`, which keep the current mode), so the discriminator bit is always correct.

---

## 12. Design Rationale

### Why mutable in-place?

Immutability without garbage collection creates memory management nightmares in C. Every modification requires a separate allocation and free. Mutable in-place is what C programmers expect and avoids hidden copies.

### Why not header-only?

Compile time and binary size. Hot accessors are inlined in the header; everything else lives in `ztr.c`. This keeps compile times low for projects that include `ztr.h` in many translation units.

### Why the high-bit-of-len discriminator?

This design maximizes SSO capacity (15 bytes on 64-bit, 7 on 32-bit) with no assumptions about pointer bit patterns, no endianness concerns, and a branchless `ztr_len` (one load + one AND). An alternative byte-0 tag approach was considered but sacrifices one byte of SSO capacity and requires assumptions about pointer bit patterns.

### Why branchless `ztr_len`?

`ztr_len` is the most frequently called function — used internally by virtually every operation. Making it branchless (one load + one mask) benefits every code path, especially in loops over mixed SSO and heap strings where branch prediction is unreliable.

### Why 1.5x growth?

A 1.5x growth factor allows allocator block reuse: the sum of previously freed blocks exceeds the current allocation after approximately 3 growths. This wastes less memory than 2x on constrained systems while maintaining amortized O(1) appends.

### Why return codes over Result structs?

Returning a struct containing a `ztr` (24 bytes) plus an error code causes ABI issues on some platforms (hidden pointer parameters, register pressure). Return codes are zero-overhead on success and idiomatic C.

### Why ASCII-only case conversion?

Unicode case mapping requires approximately 200 KB of lookup tables and can change string length (e.g., German sharp s uppercases to SS). This belongs in a dedicated Unicode library, not a string container.

### Why a zero-allocation split iterator as the primary API?

Most split use cases process tokens sequentially without needing random access. The iterator avoids all allocation and works on constrained devices. The convenience wrapper `ztr_split_alloc` is available when a materialized array is needed.

---

## 13. Future Directions

The following features are intentionally deferred. The data structure and API are designed to accommodate all of them without breaking changes:

- Custom allocator per-instance via function pointers in a config struct
- Codepoint iterator struct for UTF-8 traversal
- Additional feature gates (`ZTR_NO_UTF8`, `ZTR_NO_SPLIT`)
- `ZTR_NO_ALLOC` compile-time mode for SSO-only, zero-heap environments
- Fixed-buffer mode as a separate `ztr_fixed` type
- File I/O integration (`ztr_getline`, `ztr_read_file`), gated behind `<stdio.h>`
- Case-insensitive search (`ztr_find_ascii_nocase`)
- Secure erasure via `ztr_free_secure()` using `explicit_bzero` or `memset_s`

---

## 14. String View (`ztr_view`)

### Overview

`ztr_view` is a non-owning, read-only reference to a contiguous range of bytes. It enables zero-copy patterns for parsers and APIs that reference slices of existing buffers without allocating.

**Lifetime contract:** A `ztr_view` does **not** own its data. The caller must ensure the underlying buffer outlives the view and is not mutated while the view is in use. Mutating or freeing the source (`ztr`, buffer, etc.) invalidates all views derived from it. C has no borrow checker — this contract is enforced by documentation, not the type system.

### Layout

```c
typedef struct ztr_view {
    const char *data;   // pointer to byte data (NOT guaranteed null-terminated)
    size_t len;         // byte length
} ztr_view;
// sizeof: 16 on 64-bit, 8 on 32-bit. Passed by value (fits in 2 registers).

_Static_assert(sizeof(ztr_view) == sizeof(size_t) * 2, "unexpected ztr_view struct size");
```

### Properties

| Property              | Value                                                         |
| --------------------- | ------------------------------------------------------------- |
| `sizeof(ztr_view)`    | 16 on 64-bit, 8 on 32-bit                                    |
| Null-terminated?      | No — views can reference slices mid-buffer                    |
| Passed by             | Value (2 registers on all common calling conventions)          |
| Ownership             | None — caller responsible for source lifetime                 |
| Mutation              | None — all operations are read-only                           |

### Constants and Macros

```c
// Canonical empty view. data is always non-NULL and dereferenceable.
// C++ compatible (compound literals are not valid C++).
#ifdef __cplusplus
#define ZTR_VIEW_EMPTY  (ztr_view{"", 0})
#else
#define ZTR_VIEW_EMPTY  ((ztr_view){"", 0})
#endif

// Compile-time view from a string literal (no strlen, zero runtime cost).
// The argument must be a string literal: `"" s ""` only compiles when s is one,
// so a char pointer or a char array is rejected at compile time on every
// compiler. An embedded NUL is part of the view: ZTR_VIEW_LIT("a\0b").len == 3.
// (In C++ the macro expands to ztr_view{"" s "", sizeof(s) - 1}.)
#define ZTR_VIEW_LIT(s) ((ztr_view){"" s "", sizeof(s) - 1})

// Printf helpers: printf("val=" ZTR_VIEW_FMT "\n", ZTR_VIEW_ARG(v));
// View data is NOT null-terminated — always use these macros, never %s.
// ZTR_VIEW_ARG evaluates its argument more than once: pass a plain variable, not
// an expression with side effects.
#define ZTR_VIEW_FMT       "%.*s"
#define ZTR_VIEW_ARG(v)    (int)((v).len > (size_t)INT_MAX              \
                                ? (size_t)INT_MAX : (v).len),           \
                            (v).data
```

### NULL Handling

- `ztr_view_from_cstr(NULL)` → `ZTR_VIEW_EMPTY`.
- `ztr_view_from_buf(NULL, 0)` → `ZTR_VIEW_EMPTY`.
- `ztr_view_from_buf(NULL, n>0)` → `ZTR_VIEW_EMPTY`.
- `ztr_view_from_ztr(NULL)` → `ZTR_VIEW_EMPTY`.
- `_cstr` needle functions with `NULL` → treat as `""`.
- `ztr_view_split_begin_cstr(it, s, NULL)` → treats as empty delimiter (yields entire string as one token).
- `data` is always non-NULL for views produced by library functions.

### 14.1 Construction (static inline, infallible)

```c
// From a null-terminated C string. Calls strlen.
ztr_view ztr_view_from_cstr(const char *cstr);

// From a byte buffer with explicit length. No strlen.
ztr_view ztr_view_from_buf(const char *buf, size_t len);

// From an existing ztr (borrows, does not copy).
// The ztr must not be mutated or freed while the view is in use.
ztr_view ztr_view_from_ztr(const ztr *s);

// Extract a sub-view. Clamped: pos >= len returns ZTR_VIEW_EMPTY,
// count is clamped to available bytes. No allocation, no UB.
ztr_view ztr_view_substr(ztr_view v, size_t pos, size_t count);
```

### 14.2 Accessors (static inline, infallible)

```c
size_t      ztr_view_len(ztr_view v);       // byte length
const char *ztr_view_data(ztr_view v);      // pointer to data (NOT null-terminated)
bool        ztr_view_is_empty(ztr_view v);  // true if len == 0
char        ztr_view_at(ztr_view v, size_t i); // byte at index; '\0' if i >= len
```

### 14.3 Comparison

```c
bool ztr_view_eq(ztr_view a, ztr_view b);
bool ztr_view_eq_cstr(ztr_view v, const char *cstr);
int  ztr_view_cmp(ztr_view a, ztr_view b);
int  ztr_view_cmp_cstr(ztr_view v, const char *cstr);
bool ztr_view_eq_ascii_nocase(ztr_view a, ztr_view b);
bool ztr_view_eq_ascii_nocase_cstr(ztr_view v, const char *cstr);
```

### 14.4 Search (view needle)

All search functions return `ZTR_NPOS` when not found. Empty needle behavior matches the `ztr` search API.

```c
size_t ztr_view_find(ztr_view v, ztr_view needle, size_t start);
size_t ztr_view_rfind(ztr_view v, ztr_view needle, size_t start);
bool   ztr_view_contains(ztr_view v, ztr_view needle);
bool   ztr_view_starts_with(ztr_view v, ztr_view prefix);
bool   ztr_view_ends_with(ztr_view v, ztr_view suffix);
size_t ztr_view_count(ztr_view v, ztr_view needle);
```

### 14.5 Search (C string needle — convenience)

Thin wrappers that call `strlen` on the needle, then delegate to the view-needle version. For string literals, prefer `ZTR_VIEW_LIT` with the view-needle functions to avoid `strlen`.

```c
size_t ztr_view_find_cstr(ztr_view v, const char *needle, size_t start);
size_t ztr_view_rfind_cstr(ztr_view v, const char *needle, size_t start);
bool   ztr_view_contains_cstr(ztr_view v, const char *needle);
bool   ztr_view_starts_with_cstr(ztr_view v, const char *prefix);
bool   ztr_view_ends_with_cstr(ztr_view v, const char *suffix);
size_t ztr_view_count_cstr(ztr_view v, const char *needle);
```

### 14.6 Search (single character)

Direct `memchr` fast path. Optimal for delimiter scanning in parsers.

```c
size_t ztr_view_find_char(ztr_view v, char c, size_t start);
size_t ztr_view_rfind_char(ztr_view v, char c, size_t start);
bool   ztr_view_contains_char(ztr_view v, char c);
```

### 14.7 Trimming (returns narrowed view, no allocation)

ASCII whitespace only: `' '`, `'\t'`, `'\n'`, `'\r'`, `'\v'`, `'\f'`.

```c
ztr_view ztr_view_trim(ztr_view v);
ztr_view ztr_view_trim_start(ztr_view v);
ztr_view ztr_view_trim_end(ztr_view v);
```

### 14.8 Slice Manipulation (static inline, clamped)

```c
// Remove n bytes from the front. Returns ZTR_VIEW_EMPTY if n >= len.
ztr_view ztr_view_remove_prefix(ztr_view v, size_t n);

// Remove n bytes from the back. Returns ZTR_VIEW_EMPTY if n >= len.
ztr_view ztr_view_remove_suffix(ztr_view v, size_t n);
```

### 14.9 Split Iterator

Mirrors the `ztr_split_iter` pattern. Zero allocation. The source view must remain valid for the lifetime of the iterator.

```c
typedef struct {
    ztr_view ztr_p_remaining;
    ztr_view ztr_p_delim;
    bool     ztr_p_done;
} ztr_view_split_iter;

void ztr_view_split_begin(ztr_view_split_iter *it, ztr_view s, ztr_view delim);
void ztr_view_split_begin_cstr(ztr_view_split_iter *it, ztr_view s, const char *delim);
bool ztr_view_split_next(ztr_view_split_iter *it, ztr_view *token);
```

**Usage:**
```c
ztr_view_split_iter it;
ztr_view token;
ztr_view_split_begin_cstr(&it, input, ",");
while (ztr_view_split_next(&it, &token)) {
    printf("token: " ZTR_VIEW_FMT "\n", ZTR_VIEW_ARG(token));
}
```

### 14.10 Utility

```c
bool ztr_view_is_ascii(ztr_view v);
bool ztr_view_is_valid_utf8(ztr_view v);
```

### 14.11 Interop

```c
// Copy view data into an owned ztr; same as ztr_assign_buf(s, v.data, v.len).
// Unlike the other ztr_from_* functions, s MUST already be initialized
// (ztr_init, = {0}, or a live string): its content is replaced, and its buffer
// is reused when the data fits. Passing an uninitialized object is undefined
// behavior. This is because views commonly reference the target string's own
// buffer.
// Safe when v references s's buffer (self-referential).
ztr_err ztr_from_view(ztr *s, ztr_view v);
```

### 14.12 View API Summary Table

| Function                         | Returns       | Inline?  | Category       |
| -------------------------------- | ------------- | -------- | -------------- |
| `ztr_view_from_cstr`             | `ztr_view`    | Yes      | Construction   |
| `ztr_view_from_buf`              | `ztr_view`    | Yes      | Construction   |
| `ztr_view_from_ztr`              | `ztr_view`    | Yes      | Construction   |
| `ztr_view_substr`                | `ztr_view`    | Yes      | Construction   |
| `ztr_view_len`                   | `size_t`      | Yes      | Accessor       |
| `ztr_view_data`                  | `const char*` | Yes      | Accessor       |
| `ztr_view_is_empty`              | `bool`        | Yes      | Accessor       |
| `ztr_view_at`                    | `char`        | Yes      | Accessor       |
| `ztr_view_eq`                    | `bool`        | No       | Comparison     |
| `ztr_view_eq_cstr`               | `bool`        | No       | Comparison     |
| `ztr_view_cmp`                   | `int`         | No       | Comparison     |
| `ztr_view_cmp_cstr`              | `int`         | No       | Comparison     |
| `ztr_view_eq_ascii_nocase`       | `bool`        | No       | Comparison     |
| `ztr_view_eq_ascii_nocase_cstr`  | `bool`        | Yes      | Comparison     |
| `ztr_view_find`                  | `size_t`      | No       | Search (view)  |
| `ztr_view_rfind`                 | `size_t`      | No       | Search (view)  |
| `ztr_view_contains`              | `bool`        | No       | Search (view)  |
| `ztr_view_starts_with`           | `bool`        | No       | Search (view)  |
| `ztr_view_ends_with`             | `bool`        | No       | Search (view)  |
| `ztr_view_count`                 | `size_t`      | No       | Search (view)  |
| `ztr_view_find_cstr`             | `size_t`      | Yes      | Search (cstr)  |
| `ztr_view_rfind_cstr`            | `size_t`      | Yes      | Search (cstr)  |
| `ztr_view_contains_cstr`         | `bool`        | Yes      | Search (cstr)  |
| `ztr_view_starts_with_cstr`      | `bool`        | Yes      | Search (cstr)  |
| `ztr_view_ends_with_cstr`        | `bool`        | Yes      | Search (cstr)  |
| `ztr_view_count_cstr`            | `size_t`      | Yes      | Search (cstr)  |
| `ztr_view_find_char`             | `size_t`      | No       | Search (char)  |
| `ztr_view_rfind_char`            | `size_t`      | No       | Search (char)  |
| `ztr_view_contains_char`         | `bool`        | No       | Search (char)  |
| `ztr_view_trim`                  | `ztr_view`    | No       | Trimming       |
| `ztr_view_trim_start`            | `ztr_view`    | No       | Trimming       |
| `ztr_view_trim_end`              | `ztr_view`    | No       | Trimming       |
| `ztr_view_remove_prefix`         | `ztr_view`    | Yes      | Slice          |
| `ztr_view_remove_suffix`         | `ztr_view`    | Yes      | Slice          |
| `ztr_view_split_begin`           | `void`        | No       | Split          |
| `ztr_view_split_begin_cstr`      | `void`        | No       | Split          |
| `ztr_view_split_next`            | `bool`        | No       | Split          |
| `ztr_view_is_ascii`              | `bool`        | No       | Utility        |
| `ztr_view_is_valid_utf8`         | `bool`        | No       | Utility        |
| `ztr_from_view`                  | `ztr_err`     | No       | Interop        |

**Total: 40 `ztr_view` functions** (17 `static inline` in header, 23 in `ztr.c`).
**4 view macros:** `ZTR_VIEW_EMPTY`, `ZTR_VIEW_LIT`, `ZTR_VIEW_FMT`, `ZTR_VIEW_ARG`. Additionally, `ZTR_FMT` and `ZTR_ARG` (documented in section 5) mirror the view macros for the owning `ztr` type.

---

_This document is the authoritative API reference for ztr._
