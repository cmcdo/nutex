/* Small helpers shared by the whole engine (util.h). */
#define _POSIX_C_SOURCE 200809L
#include "util.h"
#include <dirent.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- byte buffers ---- */

void strbuf_grow(StrBuf *buffer) {
    size_t capacity = 64;
    if (buffer->capacity > 0) {
        if (buffer->capacity > SIZE_MAX / 2) {
            xalloc_failed();
        }
        capacity = buffer->capacity * 2;
    }
    buffer->data = xrealloc(buffer->data, capacity);
    buffer->capacity = capacity;
}

void strbuf_reserve(StrBuf *buffer, size_t more) {
    if (more > SIZE_MAX - buffer->length) {
        xalloc_failed();
    }
    buffer->data = xgrow(buffer->data, &buffer->capacity, buffer->length + more, 1, 64);
}

void strbuf_append_bytes(StrBuf *buffer, const void *bytes, size_t n) {
    if (n == 0) {
        return;
    }
    strbuf_reserve(buffer, n);
    memcpy(buffer->data + buffer->length, bytes, n);
    buffer->length += n;
}

void strbuf_append_text(StrBuf *buffer, const char *text) {
    strbuf_append_bytes(buffer, text, strlen(text));
}

/* Formatted straight into the buffer: once when the room kept after it is enough (almost always), twice when it is not. */
enum { STRBUF_PRINTF_ROOM = 256 };

void strbuf_printf(StrBuf *buffer, const char *format, ...) {
    strbuf_reserve(buffer, STRBUF_PRINTF_ROOM);
    size_t room = buffer->capacity - buffer->length;
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf((char *)buffer->data + buffer->length, room, format, ap);
    va_end(ap);
    if (n < 0) {
        fprintf(stderr, "NuTeX: formatting \"%s\" failed\n", format);
        abort();                            /* (only a format the engine itself got wrong does this) */
    }
    if ((size_t)n >= room) {
        strbuf_reserve(buffer, (size_t)n + 1);   /* (vsnprintf writes a NUL after the text) */
        va_start(ap, format);
        vsnprintf((char *)buffer->data + buffer->length, (size_t)n + 1, format, ap);
        va_end(ap);
    }
    buffer->length += (size_t)n;
}

void strbuf_free(StrBuf *buffer) {
    free(buffer->data);
    memset(buffer, 0, sizeof *buffer);
}

/* ---- files ---- */

bool file_write_atomic(const char *path, const uint8_t *data, size_t length, char *why, size_t why_cap) {
    size_t temp_size = strlen(path) + 32;
    char *temp = xmalloc(temp_size);
    snprintf(temp, temp_size, "%s.%ld.tmp", path, (long)getpid());
    FILE *f = fopen(temp, "wb");
    if (f == NULL) {
        snprintf(why, why_cap, "cannot write %s: %s", temp, strerror(errno));
        free(temp);
        return false;
    }
    bool ok = true;
    if (length > 0 && fwrite(data, 1, length, f) != length) {
        snprintf(why, why_cap, "cannot write %s: %s", temp, strerror(errno));
        ok = false;
    }
    if (fclose(f) != 0 && ok) {
        snprintf(why, why_cap, "cannot write %s: %s", temp, strerror(errno));
        ok = false;
    }
    if (ok && rename(temp, path) != 0) {
        snprintf(why, why_cap, "cannot rename %s to %s: %s", temp, path, strerror(errno));
        ok = false;
    }
    if (!ok) {
        if (unlink(temp) != 0 && errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", temp, strerror(errno));
        }
    }
    free(temp);
    return ok;
}

bool make_directories(const char *dir, char *why, size_t why_cap) {
    char *copy = xstrdup(dir);
    size_t length = strlen(copy);
    for (size_t i = 1; i <= length; ++i) {
        if (copy[i] != '/' && copy[i] != 0) {
            continue;
        }
        char saved = copy[i];
        copy[i] = 0;
        if (mkdir(copy, 0777) != 0 && errno != EEXIST) {
            snprintf(why, why_cap, "cannot make the directory %s: %s", copy, strerror(errno));
            free(copy);
            return false;
        }
        copy[i] = saved;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(why, why_cap, "%s is not a directory", dir);
        free(copy);
        return false;
    }
    free(copy);
    return true;
}

char *nutex_cache_dir(void) {
    const char *over = getenv("NUTEX_CACHE_DIR");
    if (over != NULL && over[0] != 0) {
        return xstrdup(over);
    }
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == 0) {
        return NULL;
    }
    size_t size = strlen(home) + sizeof "/.cache/nutex";
    char *path = xmalloc(size);
    snprintf(path, size, "%s/.cache/nutex", home);
    return path;
}

bool file_write_or_say(const char *path, const uint8_t *data, size_t length) {
    char why[1024];
    if (!file_write_atomic(path, data, length, why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s\n", why);
        return false;
    }
    return true;
}

bool file_map_readonly(const char *path, uint8_t **data, size_t *length) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return false;
    }
    size_t size = (size_t)st.st_size;
    void *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);                          /* (a mapping stays valid without its descriptor) */
    if (map == MAP_FAILED) {
        return false;
    }
    *data = map;
    *length = size;
    return true;
}

void file_unmap(uint8_t *data, size_t length) {
    if (data == NULL) {
        return;
    }
    if (munmap(data, length) != 0) {
        /* (only a bad address or length fails, which is a mistake in the caller: say so rather than lose it) */
        fprintf(stderr, "NuTeX: unmapping a file failed: %s\n", strerror(errno));
    }
}

/* ---- the clock and the environment ---- */

double now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0) {
        /* (CLOCK_MONOTONIC is always there on the systems NuTeX runs on; were it not, every time reads 0 and nothing waits) */
        return 0.0;
    }
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

long env_long(const char *name, long fallback, long min, long max) {
    const char *text = getenv(name);
    if (text == NULL || *text == 0) {
        return fallback;
    }
    char *end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != 0 || value < min || value > max) {
        fprintf(stderr, "NuTeX: %s must be a whole number from %ld to %ld; ignored\n", name, min, max);
        return fallback;
    }
    return value;
}

int env_width(const char *name, int fallback) {
    return (int)env_long(name, fallback, 10, 1000000);
}

/* ---- bounded caches ---- */

typedef struct {
    char *path;
    time_t mtime;
    uint64_t size;
} CacheEntry;

static int cache_entry_order(const void *a, const void *b) {
    const CacheEntry *x = a;
    const CacheEntry *y = b;
    if (x->mtime < y->mtime) {
        return -1;
    }
    if (x->mtime > y->mtime) {
        return 1;
    }
    return strcmp(x->path, y->path);
}

static bool ends_with(const char *text, const char *end) {
    size_t length = strlen(text);
    size_t end_length = strlen(end);
    return length > end_length && strcmp(text + length - end_length, end) == 0;
}

void cache_trim(const char *dir, const CacheBound *bound, const char *keep) {
    DIR *d = opendir(dir);
    if (d == NULL) {
        fprintf(stderr, "NuTeX: cannot read %s: %s\n", dir, strerror(errno));
        return;
    }
    CacheEntry *entries = NULL;
    size_t n = 0;
    size_t cap = 0;
    time_t now = time(NULL);
    size_t prefix_length = strlen(bound->prefix);
    for (;;) {
        struct dirent *e = readdir(d);
        if (e == NULL) {
            break;
        }
        if (strncmp(e->d_name, bound->prefix, prefix_length) != 0) {
            continue;
        }
        size_t size = strlen(dir) + strlen(e->d_name) + 2;
        char *path = xmalloc(size);
        snprintf(path, size, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) {
            free(path);                 /* (removed by another process since readdir saw it) */
            continue;
        }
        /* what a writer leaves beside its file: its temporary file and its lock (a writer touches its lock), and the transcript of
         * a build that failed; one untouched for a day belongs to no writer */
        bool leftover = ends_with(e->d_name, ".tmp") || ends_with(e->d_name, ".lock") || ends_with(e->d_name, ".log");
        if (leftover) {
            if (now - st.st_mtime > CACHE_LEFTOVER_AGE_S && unlink(path) != 0 && errno != ENOENT) {
                fprintf(stderr, "NuTeX: cannot remove %s: %s\n", path, strerror(errno));
            }
            free(path);
            continue;
        }
        entries = xgrow(entries, &cap, n + 1, sizeof *entries, 16);
        entries[n].path = path;
        entries[n].mtime = st.st_mtime;
        entries[n].size = (uint64_t)st.st_size;
        n += 1;
    }
    if (closedir(d) != 0) {
        fprintf(stderr, "NuTeX: cannot close %s: %s\n", dir, strerror(errno));
    }
    if (n > 0) {
        qsort(entries, n, sizeof *entries, cache_entry_order);
    }
    uint64_t total = 0;
    for (size_t i = 0; i < n; ++i) {
        total += entries[i].size;
    }
    size_t count = n;
    for (size_t i = 0; i < n; ++i) {
        bool is_kept = keep != NULL && strcmp(entries[i].path, keep) == 0;
        bool too_old = now - entries[i].mtime > bound->max_age_s;
        bool too_many = count > bound->max_files || total > bound->max_bytes;
        if (!is_kept && (too_old || too_many)) {
            if (unlink(entries[i].path) != 0 && errno != ENOENT) {
                fprintf(stderr, "NuTeX: cannot remove %s: %s\n", entries[i].path, strerror(errno));
            } else {
                count -= 1;
                total -= entries[i].size;
            }
        }
        free(entries[i].path);
    }
    free(entries);
}

void cache_touch(const char *path) {
    if (utimensat(AT_FDCWD, path, NULL, 0) != 0) {
        /* not an error: the file is then thought older than it is, and may go before another when the cache is trimmed */
        fprintf(stderr, "NuTeX: cannot mark %s as used: %s\n", path, strerror(errno));
    }
}
