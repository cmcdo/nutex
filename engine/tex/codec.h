/* The byte codec of the files the engine writes and reads back: saved sessions (session.c) and formats (fmt.c). A writer appends
 * to a growing buffer (W); a reader (Rd) walks a byte range and, on anything out of place, sets `bad` and gives zeros: the caller
 * checks `bad` once a record is read, since a file may be damaged. Integers are LEB128 (w_var), signed ones zigzag (w_sig); words of
 * a fixed size are little-endian. */
#ifndef NUTEX_TEX_CODEC_H
#define NUTEX_TEX_CODEC_H

#include "xalloc.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* bounds on what a file may ask a reader to allocate, far above any document */
enum { MAX_COUNT = 1 << 28 };

/* The readers and writers of single integers are a few instructions each, called millions of times on a large session: always
 * inlined (the compiler's heuristics do not, in a program compiled as one unit). */
#define ALWAYS_INLINE inline __attribute__((always_inline))

typedef struct { uint8_t *d; size_t n, cap; } W;
typedef struct { const uint8_t *d; size_t n, pos; bool bad; } Rd;

/* The slow path of w_reserve: a larger buffer. */
static inline void w_grow(W *w, size_t more) {
    size_t cap = w->cap;
    if (cap == 0) {
        cap = (size_t)1 << 20;
    }
    while (cap < w->n + more) {
        cap *= 2;
    }
    w->d = xrealloc(w->d, cap);
    w->cap = cap;
}

static ALWAYS_INLINE void w_reserve(W *w, size_t more) {
    if (w->cap - w->n >= more) {
        return;
    }
    w_grow(w, more);
}

static ALWAYS_INLINE void w_byte(W *w, uint8_t b) {
    w_reserve(w, 1);
    w->d[w->n] = b;
    w->n += 1;
}

static ALWAYS_INLINE void w_var(W *w, uint64_t v) {
    w_reserve(w, 10);
    while (v >= 0x80) {
        w->d[w->n] = (uint8_t)(v | 0x80);
        w->n += 1;
        v >>= 7;
    }
    w->d[w->n] = (uint8_t)v;
    w->n += 1;
}

static ALWAYS_INLINE void w_sig(W *w, int64_t v) {
    uint64_t zigzag = ((uint64_t)v << 1) ^ (uint64_t)(v >> 63);
    w_var(w, zigzag);
}

static inline void w_bytes(W *w, const void *p, size_t n) {
    w_reserve(w, n);
    if (n > 0) {
        memcpy(w->d + w->n, p, n);
    }
    w->n += n;
}

static inline void w_blob(W *w, const void *p, size_t n) {
    w_var(w, n);
    w_bytes(w, p, n);
}

/* A string that may be absent: 0, or its length plus one and its bytes. */
static inline void w_opt_str(W *w, const char *text) {
    if (text == NULL) {
        w_var(w, 0);
        return;
    }
    size_t n = strlen(text);
    w_var(w, (uint64_t)n + 1);
    w_bytes(w, text, n);
}

static inline void put_u32le(uint8_t *at, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        at[i] = (uint8_t)(v >> (8 * i));
    }
}

static inline void put_u64le(uint8_t *at, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        at[i] = (uint8_t)(v >> (8 * i));
    }
}

static inline uint32_t get_u32le(const uint8_t *at) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= (uint32_t)at[i] << (8 * i);
    }
    return v;
}

static inline uint64_t get_u64le(const uint8_t *at) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= (uint64_t)at[i] << (8 * i);
    }
    return v;
}

/* The slow path of r_var: near the end of the payload, or a damaged integer. */
static inline uint64_t r_var_slow(Rd *r) {
    uint64_t v = 0;
    int shift = 0;
    for (;;) {
        if (r->pos >= r->n || shift > 63) {
            r->bad = true;
            return 0;
        }
        uint8_t b = r->d[r->pos];
        r->pos += 1;
        v |= (uint64_t)(b & 0x7f) << shift;
        if ((b & 0x80) == 0) {
            return v;
        }
        shift += 7;
    }
}

static ALWAYS_INLINE uint64_t r_var(Rd *r) {
    if (r->n - r->pos < 10) {
        return r_var_slow(r);
    }
    const uint8_t *p = r->d + r->pos;
    uint64_t v = 0;
    for (int i = 0; i < 10; ++i) {
        uint8_t b = p[i];
        v |= (uint64_t)(b & 0x7f) << (7 * i);
        if ((b & 0x80) == 0) {
            r->pos += (size_t)i + 1;
            return v;
        }
    }
    r->bad = true;              /* (more than ten bytes: no integer of the file is that long) */
    return 0;
}

static ALWAYS_INLINE int64_t r_sig(Rd *r) {
    uint64_t u = r_var(r);
    int64_t magnitude = (int64_t)(u >> 1);
    int64_t sign = -(int64_t)(u & 1);
    return magnitude ^ sign;
}

static ALWAYS_INLINE uint8_t r_byte(Rd *r) {
    if (r->pos >= r->n) {
        r->bad = true;
        return 0;
    }
    uint8_t b = r->d[r->pos];
    r->pos += 1;
    return b;
}

static ALWAYS_INLINE bool r_bool(Rd *r) {
    uint8_t b = r_byte(r);
    if (b > 1) {
        r->bad = true;
    }
    return b == 1;
}

static inline const uint8_t *r_bytes(Rd *r, size_t n) {
    if (r->pos > r->n || r->n - r->pos < n) {
        r->bad = true;
        return NULL;
    }
    const uint8_t *p = r->d + r->pos;
    r->pos += n;
    return p;
}

/* A count of things that take at least `unit` bytes each in the file, so that a damaged count cannot ask for more memory than the
 * file could describe; at most `max`. */
static ALWAYS_INLINE size_t r_count(Rd *r, size_t max, size_t unit) {
    uint64_t v = r_var(r);
    if (r->bad) {
        return 0;
    }
    size_t left = r->n - r->pos;
    if (v > max || v > MAX_COUNT || (unit > 0 && v > left / unit)) {
        r->bad = true;
        return 0;
    }
    return (size_t)v;
}

/* A value that must lie in [lo, hi]. */
static ALWAYS_INLINE int64_t r_range(Rd *r, int64_t lo, int64_t hi) {
    int64_t v = r_sig(r);
    if (v < lo || v > hi) {
        r->bad = true;
        return lo;
    }
    return v;
}

static ALWAYS_INLINE uint64_t r_uptr(Rd *r, uint64_t hi) {
    uint64_t v = r_var(r);
    if (v > hi) {
        r->bad = true;
        return 0;
    }
    return v;
}

/* A copy of a byte string with one more byte (zero) after it, so that an empty one is still an allocation. */
static inline uint8_t *r_blob_copy(Rd *r, size_t *length) {
    size_t n = r_count(r, SIZE_MAX, 1);
    const uint8_t *p = r_bytes(r, n);
    if (p == NULL) {
        *length = 0;
        return NULL;
    }
    uint8_t *copy = xmalloc(n + 1);
    if (n > 0) {
        memcpy(copy, p, n);
    }
    copy[n] = 0;
    *length = n;
    return copy;
}

/* Body payloads are counted byte arrays, not C strings. Use the cold body's
 * empty value instead of allocating a trailing NUL for every empty field. */
static inline uint8_t *r_body_blob(Rd *r, size_t *length, uint8_t *empty) {
    size_t n = r_count(r, SIZE_MAX, 1);
    const uint8_t *p = r_bytes(r, n);
    *length = 0;
    if (!p || !n) {
        return empty;
    }
    uint8_t *copy = xmalloc(n);
    memcpy(copy, p, n);
    *length = n;
    return copy;
}

/* A string without NUL bytes that may be absent (w_opt_str): NULL when absent; *present says which. */
static inline char *r_opt_str(Rd *r, bool *present) {
    uint64_t v = r_var(r);
    *present = false;
    if (r->bad || v == 0) {
        return NULL;
    }
    size_t n = (size_t)(v - 1);
    if (v - 1 > r->n) {
        r->bad = true;
        return NULL;
    }
    const uint8_t *p = r_bytes(r, n);
    if (p == NULL) {
        return NULL;
    }
    if (n > 0 && memchr(p, 0, n) != NULL) {
        r->bad = true;
        return NULL;
    }
    char *text = xmalloc(n + 1);
    if (n > 0) {
        memcpy(text, p, n);
    }
    text[n] = 0;
    *present = true;
    return text;
}

/* A string that must be there. */
static inline char *r_str(Rd *r) {
    bool present = false;
    char *text = r_opt_str(r, &present);
    if (!present && !r->bad) {
        r->bad = true;
    }
    return text;
}

#endif
