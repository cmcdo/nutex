/* The TeX tree index (roadmap 4.5): file name to path for the TeX tree.
 *
 * The tree is the one NuTeX fetches from TeX Live (texlive.c): its index is made from TeX Live's catalogue, so it lists every file
 * of TeX Live whether or not its package was fetched yet, and a file found is fetched (texlive_ensure) before its path is given
 * out. NUTEX_TEXMF (colon separated roots) names a tree on disk instead, for the tests and the oracles; it is walked, and nothing
 * is fetched. Under each root only SUB/ is indexed (tex/ for TeX's own files), ranked like pdfLaTeX's TEXINPUTS: tex/latex first,
 * then tex/generic, then everything else under tex/; tex/latex-dev is never searched. Of two files with one name and one rank, the
 * one under the root that comes first in the list is found. An index is made on the first lookup that needs it and cached
 * (the fetched tree's in its snapshot, from the catalogue's list of files, texlive_list; a walked one's under the cache directory). Files in the tree are assumed immutable while a
 * session lives: a fetch puts a file where the index said it is, with the bytes the catalogue's checksum fixed. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "texlive.h"

#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* An index is kept in a file and mapped, not read: the index of a full TeX Live tree has 80,000 TFM files and 35,000 under tex/, of
 * which the few dozen lookups of a document touch a few pages (roadmap 5.26). Its form ("nutex-index 4"):
 *
 *   a header line, "nutex-index 4 FINGERPRINT\n", then numbers of 4 bytes (little-endian): the counts of entries, blocks,
 *   directories and owners, and where the block table, the entries, the directory table, the owner table and the strings are and
 *   how long (from the end of the header line);
 *   the entries, sorted by file name, then rank, then root, then path, then owner (compare_entries), in blocks of INDEX_BLOCK: an
 *   entry is the length of the part of its name it shares with the entry before it in its block (0 for the first), the length and
 *   the bytes of the rest, its directory and its owner (1 more than the owner's number; 0 for none), each number in LEB128;
 *   the block table: where each block starts among the entries;
 *   the directory table: per directory, where its path (under ROOT/SUB, "" for SUB itself) is among the strings, and its root (its
 *   place in the list of roots) and rank (pdfLaTeX's TEXINPUTS order under tex/), 4 bytes each;
 *   the owner table: where each owner's name is among the strings (the package of TeX Live a file comes from, or "@NAME" for a
 *   file NuTeX makes, texlive.c; a walked tree has none);
 *   the strings, each ended by a NUL.
 *
 * A path is ROOT/SUB/DIRECTORY/NAME, the root being the one of that number in tree_roots(): nothing in an index names where the
 * tree is. A lookup is a binary search over the first names of the blocks, then a walk through the blocks from there. The bytes are
 * not trusted: every number is checked against the bounds of what it points into, and an index that is damaged or not sorted gives
 * wrong answers, not a crash. */
enum { INDEX_BLOCK = 16, INDEX_FIELDS = 11, INDEX_NAME_MAX = 4096 };
#define INDEX_VERSION "nutex-index 4"

struct TreeIndex {
    const uint8_t *data;        /* the index file (or the index just made), header line included */
    size_t length;              /* bytes of `data` */
    bool mapped;                /* `data` is a mapping of `length` bytes (file_unmap), else malloc'd (free) */
    /* the parts, checked to lie inside `data` when the index was opened */
    uint32_t nentries, nblocks, ndirs, nowners;
    const uint8_t *blocks;
    const uint8_t *entries;
    size_t entries_length;
    const uint8_t *dirs;
    const uint8_t *owners;
    const char *strings;
    size_t strings_length;
    char **roots;               /* the roots the paths are under, in the order of their numbers */
    size_t nroots;
    char *sub;
};

static uint32_t read_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u32(StrBuf *out, uint32_t value) {
    strbuf_append(out, (uint8_t)value);
    strbuf_append(out, (uint8_t)(value >> 8));
    strbuf_append(out, (uint8_t)(value >> 16));
    strbuf_append(out, (uint8_t)(value >> 24));
}

static void put_var(StrBuf *out, uint64_t value) {
    while (value >= 0x80) {
        strbuf_append(out, (uint8_t)(value | 0x80));
        value >>= 7;
    }
    strbuf_append(out, (uint8_t)value);
}

/* ---- making an index ---- */

/* A file of the tree being indexed. */
typedef struct {
    char *name;
    char *dir;                  /* its directory under ROOT/SUB ("" for SUB itself) */
    char *rest;                 /* DIRECTORY/NAME (NAME alone for SUB itself): what orders two files of one name, rank and root */
    const char *owner;          /* NULL for none; points into the owners being collected */
    int rank;
    int root;
    uint32_t dir_id;
    uint32_t owner_id;
} TreeEntry;

typedef struct {
    TreeEntry *entries;
    size_t count;
    size_t capacity;
    char **owners;              /* the owners, each once (sorted when the index is made) */
    size_t nowners;
    size_t owners_capacity;
} TreeFiles;

/* Adds the file `rest` (its path under ROOT/SUB) to `files`. */
static void add_file(TreeFiles *files, const char *rest, int rank, int root, const char *owner) {
    files->entries = xgrow(files->entries, &files->capacity, files->count + 1, sizeof *files->entries, 4096);
    TreeEntry *e = &files->entries[files->count];
    files->count += 1;
    memset(e, 0, sizeof *e);
    const char *slash = strrchr(rest, '/');
    if (slash == NULL) {
        e->name = xstrdup(rest);
        e->dir = xstrdup("");
    } else {
        e->name = xstrdup(slash + 1);
        size_t dir_length = (size_t)(slash - rest);
        e->dir = xmalloc(dir_length + 1);
        memcpy(e->dir, rest, dir_length);
        e->dir[dir_length] = 0;
    }
    e->rest = xstrdup(rest);
    e->rank = rank;
    e->root = root;
    e->owner = NULL;
    if (owner == NULL) {
        return;
    }
    /* (the files of a package come one after the other: the last owner is the one, but for the first file of each package) */
    if (files->nowners > 0 && strcmp(files->owners[files->nowners - 1], owner) == 0) {
        e->owner = files->owners[files->nowners - 1];
        return;
    }
    for (size_t i = 0; i < files->nowners; ++i) {
        if (strcmp(files->owners[i], owner) == 0) {
            e->owner = files->owners[i];
            return;
        }
    }
    files->owners = xgrow(files->owners, &files->owners_capacity, files->nowners + 1, sizeof *files->owners, 256);
    files->owners[files->nowners] = xstrdup(owner);
    e->owner = files->owners[files->nowners];
    files->nowners += 1;
}

static void tree_files_free(TreeFiles *files) {
    for (size_t i = 0; i < files->count; ++i) {
        free(files->entries[i].name);
        free(files->entries[i].dir);
        free(files->entries[i].rest);
    }
    free(files->entries);
    for (size_t i = 0; i < files->nowners; ++i) {
        free(files->owners[i]);
    }
    free(files->owners);
}

static int compare_entries(const void *a, const void *b) {
    const TreeEntry *x = a;
    const TreeEntry *y = b;
    int c = strcmp(x->name, y->name);
    if (c != 0) {
        return c;
    }
    if (x->rank != y->rank) {
        return x->rank - y->rank;
    }
    if (x->root != y->root) {
        return x->root - y->root;
    }
    c = strcmp(x->rest, y->rest);
    if (c != 0) {
        return c;
    }
    /* (a walked tree has no owners, the fetched one an owner for every file: one without comes first) */
    if (x->owner == NULL && y->owner == NULL) {
        return 0;
    }
    if (x->owner == NULL) {
        return -1;
    }
    if (y->owner == NULL) {
        return 1;
    }
    return strcmp(x->owner, y->owner);
}

/* Directories ordered by root, rank and path, to number them. */
static int compare_dirs(const void *a, const void *b) {
    const TreeEntry *const *x = a;
    const TreeEntry *const *y = b;
    if ((*x)->root != (*y)->root) {
        return (*x)->root - (*y)->root;
    }
    if ((*x)->rank != (*y)->rank) {
        return (*x)->rank - (*y)->rank;
    }
    return strcmp((*x)->dir, (*y)->dir);
}

static int compare_owner_names(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

/* Appends `text` and its NUL to the strings; where it starts. */
static uint32_t add_string(StrBuf *strings, const char *text) {
    uint32_t at = (uint32_t)strings->length;
    strbuf_append_text(strings, text);
    strbuf_append(strings, 0);
    return at;
}

/* The index of `files` in its file form, with the header line of `print`. */
static void index_encode(TreeFiles *files, const char *print, StrBuf *out) {
    memset(out, 0, sizeof *out);
    if (files->count > 0) {
        qsort(files->entries, files->count, sizeof *files->entries, compare_entries);
    }
    StrBuf strings = {0};
    /* the owners, sorted, numbered by their place */
    if (files->nowners > 0) {
        qsort(files->owners, files->nowners, sizeof *files->owners, compare_owner_names);
    }
    StrBuf owner_table = {0};
    for (size_t i = 0; i < files->nowners; ++i) {
        put_u32(&owner_table, add_string(&strings, files->owners[i]));
    }
    for (size_t i = 0; i < files->count; ++i) {
        TreeEntry *e = &files->entries[i];
        e->owner_id = 0;
        if (e->owner != NULL) {
            const char **found = bsearch(&e->owner, files->owners, files->nowners, sizeof *files->owners, compare_owner_names);
            e->owner_id = (uint32_t)(found - (const char **)files->owners) + 1;
        }
    }
    /* the directories, numbered in their order */
    TreeEntry **by_dir = xcalloc(files->count + 1, sizeof *by_dir);
    for (size_t i = 0; i < files->count; ++i) {
        by_dir[i] = &files->entries[i];
    }
    if (files->count > 0) {
        qsort(by_dir, files->count, sizeof *by_dir, compare_dirs);
    }
    StrBuf dir_table = {0};
    uint32_t ndirs = 0;
    for (size_t i = 0; i < files->count; ++i) {
        if (i == 0 || compare_dirs(&by_dir[i - 1], &by_dir[i]) != 0) {
            put_u32(&dir_table, add_string(&strings, by_dir[i]->dir));
            put_u32(&dir_table, (uint32_t)by_dir[i]->root | ((uint32_t)by_dir[i]->rank << 16));
            ndirs += 1;
        }
        by_dir[i]->dir_id = ndirs - 1;
    }
    free(by_dir);
    /* the entries, in blocks */
    StrBuf entry_area = {0};
    StrBuf block_table = {0};
    uint32_t nblocks = 0;
    for (size_t i = 0; i < files->count; ++i) {
        const TreeEntry *e = &files->entries[i];
        size_t shared = 0;
        if (i % INDEX_BLOCK == 0) {
            put_u32(&block_table, (uint32_t)entry_area.length);
            nblocks += 1;
        } else {
            const char *previous = files->entries[i - 1].name;
            while (previous[shared] != 0 && previous[shared] == e->name[shared]) {
                shared += 1;
            }
        }
        size_t length = strlen(e->name);
        put_var(&entry_area, shared);
        put_var(&entry_area, length - shared);
        strbuf_append_bytes(&entry_area, e->name + shared, length - shared);
        put_var(&entry_area, e->dir_id);
        put_var(&entry_area, e->owner_id);
    }
    strbuf_printf(out, "%s %s\n", INDEX_VERSION, print);
    uint32_t at = INDEX_FIELDS * 4;
    uint32_t blocks_at = at;
    at += (uint32_t)block_table.length;
    uint32_t entries_at = at;
    at += (uint32_t)entry_area.length;
    uint32_t dirs_at = at;
    at += (uint32_t)dir_table.length;
    uint32_t owners_at = at;
    at += (uint32_t)owner_table.length;
    uint32_t strings_at = at;
    put_u32(out, (uint32_t)files->count);
    put_u32(out, nblocks);
    put_u32(out, ndirs);
    put_u32(out, (uint32_t)files->nowners);
    put_u32(out, blocks_at);
    put_u32(out, entries_at);
    put_u32(out, (uint32_t)entry_area.length);
    put_u32(out, dirs_at);
    put_u32(out, owners_at);
    put_u32(out, strings_at);
    put_u32(out, (uint32_t)strings.length);
    strbuf_append_bytes(out, block_table.data, block_table.length);
    strbuf_append_bytes(out, entry_area.data, entry_area.length);
    strbuf_append_bytes(out, dir_table.data, dir_table.length);
    strbuf_append_bytes(out, owner_table.data, owner_table.length);
    strbuf_append_bytes(out, strings.data, strings.length);
    strbuf_free(&block_table);
    strbuf_free(&entry_area);
    strbuf_free(&dir_table);
    strbuf_free(&owner_table);
    strbuf_free(&strings);
}

static void walk(TreeFiles *files, const char *dir, size_t prefix_length, int rank, int root, bool top) {
    DIR *d = opendir(dir);
    if (d == NULL) {
        return;                         /* (a root without this directory adds nothing) */
    }
    for (;;) {
        struct dirent *ent = readdir(d);
        if (ent == NULL) {
            break;
        }
        if (ent->d_name[0] == '.') {
            continue;
        }
        size_t n = strlen(dir) + strlen(ent->d_name) + 2;
        char *path = xmalloc(n);
        snprintf(path, n, "%s/%s", dir, ent->d_name);
        struct stat st;
        if (stat(path, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                bool skipped = top && strcmp(ent->d_name, "latex-dev") == 0;
                if (!skipped) {
                    int r = rank;
                    if (top) {
                        if (strcmp(ent->d_name, "latex") == 0) {
                            r = 0;
                        } else if (strcmp(ent->d_name, "generic") == 0) {
                            r = 1;
                        } else {
                            r = 2;
                        }
                    }
                    walk(files, path, prefix_length, r, root, false);
                }
            } else {
                add_file(files, path + prefix_length, rank, root, NULL);
            }
        }
        free(path);
    }
    closedir(d);
}

static char *cache_path(const char *roots, const char *sub) {
    char *dir = nutex_cache_dir();
    if (dir == NULL) {
        return NULL;
    }
    uint32_t h = fnv1a32(FNV1A32_START, (const uint8_t *)roots, strlen(roots));
    if (strcmp(sub, "tex") != 0) {
        h = fnv1a32(h, (const uint8_t *)sub, strlen(sub));
    }
    size_t size = strlen(dir) + 64;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/tree-%08x.idx", dir, h);
    free(dir);
    return path;
}

/* A cheap fingerprint of the roots: the modification time of each root's tex directory. */
/* A file's time of last change in nanoseconds: a tree is changed and indexed within one second when a document is built
 * while packages are being installed. */
static long long change_time_ns(const struct stat *st) {
    return (long long)st->st_mtim.tv_sec * 1000000000LL + (long long)st->st_mtim.tv_nsec;
}

/* What an index of `sub` under the roots is valid for: per root, the time of the distribution's file list, the time of the
 * directory, and the number and the newest time of the directories in it. An index whose header has another text is made
 * again. (A file changed in place, deeper down, is not seen: files in the tree are replaced by a package manager, which
 * rewrites the file list.) */
static void fingerprint(const char *roots, const char *sub, char *out, size_t size) {
    out[0] = 0;
    char *copy = xstrdup(roots);
    for (char *root = strtok(copy, ":"); root; root = strtok(NULL, ":")) {
        char path[4096];
        struct stat st;
        /* the file list a TeX distribution rewrites whenever a package is installed, updated or removed */
        long long list_time = -1;
        snprintf(path, sizeof path, "%s/ls-R", root);
        if (stat(path, &st) == 0) {
            list_time = change_time_ns(&st);
        }
        /* the directory itself, and the directories in it: a new package is a new directory one or two levels down
         * (tex/latex/NAME), which changes the time of tex/latex and not of tex */
        long long top_time = -1;
        long long newest_child_time = -1;
        long children = 0;
        snprintf(path, sizeof path, "%s/%s", root, sub);
        if (stat(path, &st) == 0) {
            top_time = change_time_ns(&st);
        }
        DIR *d = opendir(path);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d))) {
                if (ent->d_name[0] == '.') {
                    continue;
                }
                char child[4096];
                int written = snprintf(child, sizeof child, "%s/%s", path, ent->d_name);
                if (written < 0 || (size_t)written >= sizeof child) {
                    continue;
                }
                if (stat(child, &st) != 0 || !S_ISDIR(st.st_mode)) {
                    continue;
                }
                children += 1;
                if (change_time_ns(&st) > newest_child_time) {
                    newest_child_time = change_time_ns(&st);
                }
            }
            closedir(d);
        }
        char piece[128];
        snprintf(piece, sizeof piece, "%lld,%lld,%ld,%lld;", list_time, top_time, children, newest_child_time);
        if (strlen(out) + strlen(piece) < size) {
            strcat(out, piece);
        }
    }
    free(copy);
}

/* ---- reading an index ---- */

/* Opens the index in `data` (taken: mapped when `mapped`, else malloc'd) when its header line is that of `print` and its parts lie
 * inside it; false (and `data` released) otherwise. */
static bool index_open(TreeIndex *t, const uint8_t *data, size_t length, bool mapped, const char *print) {
    memset(t, 0, sizeof *t);
    t->data = data;
    t->length = length;
    t->mapped = mapped;
    char header[512];
    snprintf(header, sizeof header, "%s %s\n", INDEX_VERSION, print);
    size_t header_length = strlen(header);
    bool ok = length >= header_length + INDEX_FIELDS * 4 && memcmp(data, header, header_length) == 0;
    if (ok) {
        const uint8_t *base = data + header_length;
        uint64_t available = length - header_length;
        uint32_t field[INDEX_FIELDS];
        for (int i = 0; i < INDEX_FIELDS; ++i) {
            field[i] = read_u32(base + 4 * i);
        }
        t->nentries = field[0];
        t->nblocks = field[1];
        t->ndirs = field[2];
        t->nowners = field[3];
        uint64_t blocks_at = field[4];
        uint64_t entries_at = field[5];
        uint64_t entries_length = field[6];
        uint64_t dirs_at = field[7];
        uint64_t owners_at = field[8];
        uint64_t strings_at = field[9];
        uint64_t strings_length = field[10];
        ok = blocks_at + 4 * (uint64_t)t->nblocks <= available && entries_at + entries_length <= available &&
             dirs_at + 8 * (uint64_t)t->ndirs <= available && owners_at + 4 * (uint64_t)t->nowners <= available &&
             strings_at + strings_length <= available && (uint64_t)t->nblocks * INDEX_BLOCK >= t->nentries;
        if (ok) {
            t->blocks = base + blocks_at;
            t->entries = base + entries_at;
            t->entries_length = (size_t)entries_length;
            t->dirs = base + dirs_at;
            t->owners = base + owners_at;
            t->strings = (const char *)(base + strings_at);
            t->strings_length = (size_t)strings_length;
        }
    }
    if (!ok) {
        if (mapped) {
            file_unmap((uint8_t *)data, length);
        } else {
            free((void *)data);
        }
        memset(t, 0, sizeof *t);
    }
    return ok;
}

/* A string of the index at `at`: NULL when it does not end inside the strings. */
static const char *index_string(const TreeIndex *t, uint32_t at) {
    if (at >= t->strings_length) {
        return NULL;
    }
    if (memchr(t->strings + at, 0, t->strings_length - at) == NULL) {
        return NULL;
    }
    return t->strings + at;
}

/* Reading entries one after the other: `at` in the entry area, the name of the last entry read. */
typedef struct {
    const TreeIndex *t;
    size_t at;
    size_t end;                 /* the end of the block being read */
    char name[INDEX_NAME_MAX];
    size_t name_length;
    uint32_t dir;
    uint32_t owner;             /* 0 for none, else the owner's number + 1 */
    bool bad;
} EntryReader;

static uint64_t read_var(EntryReader *r) {
    uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (r->at >= r->end) {
            r->bad = true;
            return 0;
        }
        uint8_t byte = r->t->entries[r->at];
        r->at += 1;
        value |= (uint64_t)(byte & 0x7f) << shift;
        if ((byte & 0x80) == 0) {
            return value;
        }
    }
    r->bad = true;
    return 0;
}

/* The bounds of block `b` in the entry area: false when the block table says nonsense. */
static bool block_bounds(const TreeIndex *t, uint32_t b, size_t *start, size_t *end) {
    *start = read_u32(t->blocks + 4 * (size_t)b);
    *end = t->entries_length;
    if (b + 1 < t->nblocks) {
        *end = read_u32(t->blocks + 4 * ((size_t)b + 1));
    }
    return *start <= *end && *end <= t->entries_length;
}

/* Reads the next entry of the block being read into r; false at the end of the block or on bytes that are not an entry. */
static bool read_entry(EntryReader *r, bool first) {
    if (r->at >= r->end || r->bad) {
        return false;
    }
    uint64_t shared = read_var(r);
    uint64_t rest = read_var(r);
    if (r->bad || (first && shared != 0) || shared > r->name_length || rest > INDEX_NAME_MAX - 1 - shared || rest > r->end - r->at) {
        r->bad = true;
        return false;
    }
    memcpy(r->name + shared, r->t->entries + r->at, (size_t)rest);
    r->at += (size_t)rest;
    r->name_length = (size_t)(shared + rest);
    r->name[r->name_length] = 0;
    uint64_t dir = read_var(r);
    uint64_t owner = read_var(r);
    if (r->bad || dir >= r->t->ndirs || owner > r->t->nowners) {
        r->bad = true;
        return false;
    }
    r->dir = (uint32_t)dir;
    r->owner = (uint32_t)owner;
    return true;
}

/* Starts reading block b. */
static bool start_block(EntryReader *r, uint32_t b) {
    size_t start = 0;
    size_t end = 0;
    if (!block_bounds(r->t, b, &start, &end)) {
        return false;
    }
    r->at = start;
    r->end = end;
    r->name_length = 0;
    return true;
}

/* strcmp's order of the first name of block b against `base`; *bad when the block cannot be read. */
static int compare_block(const TreeIndex *t, uint32_t b, const char *base, bool *bad) {
    EntryReader r;
    memset(&r, 0, sizeof r);
    r.t = t;
    if (!start_block(&r, b) || !read_entry(&r, true)) {
        *bad = true;
        return 0;
    }
    return strcmp(r.name, base);
}

/* The directory `d` of the index: its path under ROOT/SUB and its root's path. False when the index says nonsense. */
static bool index_dir(const TreeIndex *t, uint32_t d, const char **dir, const char **root) {
    const uint8_t *record = t->dirs + 8 * (size_t)d;
    *dir = index_string(t, read_u32(record));
    uint32_t root_number = read_u32(record + 4) & 0xffff;
    if (*dir == NULL || root_number >= t->nroots) {
        return false;
    }
    *root = t->roots[root_number];
    return true;
}

/* Finds `name` (a bare file name or a relative path) in the index: true with its path and owner (new strings; the owner NULL when the
 * entry has none), false when it is not there. */
static bool tree_lookup(const TreeIndex *t, const char *name, char **path_out, char **owner_out) {
    *path_out = NULL;
    *owner_out = NULL;
    const char *slash = strrchr(name, '/');
    const char *base = name;
    if (slash != NULL) {
        base = slash + 1;
    }
    size_t name_length = strlen(name);
    if (t->nblocks == 0 || strlen(base) >= INDEX_NAME_MAX) {
        return false;
    }
    /* the last block whose first name is below `base` (or the first block): the entries named `base` start in it or after it */
    uint32_t lo = 0;
    uint32_t hi = t->nblocks;
    while (hi - lo > 1) {
        uint32_t middle = lo + (hi - lo) / 2;
        bool bad = false;
        int c = compare_block(t, middle, base, &bad);
        if (bad) {
            return false;
        }
        if (c < 0) {
            lo = middle;
        } else {
            hi = middle;
        }
    }
    EntryReader r;
    memset(&r, 0, sizeof r);
    r.t = t;
    for (uint32_t b = lo; b < t->nblocks; ++b) {
        if (!start_block(&r, b)) {
            return false;
        }
        bool first = true;
        while (read_entry(&r, first)) {
            first = false;
            int c = strcmp(r.name, base);
            if (c < 0) {
                continue;
            }
            if (c > 0) {
                return false;
            }
            const char *dir = NULL;
            const char *root = NULL;
            if (!index_dir(t, r.dir, &dir, &root)) {
                return false;
            }
            StrBuf path = {0};
            strbuf_printf(&path, "%s/%s/", root, t->sub);
            if (dir[0] != 0) {
                strbuf_printf(&path, "%s/", dir);
            }
            strbuf_append_text(&path, r.name);
            if (slash != NULL) {
                /* a relative path matches a path that ends with "/" followed by it */
                size_t length = path.length;
                bool matches = length >= name_length + 1 && memcmp(path.data + length - name_length, name, name_length) == 0 &&
                               path.data[length - name_length - 1] == '/';
                if (!matches) {
                    strbuf_free(&path);
                    continue;
                }
            }
            if (r.owner > 0) {
                const char *owner = index_string(t, read_u32(t->owners + 4 * ((size_t)r.owner - 1)));
                if (owner == NULL) {
                    strbuf_free(&path);
                    return false;
                }
                *owner_out = xstrdup(owner);
            }
            strbuf_append(&path, 0);
            *path_out = (char *)path.data;
            return true;
        }
        if (r.bad) {
            return false;
        }
    }
    return false;
}

/* Maps the cached index `file` when it is one of `print`; false (and nothing kept) otherwise. */
static bool load_cache(TreeIndex *t, const char *file, const char *print) {
    uint8_t *map = NULL;
    size_t length = 0;
    if (!file_map_readonly(file, &map, &length)) {
        return false;                   /* no cache yet, or one that cannot be read: the index is made */
    }
    return index_open(t, map, length, true, print);
}

/* Writes the index to a file of its own and renames that over `file`, so that a process that has the old index mapped keeps
 * reading the old bytes and one that opens it sees a whole file. A cache that cannot be written is not an error: the index just
 * made serves this run, and the next run makes it again. */
static void save_cache(const StrBuf *index, const char *file) {
    char *dir = xstrdup(file);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        for (char *p = dir + 1; *p; ++p) {
            if (*p == '/') {
                *p = 0;
                mkdir(dir, 0777);       /* (a directory that cannot be made shows as a failed write below) */
                *p = '/';
            }
        }
        mkdir(dir, 0777);
    }
    free(dir);
    char why[1024];
    if (!file_write_atomic(file, index->data, index->length, why, sizeof why)) {
        return;                         /* (not an error, as above: no partial file is left behind) */
    }
}

/* NUTEX_TEXMF, when it names a tree to walk instead of the fetched one. */
static const char *walked_roots(void) {
    const char *roots = getenv("NUTEX_TEXMF");
    if (roots != NULL && roots[0] != 0) {
        return roots;
    }
    return NULL;
}

bool tree_prepare(char *why, size_t why_size) {
    if (walked_roots() != NULL) {
        return true;
    }
    return texlive_prepare(why, why_size);
}

/* The roots of the TeX tree: NUTEX_TEXMF, or those of the fetched tree (its generated files first, as TEXMFSYSVAR comes before
 * TEXMFDIST in the search path of TeX Live's pdfTeX). With NUTEX_TEXMF, the directory of files made on the machine (the font maps
 * that updmap writes: some distributions keep pdftex.map only there) is expected first in the same way; a root that does not
 * exist adds nothing. */
const char *tree_roots(void) {
    const char *roots = walked_roots();
    if (roots != NULL) {
        return roots;
    }
    roots = texlive_roots();
    if (roots == NULL) {
        fputs("NuTeX: internal error: the TeX tree was used before tree_prepare\n", stderr);
        abort();
    }
    return roots;
}

/* The fetched tree's files under `sub`, as texlive_list gives them. */
static void visit_fetched(void *context, int root, int rank, const char *rest, const char *owner) {
    add_file(context, rest, rank, root, owner);
}

/* Makes the index of `sub` into *index: the fetched tree's from its catalogue, or a walk of NUTEX_TEXMF's roots. False with the
 * reason (the fetched tree only). */
static bool index_make(const char *roots, bool walked, const char *sub, const char *print, StrBuf *index, char *why, size_t why_size) {
    TreeFiles files;
    memset(&files, 0, sizeof files);
    if (walked) {
        char *copy = xstrdup(roots);
        int root_index = 0;
        char *saved = NULL;
        for (char *root = strtok_r(copy, ":", &saved); root != NULL; root = strtok_r(NULL, ":", &saved)) {
            size_t size = strlen(root) + strlen(sub) + 2;
            char *path = xmalloc(size);
            snprintf(path, size, "%s/%s", root, sub);
            walk(&files, path, strlen(path) + 1, 2, root_index, strcmp(sub, "tex") == 0);
            free(path);
            root_index += 1;
        }
        free(copy);
    } else if (!texlive_list(sub, visit_fetched, &files, why, why_size)) {
        tree_files_free(&files);
        return false;
    }
    index_encode(&files, print, index);
    tree_files_free(&files);
    return true;
}

/* The index of `sub`: the cached one when it is still valid, else one made now (and cached). NULL with the reason (the fetched tree
 * only). */
static TreeIndex *tree_build(const char *sub, char *why, size_t why_size) {
    const char *roots = walked_roots();
    bool walked = roots != NULL;
    char print[256];
    char *cache = NULL;
    if (walked) {
        fingerprint(roots, sub, print, sizeof print);
        cache = cache_path(roots, sub);
    } else {
        roots = tree_roots();
        snprintf(print, sizeof print, "texlive-%s", texlive_snapshot_id());
        cache = texlive_index_path(sub);
    }
    TreeIndex *t = xcalloc(1, sizeof *t);
    bool loaded = cache != NULL && load_cache(t, cache, print);
    if (!loaded) {
        StrBuf index = {0};
        if (!index_make(roots, walked, sub, print, &index, why, why_size)) {
            free(cache);
            free(t);
            return NULL;
        }
        if (cache != NULL) {
            save_cache(&index, cache);
        }
        if (!index_open(t, index.data, index.length, false, print)) {
            snprintf(why, why_size, "the index of %s just made cannot be read (internal error)", sub);
            free(cache);
            free(t);
            return NULL;
        }
    }
    free(cache);
    t->sub = xstrdup(sub);
    char *copy = xstrdup(roots);
    size_t capacity = 0;
    char *saved = NULL;
    for (char *root = strtok_r(copy, ":", &saved); root != NULL; root = strtok_r(NULL, ":", &saved)) {
        t->roots = xgrow(t->roots, &capacity, t->nroots + 1, sizeof *t->roots, 4);
        t->roots[t->nroots] = xstrdup(root);
        t->nroots += 1;
    }
    free(copy);
    return t;
}

void tree_free(TreeIndex *t) {
    if (t == NULL) {
        return;
    }
    if (t->mapped) {
        file_unmap((uint8_t *)t->data, t->length);
    } else {
        free((void *)t->data);
    }
    for (size_t i = 0; i < t->nroots; ++i) {
        free(t->roots[i]);
    }
    free(t->roots);
    free(t->sub);
    free(t);
}

TreeResult tree_probe(TreeIndex **cache, const char *sub, const char *name, char *why, size_t why_size) {
    if (*cache == NULL) {
        *cache = tree_build(sub, why, why_size);
        if (*cache == NULL) {
            return TREE_FAILED;
        }
    }
    char *path = NULL;
    char *owner = NULL;
    bool found = tree_lookup(*cache, name, &path, &owner);
    free(path);
    free(owner);
    if (found) {
        return TREE_FOUND;
    }
    return TREE_ABSENT;
}

TreeResult tree_get(TreeIndex **cache, const char *sub, const char *name, char **path_out, char *why, size_t why_size) {
    *path_out = NULL;
    if (*cache == NULL) {
        *cache = tree_build(sub, why, why_size);
        if (*cache == NULL) {
            return TREE_FAILED;
        }
    }
    char *path = NULL;
    char *owner = NULL;
    if (!tree_lookup(*cache, name, &path, &owner)) {
        return TREE_ABSENT;
    }
    if (owner != NULL) {
        bool present = texlive_ensure(owner, path, why, why_size);
        free(owner);
        if (!present) {
            free(path);
            return TREE_FAILED;
        }
    }
    *path_out = path;
    return TREE_FOUND;
}

char *tree_find_in(TexState *s, TreeIndex **cache, const char *sub, const char *name) {
    char *path = NULL;
    char why[1024];
    TreeResult result = tree_get(cache, sub, name, &path, why, sizeof why);
    switch (result) {
    case TREE_FOUND:
        return path;
    case TREE_ABSENT:
        return NULL;
    case TREE_FAILED:
        tex_fetch_failed(s, why);
        return NULL;
    }
    return NULL;
}


void tree_font_map(TexState *s, const char *font) {
    if (walked_roots() != NULL) {
        return;                         /* (a tree on disk has its pdftex.map made already) */
    }
    char why[1024];
    if (s->tfm_tree == NULL) {
        s->tfm_tree = tree_build("fonts/tfm", why, sizeof why);
        if (s->tfm_tree == NULL) {
            tex_fetch_failed(s, why);
            return;
        }
    }
    char tfm[512];
    snprintf(tfm, sizeof tfm, "%s.tfm", font);
    char *path = NULL;
    char *owner = NULL;
    bool found = tree_lookup(s->tfm_tree, tfm, &path, &owner);
    free(path);
    if (!found) {
        owner = NULL;
    }
    bool ok = texlive_font_map(font, owner, why, sizeof why);
    free(owner);
    if (!ok) {
        tex_fetch_failed(s, why);
    }
}

bool tree_prefetch_format(const char *format, char *why, size_t why_size) {
    if (walked_roots() != NULL) {
        return true;                    /* (a tree on disk has every file already) */
    }
    return texlive_prefetch_format(format, why, why_size);
}

void tree_record_format(const char *format) {
    if (walked_roots() != NULL) {
        return;
    }
    texlive_record_format(format);
}

unsigned long tree_generation(void) {
    if (walked_roots() != NULL) {
        return 0;
    }
    return texlive_generation();
}
