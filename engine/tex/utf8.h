/* UTF-8, for Unicode documents (docs/tex-core-roadmap.md 5.92): input lines, the names of control sequences, the transcript. */
#ifndef NUTEX_TEX_UTF8_H
#define NUTEX_TEX_UTF8_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#define UNICODE_MAX 0x10FFFFu
#define UNICODE_REPLACEMENT 0xFFFDu

/* Writes the encoding of `c` (at most UNICODE_MAX) to `out` and returns its length, 1 to 4. */
static inline int utf8_encode(uint32_t c, uint8_t out[4]) {
    if (c < 0x80u) {
        out[0] = (uint8_t)c;
        return 1;
    }
    if (c < 0x800u) {
        out[0] = (uint8_t)(0xC0u | (c >> 6));
        out[1] = (uint8_t)(0x80u | (c & 0x3Fu));
        return 2;
    }
    if (c < 0x10000u) {
        out[0] = (uint8_t)(0xE0u | (c >> 12));
        out[1] = (uint8_t)(0x80u | ((c >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (c & 0x3Fu));
        return 3;
    }
    out[0] = (uint8_t)(0xF0u | (c >> 18));
    out[1] = (uint8_t)(0x80u | ((c >> 12) & 0x3Fu));
    out[2] = (uint8_t)(0x80u | ((c >> 6) & 0x3Fu));
    out[3] = (uint8_t)(0x80u | (c & 0x3Fu));
    return 4;
}

/* The character that begins at `p` (with `avail` bytes there, at least 1) and the length of its encoding in *length. A byte that
 * does not begin a well-formed sequence (an overlong form, a surrogate, a code above UNICODE_MAX, a sequence cut short) is
 * UNICODE_REPLACEMENT with length 1, and *bad is set when `bad` is not NULL. */
static inline uint32_t utf8_decode(const uint8_t *p, size_t avail, int *length, int *bad) {
    uint32_t b0 = p[0];
    if (b0 < 0x80u) {
        *length = 1;
        return b0;
    }
    int need = 0;
    uint32_t c = 0;
    uint32_t min = 0;
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        need = 1;
        c = b0 & 0x1Fu;
        min = 0x80u;
    } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
        need = 2;
        c = b0 & 0x0Fu;
        min = 0x800u;
    } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
        need = 3;
        c = b0 & 0x07u;
        min = 0x10000u;
    } else {
        need = -1;
    }
    if (need > 0 && (size_t)need < avail) {
        bool ok = true;
        for (int k = 1; k <= need; ++k) {
            uint32_t b = p[k];
            if ((b & 0xC0u) != 0x80u) {
                ok = false;
                break;
            }
            c = (c << 6) | (b & 0x3Fu);
        }
        if (ok && c >= min && c <= UNICODE_MAX && (c < 0xD800u || c > 0xDFFFu)) {
            *length = need + 1;
            return c;
        }
    }
    *length = 1;
    if (bad) {
        *bad = 1;
    }
    return UNICODE_REPLACEMENT;
}

#endif
