/* \write18: pdfTeX's shell escape, off unless --shell-escape (CoreConfig.shell_escape).
 *
 * Off, the command is shown in the log and not run ("runsystem(...)...disabled."), as pdfTeX -no-shell-escape does. On, it is run as
 * pdfTeX -shell-escape runs it (/bin/sh -c, in the working directory, with the process's environment), inside the sandbox of
 * shellrun.c, and the log says "executed." whatever the command's exit status, as pdfTeX's does. A pipe of pdfTeX's (\input|"command"
 * and \openin to one, files.c) runs its command in the same way, with nothing in the log; what the command wrote on its standard
 * output is the file read, kept with the run (below) so that a run taken again gives it again.
 *
 * A command is an effect on the working directory that the recorder must be able to replay and to judge, so the sandbox gives it a
 * view of the directory as the build sees it at that moment and keeps what it does to it:
 *
 *   - The view: an overlay whose lower layer is the directory on disk (the files of the last good build) and whose upper layer starts
 *     with the build's files (placements): the files this pass wrote so far (virtual files, TeX's and earlier commands'), the client's
 *     buffers, and what earlier passes of the build staged (stage.h), each with its removals.
 *   - What it read: every path it opened, looked at or listed (shellrun.c traces it), each read here through a cell, so that the unit
 *     that ran the command is run again when one of them changes and only then: in the working directory, the virtual file of the path
 *     (the directory of virtual files and its content) or the FILE cell of the path (its content, FPATH_FILE; its kind and size,
 *     FPATH_META; its names, FPATH_LIST); outside it, lstat's identity of the path (FPATH_STAT). The machine's own (/proc, /sys,
 *     /dev) is not an input, as the clock is not.
 *   - What it did: the upper layer once it has ended, compared with the view it started from, becomes virtual files of the pass (files
 *     written, files removed, directories made and removed: VFileKind). TeX reads them as the files they are; later commands see them;
 *     the build stages them when the pass ends, and they reach the disk only when the build is committed (a failed or interrupted
 *     build leaves the directory as it was). A unit that is replayed replays them: the command is not run again.
 *   - What cannot be judged: a command that wrote outside the working directory a file it did not remove again, opened a socket, or
 *     did one of the other things shellrun.c lists, reads a cell that changes at every look (FPATH_UNTRACKED): it is run again at every
 *     pass, as pdfLaTeX runs it at every run. Its writes outside the working directory are not undone.
 */
#define _GNU_SOURCE
#include "buffers.h"
#include "shellrun.h"
#include "stage.h"
#include "tex.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- paths ---- */

/* The normal form of `path` relative to the working directory `cwd` (absolute): no empty or "." part; "" for the working directory
 * itself. NULL for a path outside it or with a ".." part. A new string. */
static char *relative_normal(const char *path, const char *cwd) {
    const char *rest = path;
    if (path[0] == '/') {
        size_t n = strlen(cwd);
        if (strcmp(cwd, "/") == 0) {
            rest = path + 1;
        } else if (strncmp(path, cwd, n) == 0 && (path[n] == 0 || path[n] == '/')) {
            rest = path + n;
        } else {
            return NULL;
        }
    }
    size_t length = strlen(rest);
    char *out = xmalloc(length + 1);
    size_t used = 0;
    size_t i = 0;
    while (i < length) {
        while (i < length && rest[i] == '/') {
            i += 1;
        }
        size_t start = i;
        while (i < length && rest[i] != '/') {
            i += 1;
        }
        size_t part = i - start;
        if (part == 0) {
            continue;
        }
        if (part == 1 && rest[start] == '.') {
            continue;
        }
        if (part == 2 && rest[start] == '.' && rest[start + 1] == '.') {
            free(out);
            return NULL;
        }
        if (used > 0) {
            out[used] = '/';
            used += 1;
        }
        memcpy(out + used, rest + start, part);
        used += part;
    }
    out[used] = 0;
    return out;
}

/* Whether `ancestor` is a directory above `path` (both relative and normal). */
static bool is_below(const char *path, const char *ancestor) {
    size_t n = strlen(ancestor);
    return n > 0 && strncmp(path, ancestor, n) == 0 && path[n] == '/';
}

/* ---- the view the command starts from ---- */

typedef struct {
    char *path;                     /* relative, normal */
    PlaceKind kind;
    const uint8_t *data;            /* (not owned: a virtual file's, a buffer's or a staged file's bytes, unchanged while the command runs) */
    size_t length;
    int rank;                       /* 0 a virtual file, 1 a buffer, 2 a staged file: the lowest wins */
    size_t order;                   /* among virtual files, the later the lower */
} Place;

typedef struct {
    Place *items;
    size_t count, capacity;
    const char *cwd;
} Places;

static void places_add(Places *p, const char *path, PlaceKind kind, const uint8_t *data, size_t length, int rank, size_t order) {
    char *rel = relative_normal(path, p->cwd);
    if (rel == NULL) {
        return;                     /* (outside the working directory: not in the overlay) */
    }
    if (rel[0] == 0) {
        free(rel);
        return;
    }
    p->items = xgrow(p->items, &p->capacity, p->count + 1, sizeof *p->items, 64);
    Place *e = &p->items[p->count];
    p->count += 1;
    e->path = rel;
    e->kind = kind;
    e->data = data;
    e->length = length;
    e->rank = rank;
    e->order = order;
}

static void places_buffered(void *context, const char *name, const BufferView *view) {
    places_add(context, name, PLACE_FILE, view->data, view->length, 1, 0);
}

static void places_staged(void *context, const char *key, StageState state, const uint8_t *data, size_t length) {
    switch (state) {
    case STAGE_NONE:
        return;
    case STAGE_PRESENT:
        places_add(context, key, PLACE_FILE, data, length, 2, 0);
        return;
    case STAGE_REMOVED:
        places_add(context, key, PLACE_WHITEOUT, NULL, 0, 2, 0);
        return;
    case STAGE_DIR:
        places_add(context, key, PLACE_DIR, NULL, 0, 2, 0);
        return;
    }
}

static int place_order(const void *a, const void *b) {
    const Place *x = a;
    const Place *y = b;
    int c = strcmp(x->path, y->path);
    if (c != 0) {
        return c;
    }
    if (x->rank != y->rank) {
        if (x->rank < y->rank) {
            return -1;
        }
        return 1;
    }
    if (x->order != y->order) {
        if (x->order > y->order) {
            return -1;
        }
        return 1;
    }
    return 0;
}

static const Place *place_find(const Places *p, const char *path) {
    size_t lo = 0;
    size_t hi = p->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(p->items[mid].path, path);
        if (c == 0) {
            return &p->items[mid];
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

/* The placement of the nearest directory above `path` that hides what the disk holds under it (a removal or a file), or NULL. */
static const Place *place_hiding(const Places *p, const char *path) {
    size_t n = strlen(path);
    char *prefix = xmalloc(n + 1);
    const Place *found = NULL;
    for (size_t i = 0; i < n && found == NULL; ++i) {
        if (path[i] != '/') {
            continue;
        }
        memcpy(prefix, path, i);
        prefix[i] = 0;
        const Place *e = place_find(p, prefix);
        if (e != NULL && e->kind != PLACE_DIR) {
            found = e;
        }
    }
    free(prefix);
    return found;
}

/* The build's files as the command is to see them: one placement a path, the pass's virtual files first, then the client's buffers, then
 * the staged files; none under a path that is removed or a file. Sorted by path. */
static void places_collect(TexState *s, Places *p) {
    for (size_t i = 0; i < s->vfile_count; ++i) {
        const VFile *v = &s->vfiles[i];
        PlaceKind kind = PLACE_FILE;
        switch (vfile_kind(v->name)) {
        case VFILE_TEX:
            kind = PLACE_FILE;
            break;
        case VFILE_CMD_WRITTEN:
            kind = PLACE_FILE;
            break;
        case VFILE_CMD_REMOVED:
            kind = PLACE_WHITEOUT;
            break;
        case VFILE_CMD_DIR_MADE:
            kind = PLACE_DIR;
            break;
        case VFILE_CMD_DIR_REMOVED:
            kind = PLACE_WHITEOUT;
            break;
        }
        places_add(p, vfile_path(v->name), kind, v->data.data, v->data.length, 0, i);
    }
    buffer_each(places_buffered, p);
    stage_each(places_staged, p);
    if (p->count > 1) {
        qsort(p->items, p->count, sizeof *p->items, place_order);
    }
    size_t kept = 0;
    for (size_t i = 0; i < p->count; ++i) {
        if (kept > 0 && strcmp(p->items[kept - 1].path, p->items[i].path) == 0) {
            free(p->items[i].path);
            continue;
        }
        p->items[kept] = p->items[i];
        kept += 1;
    }
    p->count = kept;
    kept = 0;
    for (size_t i = 0; i < p->count; ++i) {
        Places so_far = {p->items, kept, 0, p->cwd};
        if (place_hiding(&so_far, p->items[i].path) != NULL) {
            free(p->items[i].path);
            continue;
        }
        p->items[kept] = p->items[i];
        kept += 1;
    }
    p->count = kept;
}

static void places_free(Places *p) {
    for (size_t i = 0; i < p->count; ++i) {
        free(p->items[i].path);
    }
    free(p->items);
}

/* ---- what was there before the command ran ---- */

typedef enum { BEFORE_ABSENT, BEFORE_FILE, BEFORE_DIR, BEFORE_OTHER } BeforeKind;

/* What the command found at `path` (relative, normal): its placement, else nothing under a removed path, else the disk's. */
static BeforeKind before_kind(const Places *p, const char *path, const Place **placed) {
    *placed = NULL;
    const Place *e = place_find(p, path);
    if (e != NULL) {
        *placed = e;
        switch (e->kind) {
        case PLACE_FILE:
            return BEFORE_FILE;
        case PLACE_WHITEOUT:
            return BEFORE_ABSENT;
        case PLACE_DIR:
            return BEFORE_DIR;
        }
    }
    if (place_hiding(p, path) != NULL) {
        return BEFORE_ABSENT;
    }
    struct stat st;
    if (lstat(path, &st) != 0) {
        return BEFORE_ABSENT;
    }
    if (S_ISREG(st.st_mode)) {
        return BEFORE_FILE;
    }
    if (S_ISDIR(st.st_mode)) {
        return BEFORE_DIR;
    }
    return BEFORE_OTHER;
}

/* Whether the command's file `path` holds what was there before (a regular file with these bytes). */
static bool before_same_file(const Places *p, const char *path, const uint8_t *data, size_t length) {
    const Place *placed = NULL;
    BeforeKind kind = before_kind(p, path, &placed);
    if (kind != BEFORE_FILE) {
        return false;
    }
    if (placed != NULL) {
        return placed->length == length && (length == 0 || memcmp(placed->data, data, length) == 0);
    }
    uint8_t *disk = NULL;
    size_t disk_length = 0;
    if (!file_read_all(path, &disk, &disk_length)) {
        return false;
    }
    bool same = disk_length == length && (length == 0 || memcmp(disk, data, length) == 0);
    free(disk);
    return same;
}

/* ---- what the command did ---- */

typedef struct {
    char *path;                     /* relative, normal */
    VFileKind kind;
    const uint8_t *data;            /* (VFILE_CMD_WRITTEN: the run's bytes) */
    size_t length;
} Effect;

typedef struct {
    Effect *items;
    size_t count, capacity;
} Effects;

static void effect_add(Effects *e, const char *path, VFileKind kind, const uint8_t *data, size_t length) {
    for (size_t i = 0; i < e->count; ++i) {
        if (strcmp(e->items[i].path, path) == 0) {
            return;                 /* (a path the walk met already: one effect a path) */
        }
    }
    e->items = xgrow(e->items, &e->capacity, e->count + 1, sizeof *e->items, 32);
    Effect *x = &e->items[e->count];
    e->count += 1;
    x->path = xstrdup(path);
    x->kind = kind;
    x->data = data;
    x->length = length;
}

static bool upper_has(const ShellRun *run, const char *path) {
    for (size_t i = 0; i < run->nupper; ++i) {
        if (strcmp(run->upper[i].path, path) == 0) {
            return true;
        }
    }
    return false;
}

/* The paths directly in directory `dir` (relative, normal) as the command found it: the disk's unless a placement hides them, and the
 * placements in it. */
static void before_children(const Places *p, const char *dir, char ***names, size_t *count) {
    size_t capacity = 0;
    *names = NULL;
    *count = 0;
    const Place *placed = NULL;
    BeforeKind kind = before_kind(p, dir, &placed);
    if (kind != BEFORE_DIR) {
        return;
    }
    size_t n = strlen(dir);
    if (place_hiding(p, dir) == NULL) {
        DIR *listing = opendir(dir);
        if (listing != NULL) {
            for (struct dirent *d = readdir(listing); d != NULL; d = readdir(listing)) {
                if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0) {
                    continue;
                }
                size_t size = n + 1 + strlen(d->d_name) + 1;
                char *child = xmalloc(size);
                snprintf(child, size, "%s/%s", dir, d->d_name);
                *names = xgrow(*names, &capacity, *count + 1, sizeof **names, 16);
                (*names)[*count] = child;
                *count += 1;
            }
            if (closedir(listing) != 0) {
                /* (the listing was read to its end) */
            }
        }
    }
    for (size_t i = 0; i < p->count; ++i) {
        const char *path = p->items[i].path;
        if (!is_below(path, dir) || strchr(path + n + 1, '/') != NULL) {
            continue;
        }
        bool listed = false;
        for (size_t k = 0; k < *count; ++k) {
            if (strcmp((*names)[k], path) == 0) {
                listed = true;
            }
        }
        if (!listed) {
            *names = xgrow(*names, &capacity, *count + 1, sizeof **names, 16);
            (*names)[*count] = xstrdup(path);
            *count += 1;
        }
    }
}

/* The command removed `path` and everything under it (a whiteout, or a path an opaque directory hides) except what its upper layer
 * holds anew: the files first, the directories after those in them. */
static void effect_remove_tree(const Places *p, const ShellRun *run, Effects *e, const char *path, bool keep_upper) {
    if (keep_upper && upper_has(run, path)) {
        return;
    }
    const Place *placed = NULL;
    BeforeKind kind = before_kind(p, path, &placed);
    switch (kind) {
    case BEFORE_ABSENT:
        return;
    case BEFORE_FILE:
        effect_add(e, path, VFILE_CMD_REMOVED, NULL, 0);
        return;
    case BEFORE_OTHER:
        effect_add(e, path, VFILE_CMD_REMOVED, NULL, 0);
        return;
    case BEFORE_DIR: {
        char **names = NULL;
        size_t count = 0;
        before_children(p, path, &names, &count);
        for (size_t i = 0; i < count; ++i) {
            effect_remove_tree(p, run, e, names[i], keep_upper);
            free(names[i]);
        }
        free(names);
        effect_add(e, path, VFILE_CMD_DIR_REMOVED, NULL, 0);
        return;
    }
    }
}

static int upper_order(const void *a, const void *b) {
    const UpperEntry *x = a;
    const UpperEntry *y = b;
    return strcmp(x->path, y->path);
}

/* What the command did, from its upper layer: false (with *why) for what NuTeX cannot keep. */
static bool effects_of(const Places *p, ShellRun *run, Effects *e, const char **why_path, const char **why) {
    if (run->nupper > 1) {
        qsort(run->upper, run->nupper, sizeof *run->upper, upper_order);
    }
    for (size_t i = 0; i < run->nupper; ++i) {
        const UpperEntry *u = &run->upper[i];
        const Place *placed = NULL;
        BeforeKind before = before_kind(p, u->path, &placed);
        switch (u->kind) {
        case UPPER_FILE:
            if (before == BEFORE_DIR) {
                *why_path = u->path;
                *why = "replaces a directory by a file";
                return false;
            }
            if (!before_same_file(p, u->path, u->data, u->length)) {
                effect_add(e, u->path, VFILE_CMD_WRITTEN, u->data, u->length);
            }
            break;
        case UPPER_DIR:
            if (before != BEFORE_DIR) {
                effect_add(e, u->path, VFILE_CMD_DIR_MADE, NULL, 0);
            }
            if (u->opaque && before == BEFORE_DIR) {
                /* the command removed the directory and made it again: what was in it and is not in it now is gone */
                char **names = NULL;
                size_t count = 0;
                before_children(p, u->path, &names, &count);
                for (size_t k = 0; k < count; ++k) {
                    effect_remove_tree(p, run, e, names[k], true);
                    free(names[k]);
                }
                free(names);
            }
            break;
        case UPPER_WHITEOUT:
            effect_remove_tree(p, run, e, u->path, false);
            break;
        case UPPER_OTHER:
            *why_path = u->path;
            *why = "makes a symbolic link, a pipe, a socket or a device";
            return false;
        }
    }
    /* a placed file or directory that is not in the upper layer any more was removed: the overlay leaves no whiteout where the lower layer
     * has nothing (one there would have left a whiteout, met above) */
    for (size_t i = 0; i < p->count; ++i) {
        const Place *placed = &p->items[i];
        if (placed->kind == PLACE_WHITEOUT || upper_has(run, placed->path)) {
            continue;
        }
        switch (placed->kind) {
        case PLACE_FILE:
            effect_add(e, placed->path, VFILE_CMD_REMOVED, NULL, 0);
            break;
        case PLACE_DIR:
            effect_add(e, placed->path, VFILE_CMD_DIR_REMOVED, NULL, 0);
            break;
        case PLACE_WHITEOUT:
            break;
        }
    }
    return true;
}

/* ---- the reads ---- */

/* What a command saw at a path, as the cells give it now: where it came from and up to three cell values (equal signatures, equal
 * views: a cell's value is a full identity, an interned blob or chain of this state, or a number). */
typedef struct {
    uint8_t source;                 /* 1 outside the working directory, 2 a virtual file, 3 the build's view of the disk */
    Value v[3];
} ProbeSig;

/* A read of what the command saw at `path` (absolute, normal) as `kind`, through the cells of the unit: the signature. */
static ProbeSig probe_sig(TexState *s, const char *cwd, ProbeKind kind, const char *path) {
    ProbeSig sig;
    memset(&sig, 0, sizeof sig);
    char *rel = relative_normal(path, cwd);
    if (rel == NULL) {
        long id = fpath_kind_id(s, path, FPATH_STAT);
        sig.source = 1;
        sig.v[0] = cell_get(s, CELL(REGION_FILE, 2 * id));
        return sig;
    }
    long v = vfile_lookup(s, rel);
    if (v >= 0) {
        sig.source = 2;
        sig.v[0] = (Value)vfile_kind(s->vfiles[v].name);
        if (vfile_is_file(s->vfiles[v].name)) {
            sig.v[1] = (Value)vfile_read(s, v);
        }
        if (kind != PROBE_LIST) {
            free(rel);
            return sig;
        }
    } else {
        sig.source = 3;
    }
    const char *name = rel;
    if (rel[0] == 0) {
        name = ".";
    }
    switch (kind) {
    case PROBE_CONTENT: {
        long id = fpath_id(s, name);
        Value content = cell_get(s, CELL(REGION_FILE, 2 * id));
        sig.v[0] = content;
        if (content == 0) {
            /* (no file: whether there is a directory or nothing) */
            long meta = fpath_kind_id(s, name, FPATH_META);
            sig.v[1] = cell_get(s, CELL(REGION_FILE, 2 * meta));
        }
        break;
    }
    case PROBE_META: {
        long id = fpath_kind_id(s, name, FPATH_META);
        sig.v[0] = cell_get(s, CELL(REGION_FILE, 2 * id));
        break;
    }
    case PROBE_LIST: {
        long id = fpath_kind_id(s, rel, FPATH_LIST);
        sig.v[2] = cell_get(s, CELL(REGION_FILE, 2 * id));
        break;
    }
    }
    free(rel);
    return sig;
}

static bool sig_equal(const ProbeSig *a, const ProbeSig *b) {
    return a->source == b->source && a->v[0] == b->v[0] && a->v[1] == b->v[1] && a->v[2] == b->v[2];
}

/* ---- runs remembered ----
 * A unit that runs again (something before it changed) runs its command again; when the command, the working directory and every
 * signature of what it saw are those of a run of this state, that run's effects are taken instead (the command is assumed to give
 * the same effects from the same inputs, as replaying its unit does). Kept in the state (TexState.shell_memo), whose interned values
 * the signatures name; bounded, the least recently used going first; a run that could not be tracked is not kept. */
enum { MEMO_ENTRIES_MAX = 256 };
#define MEMO_BYTES_MAX ((size_t)64 << 20)

typedef struct {
    ProbeKind kind;
    char *path;
    ProbeSig sig;
} MemoProbe;

typedef struct {
    char *name;                     /* the virtual file's name, its mark first (VFileKind) */
    uint8_t *data;
    size_t length;
} MemoEffect;

typedef struct {
    char *command;
    char *cwd;
    bool pipe;                      /* run as a pipe (its standard output is `output`), or by \write18 */
    uint8_t *output;
    size_t output_length;
    MemoProbe *probes;
    size_t nprobes;
    MemoEffect *effects;
    size_t neffects;
    size_t bytes;
    uint64_t used;                  /* when it was last made or taken (ShellMemo.clock) */
} MemoEntry;

struct ShellMemo {
    MemoEntry *entries;
    size_t count, capacity;
    size_t bytes;
    uint64_t clock;
};

static void memo_entry_free(MemoEntry *e) {
    free(e->command);
    free(e->cwd);
    free(e->output);
    for (size_t i = 0; i < e->nprobes; ++i) {
        free(e->probes[i].path);
    }
    free(e->probes);
    for (size_t i = 0; i < e->neffects; ++i) {
        free(e->effects[i].name);
        free(e->effects[i].data);
    }
    free(e->effects);
}

void shell_memo_free(TexState *s) {
    ShellMemo *m = s->shell_memo;
    if (m == NULL) {
        return;
    }
    for (size_t i = 0; i < m->count; ++i) {
        memo_entry_free(&m->entries[i]);
    }
    free(m->entries);
    free(m);
    s->shell_memo = NULL;
}

/* The entry of a run of `command` in `cwd`, as a pipe or not, whose every probe has the signature it has now (each looked at is a read
 * of the unit), or NULL. */
static MemoEntry *memo_find(TexState *s, const char *command, const char *cwd, bool pipe) {
    ShellMemo *m = s->shell_memo;
    if (m == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < m->count; ++i) {
        MemoEntry *e = &m->entries[i];
        if (strcmp(e->command, command) != 0 || strcmp(e->cwd, cwd) != 0 || e->pipe != pipe) {
            continue;
        }
        bool same = true;
        for (size_t k = 0; k < e->nprobes && same; ++k) {
            ProbeSig now = probe_sig(s, cwd, e->probes[k].kind, e->probes[k].path);
            same = sig_equal(&now, &e->probes[k].sig);
        }
        if (same) {
            m->clock += 1;
            e->used = m->clock;
            return e;
        }
    }
    return NULL;
}

static void memo_drop(ShellMemo *m, size_t index) {
    m->bytes -= m->entries[index].bytes;
    memo_entry_free(&m->entries[index]);
    m->entries[index] = m->entries[m->count - 1];
    m->count -= 1;
}

/* Keeps a run: its command, what it saw (`sigs`, one for each probe), its effects and, run as a pipe, its output. */
static void memo_keep(TexState *s, const char *command, const char *cwd, bool pipe, const ShellRun *run, const ProbeSig *sigs,
                      const Effects *effects) {
    size_t bytes = strlen(command) + strlen(cwd) + sizeof(MemoEntry) + run->output_length;
    for (size_t i = 0; i < run->nprobes; ++i) {
        bytes += strlen(run->probes[i].path) + sizeof(MemoProbe);
    }
    for (size_t i = 0; i < effects->count; ++i) {
        bytes += strlen(effects->items[i].path) + 2 + effects->items[i].length + sizeof(MemoEffect);
    }
    if (bytes > MEMO_BYTES_MAX / 4) {
        return;                     /* (a run too large to keep: it runs again) */
    }
    if (s->shell_memo == NULL) {
        s->shell_memo = xcalloc(1, sizeof *s->shell_memo);
    }
    ShellMemo *m = s->shell_memo;
    while (m->count > 0 && (m->count >= MEMO_ENTRIES_MAX || m->bytes + bytes > MEMO_BYTES_MAX)) {
        size_t oldest = 0;
        for (size_t i = 1; i < m->count; ++i) {
            if (m->entries[i].used < m->entries[oldest].used) {
                oldest = i;
            }
        }
        memo_drop(m, oldest);
    }
    m->entries = xgrow(m->entries, &m->capacity, m->count + 1, sizeof *m->entries, 16);
    MemoEntry *e = &m->entries[m->count];
    m->count += 1;
    memset(e, 0, sizeof *e);
    e->command = xstrdup(command);
    e->cwd = xstrdup(cwd);
    e->pipe = pipe;
    e->output = xmalloc(run->output_length + 1);
    if (run->output_length > 0) {
        memcpy(e->output, run->output, run->output_length);
    }
    e->output_length = run->output_length;
    e->probes = xcalloc(run->nprobes + 1, sizeof *e->probes);
    e->nprobes = run->nprobes;
    for (size_t i = 0; i < run->nprobes; ++i) {
        e->probes[i].kind = run->probes[i].kind;
        e->probes[i].path = xstrdup(run->probes[i].path);
        e->probes[i].sig = sigs[i];
    }
    e->effects = xcalloc(effects->count + 1, sizeof *e->effects);
    e->neffects = effects->count;
    for (size_t i = 0; i < effects->count; ++i) {
        const Effect *x = &effects->items[i];
        size_t length = strlen(x->path);
        e->effects[i].name = xmalloc(length + 2);
        e->effects[i].name[0] = (char)x->kind;
        memcpy(e->effects[i].name + 1, x->path, length + 1);
        e->effects[i].data = xmalloc(x->length + 1);
        if (x->length > 0) {
            memcpy(e->effects[i].data, x->data, x->length);
        }
        e->effects[i].length = x->length;
    }
    e->bytes = bytes;
    m->bytes += bytes;
    m->clock += 1;
    e->used = m->clock;
}

/* ---- \write18 ---- */

/* The log's line for the command, as pdfTeX writes it: "runsystem(COMMAND)..." and then `outcome`, in the log alone unless
 * \tracingonline is above zero. */
static void say_runsystem(TexState *s, const StrBuf *command, const char *outcome) {
    bool old_log_only = s->log_only;
    s->log_only = cell_get(s, CELL(REGION_INT, INT_TRACINGONLINE)) <= 0;
    print_nl(s, "runsystem(");
    print_text_codes(s, command->data, command->length);
    print_str(s, ")...");
    print_str(s, outcome);
    print_char(s, '.');
    print_nl(s, "");
    print_ln(s);
    s->log_only = old_log_only;
}

static char *current_directory(void) {
    size_t size = PATH_MAX;
    for (;;) {
        char *out = xmalloc(size);
        if (getcwd(out, size) != NULL) {
            return out;
        }
        free(out);
        if (errno != ERANGE || size > (size_t)1 << 20) {
            return NULL;
        }
        size *= 2;
    }
}

/* Gives the command's output (a pipe's) to the caller: a fresh copy, with a NUL after it. */
static void output_copy(const uint8_t *data, size_t length, uint8_t **output, size_t *output_length) {
    *output = xmalloc(length + 1);
    if (length > 0) {
        memcpy(*output, data, length);
    }
    (*output)[length] = 0;
    *output_length = length;
}

/* Runs `text` (a command without a NUL; freed here, also when the job ends here) as \write18 runs it, or as a pipe of pdfTeX's
 * (`pipe`: its standard output, the file the document reads, goes to *output and *output_length), in the sandbox; or takes the
 * effects (and output) of an earlier run of it that saw what this one would see. What it did to the working directory becomes virtual
 * files of the build. True when it was stopped (the build is interrupted: nothing it did counts, and *output is NULL). */
static bool shell_command(TexState *s, char *text, bool pipe, uint8_t **output, size_t *output_length) {
    *output = NULL;
    *output_length = 0;
    char *cwd = current_directory();
    if (cwd == NULL) {
        free(text);
        tex_fatal(s, "NuTeX cannot run a shell command: the working directory is unknown (%s)", strerror(errno));
    }
    MemoEntry *known = memo_find(s, text, cwd, pipe);
    if (known != NULL) {
        for (size_t i = 0; i < known->neffects; ++i) {
            (void)vfile_add(s, known->effects[i].name, known->effects[i].data, known->effects[i].length);
        }
        if (pipe) {
            output_copy(known->output, known->output_length, output, output_length);
        }
        rec_shell_reused(s);
        free(cwd);
        free(text);
        return false;
    }
    Places places = {NULL, 0, 0, cwd};
    places_collect(s, &places);
    Placement *placements = xcalloc(places.count + 1, sizeof *placements);
    for (size_t i = 0; i < places.count; ++i) {
        placements[i].path = places.items[i].path;
        placements[i].kind = places.items[i].kind;
        placements[i].data = places.items[i].data;
        placements[i].length = places.items[i].length;
    }
    ShellStop stop = {false, 0, false};
    stop.watch = rec_shell_watch(s, &stop.deadline_ms, &stop.input);
    ShellRun run;
    bool ok = shellrun(text, cwd, placements, places.count, &stop, pipe, &run);
    free(placements);
    if (run.interrupted) {
        shellrun_free(&run);
        places_free(&places);
        free(cwd);
        free(text);
        return true;
    }
    if (!ok) {
        char why[400];
        snprintf(why, sizeof why, "%s", run.error);
        shellrun_free(&run);
        places_free(&places);
        free(cwd);
        free(text);
        tex_fatal(s, "NuTeX cannot run a shell command: %s", why);
    }
    rec_shell_ran(s, run.ms);
    /* what it read, before what it did: the unit depends on the first */
    ProbeSig *sigs = xcalloc(run.nprobes + 1, sizeof *sigs);
    for (size_t i = 0; i < run.nprobes; ++i) {
        sigs[i] = probe_sig(s, cwd, run.probes[i].kind, run.probes[i].path);
    }
    if (run.untracked != NULL) {
        fprintf(stderr, "NuTeX: the shell command '%s' is run again at every pass: %s\n", text, run.untracked);
        long id = fpath_kind_id(s, "", FPATH_UNTRACKED);
        (void)cell_get(s, CELL(REGION_FILE, 2 * id));
    }
    Effects effects = {NULL, 0, 0};
    const char *why_path = NULL;
    const char *why = NULL;
    if (!effects_of(&places, &run, &effects, &why_path, &why)) {
        char message[480];
        snprintf(message, sizeof message, "a shell command that %s (%s)", why, why_path);
        for (size_t i = 0; i < effects.count; ++i) {
            free(effects.items[i].path);
        }
        free(effects.items);
        free(sigs);
        shellrun_free(&run);
        places_free(&places);
        free(cwd);
        free(text);
        tex_unsupported(s, "%s", message);
    }
    if (run.untracked == NULL) {
        memo_keep(s, text, cwd, pipe, &run, sigs, &effects);
    }
    free(sigs);
    for (size_t i = 0; i < effects.count; ++i) {
        const Effect *x = &effects.items[i];
        size_t length = strlen(x->path);
        char *name = xmalloc(length + 2);
        name[0] = (char)x->kind;
        memcpy(name + 1, x->path, length + 1);
        (void)vfile_add(s, name, x->data, x->length);
        free(name);
        free(x->path);
    }
    free(effects.items);
    if (pipe) {
        output_copy(run.output, run.output_length, output, output_length);
    }
    shellrun_free(&run);
    places_free(&places);
    free(cwd);
    free(text);
    return false;
}

bool shell_write(TexState *s, const TokList *expanded) {
    StrBuf *command = sb_new(s);
    StrBuf *outer = s->capture;
    s->capture = command;
    token_show(s, expanded);
    s->capture = outer;
    if (!s->shell_escape) {
        say_runsystem(s, command, "disabled");
        sb_free(s, command);
        return false;
    }
    if (command->length > 0 && memchr(command->data, 0, command->length) != NULL) {
        say_runsystem(s, command, "clobbered");
        sb_free(s, command);
        return false;
    }
    char *text = xmalloc(command->length + 1);
    if (command->length > 0) {
        memcpy(text, command->data, command->length);
    }
    text[command->length] = 0;
    uint8_t *output = NULL;
    size_t output_length = 0;
    bool stopped = shell_command(s, text, false, &output, &output_length);
    free(output);
    if (stopped) {
        sb_free(s, command);
        return true;
    }
    say_runsystem(s, command, "executed");
    sb_free(s, command);
    return false;
}

bool shell_pipe(TexState *s, char *command, uint8_t **data, size_t *length) {
    return shell_command(s, command, true, data, length);
}
