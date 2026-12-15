/* Small helpers shared by the whole engine: byte buffers, files written whole, files mapped, the clock, settings from the
 * environment and the hashes of bytes (util.c). */
#ifndef NUTEX_TEX_UTIL_H
#define NUTEX_TEX_UTIL_H

#include "xalloc.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ---- byte buffers ---- */

typedef struct { uint8_t *data; size_t length, capacity; } StrBuf;

void strbuf_grow(StrBuf *buffer);
/* inline: printing into a string (\the, \string, \meaning, \number) appends one byte at a time */
static inline void strbuf_append(StrBuf *buffer, uint8_t byte) {
    if (buffer->length == buffer->capacity) {
        strbuf_grow(buffer);
    }
    buffer->data[buffer->length] = byte;
    buffer->length += 1;
}
/* Room for `more` bytes after the buffer's length. */
void strbuf_reserve(StrBuf *buffer, size_t more);
void strbuf_append_bytes(StrBuf *buffer, const void *bytes, size_t n);
void strbuf_append_text(StrBuf *buffer, const char *text);
/* The text printf makes of `format`, whatever its length. */
void strbuf_printf(StrBuf *buffer, const char *format, ...) __attribute__((format(printf, 2, 3)));
void strbuf_free(StrBuf *buffer);

/* ---- files ---- */

/* Writes the `length` bytes at `data` to `path` through a temporary file beside it (PATH.PID.tmp) renamed over it, so that a reader
 * sees the old file or the whole new one, never a part. False when anything fails, with what failed (naming the file) in `why`; the
 * temporary file is removed then. */
bool file_write_atomic(const char *path, const uint8_t *data, size_t length, char *why, size_t why_cap);
/* file_write_atomic, with what failed said on stderr. */
bool file_write_or_say(const char *path, const uint8_t *data, size_t length);
/* The bytes of the regular file `path`, mapped read-only (a file is replaced by renaming, never rewritten in place, so a mapping
 * keeps its bytes while it lives). False when it cannot be opened or mapped, or is empty. */
bool file_map_readonly(const char *path, uint8_t **data, size_t *length);
void file_unmap(uint8_t *data, size_t length);
/* Makes the directory `dir` and those above it that are missing. False with what failed in `why`. */
bool make_directories(const char *dir, char *why, size_t why_cap);
/* NuTeX's cache directory: NUTEX_CACHE_DIR, else ~/.cache/nutex. A new string; NULL when neither is set. */
char *nutex_cache_dir(void);

/* A bounded cache of files in one directory, those whose names begin with `prefix`: at most `max_files` files and `max_bytes` bytes,
 * the least recently used (by modification time: a use touches the file, cache_touch) going first, and none unused for
 * `max_age_s`. */
typedef struct {
    const char *prefix;
    size_t max_files;
    uint64_t max_bytes;
    long max_age_s;
} CacheBound;
#define CACHE_LEFTOVER_AGE_S (24L * 3600)
/* Brings the files of `bound` in `dir` within it; `keep` (a path, or NULL) is never removed. A temporary file (.tmp), a lock (.lock)
 * or a transcript (.log) of the prefix untouched for CACHE_LEFTOVER_AGE_S is removed. Failures are said on stderr. */
void cache_trim(const char *dir, const CacheBound *bound, const char *keep);
/* Marks the file at `path` as used now, for cache_trim. */
void cache_touch(const char *path);

/* ---- the clock and the environment ---- */

/* A monotonic clock in milliseconds, for timings and waits. */
double now_ms(void);
/* The environment variable `name` as a whole number from `min` to `max`; `fallback` when it is unset or empty, and (said on stderr)
 * when it is not such a number. */
long env_long(const char *name, long fallback, long min, long max);
/* A line width from the environment (max_print_line, error_line, half_error_line), from 10 to 1,000,000 as TeX Live takes it. */
int env_width(const char *name, int fallback);

/* ---- hashes ---- */

/* FNV-1a over bytes, 64 and 32 bits, going on from `h` (FNV1A64_START, FNV1A32_START at first). */
#define FNV1A64_START 1469598103934665603ull
#define FNV1A32_START 2166136261u
static inline uint64_t fnv1a64(uint64_t h, const uint8_t *bytes, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        h = (h ^ bytes[i]) * 1099511628211ull;
    }
    return h;
}
static inline uint32_t fnv1a32(uint32_t h, const uint8_t *bytes, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        h = (h ^ bytes[i]) * 16777619u;
    }
    return h;
}
/* A pointer mixed (the first half of MurmurHash3's finaliser), for tables keyed by address. */
static inline uint64_t ptr_mix(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return x;
}

#endif
