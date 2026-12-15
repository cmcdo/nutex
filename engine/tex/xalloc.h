/* The one allocator for the TeX core: every allocation goes through these, and running out
 * of memory is reported and ends the process (there is no sensible recovery mid-job). */
#ifndef NUTEX_TEX_XALLOC_H
#define NUTEX_TEX_XALLOC_H

#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline void xalloc_failed(void) {
    fputs("NuTeX: out of memory\n", stderr);
    exit(2);
}

static inline void *xmalloc(size_t size) {
    void *p = malloc(size ? size : 1);
    if (!p) xalloc_failed();
    return p;
}

static inline void *xcalloc(size_t count, size_t size) {
    void *p = calloc(count ? count : 1, size ? size : 1);
    if (!p) xalloc_failed();
    return p;
}

static inline void *xrealloc(void *old, size_t size) {
    void *p = realloc(old, size ? size : 1);
    if (!p) xalloc_failed();
    return p;
}

/* Room for `need` elements of `size` bytes in `array`, whose capacity (in elements) is *cap: when it holds fewer, the capacity
 * becomes `first` (when it was 0) or doubles, until it holds them, and the array is reallocated. Returns the array, perhaps moved. */
static inline void *xgrow(void *array, size_t *cap, size_t need, size_t size, size_t first) {
    if (need <= *cap) {
        return array;
    }
    size_t grown = *cap;
    if (grown == 0) {
        grown = first;
    }
    if (grown == 0) {
        grown = 1;
    }
    while (grown < need) {
        if (grown > SIZE_MAX / 2) {
            xalloc_failed();
        }
        grown *= 2;
    }
    if (size != 0 && grown > SIZE_MAX / size) {
        xalloc_failed();
    }
    void *p = xrealloc(array, grown * size);
    *cap = grown;
    return p;
}

/* A copy of `text` (NULL for NULL). */
static inline char *xstrdup(const char *text) {
    if (text == NULL) {
        return NULL;
    }
    size_t length = strlen(text);
    char *copy = xmalloc(length + 1);
    memcpy(copy, text, length + 1);
    return copy;
}

/* A copy of the `length` bytes at `text`, with a NUL after them. */
static inline char *xstrndup(const char *text, size_t length) {
    if (length == SIZE_MAX) {
        xalloc_failed();
    }
    char *copy = xmalloc(length + 1);
    memcpy(copy, text, length);
    copy[length] = 0;
    return copy;
}

#endif
