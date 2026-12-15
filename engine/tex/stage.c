/* The files of the build in progress, before they reach the disk (stage.h).
 *
 * The table holds one entry per path the build has written or removed, in the order each was first staged. A path is compared in a
 * normal form: "x", "./x" and ".//x" are one file, as they are for the operating system (the engine names an output as
 * OUTPUT_DIR/NAME and looks a file up the same way, but a name may come with "./" from the document). */
#define _POSIX_C_SOURCE 200809L
#include "stage.h"
#include "tex.h"
#include "util.h"
#include "xalloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    char *key;                      /* the normal form of the path (stage_key) */
    char *path;                     /* the path as first staged: what is written or removed */
    bool removed;
    bool directory;                 /* a directory a shell command made (present) or removed (removed) */
    uint8_t *data;
    size_t length;
    long mtime;
} StageEntry;

static StageEntry *g_entries;
static size_t g_count;
static size_t g_capacity;
static size_t g_bytes;              /* bytes of all present entries */
static bool g_active;
static bool g_broken;

/* The normal form of `path`: no empty part and no "." part (a leading "/" kept). A new string. */
static char *stage_key(const char *path) {
    size_t n = strlen(path);
    char *key = xmalloc(n + 2);
    size_t out = 0;
    size_t i = 0;
    if (path[0] == '/') {
        key[out] = '/';
        out += 1;
    }
    while (i < n) {
        while (i < n && path[i] == '/') {
            i += 1;
        }
        size_t start = i;
        while (i < n && path[i] != '/') {
            i += 1;
        }
        size_t part = i - start;
        if (part == 0) {
            continue;
        }
        if (part == 1 && path[start] == '.') {
            continue;
        }
        if (out > 0 && key[out - 1] != '/') {
            key[out] = '/';
            out += 1;
        }
        memcpy(key + out, path + start, part);
        out += part;
    }
    key[out] = 0;
    return key;
}

char *stage_path_key(const char *path) {
    return stage_key(path);
}

static StageEntry *entry_find(const char *key) {
    for (size_t i = 0; i < g_count; ++i) {
        if (strcmp(g_entries[i].key, key) == 0) {
            return &g_entries[i];
        }
    }
    return NULL;
}

static void entry_clear_data(StageEntry *e) {
    if (!e->removed) {
        g_bytes -= e->length;
    }
    free(e->data);
    e->data = NULL;
    e->length = 0;
}

static void table_free(void) {
    for (size_t i = 0; i < g_count; ++i) {
        free(g_entries[i].key);
        free(g_entries[i].path);
        free(g_entries[i].data);
    }
    free(g_entries);
    g_entries = NULL;
    g_count = 0;
    g_capacity = 0;
    g_bytes = 0;
}

void stage_begin(void) {
    if (g_count > 0 || g_active) {
        fprintf(stderr, "NuTeX: internal error: a build began while the files of another were staged; they are dropped\n");
        table_free();
    }
    g_active = true;
    g_broken = false;
}

bool stage_active(void) {
    return g_active;
}

bool stage_broken(void) {
    return g_broken;
}

/* The entry of `path`, made when there is none. NULL when the table is full (said, and the build is broken). */
static StageEntry *entry_for(const char *path) {
    char *key = stage_key(path);
    StageEntry *e = entry_find(key);
    if (e != NULL) {
        free(key);
        return e;
    }
    if (g_count >= STAGE_FILES_MAX) {
        if (!g_broken) {
            fprintf(stderr, "NuTeX: a build writes more than %d files; none of them is written\n", STAGE_FILES_MAX);
        }
        g_broken = true;
        free(key);
        return NULL;
    }
    g_entries = xgrow(g_entries, &g_capacity, g_count + 1, sizeof *g_entries, 16);
    e = &g_entries[g_count];
    g_count += 1;
    memset(e, 0, sizeof *e);
    e->key = key;
    e->path = xstrdup(path);
    e->removed = true;                  /* (until it is given bytes: no bytes are counted for it) */
    return e;
}

bool stage_put(const char *path, const uint8_t *data, size_t length) {
    if (!g_active) {
        return false;
    }
    StageEntry *e = entry_for(path);
    if (e == NULL) {
        return false;
    }
    entry_clear_data(e);
    e->removed = true;
    e->directory = false;
    if (length > STAGE_BYTES_MAX - g_bytes) {
        if (!g_broken) {
            fprintf(stderr, "NuTeX: a build writes more than %zu bytes of files; none of them is written\n", STAGE_BYTES_MAX);
        }
        g_broken = true;
        return false;
    }
    e->data = xmalloc(length + 1);
    if (length > 0) {
        memcpy(e->data, data, length);
    }
    e->length = length;
    e->removed = false;
    e->mtime = (long)time(NULL);
    g_bytes += length;
    return true;
}

bool stage_remove(const char *path) {
    if (!g_active) {
        return false;
    }
    StageEntry *e = entry_for(path);
    if (e == NULL) {
        return false;
    }
    entry_clear_data(e);
    e->removed = true;
    e->directory = false;
    return true;
}

bool stage_mkdir(const char *path) {
    if (!g_active) {
        return false;
    }
    StageEntry *e = entry_for(path);
    if (e == NULL) {
        return false;
    }
    entry_clear_data(e);
    e->removed = false;
    e->directory = true;
    e->mtime = (long)time(NULL);
    return true;
}

bool stage_rmdir(const char *path) {
    if (!g_active) {
        return false;
    }
    StageEntry *e = entry_for(path);
    if (e == NULL) {
        return false;
    }
    entry_clear_data(e);
    e->removed = true;
    e->directory = true;
    return true;
}

void stage_each(void (*visit)(void *context, const char *key, StageState state, const uint8_t *data, size_t length), void *context) {
    for (size_t i = 0; i < g_count; ++i) {
        const StageEntry *e = &g_entries[i];
        StageState state = STAGE_PRESENT;
        if (e->removed) {
            state = STAGE_REMOVED;
        } else if (e->directory) {
            state = STAGE_DIR;
        }
        visit(context, e->key, state, e->data, e->length);
    }
}

StageState stage_find(const char *path, StageView *view) {
    if (g_count == 0) {
        return STAGE_NONE;
    }
    char *key = stage_key(path);
    const StageEntry *e = entry_find(key);
    free(key);
    if (e == NULL) {
        return STAGE_NONE;
    }
    if (e->removed) {
        return STAGE_REMOVED;
    }
    if (e->directory) {
        view->data = NULL;
        view->length = 0;
        view->mtime = e->mtime;
        return STAGE_DIR;
    }
    view->data = e->data;
    view->length = e->length;
    view->mtime = e->mtime;
    return STAGE_PRESENT;
}

bool stage_read(const char *path, uint8_t **data, size_t *length) {
    StageView view;
    StageState state = stage_find(path, &view);
    switch (state) {
    case STAGE_NONE: {
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            return false;
        }
        return file_read_all(path, data, length);
    }
    case STAGE_PRESENT:
        *data = xmalloc(view.length + 1);
        if (view.length > 0) {
            memcpy(*data, view.data, view.length);
        }
        *length = view.length;
        return true;
    case STAGE_REMOVED:
        return false;
    case STAGE_DIR:
        return false;
    }
    return false;
}

bool stage_exists(const char *path) {
    StageView view;
    StageState state = stage_find(path, &view);
    switch (state) {
    case STAGE_NONE:
        return access(path, F_OK) == 0;
    case STAGE_PRESENT:
        return true;
    case STAGE_REMOVED:
        return false;
    case STAGE_DIR:
        return true;
    }
    return false;
}

bool stage_holds(const char *path, const uint8_t *data, size_t length) {
    StageView view;
    StageState state = stage_find(path, &view);
    switch (state) {
    case STAGE_NONE: {
        uint8_t *old = NULL;
        size_t old_length = 0;
        if (!file_read_all(path, &old, &old_length)) {
            return false;
        }
        bool same = old_length == length && (length == 0 || memcmp(old, data, length) == 0);
        free(old);
        return same;
    }
    case STAGE_PRESENT:
        return view.length == length && (length == 0 || memcmp(view.data, data, length) == 0);
    case STAGE_REMOVED:
        return false;
    case STAGE_DIR:
        return false;
    }
    return false;
}

/* The depth of a key: how many parts it has. */
static size_t key_depth(const char *key) {
    size_t depth = 1;
    for (const char *c = key; *c != 0; ++c) {
        if (*c == '/') {
            depth += 1;
        }
    }
    return depth;
}

/* Makes the directory of entry `e`, which a shell command made (a file of another kind at its place is removed first, as the command
 * removed it). */
static bool commit_mkdir(const StageEntry *e) {
    struct stat st;
    if (lstat(e->path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return true;
        }
        if (unlink(e->path) != 0) {
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", e->path, strerror(errno));
            return false;
        }
    }
    if (mkdir(e->path, 0777) != 0 && errno != EEXIST) {
        fprintf(stderr, "NuTeX: cannot make the directory %s: %s\n", e->path, strerror(errno));
        return false;
    }
    return true;
}

bool stage_commit(void) {
    bool ok = true;
    /* the directories shell commands made, outer ones first; then the files, in the order they were first staged; then the removals of
     * files; then the directories removed, inner ones first */
    size_t deepest = 0;
    for (size_t i = 0; i < g_count; ++i) {
        size_t depth = key_depth(g_entries[i].key);
        if (depth > deepest) {
            deepest = depth;
        }
    }
    for (size_t depth = 1; depth <= deepest; ++depth) {
        for (size_t i = 0; i < g_count; ++i) {
            const StageEntry *e = &g_entries[i];
            if (!e->directory || e->removed || key_depth(e->key) != depth) {
                continue;
            }
            if (!commit_mkdir(e)) {
                ok = false;
            }
        }
    }
    for (size_t i = 0; i < g_count; ++i) {
        const StageEntry *e = &g_entries[i];
        if (e->removed || e->directory) {
            continue;
        }
        if (!file_write_or_say(e->path, e->data, e->length)) {
            ok = false;
        }
    }
    for (size_t i = 0; i < g_count; ++i) {
        const StageEntry *e = &g_entries[i];
        if (!e->removed || e->directory) {
            continue;
        }
        if (unlink(e->path) != 0 && errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", e->path, strerror(errno));
            ok = false;
        }
    }
    for (size_t depth = deepest; depth >= 1; --depth) {
        for (size_t i = 0; i < g_count; ++i) {
            const StageEntry *e = &g_entries[i];
            if (!e->directory || !e->removed || key_depth(e->key) != depth) {
                continue;
            }
            if (rmdir(e->path) != 0 && errno != ENOENT) {
                fprintf(stderr, "NuTeX: cannot remove the directory %s: %s\n", e->path, strerror(errno));
                ok = false;
            }
        }
    }
    table_free();
    g_active = false;
    g_broken = false;
    return ok;
}

void stage_discard(void) {
    table_free();
    g_active = false;
    g_broken = false;
}
