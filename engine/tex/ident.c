/* Identity tables for file contents and virtual-file chains (see the comment in state.h), and
 * the table of disk paths whose FILE cells the recorder refreshes at the start of a build. */
#define _GNU_SOURCE
#include "tex.h"
#include "buffers.h"
#include "stage.h"

#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


/* The hash of a blob: eight bytes at a step (a file of the TeX tree is hashed whole when it is read; the hash only finds the slot, the
 * bytes are compared). */
static uint64_t blob_hash(const uint8_t *bytes, size_t n) {
    uint64_t h = FNV1A64_START ^ (uint64_t)n;
    size_t i = 0;
    while (i + 8 <= n) {
        uint64_t w;
        memcpy(&w, bytes + i, 8);
        h = (h ^ w) * 0x9e3779b97f4a7c15ull;
        h ^= h >> 29;
        i += 8;
    }
    return fnv1a64(h, bytes + i, n - i);
}


/* ---- blobs ---- */

static void blob_rehash(BlobTable *t, size_t slot_capacity) {
    free(t->slots);
    t->slot_capacity = slot_capacity;
    t->slots = xcalloc(slot_capacity, sizeof *t->slots);
    for (size_t i = 1; i < t->count; ++i) {
        size_t slot = t->items[i].hash & (slot_capacity - 1);
        while (t->slots[slot]) slot = (slot + 1) & (slot_capacity - 1);
        t->slots[slot] = (uint32_t)i;
    }
}

uint32_t blob_intern(TexState *s, const uint8_t *data, size_t length) {
    BlobTable *t = &s->blobs;
    if (!t->slots) {
        t->capacity = 16;
        t->items = xcalloc(t->capacity, sizeof *t->items);
        t->count = 1;                                   /* id 0 means "absent" */
        blob_rehash(t, 32);
    }
    uint64_t hash = blob_hash(data, length);
    size_t mask = t->slot_capacity - 1, slot = hash & mask;
    while (t->slots[slot]) {
        const Blob *b = &t->items[t->slots[slot]];
        if (b->hash == hash && b->length == length && (length == 0 || !memcmp(b->data, data, length))) return t->slots[slot];
        slot = (slot + 1) & mask;
    }
    if (t->count == t->capacity) { t->capacity *= 2; t->items = xrealloc(t->items, t->capacity * sizeof *t->items); }
    uint32_t id = (uint32_t)t->count++;
    t->items[id].data = xmalloc(length + 1);
    if (length) memcpy(t->items[id].data, data, length);
    t->items[id].length = length;
    t->items[id].hash = hash;
    t->slots[slot] = id;
    if (t->count * 2 > t->slot_capacity) blob_rehash(t, t->slot_capacity * 2);
    return id;
}

const Blob *blob_get(TexState *s, uint32_t id) { return &s->blobs.items[id]; }

/* ---- virtual-file chains ---- */

static void vchain_rehash(VChainTable *t, size_t slot_capacity) {
    free(t->slots);
    t->slot_capacity = slot_capacity;
    t->slots = xcalloc(slot_capacity, sizeof *t->slots);
    for (size_t i = 1; i < t->count; ++i) {
        size_t slot = t->items[i].hash & (slot_capacity - 1);
        while (t->slots[slot]) slot = (slot + 1) & (slot_capacity - 1);
        t->slots[slot] = (uint32_t)i;
    }
}

uint32_t vchain_intern(TexState *s, uint32_t parent, const uint8_t *bytes, size_t length) {
    VChainTable *t = &s->vchains;
    if (!t->slots) {
        t->capacity = 16;
        t->items = xcalloc(t->capacity, sizeof *t->items);
        t->count = 1;                                   /* id 0 is the empty file */
        vchain_rehash(t, 32);
    }
    uint64_t hash = fnv1a64((FNV1A64_START ^ parent) * 1099511628211ull, bytes, length);
    size_t mask = t->slot_capacity - 1, slot = hash & mask;
    while (t->slots[slot]) {
        const VChainNode *n = &t->items[t->slots[slot]];
        if (n->hash == hash && n->parent == parent && n->length == length && (length == 0 || !memcmp(n->bytes, bytes, length)))
            return t->slots[slot];
        slot = (slot + 1) & mask;
    }
    if (t->count == t->capacity) { t->capacity *= 2; t->items = xrealloc(t->items, t->capacity * sizeof *t->items); }
    uint32_t id = (uint32_t)t->count++;
    t->items[id].parent = parent;
    t->items[id].hash = hash;
    t->items[id].bytes = xmalloc(length + 1);
    if (length) memcpy(t->items[id].bytes, bytes, length);
    t->items[id].length = length;
    t->slots[slot] = id;
    if (t->count * 2 > t->slot_capacity) vchain_rehash(t, t->slot_capacity * 2);
    return id;
}

/* ---- disk files ---- */

/* The current content id (0 = absent) and modification time (-1 = absent) of a path on disk. `known`: the id the path had (0: none);
 * when the bytes are still those of that blob, it is the id (what interning them would give) without hashing them again. */
static void disk_look(TexState *s, const char *path, uint32_t known, uint32_t *content, Value *mtime) {
    uint8_t *data;
    size_t length;
    *content = 0;
    *mtime = -1;
    /* a file the client buffered (buffers.c): its bytes and date are the buffer's, whatever the disk holds */
    BufferView view;
    if (buffer_find(path, &view)) {
        *mtime = (Value)view.mtime;
        if (known != 0) {
            const Blob *b = blob_get(s, known);
            if (b->length == view.length && (view.length == 0 || memcmp(b->data, view.data, view.length) == 0)) {
                *content = known;
                return;
            }
        }
        *content = blob_intern(s, view.data, view.length);
        return;
    }
    /* a file the build in progress wrote or removed (stage.h): what its passes see until the build ends */
    StageView staged;
    StageState state = stage_find(path, &staged);
    switch (state) {
    case STAGE_NONE:
        break;
    case STAGE_REMOVED:
        return;
    case STAGE_DIR:
        return;                     /* (a directory is no file, as on disk) */
    case STAGE_PRESENT:
        *mtime = (Value)staged.mtime;
        if (known != 0) {
            const Blob *b = blob_get(s, known);
            if (b->length == staged.length && (staged.length == 0 || memcmp(b->data, staged.data, staged.length) == 0)) {
                *content = known;
                return;
            }
        }
        *content = blob_intern(s, staged.data, staged.length);
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) return;
    if (!file_read_all(path, &data, &length)) return;
    *mtime = (Value)st.st_mtime;
    if (known != 0) {
        const Blob *b = blob_get(s, known);
        if (b->length == length && (length == 0 || memcmp(b->data, data, length) == 0)) {
            *content = known;
            free(data);
            return;
        }
    }
    *content = blob_intern(s, data, length);
    free(data);
}

/* `text` as a blob, `known` when that blob holds it already. */
static uint32_t blob_of_text(TexState *s, const StrBuf *text, uint32_t known) {
    if (known != 0) {
        const Blob *b = blob_get(s, known);
        if (b->length == text->length && (text->length == 0 || memcmp(b->data, text->data, text->length) == 0)) {
            return known;
        }
    }
    return blob_intern(s, text->data, text->length);
}

/* What a shell command finds at `path` (relative to the working directory) without reading the bytes (FPATH_META): nothing, a file of
 * a size (and whether it may be run), a directory, a symbolic link to a target, or another kind of file. The client's buffers and the
 * build's staged files first, as the command's overlay has them (shell.c). */
static void meta_text(const char *path, StrBuf *out) {
    BufferView view;
    if (buffer_find(path, &view)) {
        strbuf_printf(out, "f %zu 0", view.length);
        return;
    }
    StageView staged;
    StageState state = stage_find(path, &staged);
    switch (state) {
    case STAGE_NONE:
        break;
    case STAGE_PRESENT:
        strbuf_printf(out, "f %zu 0", staged.length);
        return;
    case STAGE_REMOVED:
        strbuf_append_text(out, "-");
        return;
    case STAGE_DIR:
        strbuf_append_text(out, "d");
        return;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        strbuf_append_text(out, "-");
        return;
    }
    if (S_ISREG(st.st_mode)) {
        int runnable = 0;
        if ((st.st_mode & 0111) != 0) {
            runnable = 1;
        }
        strbuf_printf(out, "f %lld %d", (long long)st.st_size, runnable);
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        strbuf_append_text(out, "d");
        return;
    }
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        ssize_t n = readlink(path, target, sizeof target);
        if (n < 0) {
            strbuf_printf(out, "l? %d", errno);
            return;
        }
        strbuf_append_text(out, "l ");
        strbuf_append_bytes(out, target, (size_t)n);
        return;
    }
    strbuf_printf(out, "o %o", (unsigned)(st.st_mode & S_IFMT));
}

typedef struct {
    char **names;
    size_t count, capacity;
    const char *dir;                /* the directory listed, in stage_key's form ("" for the working directory) */
} Listing;

static void listing_add(Listing *l, const char *name) {
    for (size_t i = 0; i < l->count; ++i) {
        if (strcmp(l->names[i], name) == 0) {
            return;
        }
    }
    l->names = xgrow(l->names, &l->capacity, l->count + 1, sizeof *l->names, 16);
    l->names[l->count] = xstrdup(name);
    l->count += 1;
}

static void listing_remove(Listing *l, const char *name) {
    for (size_t i = 0; i < l->count; ++i) {
        if (strcmp(l->names[i], name) == 0) {
            free(l->names[i]);
            l->names[i] = l->names[l->count - 1];
            l->count -= 1;
            return;
        }
    }
}

/* The name of `key` in directory l->dir, or NULL when it is not directly in it. */
static const char *listing_child(const Listing *l, const char *key) {
    size_t n = strlen(l->dir);
    const char *rest = key;
    if (n > 0) {
        if (strncmp(key, l->dir, n) != 0 || key[n] != '/') {
            return NULL;
        }
        rest = key + n + 1;
    }
    if (rest[0] == 0 || strchr(rest, '/') != NULL) {
        return NULL;
    }
    return rest;
}

static void listing_staged(void *context, const char *key, StageState state, const uint8_t *data, size_t length) {
    (void)data;
    (void)length;
    Listing *l = context;
    const char *name = listing_child(l, key);
    if (name == NULL) {
        return;
    }
    switch (state) {
    case STAGE_NONE:
        return;
    case STAGE_PRESENT:
        listing_add(l, name);
        return;
    case STAGE_DIR:
        listing_add(l, name);
        return;
    case STAGE_REMOVED:
        listing_remove(l, name);
        return;
    }
}

static void listing_buffered(void *context, const char *name, const BufferView *view) {
    (void)view;
    Listing *l = context;
    const char *child = listing_child(l, name);
    if (child != NULL) {
        listing_add(l, child);
    }
}

static int name_order(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

/* The names in directory `path` (relative to the working directory, in stage_key's form: "" is the working directory) as a shell command
 * lists them (FPATH_LIST): the disk's, with the build's staged files and the client's buffers, sorted, each ended by a null byte; "-"
 * when there is no directory there. */
static void list_text(const char *path, StrBuf *out) {
    const char *open_path = path;
    if (path[0] == 0) {
        open_path = ".";
    }
    Listing l = {NULL, 0, 0, path};
    StageView staged;
    StageState state = stage_find(open_path, &staged);
    bool exists = false;
    switch (state) {
    case STAGE_NONE: {
        DIR *dir = opendir(open_path);
        if (dir != NULL) {
            exists = true;
            for (struct dirent *d = readdir(dir); d != NULL; d = readdir(dir)) {
                if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) {
                    continue;
                }
                listing_add(&l, d->d_name);
            }
            if (closedir(dir) != 0) {
                /* (the listing was read to its end) */
            }
        }
        break;
    }
    case STAGE_PRESENT:
        break;
    case STAGE_REMOVED:
        break;
    case STAGE_DIR:
        exists = true;
        break;
    }
    if (!exists) {
        strbuf_append_text(out, "-");
        return;
    }
    stage_each(listing_staged, &l);
    buffer_each(listing_buffered, &l);
    if (l.count > 1) {
        qsort(l.names, l.count, sizeof *l.names, name_order);
    }
    for (size_t i = 0; i < l.count; ++i) {
        strbuf_append_text(out, l.names[i]);
        strbuf_append(out, 0);
        free(l.names[i]);
    }
    free(l.names);
}

/* The identity of a path outside the working directory (FPATH_STAT): its device, inode, kind and permissions, size, and the times of its
 * last change of content and of status, as lstat gives them; or that there is nothing there. */
static void stat_text(const char *path, StrBuf *out) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        strbuf_printf(out, "- %d", errno);
        return;
    }
    strbuf_printf(out, "%llu %llu %o %lld %lld.%09ld %lld.%09ld", (unsigned long long)st.st_dev, (unsigned long long)st.st_ino,
                  (unsigned)st.st_mode, (long long)st.st_size, (long long)st.st_mtim.tv_sec, st.st_mtim.tv_nsec,
                  (long long)st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
}

/* The value of the first FILE cell of a path of kind `kind` (not FPATH_FILE) now. `known`: the value it had. */
static uint32_t probe_look(TexState *s, const char *path, FpathKind kind, uint32_t known) {
    StrBuf text = {0};
    switch (kind) {
    case FPATH_FILE:
        break;
    case FPATH_META:
        meta_text(path, &text);
        break;
    case FPATH_LIST:
        list_text(path, &text);
        break;
    case FPATH_STAT:
        stat_text(path, &text);
        break;
    case FPATH_UNTRACKED:
        /* never the same twice: a unit that reads it runs again at every pass (shell.c) */
        return known + 1;
    }
    uint32_t content = blob_of_text(s, &text, known);
    strbuf_free(&text);
    return content;
}

/* Both FILE cells of path `id` as they are now: its content and date (FPATH_FILE), or a probe's value and -1. `known`: the first's value. */
static void fpath_look(TexState *s, size_t id, uint32_t known, uint32_t *content, Value *second) {
    FpathKind kind = (FpathKind)s->fpath_kinds[id];
    if (kind == FPATH_FILE) {
        disk_look(s, s->fpaths[id], known, content, second);
        return;
    }
    *content = probe_look(s, s->fpaths[id], kind, known);
    *second = -1;
}

/* The id of a path with cells of kind `kind`. A path seen for the first time gets its cells set from the disk as it is now, without a log
 * entry: they are not written by the document, they describe the world. */
long fpath_kind_id(TexState *s, const char *path, FpathKind kind) {
    for (size_t i = 0; i < s->fpath_count; ++i) {
        if (s->fpath_kinds[i] == (uint8_t)kind && strcmp(s->fpaths[i], path) == 0) {
            return (long)i;
        }
    }
    s->fpaths = xgrow(s->fpaths, &s->fpath_capacity, s->fpath_count + 1, sizeof *s->fpaths, 8);
    s->fpath_kinds = xgrow(s->fpath_kinds, &s->fpath_kinds_capacity, s->fpath_count + 1, sizeof *s->fpath_kinds, 8);
    long id = (long)s->fpath_count;
    s->fpath_count += 1;
    s->fpaths[id] = xstrdup(path);
    s->fpath_kinds[id] = (uint8_t)kind;
    uint32_t content;
    Value second;
    fpath_look(s, (size_t)id, 0, &content, &second);
    cell_init_raw(s, CELL(REGION_FILE, 2 * id), content);
    cell_init_raw(s, CELL(REGION_FILE, 2 * id + 1), second + 1);
    return id;
}

/* The id of a file TeX reads (FPATH_FILE). */
long fpath_id(TexState *s, const char *path) {
    return fpath_kind_id(s, path, FPATH_FILE);
}

/* Re-reads every disk path consulted so far. `changed` is called for each FILE cell whose
 * value is different now, with the value it had. */
void fpaths_refresh(TexState *s, void (*changed)(void *context, Cell cell, Value old_value), void *context) {
    for (size_t i = 0; i < s->fpath_count; ++i) {
        uint32_t content;
        Value mtime;
        Cell c0 = CELL(REGION_FILE, 2 * i), c1 = CELL(REGION_FILE, 2 * i + 1);
        Value old0 = cell_peek(s, c0), old1 = cell_peek(s, c1);
        fpath_look(s, i, (uint32_t)old0, &content, &mtime);
        if (old0 != (Value)content) { cell_init_raw(s, c0, content); changed(context, c0, old0); }
        if (old1 != mtime + 1) { cell_init_raw(s, c1, mtime + 1); changed(context, c1, old1); }
    }
}

void ident_free(TexState *s) {
    for (size_t i = 1; i < s->blobs.count; ++i) free(s->blobs.items[i].data);
    free(s->blobs.items); free(s->blobs.slots);
    for (size_t i = 1; i < s->vchains.count; ++i) free(s->vchains.items[i].bytes);
    free(s->vchains.items); free(s->vchains.slots);
    for (size_t i = 0; i < s->fpath_count; ++i) free(s->fpaths[i]);
    free(s->fpaths);
    free(s->fpath_kinds);
}
