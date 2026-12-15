/* The client's buffers: `put`, `edit` and `drop` of `nutex serve`, and the reads that find them (buffers.h; docs/nutex.md, "Sending the
 * text instead of saving it"; docs/tex-core-roadmap.md 5.82).
 *
 * A buffered file is named as the engine names a file of the working directory: a relative path without "." or ".." parts. The engine's
 * lookups (ident.c disk_look for every FILE cell, rec_build.c for the main file, bibbuild.c for a .bib) ask here first, so that the file
 * the client sent is the file the build reads, with every dependency tracked as for a file on disk (a FILE cell holds its content id and
 * its date). Its date: the disk file's modification time when the client first puts it (the clock below when there is none), one second
 * later at every request that changes its bytes. Deterministic: the same requests from the same disk give the same dates, and a build
 * reads them from the table as it reads a date from the disk.
 *
 * Each buffer also keeps what changed since the version a kept build took (buffer_settled): the bytes before `lo` and the last `tail`
 * bytes are that version's. The locator starts its comparison of the old and new main file from there (rec_build.c, source_ends). */
#define _POSIX_C_SOURCE 200809L
#include "buffers.h"
#include "xalloc.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    char *name;                     /* canonical (buffer_canonical) */
    uint8_t *data;
    size_t length, capacity;
    long mtime;
    uint64_t version;
    uint64_t base;                  /* the version a kept build took (0: none), which lo and tail are counted from */
    size_t lo, tail;
} Buffer;

static Buffer *g_buffers[BUFFER_FILES_MAX];
static size_t g_count;
static size_t g_total;              /* bytes of all buffers */
static uint64_t g_next_version = 1;
static bool g_clock_set;
static long g_clock;                /* the date of a file put that is not on disk */
static bool g_cwd_tried;
static char *g_cwd;                 /* the working directory, for absolute names (NULL: unknown, and no absolute name is buffered) */

enum { PAYLOAD_CHUNK = 65536 };     /* bytes read at a time from a payload that is dropped */
enum { NUMBER_DIGITS_MAX = 12 };    /* digits of a number in a request */

/* The date of a file put with nothing on disk: SOURCE_DATE_EPOCH when it is set (as for the build's own clock, state.c), else the moment
 * the first such file was put. */
static long buffer_clock(void) {
    if (g_clock_set) {
        return g_clock;
    }
    g_clock_set = true;
    g_clock = (long)time(NULL);
    const char *epoch = getenv("SOURCE_DATE_EPOCH");
    if (epoch == NULL || *epoch == 0) {
        return g_clock;
    }
    char *end = NULL;
    errno = 0;
    long long value = strtoll(epoch, &end, 10);
    if (errno != 0 || *end != 0 || value < 0) {
        return g_clock;                 /* (a malformed SOURCE_DATE_EPOCH: the build's clock ignores it too) */
    }
    g_clock = (long)value;
    return g_clock;
}

static const char *working_directory(void) {
    if (g_cwd_tried) {
        return g_cwd;
    }
    g_cwd_tried = true;
    size_t size = 256;
    for (;;) {
        char *dir = xmalloc(size);
        if (getcwd(dir, size) != NULL) {
            g_cwd = dir;
            return g_cwd;
        }
        free(dir);
        if (errno != ERANGE || size >= 65536) {
            fprintf(stderr, "NuTeX: cannot find the working directory (%s); absolute names are not matched with buffered files\n",
                    strerror(errno));
            return NULL;
        }
        size = size * 2;
    }
}

bool buffer_canonical(const char *path, char *out) {
    if (path[0] == '/') {
        const char *dir = working_directory();
        if (dir == NULL) {
            return false;
        }
        size_t n = strlen(dir);
        if (strncmp(path, dir, n) != 0 || path[n] != '/') {
            return false;
        }
        path += n + 1;
    }
    size_t used = 0;
    const char *at = path;
    while (*at != 0) {
        const char *end = strchr(at, '/');
        size_t part = 0;
        if (end == NULL) {
            part = strlen(at);
        } else {
            part = (size_t)(end - at);
        }
        bool skip = part == 0 || (part == 1 && at[0] == '.');
        if (part == 2 && at[0] == '.' && at[1] == '.') {
            return false;
        }
        if (!skip) {
            size_t need = part;
            if (used > 0) {
                need += 1;
            }
            if (used + need > BUFFER_NAME_MAX) {
                return false;
            }
            if (used > 0) {
                out[used] = '/';
                used += 1;
            }
            memcpy(out + used, at, part);
            used += part;
        }
        at += part;
        if (*at == '/') {
            at += 1;
        }
    }
    out[used] = 0;
    return used > 0;
}

static Buffer *buffer_named(const char *canonical_name) {
    for (size_t i = 0; i < g_count; ++i) {
        if (strcmp(g_buffers[i]->name, canonical_name) == 0) {
            return g_buffers[i];
        }
    }
    return NULL;
}

static Buffer *buffer_of_path(const char *path) {
    if (g_count == 0) {
        return NULL;
    }
    char name[BUFFER_NAME_MAX + 1];
    if (!buffer_canonical(path, name)) {
        return NULL;
    }
    return buffer_named(name);
}

bool buffer_find(const char *path, BufferView *view) {
    const Buffer *b = buffer_of_path(path);
    if (b == NULL) {
        return false;
    }
    view->data = b->data;
    view->length = b->length;
    view->mtime = b->mtime;
    view->version = b->version;
    return true;
}

void buffer_each(void (*visit)(void *context, const char *name, const BufferView *view), void *context) {
    for (size_t i = 0; i < g_count; ++i) {
        const Buffer *b = g_buffers[i];
        BufferView view;
        view.data = b->data;
        view.length = b->length;
        view.mtime = b->mtime;
        view.version = b->version;
        visit(context, b->name, &view);
    }
}

bool buffer_copy(const char *path, uint8_t **data, size_t *length, uint64_t *version) {
    const Buffer *b = buffer_of_path(path);
    if (b == NULL) {
        return false;
    }
    uint8_t *copy = xmalloc(b->length + 1);
    if (b->length > 0) {
        memcpy(copy, b->data, b->length);
    }
    *data = copy;
    *length = b->length;
    *version = b->version;
    return true;
}

bool buffer_changes_since(const char *path, uint64_t base, size_t *lo, size_t *tail) {
    const Buffer *b = buffer_of_path(path);
    if (b == NULL || base == 0 || b->base != base) {
        return false;
    }
    *lo = b->lo;
    *tail = b->tail;
    return true;
}

void buffer_settled(const char *path, uint64_t version) {
    Buffer *b = buffer_of_path(path);
    if (b == NULL || b->version != version) {
        return;
    }
    b->base = version;
    b->lo = b->length;
    b->tail = b->length;
}

/* ---- requests ---- */

/* The fields of a request line, split at spaces (at most 6; more is malformed). */
typedef struct {
    const char *at[6];
    size_t len[6];
    size_t n;
    bool too_many;
} Fields;

static void fields_split(const char *line, size_t length, Fields *f) {
    f->n = 0;
    f->too_many = false;
    size_t i = 0;
    while (i < length) {
        while (i < length && line[i] == ' ') {
            i += 1;
        }
        if (i >= length) {
            break;
        }
        size_t start = i;
        while (i < length && line[i] != ' ') {
            i += 1;
        }
        if (f->n == 6) {
            f->too_many = true;
            return;
        }
        f->at[f->n] = line + start;
        f->len[f->n] = i - start;
        f->n += 1;
    }
}

/* A decimal number of at most NUMBER_DIGITS_MAX digits, nothing else. */
static bool field_number(const char *text, size_t length, size_t *value) {
    if (length == 0 || length > NUMBER_DIGITS_MAX) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < length; ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        v = v * 10 + (uint64_t)(text[i] - '0');
    }
    if (v > (uint64_t)SIZE_MAX) {
        return false;
    }
    *value = (size_t)v;
    return true;
}

/* Why `name` (one field) is not a name a client may buffer, or NULL: 1 to BUFFER_NAME_MAX bytes, none of them a space or a control
 * character, relative, already canonical (no empty, "." or ".." part). Copies it to out[BUFFER_NAME_MAX + 1]. */
static const char *name_refusal(const char *field, size_t length, char *out) {
    if (length == 0) {
        return "a file name is missing";
    }
    if (length > BUFFER_NAME_MAX) {
        return "the file name is longer than 200 bytes";
    }
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)field[i];
        if (c < 0x21 || c == 0x7F) {
            return "the file name has a control character";
        }
    }
    memcpy(out, field, length);
    out[length] = 0;
    if (out[0] == '/') {
        return "the file name is absolute (names are relative to the server's working directory)";
    }
    char canon[BUFFER_NAME_MAX + 1];
    if (!buffer_canonical(out, canon)) {
        return "the file name has a \"..\" part";
    }
    if (strcmp(canon, out) != 0) {
        return "the file name has an empty or \".\" part";
    }
    return NULL;
}

/* Reads exactly `length` bytes of payload into data (which has room for them), or drops them when data is NULL. False at the end of
 * the input. */
static bool payload_read(FILE *in, uint8_t *data, size_t length) {
    uint8_t chunk[PAYLOAD_CHUNK];
    size_t done = 0;
    while (done < length) {
        size_t want = length - done;
        uint8_t *into = NULL;
        if (data != NULL) {
            into = data + done;
        } else {
            into = chunk;
            if (want > sizeof chunk) {
                want = sizeof chunk;
            }
        }
        size_t got = fread(into, 1, want, in);
        if (got == 0) {
            if (ferror(in)) {
                fprintf(stderr, "NuTeX: reading a request's bytes: %s\n", strerror(errno));
            }
            return false;
        }
        done += got;
    }
    return true;
}

/* The date of a file that is put for the first time: its disk file's modification time, else the clock. */
static long first_date(const char *name) {
    struct stat st;
    if (stat(name, &st) == 0 && S_ISREG(st.st_mode)) {
        return (long)st.st_mtime;
    }
    return buffer_clock();
}

static void buffer_remove(size_t index) {
    Buffer *b = g_buffers[index];
    g_total -= b->length;
    free(b->name);
    free(b->data);
    free(b);
    g_buffers[index] = g_buffers[g_count - 1];
    g_buffers[g_count - 1] = NULL;
    g_count -= 1;
}

static void answer_error(FILE *out, const char *verb, const char *why) {
    fprintf(out, "error %s: %s\n", verb, why);
}

/* put NAME LENGTH: `data` (LENGTH bytes, owned) becomes the file. */
static void request_put(FILE *out, const char *name, uint8_t *data, size_t length) {
    Buffer *b = buffer_named(name);
    if (b == NULL) {
        if (g_count == BUFFER_FILES_MAX) {
            free(data);
            answer_error(out, "put", "1024 files are buffered already (drop one first)");
            return;
        }
        if (length > BUFFER_TOTAL_MAX - g_total) {
            free(data);
            answer_error(out, "put", "the buffered files would hold more than 512 MiB");
            return;
        }
        b = xcalloc(1, sizeof *b);
        size_t n = strlen(name) + 1;
        b->name = xmalloc(n);
        memcpy(b->name, name, n);
        b->data = data;
        b->length = length;
        b->capacity = length;
        b->mtime = first_date(name);
        b->version = g_next_version;
        g_next_version += 1;
        b->base = 0;
        g_buffers[g_count] = b;
        g_count += 1;
        g_total += length;
        fprintf(out, "put length=%zu date=%ld file=%s\n", b->length, b->mtime, b->name);
        return;
    }
    if (length > b->length && length - b->length > BUFFER_TOTAL_MAX - g_total) {
        free(data);
        answer_error(out, "put", "the buffered files would hold more than 512 MiB");
        return;
    }
    bool same = length == b->length && (length == 0 || memcmp(data, b->data, length) == 0);
    if (same) {
        free(data);                     /* (nothing changes: not its version, not its date) */
        fprintf(out, "put length=%zu date=%ld file=%s\n", b->length, b->mtime, b->name);
        return;
    }
    g_total -= b->length;
    g_total += length;
    free(b->data);
    b->data = data;
    b->length = length;
    b->capacity = length;
    b->mtime += 1;
    b->version = g_next_version;
    g_next_version += 1;
    b->lo = 0;                          /* (any byte may have changed: the comparison finds out) */
    b->tail = 0;
    fprintf(out, "put length=%zu date=%ld file=%s\n", b->length, b->mtime, b->name);
}

/* edit NAME OFFSET DELETE LENGTH: the DELETE bytes at OFFSET become `data` (LENGTH bytes). */
static void request_edit(FILE *out, const char *name, size_t offset, size_t deleted, const uint8_t *data, size_t length) {
    Buffer *b = buffer_named(name);
    if (b == NULL) {
        answer_error(out, "edit", "the file is not buffered (put it first)");
        return;
    }
    if (offset > b->length) {
        answer_error(out, "edit", "OFFSET is beyond the end of the file");
        return;
    }
    if (deleted > b->length - offset) {
        answer_error(out, "edit", "OFFSET + DELETE is beyond the end of the file");
        return;
    }
    size_t kept = b->length - deleted;
    if (length > BUFFER_FILE_MAX - kept) {
        answer_error(out, "edit", "the file would be longer than 64 MiB");
        return;
    }
    size_t new_length = kept + length;
    if (new_length > b->length && new_length - b->length > BUFFER_TOTAL_MAX - g_total) {
        answer_error(out, "edit", "the buffered files would hold more than 512 MiB");
        return;
    }
    bool same = deleted == length && (length == 0 || memcmp(b->data + offset, data, length) == 0);
    if (same) {
        fprintf(out, "edit length=%zu date=%ld file=%s\n", b->length, b->mtime, b->name);
        return;
    }
    size_t after = b->length - offset - deleted;     /* the bytes after the replaced ones, which stay */
    if (new_length > b->capacity) {
        size_t capacity = b->capacity + b->capacity / 2;
        if (capacity < new_length) {
            capacity = new_length;
        }
        if (capacity > BUFFER_FILE_MAX) {
            capacity = new_length;
        }
        b->data = xrealloc(b->data, capacity);
        b->capacity = capacity;
    }
    if (after > 0 && length != deleted) {
        memmove(b->data + offset + length, b->data + offset + deleted, after);
    }
    if (length > 0) {
        memcpy(b->data + offset, data, length);
    }
    g_total -= b->length;
    g_total += new_length;
    b->length = new_length;
    b->mtime += 1;
    b->version = g_next_version;
    g_next_version += 1;
    if (b->base != 0) {
        if (offset < b->lo) {
            b->lo = offset;
        }
        if (after < b->tail) {
            b->tail = after;
        }
    }
    fprintf(out, "edit length=%zu date=%ld file=%s\n", b->length, b->mtime, b->name);
}

static void request_drop(FILE *out, const char *name) {
    for (size_t i = 0; i < g_count; ++i) {
        if (strcmp(g_buffers[i]->name, name) == 0) {
            buffer_remove(i);
            fprintf(out, "drop file=%s\n", name);
            return;
        }
    }
    answer_error(out, "drop", "the file is not buffered");
}

bool buffer_request_is(const char *line) {
    return strncmp(line, "put ", 4) == 0 || strncmp(line, "edit ", 5) == 0 || strncmp(line, "drop ", 5) == 0 ||
           strcmp(line, "put\n") == 0 || strcmp(line, "edit\n") == 0 || strcmp(line, "drop\n") == 0;
}

/* Reads the rest of an over-long line, up to and including its \n. False at the end of the input. */
static bool line_rest_drop(FILE *in) {
    for (;;) {
        int c = fgetc(in);
        if (c == EOF) {
            return false;
        }
        if (c == '\n') {
            return true;
        }
    }
}

bool buffer_request(const char *line, FILE *in, FILE *out, bool (*written)(void *context, const char *name), void *context) {
    size_t length = strlen(line);
    const char *verb = "drop";
    if (strncmp(line, "put", 3) == 0) {
        verb = "put";
    } else if (strncmp(line, "edit", 4) == 0) {
        verb = "edit";
    }
    if (length == 0 || line[length - 1] != '\n') {
        bool more = line_rest_drop(in);
        answer_error(out, verb, "the request line is longer than 255 bytes (its bytes, if any, are read as requests)");
        fflush(out);
        return more;
    }
    length -= 1;
    Fields f;
    fields_split(line, length, &f);
    /* The payload: the last field of a put or edit line, when it is a number, is the count of bytes that follow the line, and they are
     * read whatever else is wrong with the request, so that they are never taken for requests. */
    bool has_payload = strcmp(verb, "drop") != 0 && f.n >= 2 && !f.too_many;
    size_t payload = 0;
    if (has_payload && !field_number(f.at[f.n - 1], f.len[f.n - 1], &payload)) {
        has_payload = false;
    }
    uint8_t *data = NULL;
    const char *why = NULL;
    if (has_payload && payload > BUFFER_FILE_MAX) {
        why = "LENGTH is more than 64 MiB";
    }
    if (has_payload) {
        if (why == NULL) {
            data = xmalloc(payload + 1);
        }
        if (!payload_read(in, data, payload)) {
            free(data);
            return false;
        }
    }
    size_t want = 2;
    if (strcmp(verb, "put") == 0) {
        want = 3;
    } else if (strcmp(verb, "edit") == 0) {
        want = 5;
    }
    if (why == NULL && (f.too_many || f.n != want)) {
        if (strcmp(verb, "put") == 0) {
            why = "expected \"put FILE LENGTH\" and LENGTH bytes";
        } else if (strcmp(verb, "edit") == 0) {
            why = "expected \"edit FILE OFFSET DELETE LENGTH\" and LENGTH bytes";
        } else {
            why = "expected \"drop FILE\"";
        }
    }
    if (why == NULL && strcmp(verb, "drop") != 0 && !has_payload) {
        why = "LENGTH is not a decimal number of at most 12 digits (nothing after the line was read)";
    }
    size_t offset = 0;
    size_t deleted = 0;
    if (why == NULL && strcmp(verb, "edit") == 0) {
        if (!field_number(f.at[2], f.len[2], &offset) || !field_number(f.at[3], f.len[3], &deleted)) {
            why = "OFFSET and DELETE must be decimal numbers of at most 12 digits";
        }
    }
    char name[BUFFER_NAME_MAX + 1];
    if (why == NULL) {
        why = name_refusal(f.at[1], f.len[1], name);
    }
    if (why == NULL && strcmp(verb, "drop") != 0 && written != NULL && written(context, name)) {
        why = "the build writes this file";
    }
    if (why != NULL) {
        free(data);
        answer_error(out, verb, why);
        fflush(out);
        return true;
    }
    if (strcmp(verb, "put") == 0) {
        request_put(out, name, data, payload);     /* (data is the buffer's now, or freed) */
    } else if (strcmp(verb, "edit") == 0) {
        request_edit(out, name, offset, deleted, data, payload);
        free(data);
    } else {
        request_drop(out, name);
    }
    fflush(out);
    return true;
}

void buffers_free(void) {
    while (g_count > 0) {
        buffer_remove(g_count - 1);
    }
    free(g_cwd);
    g_cwd = NULL;
    g_cwd_tried = false;
}
