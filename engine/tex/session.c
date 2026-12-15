/* Saved sessions (docs/tex-core-roadmap.md 5.44): the session a kept build leaves is written to the cache directory, and a new
 * process that builds the same document with the same engine, tree, format and options starts from it, so that its first build
 * is a warm one.
 *
 * What is saved is what the session holds between builds: the interpreter state (every cell and its level, the save stack, the
 * transcript, the tables of names, token lists and boxes, glue, file contents, virtual files, fonts, hyphenation and identity
 * nodes, the shipped items) and the recorder's timeline (the units, their pieces and bodies, frames and box records, the committed
 * source, the line marks). Derived data (hash slots, tries, PDF caches, font glyph nodes, the tree indexes) is not saved: it is made
 * again on use, as after a format is loaded. The tables a format brings (names, glue, fonts, blobs, hyphenation patterns) are
 * append-only: the session holds what was added after the format and is loaded over the same format.
 *
 * A session file is input from outside: it is used only when its identity, compared in full, is the identity of this run (the
 * engine build, the TeX roots, the header of the format with its manifest, the directory, the input and output names, the options
 * and the settings that change the transcript), when its checksum holds, and when every count, index and reference in it checks
 * out (indices into the tables, token-list holder counts, cells within their regions, each list of the kind its holder needs: tokens
 * or values, 5.52). Anything else is a cold build. A loaded
 * session marks the files on disk as not the kept build's, so its first build writes them all.
 *
 * Layout: SESSION_MAGIC, the version (4 bytes), the payload length, its checksum and the far section's length (8 bytes each, little
 * endian), then the payload: integers as LEB128 (signed ones zigzag), byte strings as a length and the bytes; then the far section
 * (5.87): the records of the far items' operations, as the far store keeps them (store.h). The loader does not read the far section:
 * it keeps the file open as a part of the far store, and a record is read and checked when a build needs it. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE         /* (MAP_POPULATE) */
#include "record_int.h"
#include "codec.h"
#include "font.h"
#include "otfont.h"
#include "pdfout.h"
#include "solo.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define SESSION_MAGIC "NUSESS\r\n"
/* Version 14 (5.87): far items, their records in a far section after the payload, whose length the header gives after the checksum. */
/* Version 17 (5.91): the columns of a box's characters after its pairs, and the glyph codes of a page after its rectangles. Version
 * 18: a box record's columns of the control sequence it began and ended under, and its token levels' columns. Version 19: the
 * magic changed with the program's name, so that no older session is read. */
/* Version 24: the pseudo cell PS_SHIPCARRY, and five more integer parameters (\pdfforcepagebox, \pdfomitinfodict, ...). Version 25:
 * the font cache entries carry the \pdffontattr attributes and all_glyphs, fonts their vf1 and vf_local. */
/* Version 26: pdfTeX's object numbers (PS_OBJSTM_OBJS and the cells of pdfext.c, "object numbers"), forms that wait to be
 * shipped, the files of PDF images (PS_PDFDOC_BASE). Version 28: the named objects of xdvipdfmx (PS_DVNAMED_BASE). Version 30: the
 * history's five levels (tex.h: an undefined control sequence and any other error apart). Version 32 (5.94): a closer may end on a
 * loop stack over a file level of its frame (Unit.closer with loop_end, its loop_keep the levels of the frame it kept). */
enum { SESSION_VERSION = 32, SESSION_HEADER_BYTES = 8 + 4 + 8 + 8 + 8 };
/* The payload is a table and five sections, each decoded on its own (the pools and the bodies by threads of their own, 5.47): */
enum { SEC_MAIN, SEC_TOKS, SEC_NODES, SEC_ITEMS, SEC_BODIES, SEC_COUNT };
/* the counts the sections of the pools and the bodies are checked against, which the main section gives too (and must give alike) */
enum { SHARED_NAMES, SHARED_LINE_IDS, SHARED_FONTS, SHARED_GLUE, SHARED_COUNT };
/* the table: for each section its offset in the payload, its length and its checksum, then the shared counts, 8 bytes each */
enum { SESSION_TABLE_BYTES = SEC_COUNT * 24 + SHARED_COUNT * 8 };
/* The cache keeps at most this many sessions and bytes of sessions; one not used for SESSION_MAX_AGE_S is removed. */
enum { SESSION_CACHE_FILES = 64 };
#define SESSION_CACHE_BYTES ((uint64_t)1 << 30)
#define SESSION_MAX_AGE_S (14L * 24 * 3600)
/* A run waits at most this long for a process still writing its session (then it reads what is there: an older session, or none). */
enum { SESSION_LOCK_WAIT_MS = 10000 };

/* ---- bytes (codec.h) ---- */

/* Eight bytes of the payload as a little-endian integer, in one load where the machine is little-endian. */
static ALWAYS_INLINE uint64_t load_u64le(const uint8_t *at) {
    uint64_t v = 0;
    memcpy(&v, at, sizeof v);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap64(v);
#endif
    return v;
}

/* The checksum of the payload: it finds a file that was cut short or damaged on disk. It never decides that a session fits: the
 * identity does, compared in full. Four independent lanes of 8 bytes, so that the multiplications overlap. */
static uint64_t checksum(const uint8_t *d, size_t n) {
    uint64_t lane[4] = {0x9E3779B97F4A7C15ull ^ (uint64_t)n, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
    size_t i = 0;
    while (i + 32 <= n) {
        for (int k = 0; k < 4; ++k) {
            uint64_t x = load_u64le(d + i + 8 * (size_t)k);
            lane[k] = (lane[k] ^ x) * 0xff51afd7ed558ccdull;
            lane[k] ^= lane[k] >> 29;
        }
        i += 32;
    }
    uint64_t tail = 0xcbf29ce484222325ull;
    while (i < n) {
        tail = (tail ^ d[i]) * 0x100000001b3ull;
        i += 1;
    }
    uint64_t h = tail;
    for (int k = 0; k < 4; ++k) {
        h = (h ^ lane[k]) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 31;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

/* ---- pointer pools ----
 *
 * Objects that several holders share (token lists, nodes and node lists, shipped items, bodies, frames, box records) are written
 * once each and referred to by their place in a pool; a reference is the place plus one, 0 for none. */

typedef struct {
    const void **keys;
    uint32_t *ids;
    size_t cap, count;
    void **items;
    uint8_t *kinds;              /* the object pool: OBJ_NODE or OBJ_LIST per item */
    size_t n, itemcap;
} Pool;

enum { OBJ_NODE = 0, OBJ_LIST = 1 };
/* The fields of a node in the node pool: a bit for each that is not zero, and only those follow (in this order). */
enum {
    NF_SUBTYPE, NF_GLUE_SIGN, NF_GLUE_ORDER, NF_FONT, NF_CHR, NF_WIDTH, NF_HEIGHT, NF_DEPTH, NF_SHIFT, NF_A, NF_B, NF_GLUE_SET,
    NF_LIST, NF_LIST2, NF_LEADER, NF_TOKS, NF_TEXT, NF_SYNC, NF_COUNT
};
/* The fields of an operation of a shipped item: its kind, then a bit for each field that differs from the operation before (the font
 * and the position) or is not zero (the others), and only those follow; the font and the position as the difference. */
enum { OF_MODE, OF_CODE, OF_FONT, OF_X, OF_Y, OF_W, OF_H, OF_D, OF_M, OF_OFF, OF_LEN, OF_COUNT };

static size_t ptr_slot(const void *p, size_t cap) {
    return (size_t)ptr_mix(p) & (cap - 1);
}

static bool pool_find(const Pool *pool, const void *p, uint32_t *id) {
    if (pool->count == 0) {
        return false;
    }
    size_t i = ptr_slot(p, pool->cap);
    while (pool->keys[i] != NULL) {
        if (pool->keys[i] == p) {
            *id = pool->ids[i];
            return true;
        }
        i = (i + 1) & (pool->cap - 1);
    }
    return false;
}

static void pool_rehash(Pool *pool, size_t cap) {
    const void **old_keys = pool->keys;
    uint32_t *old_ids = pool->ids;
    size_t old_cap = pool->cap;
    pool->keys = xcalloc(cap, sizeof *pool->keys);
    pool->ids = xcalloc(cap, sizeof *pool->ids);
    pool->cap = cap;
    for (size_t k = 0; k < old_cap; ++k) {
        if (old_keys[k] == NULL) {
            continue;
        }
        size_t i = ptr_slot(old_keys[k], cap);
        while (pool->keys[i] != NULL) {
            i = (i + 1) & (cap - 1);
        }
        pool->keys[i] = old_keys[k];
        pool->ids[i] = old_ids[k];
    }
    free(old_keys);
    free(old_ids);
}

/* Adds p (not NULL, not in the pool yet) as the next item. */
static uint32_t pool_add(Pool *pool, void *p, uint8_t kind) {
    if ((pool->count + 1) * 2 > pool->cap) {
        size_t cap = 1024;
        if (pool->cap > 0) {
            cap = pool->cap * 2;
        }
        pool_rehash(pool, cap);
    }
    uint32_t id = (uint32_t)pool->n;
    size_t i = ptr_slot(p, pool->cap);
    while (pool->keys[i] != NULL) {
        i = (i + 1) & (pool->cap - 1);
    }
    pool->keys[i] = p;
    pool->ids[i] = id;
    pool->count += 1;
    if (pool->n == pool->itemcap) {
        size_t cap = 256;
        if (pool->itemcap > 0) {
            cap = pool->itemcap * 2;
        }
        pool->items = xrealloc(pool->items, cap * sizeof *pool->items);
        pool->kinds = xrealloc(pool->kinds, cap * sizeof *pool->kinds);
        pool->itemcap = cap;
    }
    pool->items[pool->n] = p;
    pool->kinds[pool->n] = kind;
    pool->n += 1;
    return id;
}

static void pool_free(Pool *pool) {
    free(pool->keys);
    free(pool->ids);
    free(pool->items);
    free(pool->kinds);
    memset(pool, 0, sizeof *pool);
}

/* The reference to p in a pool it was collected into: its place plus one, 0 for NULL. */
static uint64_t pool_ref(const Pool *pool, const void *p) {
    if (p == NULL) {
        return 0;
    }
    uint32_t id = 0;
    if (!pool_find(pool, p, &id)) {
        fputs("NuTeX: internal error: an object of the session was not collected\n", stderr);
        abort();
    }
    return (uint64_t)id + 1;
}

/* ---- identity ---- */

/* Everything a session depends on besides the files it read (whose contents it holds and compares at its first build): the engine
 * build and the deflate it is linked with, the TeX roots, the format (its header: the build that made it and the manifest of what it read, with its length), where the
 * process runs, the names it was given, the switches that change what a build does, and the settings that change the transcript.
 * Two runs with equal identities and equal files give equal builds. */
static void identity_bytes(const Rec *R, W *w) {
    w_opt_str(w, "NuTeX session");
    w_opt_str(w, R->cfg.build_id);
    w_opt_str(w, tree_roots());
    if (R->cfg.fmt_data != NULL) {
        w_var(w, 1);
        w_var(w, R->cfg.fmt_len);
        w_blob(w, R->cfg.fmt_data, R->cfg.fmt_payload);
    } else {
        w_var(w, 0);
    }
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof cwd) != NULL) {
        w_opt_str(w, cwd);
    } else {
        w_opt_str(w, NULL);
    }
    w_opt_str(w, R->input);
    w_opt_str(w, R->jobname);
    w_opt_str(w, R->output_dir);
    w_opt_str(w, R->log_path);
    w_opt_str(w, R->cfg.pdf_path);
    w_byte(w, (uint8_t)((int)R->cfg.etex + 2 * (int)R->cfg.unicode));
    w_byte(w, R->cfg.draft);
    /* with --shell-escape, the environment the commands run in: they may read any of it */
    w_byte(w, R->cfg.shell_escape);
    if (R->cfg.shell_escape) {
        size_t count = 0;
        while (environ[count] != NULL) {
            count += 1;
        }
        w_var(w, count);
        for (size_t i = 0; i < count; ++i) {
            w_opt_str(w, environ[i]);
        }
    }
    w_var(w, (uint64_t)env_width("max_print_line", 79));
    w_var(w, (uint64_t)env_width("error_line", 79));
    w_var(w, (uint64_t)env_width("half_error_line", 50));
    w_opt_str(w, getenv("SOURCE_DATE_EPOCH"));
    /* the deflate the writer's caches were made with: the page, font and image caches and the stream memo hold deflated bytes, and
     * the zlib under the same engine build can be replaced (a shared library) */
    char encoder[160];
    pdf_stream_memo_encoder(encoder, sizeof encoder);
    w_opt_str(w, encoder);
}

/* ---- the files the document's builds wrote ----
 * The files a build left beside its PDF (\openout ..., and those it kept because its passes read them: R->written) are those the next
 * build removes when it neither writes nor reads them again (rec_build.c, write_outputs), so that the directory is what a cold run
 * leaves. They outlive the process in outputs-<hash>.txt in the cache directory,
 * whose identity is the document's names alone (where the process runs, the input, the job name, the output directory, the
 * transcript and the PDF), not the format, the document's kind or the engine build that the session's identity holds: a process that
 * starts after an edit changed the document's kind (its magic comment), and so finds no session, still knows which files on disk are
 * the document's. The file is written whenever the list changes (session_outputs_record) and read when a process starts
 * (session_outputs_adopt), where each name is checked: a path in the output directory (or the current one), relative, with no `.`,
 * `..` or empty part. A file that does not check out is not used at all: NuTeX never removes a file that it did not write. */

#define OUTPUTS_HEADER "NuTeX outputs 1\n"
enum { OUTPUTS_MAX_FILES = 65536, OUTPUTS_CACHE_FILES = 1024 };
#define OUTPUTS_MAX_BYTES ((off_t)16 << 20)
#define OUTPUTS_CACHE_BYTES ((uint64_t)64 << 20)

/* A list of the document's in the cache directory: PREFIX<hash>.txt, the hash of `label` and the document's names. NULL when
 * sessions are off. */
static char *document_list_path(const Rec *R, const char *label, const char *prefix) {
    if (R->cfg.session_dir == NULL) {
        return NULL;
    }
    W id = {0};
    w_opt_str(&id, label);
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof cwd) != NULL) {
        w_opt_str(&id, cwd);
    } else {
        w_opt_str(&id, NULL);
    }
    w_opt_str(&id, R->input);
    w_opt_str(&id, R->jobname);
    w_opt_str(&id, R->output_dir);
    w_opt_str(&id, R->log_path);
    w_opt_str(&id, R->cfg.pdf_path);
    uint64_t key = fnv1a64(FNV1A64_START, id.d, id.n);
    free(id.d);
    size_t size = strlen(R->cfg.session_dir) + strlen(prefix) + 64;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/%s%016llx.txt", R->cfg.session_dir, prefix, (unsigned long long)key);
    return path;
}

static char *outputs_path(const Rec *R) {
    return document_list_path(R, "NuTeX outputs", "outputs-");
}

char *session_pages_list_path(const Rec *R) {
    return document_list_path(R, "NuTeX page files", "pages-");
}

/* Whether `path` names a file this document's builds can have written: the output directory's name and a slash (when there is
 * one), then a relative name whose parts are neither empty nor `.` nor `..`, with no newline. */
static bool outputs_name_ok(const Rec *R, const char *path) {
    size_t length = strlen(path);
    if (length == 0 || length >= PATH_MAX) {
        return false;
    }
    if (strchr(path, '\n') != NULL) {
        return false;
    }
    const char *name = path;
    if (R->output_dir != NULL) {
        size_t dir_length = strlen(R->output_dir);
        if (strncmp(path, R->output_dir, dir_length) != 0) {
            return false;
        }
        if (path[dir_length] != '/') {
            return false;
        }
        name = path + dir_length + 1;
    }
    if (*name == '\0' || *name == '/') {
        return false;
    }
    const char *part = name;
    for (;;) {
        const char *slash = strchr(part, '/');
        size_t part_length = 0;
        if (slash == NULL) {
            part_length = strlen(part);
        } else {
            part_length = (size_t)(slash - part);
        }
        if (part_length == 0) {
            return false;
        }
        if (part_length == 1 && part[0] == '.') {
            return false;
        }
        if (part_length == 2 && part[0] == '.' && part[1] == '.') {
            return false;
        }
        if (slash == NULL) {
            return true;
        }
        part = slash + 1;
    }
}

void session_outputs_record(Rec *R) {
    char *path = outputs_path(R);
    if (path == NULL) {
        return;
    }
    StrBuf text = {0};
    strbuf_append_bytes(&text, OUTPUTS_HEADER, strlen(OUTPUTS_HEADER));
    for (size_t i = 0; i < R->nwritten; ++i) {
        if (!outputs_name_ok(R, R->written[i])) {
            continue;           /* (a name a later process could not check: it is not passed on, and that file is left alone) */
        }
        strbuf_append_bytes(&text, R->written[i], strlen(R->written[i]));
        strbuf_append_bytes(&text, "\n", 1);
    }
    (void)file_write_or_say(path, text.data, text.length);     /* (said on stderr; a later process then knows fewer files) */
    strbuf_free(&text);
    CacheBound bound;
    bound.prefix = "outputs-";
    bound.max_files = OUTPUTS_CACHE_FILES;
    bound.max_bytes = OUTPUTS_CACHE_BYTES;
    bound.max_age_s = SESSION_MAX_AGE_S;
    cache_trim(R->cfg.session_dir, &bound, path);
    free(path);
}

void session_outputs_adopt(Rec *R) {
    char *path = outputs_path(R);
    if (path == NULL) {
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot read %s: %s; the files earlier builds wrote are not known\n", path, strerror(errno));
        }
        free(path);
        return;
    }
    if (!S_ISREG(st.st_mode) || st.st_size > OUTPUTS_MAX_BYTES) {
        fprintf(stderr, "NuTeX: %s is not a list of files NuTeX wrote; it is not used\n", path);
        free(path);
        return;
    }
    uint8_t *data = NULL;
    size_t length = 0;
    if (!file_read_all(path, &data, &length)) {
        fprintf(stderr, "NuTeX: cannot read %s; the files earlier builds wrote are not known\n", path);
        free(path);
        return;
    }
    size_t header_length = strlen(OUTPUTS_HEADER);
    bool ok = true;
    if (length < header_length || memcmp(data, OUTPUTS_HEADER, header_length) != 0) {
        ok = false;
    } else if (data[length - 1] != '\n') {
        ok = false;
    } else if (memchr(data, '\0', length) != NULL) {
        ok = false;
    }
    char **names = NULL;
    size_t count = 0;
    size_t at = header_length;
    while (ok && at < length) {
        const uint8_t *end = memchr(data + at, '\n', length - at);
        size_t name_length = (size_t)(end - (data + at));
        char *name = xmalloc(name_length + 1);
        memcpy(name, data + at, name_length);
        name[name_length] = '\0';
        at += name_length + 1;
        if (count >= OUTPUTS_MAX_FILES || !outputs_name_ok(R, name)) {
            free(name);
            ok = false;
            break;
        }
        names = xrealloc(names, (count + 1) * sizeof *names);
        names[count] = name;
        count += 1;
    }
    free(data);
    if (!ok) {
        fprintf(stderr, "NuTeX: %s is not a list of files NuTeX wrote; it is not used\n", path);
        for (size_t i = 0; i < count; ++i) {
            free(names[i]);
        }
        free(names);
        free(path);
        return;
    }
    cache_touch(path);
    free(path);
    session_add_written(R, names, count);
}

/* The file of this document's session in the cache directory: session-<hash of the identity>.tts (the name only finds the file;
 * the identity inside it decides). NULL when sessions are off. */
static char *session_path(const Rec *R) {
    if (R->cfg.session_dir == NULL) {
        return NULL;
    }
    W id = {0};
    identity_bytes(R, &id);
    uint64_t key = fnv1a64(FNV1A64_START, id.d, id.n);
    free(id.d);
    size_t size = strlen(R->cfg.session_dir) + 64;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/session-%016llx.tts", R->cfg.session_dir, (unsigned long long)key);
    return path;
}

/* The local date (year, month, day) of a moment. */
static long local_day(long moment) {
    time_t t = (time_t)moment;
    struct tm parts;
    if (localtime_r(&t, &parts) == NULL) {
        return -1;
    }
    return ((long)parts.tm_year * 16 + parts.tm_mon) * 32 + parts.tm_mday;
}

/* ---- saving ---- */

typedef struct {
    Rec *R;
    TexState *s;
    const char *err;
    Pool toks;                   /* TokList */
    Pool objs;                   /* Node and NodeList, each after what it refers to */
    Pool items;                  /* PdfItem */
    Pool bodies, frames, boxsets, loops;
    /* the counts of the tables the format brought (0 without a format): what is above them is saved */
    size_t names0, glue0, blobs0, vchains0, fonts0, fid0, fcs0, hyph0, ident0;
    /* the far records of items (5.87) and of level-2 spans' units (5.92), in the order they go into the far section after the payload,
     * and the section's length so far */
    const StoreRef **far;
    size_t nfar, far_cap;
    uint64_t far_bytes;
    /* a repack (5.87): a far item's reference is written as it is (its file and place in the far store), not copied to a far section */
    bool far_in_place;
} Saver;

static void collect_toks(Saver *v, TokList *list) {
    if (list == NULL) {
        return;
    }
    uint32_t id = 0;
    if (pool_find(&v->toks, list, &id)) {
        return;
    }
    pool_add(&v->toks, list, 0);
}

static void collect_node(Saver *v, Node *n);

static void collect_list(Saver *v, NodeList *l) {
    if (l == NULL) {
        return;
    }
    uint32_t id = 0;
    if (pool_find(&v->objs, l, &id)) {
        return;
    }
    uint32_t start = 0;
    if (l->prefix) {
        collect_list(v, l->prefix);
        start = l->prefix->count;
    }
    for (uint32_t i = start; i < l->count; ++i) {
        collect_node(v, l->items[i]);
    }
    pool_add(&v->objs, l, OBJ_LIST);
}

static void collect_node(Saver *v, Node *n) {
    if (n == NULL) {
        return;
    }
    uint32_t id = 0;
    if (pool_find(&v->objs, n, &id)) {
        return;
    }
    if (n->noad != NULL) {
        v->err = "a math noad is held between builds";
        return;
    }
    collect_list(v, n->list);
    collect_list(v, n->list2);
    collect_node(v, n->leader);
    collect_toks(v, n->toks);
    pool_add(&v->objs, n, OBJ_NODE);
}

static void collect_item(Saver *v, PdfItem *item) {
    if (item == NULL) {
        return;
    }
    uint32_t id = 0;
    if (pool_find(&v->items, item, &id)) {
        return;
    }
    pool_add(&v->items, item, 0);
}

static void collect_body(Saver *v, Body *b) {
    uint32_t id = 0;
    if (pool_find(&v->bodies, b, &id)) {
        return;
    }
    for (uint32_t i = 0; i < b->nscript; ++i) {
        collect_node(v, b->script[i]);
    }
    for (uint32_t i = 0; i < b->nvops; ++i) {
        collect_item(v, b->vops[i].item);
    }
    pool_add(&v->bodies, b, 0);
}

static void collect_boxset(Saver *v, BoxSet *set) {
    if (set == NULL) {
        return;
    }
    uint32_t id = 0;
    if (pool_find(&v->boxsets, set, &id)) {
        return;
    }
    for (uint32_t i = 0; i < set->n; ++i) {
        const BoxMemo *m = &set->m[i];
        for (size_t k = 0; k < m->above; ++k) {
            if (k == 0 && m->file) {
                continue;
            }
            collect_toks(v, m->orig[k].list);
        }
        for (size_t k = 0; k < m->nleft; ++k) {
            collect_toks(v, m->left[k].list);
        }
        collect_node(v, m->box);
    }
    pool_add(&v->boxsets, set, 0);
}

static void collect_all(Saver *v) {
    TexState *s = v->s;
    const TokTable *t = &s->toktab;
    for (size_t i = 1; i < t->count; ++i) {
        collect_toks(v, t->lists[i]);
    }
    for (size_t i = 1; i < t->count; ++i) {
        collect_node(v, t->boxes[i]);
    }
    size_t nitems = 0;
    PdfItem *const *items = pdf_items(s, &nitems);
    for (size_t i = 0; i < nitems; ++i) {
        collect_item(v, items[i]);
    }
    size_t npages = pdf_cached_pages(s);
    for (size_t i = 0; i < npages; ++i) {
        PdfCachedPage page;
        pdf_cached_page(s, i, &page);
        collect_item(v, page.item);
    }
    size_t nimages = pdf_cached_images(s);
    for (size_t i = 0; i < nimages; ++i) {
        PdfCachedImage image;
        pdf_cached_image(s, i, &image);
        collect_item(v, image.item);
    }
    const Rec *R = v->R;
    for (size_t u = 0; u < R->nunits; ++u) {
        const Unit *unit = &R->units[u];
        for (uint32_t p = 0; p < unit->np; ++p) {
            collect_body(v, unit->pc[p].body);
        }
        if (unit->span != NULL) {
            for (uint32_t k = 0; k < unit->span->nvops; ++k) {
                collect_item(v, unit->span->vops[k].item);
            }
        }
        if (unit->frame != NULL) {
            uint32_t id = 0;
            if (!pool_find(&v->frames, unit->frame, &id)) {
                pool_add(&v->frames, unit->frame, 0);
            }
        }
        collect_boxset(v, unit->boxes);
        if (unit->loop != NULL) {
            uint32_t id = 0;
            if (!pool_find(&v->loops, unit->loop, &id)) {
                pool_add(&v->loops, unit->loop, 0);
            }
        }
    }
}

/* A conditional stack of a unit (roadmap 5.49): the conditionals open, outermost first, then the innermost one's limit, type and line. */
static void w_conds(W *w, const Conds *c) {
    w_var(w, c->length);
    for (size_t i = 0; i < c->length; ++i) {
        w_sig(w, c->entries[i].limit);
        w_sig(w, c->entries[i].cur_if);
        w_sig(w, c->entries[i].line);
    }
    w_sig(w, c->if_limit);
    w_sig(w, c->cur_if);
    w_sig(w, c->if_line);
}

static void w_scal(W *w, const Scal *c) {
    w_sig(w, c->file_off);
    w_sig(w, c->term_off);
    w_sig(w, c->parens);
    w_sig(w, c->depth);
    w_sig(w, c->group);
    w_sig(w, c->align);
    w_sig(w, c->errors);
}

static void w_entry(W *w, const SaveEntry *e) {
    w_byte(w, e->kind);
    w_byte(w, e->group);
    w_var(w, e->level);
    w_var(w, e->cell);
    w_sig(w, e->value);
}

/* Whether cell i of a region holds what it holds in a state fresh from the format. */
static ALWAYS_INLINE bool cell_as_base(const Region *reg, const Region *base, size_t i) {
    Value value = reg->deflt;
    uint32_t level = 0;
    if (i < base->size) {
        value = base->data[i];
        level = base->level[i];
    }
    return reg->data[i] == value && reg->level[i] == level;
}

/* The cells of a region as they differ from those of a state fresh from the format (`base`, whose region may be smaller: its cells
 * beyond hold the default at level 0): runs of cells that are the same as there (value and level), each followed by a run of cells
 * that are not, given as values (less the default) and levels. The loader starts from such a state and touches only these. */
static void w_cells(W *w, const Region *reg, const Region *base) {
    size_t n = reg->size;
    size_t i = 0;
    while (i < n) {
        size_t z = i;
        while (z < n && cell_as_base(reg, base, z)) {
            z += 1;
        }
        if (z == n) {
            break;
        }
        size_t e = z;
        while (e < n && !cell_as_base(reg, base, e)) {
            e += 1;
        }
        w_var(w, z - i);
        w_var(w, e - z);
        for (size_t k = z; k < e; ++k) {
            w_sig(w, reg->data[k] - reg->deflt);
            w_var(w, reg->level[k]);
        }
        i = e;
    }
    w_var(w, 0);
    w_var(w, 0);                    /* (an empty run of differing cells ends the region) */
}

static void w_font(W *w, const Font *f) {
    w_opt_str(w, f->name);
    w_opt_str(w, f->area);
    w_sig(w, f->size);
    w_sig(w, f->dsize);
    w_var(w, f->blob);
    w_byte(w, f->from_tree);
    w_sig(w, f->bc);
    w_sig(w, f->ec);
    w_sig(w, f->np);
    for (int k = 0; k < f->np; ++k) {
        w_sig(w, f->param[k]);
    }
    int nchars = 0;
    if (f->ec >= f->bc) {
        nchars = f->ec - f->bc + 1;
    }
    for (int k = 0; k < nchars; ++k) {
        const CharInfo *c = &f->info[k];
        w_sig(w, c->wd);
        w_sig(w, c->ht);
        w_sig(w, c->dp);
        w_sig(w, c->ic);
        w_byte(w, c->tag);
        w_byte(w, c->rem);
        w_byte(w, c->exists);
    }
    w_sig(w, f->nl);
    for (int k = 0; k < f->nl; ++k) {
        w_byte(w, f->lk[k].skip);
        w_byte(w, f->lk[k].next);
        w_byte(w, f->lk[k].op);
        w_byte(w, f->lk[k].rem);
    }
    w_sig(w, f->nk);
    for (int k = 0; k < f->nk; ++k) {
        w_sig(w, f->kerns[k]);
    }
    w_sig(w, f->ne);
    for (int k = 0; k < f->ne; ++k) {
        w_byte(w, f->ext[k].top);
        w_byte(w, f->ext[k].mid);
        w_byte(w, f->ext[k].bot);
        w_byte(w, f->ext[k].rep);
    }
    w_sig(w, f->bchar_label);
    w_sig(w, f->bchar);
    w_sig(w, f->false_bchar);
    if (f->cs == NAME_NONE) {
        w_var(w, 0);
    } else {
        w_var(w, (uint64_t)f->cs + 1);
    }
    w_sig(w, f->base1);
    w_sig(w, f->ratio);
    w_sig(w, f->src1);
    w_sig(w, f->copy_key);
    w_sig(w, f->letterspace);
    w_sig(w, f->ls_extra);
    w_sig(w, f->is_ls);
    w_sig(w, f->vf1);
    w_sig(w, f->vf_local);
    /* a native font: its file, face, mapping and where it was found (otfont_reopen makes the rest again) */
    if (f->ot == NULL) {
        w_byte(w, 0);
        return;
    }
    w_byte(w, 1);
    w_var(w, otfont_blob(f->ot));
    w_var(w, (uint64_t)otfont_index(f->ot));
    w_var(w, otfont_mapping_blob(f->ot));
    w_opt_str(w, otfont_path(f->ot));
}

static void w_node_table(Saver *v, W *w, HyphTable *t, size_t from) {
    w_var(w, t->count);
    for (size_t i = from; i < t->count; ++i) {
        if (i == 0) {
            continue;
        }
        const HyphNode *n = hyph_node(v->s, t, (uint32_t)i);
        w_var(w, n->parent);
        w_byte(w, n->kind);
        w_byte(w, n->lang);
        w_blob(w, n->data, n->length);
    }
}

static void w_tokens(W *w, const Token *tokens, size_t n) {
    w_var(w, n);
    for (size_t i = 0; i < n; ++i) {
        w_var(w, tokens[i]);
    }
}

static void w_box_level(Saver *v, W *w, const BoxLevel *l) {
    w_sig(w, l->token_type);
    w_var(w, l->macro_name);
    w_var(w, pool_ref(&v->toks, l->list));
    w_var(w, l->count);
    if (l->list == NULL) {
        for (size_t i = 0; i < l->count; ++i) {
            w_var(w, l->one[i]);
        }
    }
    w_var(w, l->index);
    w_var(w, l->end);
    w_var(w, l->sync_col);
    w_sig(w, l->param_count);
    size_t total = 0;
    for (int a = 0; a < l->param_count; ++a) {
        w_var(w, l->arg_lengths[a]);
        total += l->arg_lengths[a];
    }
    for (size_t i = 0; i < total; ++i) {
        w_var(w, l->args[i]);
    }
}

/* The pool of token lists (SEC_TOKS): for each its kind (TOKLIST_TOKENS or TOKLIST_VALUES) and what it holds. */
static void w_tok_pool(Saver *v, W *w) {
    w_var(w, v->toks.n);
    for (size_t i = 0; i < v->toks.n; ++i) {
        const TokList *list = v->toks.items[i];
        w_byte(w, list->kind);
        w_tokens(w, list->tokens, list->length);
    }
}

/* The pool of nodes and node lists (SEC_NODES), each after what it refers to. */
static void w_node_pool(Saver *v, W *w) {
    w_var(w, v->objs.n);
    for (size_t i = 0; i < v->objs.n; ++i) {
        w_byte(w, v->objs.kinds[i]);
        if (v->objs.kinds[i] == OBJ_LIST) {
            const NodeList *l = v->objs.items[i];
            uint32_t start = 0;
            uint64_t tag = l->page_block;
            if (l->prefix) {
                tag = 1 + pool_ref(&v->objs, l->prefix);
                start = l->prefix->count;
            }
            w_var(w, tag);
            w_var(w, l->count - start);
            for (uint32_t k = start; k < l->count; ++k) {
                w_var(w, pool_ref(&v->objs, l->items[k]));
            }
            continue;
        }
        const Node *n = v->objs.items[i];
        uint64_t glue_bits = 0;
        memcpy(&glue_bits, &n->glue_set, sizeof glue_bits);
        uint64_t refs[4] = {pool_ref(&v->objs, n->list), pool_ref(&v->objs, n->list2), pool_ref(&v->objs, n->leader),
                            pool_ref(&v->toks, n->toks)};
        /* the fields that are not zero, then those fields (most nodes have a few: a character its font, code and box) */
        uint32_t mask = 0;
        mask |= (uint32_t)(n->subtype != 0) << NF_SUBTYPE;
        mask |= (uint32_t)(n->glue_sign != 0) << NF_GLUE_SIGN;
        mask |= (uint32_t)(n->glue_order != 0) << NF_GLUE_ORDER;
        mask |= (uint32_t)(n->font != 0) << NF_FONT;
        mask |= (uint32_t)(n->chr != 0) << NF_CHR;
        mask |= (uint32_t)(n->width != 0) << NF_WIDTH;
        mask |= (uint32_t)(n->height != 0) << NF_HEIGHT;
        mask |= (uint32_t)(n->depth != 0) << NF_DEPTH;
        mask |= (uint32_t)(n->shift != 0) << NF_SHIFT;
        mask |= (uint32_t)(n->a != 0) << NF_A;
        mask |= (uint32_t)(n->b != 0) << NF_B;
        mask |= (uint32_t)(glue_bits != 0) << NF_GLUE_SET;
        mask |= (uint32_t)(refs[0] != 0) << NF_LIST;
        mask |= (uint32_t)(refs[1] != 0) << NF_LIST2;
        mask |= (uint32_t)(refs[2] != 0) << NF_LEADER;
        mask |= (uint32_t)(refs[3] != 0) << NF_TOKS;
        mask |= (uint32_t)(n->text != NULL) << NF_TEXT;
        mask |= (uint32_t)(n->sync != NULL) << NF_SYNC;
        w_byte(w, n->type);
        w_var(w, mask);
        if (mask & (1u << NF_SUBTYPE)) {
            w_byte(w, n->subtype);
        }
        if (mask & (1u << NF_GLUE_SIGN)) {
            w_byte(w, n->glue_sign);
        }
        if (mask & (1u << NF_GLUE_ORDER)) {
            w_byte(w, n->glue_order);
        }
        if (mask & (1u << NF_FONT)) {
            w_var(w, n->font);
        }
        if (mask & (1u << NF_CHR)) {
            w_var(w, n->chr);
        }
        const int32_t dims[6] = {n->width, n->height, n->depth, n->shift, n->a, n->b};
        for (int k = 0; k < 6; ++k) {
            if (mask & (1u << (NF_WIDTH + k))) {
                w_sig(w, dims[k]);
            }
        }
        if (mask & (1u << NF_GLUE_SET)) {
            w_bytes(w, &n->glue_set, sizeof n->glue_set);
        }
        for (int k = 0; k < 4; ++k) {
            if (mask & (1u << (NF_LIST + k))) {
                w_var(w, refs[k]);
            }
        }
        if (mask & (1u << NF_TEXT)) {
            w_opt_str(w, n->text);
        }
        if (mask & (1u << NF_SYNC)) {
            /* the pairs (index, line id), each index as the difference from the one before */
            w_var(w, n->sync->n);
            uint32_t before = 0;
            for (uint32_t k = 0; k < n->sync->n; ++k) {
                w_var(w, n->sync->at[2 * k] - before);
                w_var(w, n->sync->at[2 * k + 1]);
                before = n->sync->at[2 * k];
            }
            /* the column entries (5.91): index as the difference from the one before, the column word */
            const uint32_t *cols = n->sync->at + 2 * (size_t)n->sync->n;
            uint32_t ncol = n->sync->ncol;
            if (FAULT2(FAULT2_COLSAVE)) {
                ncol = 0;
            }
            w_var(w, ncol);
            before = 0;
            for (uint32_t k = 0; k < ncol; ++k) {
                w_var(w, cols[2 * k] - before);
                w_var(w, cols[2 * k + 1]);
                before = cols[2 * k];
            }
        }
    }
}

/* One operation of a shipped item, as a difference from the one before (`before`, which then becomes this one). */
static void w_item_op(W *w, const POp *op, POp *before_io) {
    POp before = *before_io;
    /* (differences in 64 bits: the fields are 32-bit, so a difference is too, and its zigzag code a 33-bit one) */
    int64_t dfont = (int64_t)op->font - (int64_t)before.font;
    int64_t dx = (int64_t)op->x - (int64_t)before.x;
    int64_t dy = (int64_t)op->y - (int64_t)before.y;
    uint32_t mask = 0;
    mask |= (uint32_t)(op->mode != 0) << OF_MODE;
    mask |= (uint32_t)(op->code != 0) << OF_CODE;
    mask |= (uint32_t)(dfont != 0) << OF_FONT;
    mask |= (uint32_t)(dx != 0) << OF_X;
    mask |= (uint32_t)(dy != 0) << OF_Y;
    mask |= (uint32_t)(op->w != 0) << OF_W;
    mask |= (uint32_t)(op->h != 0) << OF_H;
    mask |= (uint32_t)(op->d != 0) << OF_D;
    mask |= (uint32_t)(op->m != 0) << OF_M;
    mask |= (uint32_t)(op->off != 0) << OF_OFF;
    mask |= (uint32_t)(op->len != 0) << OF_LEN;
    w_byte(w, op->kind);
    w_var(w, mask);
    if (mask & (1u << OF_MODE)) {
        w_byte(w, op->mode);
    }
    if (mask & (1u << OF_CODE)) {
        w_var(w, op->code);
    }
    if (mask & (1u << OF_FONT)) {
        w_sig(w, dfont);
    }
    if (mask & (1u << OF_X)) {
        w_sig(w, dx);
    }
    if (mask & (1u << OF_Y)) {
        w_sig(w, dy);
    }
    const int32_t sizes[4] = {op->w, op->h, op->d, op->m};
    for (int f = 0; f < 4; ++f) {
        if (mask & (1u << (OF_W + f))) {
            w_sig(w, sizes[f]);
        }
    }
    if (mask & (1u << OF_OFF)) {
        w_var(w, op->off);
    }
    if (mask & (1u << OF_LEN)) {
        w_var(w, op->len);
    }
    *before_io = *op;
}

/* The operations of a shipped item, each as a difference from the one before: the pool of shipped items and the far store's records
 * (5.87) write them alike. */
static void w_item_ops(W *w, const PdfItem *it) {
    POp before;
    memset(&before, 0, sizeof before);
    for (size_t k = 0; k < it->nops; ++k) {
        w_item_op(w, PDF_OP(it, k), &before);
    }
}

/* What a far item keeps in RAM (5.87), after its count of operations: the operations that are not glyphs with their positions, the
 * largest font, its record (where it lies in the session's far section, which the saver fills in this order: Saver.far), its hash
 * and its fonts with their characters. */
/* A reference to a far record (5.87): a repack's names the record where it is; a session's, its place in the far section after the
 * payload, where save_now copies it (Saver.far). */
static void w_far_ref(Saver *v, W *w, const StoreRef *ref) {
    if (v->far_in_place) {
        w_var(w, ref->file);
        w_var(w, ref->off);
    } else {
        w_var(w, v->far_bytes);
    }
    w_var(w, ref->len);
    w_bytes(w, &ref->sum, sizeof ref->sum);
    if (v->far_in_place) {
        return;
    }
    v->far_bytes += STORE_HEADER_BYTES + (uint64_t)ref->len;
    if (v->nfar == v->far_cap) {
        v->far_cap = v->far_cap * 2 + 64;
        v->far = xrealloc(v->far, v->far_cap * sizeof *v->far);
    }
    v->far[v->nfar] = ref;
    v->nfar += 1;
}

static void w_far_item(Saver *v, W *w, const PdfItem *it) {
    w_var(w, it->nfull);
    POp before;
    memset(&before, 0, sizeof before);
    uint64_t at = 0;
    for (size_t k = 0; k < it->nfull; ++k) {
        w_var(w, it->full_pos[k] - at);
        at = it->full_pos[k];
        w_item_op(w, &it->ops[k], &before);
    }
    w_var(w, (uint64_t)it->far_font_limit);
    w_far_ref(v, w, &it->far_ref);
    w_bytes(w, &it->hash, sizeof it->hash);
    w_var(w, it->nfonts);
    for (size_t k = 0; k < it->nfonts; ++k) {
        w_var(w, (uint64_t)it->fonts[k]);
        w_bytes(w, it->font_chars + 32 * k, 32);
    }
    w_var(w, it->nfont_glyphs);
    for (size_t k = 0; k < it->nfont_glyphs; ++k) {
        w_var(w, it->font_glyphs[k]);
    }
}

/* The pool of shipped items (SEC_ITEMS). */
static void w_item_pool(Saver *v, W *w) {
    w_var(w, v->items.n);
    for (size_t i = 0; i < v->items.n; ++i) {
        const PdfItem *it = v->items.items[i];
        w_sig(w, it->kind);
        w_sig(w, it->width);
        w_sig(w, it->height);
        w_sig(w, it->h_origin);
        w_sig(w, it->v_origin);
        w_sig(w, it->compress);
        w_sig(w, it->minor);
        for (int k = 0; k < 10; ++k) {
            w_sig(w, it->count[k]);
        }
        w_var(w, it->attr_off);
        w_var(w, it->attr_len);
        w_var(w, it->res_off);
        w_var(w, it->res_len);
        w_sig(w, it->digits);
        w_sig(w, it->num2);
        w_sig(w, it->num);
        w_var(w, it->flags);
        for (int k = 0; k < 4; ++k) {
            w_sig(w, it->bbox[k]);
        }
        w_var(w, it->lab_off);
        w_var(w, it->lab_len);
        w_blob(w, it->blob, it->blob_len);
        w_byte(w, it->far);
        w_var(w, it->nops);
        if (it->far) {
            w_far_item(v, w, it);
        } else {
            w_item_ops(w, it);
        }
        w_blob(w, it->text, it->ntext);
        /* the rectangles of source lines (5.90), each position as the difference from the one before */
        w_var(w, it->nsync);
        PdfSync before = {0, 0, 0, 0, 0, 0};
        for (size_t k = 0; k < it->nsync; ++k) {
            const PdfSync *e = &it->sync[k];
            w_var(w, e->id);
            w_sig(w, (int64_t)e->x - (int64_t)before.x);
            w_sig(w, (int64_t)e->y - (int64_t)before.y);
            w_sig(w, e->w);
            w_sig(w, e->h);
            w_sig(w, e->d);
            before = *e;
        }
        /* the glyph codes and the pairs they take (5.91) */
        size_t ngcodes = it->ngcodes;
        if (FAULT2(FAULT2_COLSAVE)) {
            ngcodes = 0;
        }
        w_var(w, ngcodes);
        if (ngcodes > 0) {
            w_blob(w, it->gcodes, (it->ngcodes + 3) / 4);
            w_var(w, it->ngx);
            for (size_t k = 0; k < 2 * it->ngx; ++k) {
                w_var(w, it->gx[k]);
            }
        }
    }
}

static void w_frames(Saver *v, W *w) {
    w_var(w, v->frames.n);
    for (size_t i = 0; i < v->frames.n; ++i) {
        const Frame *f = v->frames.items[i];
        w_var(w, f->depth);
        w_sig(w, f->params);
        w_var(w, f->tokens);
        w_var(w, f->nplaces);
        for (uint32_t k = 0; k < f->nplaces; ++k) {
            w_var(w, f->places[k].name);
            w_var(w, f->places[k].pos);
        }
        w_var(w, f->anchor);
        for (size_t k = 0; k + 1 < f->depth; ++k) {
            const FrameLevel *l = &f->lv[k];
            w_sig(w, l->kind);
            if (l->kind == LV_FILE) {
                w_var(w, l->name);
                w_var(w, l->serial);
                w_var(w, l->position);
                w_sig(w, l->line_number);
                w_sig(w, l->loc);
                w_sig(w, l->limit);
                w_sig(w, l->state);
                w_byte(w, l->eof_seen);
                if (l->limit >= 0) {
                    w_bytes(w, l->line, (size_t)l->limit + 1);
                }
                continue;
            }
            w_sig(w, l->token_type);
            w_var(w, l->macro_name);
            w_var(w, l->index);
            w_tokens(w, l->tokens, l->count);
            w_sig(w, l->param_count);
            size_t total = 0;
            for (int a = 0; a < l->param_count; ++a) {
                w_var(w, l->arg_lengths[a]);
                total += l->arg_lengths[a];
            }
            for (size_t a = 0; a < total; ++a) {
                w_var(w, l->args[a]);
            }
        }
    }
}

/* The loop stacks the units began on (5.93): the file's line, the columns, and each token level with its list and arguments as
 * entries of the table (saved whole: their holders are counted with the recorder's, rec_count_holders). */
static void w_loops(Saver *v, W *w) {
    w_var(w, v->loops.n);
    for (size_t i = 0; i < v->loops.n; ++i) {
        const Loop *l = v->loops.items[i];
        w_sig(w, l->loc);
        w_sig(w, l->limit);
        w_sig(w, l->state);
        if (l->limit >= 0) {
            w_bytes(w, l->line, (size_t)l->limit + 1);
        }
        w_var(w, l->sync_file_at);
        w_var(w, l->sync_cs_at);
        w_var(w, l->nlv);
        for (uint32_t k = 0; k < l->nlv; ++k) {
            const LoopLevel *x = &l->lv[k];
            w_sig(w, x->token_type);
            w_var(w, x->macro_name);
            w_var(w, x->list);
            w_var(w, x->index);
            w_var(w, x->count);
            w_var(w, x->sync_col);
            w_byte(w, x->interchar_char);
            w_byte(w, x->one);
            w_var(w, x->param_count);
            for (uint32_t a = 0; a < x->param_count; ++a) {
                w_var(w, x->args[a]);
            }
        }
    }
}

static void w_boxsets(Saver *v, W *w) {
    w_var(w, v->boxsets.n);
    for (size_t i = 0; i < v->boxsets.n; ++i) {
        const BoxSet *set = v->boxsets.items[i];
        w_var(w, set->n);
        for (uint32_t k = 0; k < set->n; ++k) {
            const BoxMemo *m = &set->m[k];
            w_var(w, m->ordinal);
            w_var(w, m->inner);
            w_var(w, m->piece0);
            w_var(w, m->npieces);
            for (uint32_t p = 0; p <= m->npieces; ++p) {
                w_var(w, m->raw_start[p]);
            }
            for (uint32_t r = 0; r < m->raw_start[m->npieces]; ++r) {
                w_var(w, m->raw[r].cell);
                w_byte(w, m->raw[r].blind);
                w_byte(w, m->raw[r].dropped);
            }
            w_sig(w, m->group);
            w_sig(w, m->spec_code);
            w_sig(w, m->dimen);
            w_byte(w, m->file);
            w_var(w, m->above);
            for (size_t a = 0; a < m->above; ++a) {
                if (a == 0 && m->file) {
                    continue;
                }
                w_box_level(v, w, &m->orig[a]);
            }
            if (m->file) {
                const BoxFile *bf = &m->bf;
                w_sig(w, bf->loc);
                w_sig(w, bf->limit);
                w_sig(w, bf->line_number);
                w_byte(w, bf->rel_lines);
                w_sig(w, bf->state);
                w_var(w, bf->position);
                w_byte(w, bf->same_line);
                w_byte(w, bf->peek_to_limit);
                w_blob(w, bf->rest, bf->nrest);
                w_var(w, bf->end_position);
                w_bytes(w, bf->bytes, bf->end_position - bf->position);
                w_sig(w, bf->end_loc);
                w_sig(w, bf->end_limit);
                w_sig(w, bf->end_line_number);
                w_sig(w, bf->end_state);
                if (bf->end_limit >= 0) {
                    w_bytes(w, bf->end_line, (size_t)bf->end_limit + 1);
                }
            }
            w_var(w, m->nleft);
            for (size_t a = 0; a < m->nleft; ++a) {
                w_box_level(v, w, &m->left[a]);
            }
            w_var(w, pool_ref(&v->objs, m->box));
            w_byte(w, m->at.rel);
            w_sig(w, m->at.line);
            w_var(w, m->sync_cs_at);
            w_var(w, m->end_cs_at);
        }
    }
}

/* The writes of a body or a level-2 span. */
static void w_writes(W *w, const WriteRec *writes, uint32_t n) {
    w_var(w, n);
    for (uint32_t k = 0; k < n; ++k) {
        const WriteRec *x = &writes[k];
        w_var(w, x->cell);
        w_sig(w, x->old_v);
        w_sig(w, x->new_v);
        w_var(w, x->old_l);
        w_var(w, x->new_l);
    }
}

static void w_entries(W *w, const SaveEntry *entries, uint32_t n) {
    w_var(w, n);
    for (uint32_t k = 0; k < n; ++k) {
        w_entry(w, &entries[k]);
    }
}

/* The file operations of a body or a level-2 span, each item by its place in the pool. */
static void w_vops(Saver *v, W *w, const VOp *vops, uint32_t n) {
    w_var(w, n);
    for (uint32_t k = 0; k < n; ++k) {
        const VOp *op = &vops[k];
        w_byte(w, op->is_new);
        w_var(w, op->vfile);
        w_opt_str(w, op->name);
        w_blob(w, op->bytes, op->n);
        w_var(w, pool_ref(&v->items, op->item));
    }
}

static void w_bodies(Saver *v, W *w) {
    w_var(w, v->bodies.n);
    for (size_t i = 0; i < v->bodies.n; ++i) {
        const Body *b = v->bodies.items[i];
        w_var(w, b->flags);
        w_sig(w, b->line0);
        w_sig(w, b->hist_floor);
        w_sig(w, b->in_history);
        w_scal(w, &b->in);
        w_scal(w, &b->out);
        w_var(w, b->nreads);
        uint64_t previous = 0;
        for (uint32_t k = 0; k < b->nreads; ++k) {
            w_var(w, b->reads[k] - previous);       /* (sorted and unique: each step is at least 1 after the first) */
            previous = b->reads[k];
        }
        w_writes(w, b->writes, b->nwrites);
        w_entries(w, b->sstart, b->nstart);
        w_entries(w, b->send, b->nend);
        w_var(w, b->low);
        w_blob(w, b->tr, b->ntr);
        w_vops(v, w, b->vops, b->nvops);
        w_var(w, b->nscript);
        for (uint32_t k = 0; k < b->nscript; ++k) {
            w_var(w, pool_ref(&v->objs, b->script[k]));
            w_sig(w, b->sline[k]);
        }
        w_var(w, b->nadmit);
        if (b->nadmit > 0) {
            for (uint32_t k = 0; k < b->nscript; ++k) {
                w_var(w, b->cslot[k]);
            }
        }
        w_var(w, b->nmade);
        for (uint32_t k = 0; k < b->nmade; ++k) {
            w_var(w, b->made[k].id);
            w_sig(w, b->made[k].offset);
            w_byte(w, b->made[k].absolute);
        }
        w_var(w, b->ncmp);
        for (uint32_t k = 0; k < b->ncmp; ++k) {
            const CmpRec *c = &b->cmps[k];
            w_byte(w, (uint8_t)c->test);
            w_byte(w, c->absolute);
            w_byte(w, c->outcome);
            w_sig(w, c->nops);
            for (int o = 0; o < c->nops; ++o) {
                w_sig(w, c->op[o].kind);
                w_var(w, c->op[o].cell);
                w_sig(w, c->op[o].cmd);
                w_sig(w, c->op[o].value);
            }
        }
        w_var(w, b->nproj);
        for (uint32_t k = 0; k < b->nproj; ++k) {
            const ProjRec *x = &b->projs[k];
            w_var(w, x->cell);
            w_sig(w, x->cmd);
            w_var(w, x->first);
            w_byte(w, x->c_long);
            w_var(w, x->nparams);
            for (uint8_t i = 0; i < x->nparams; ++i) {
                w_var(w, x->use[i]);
                w_var(w, x->narg[i]);
                if (x->use[i] == PARAM_IFX) {
                    w_var(w, x->ifx_other[i]);
                    w_byte(w, x->ifx_first[i]);
                    w_byte(w, x->ifx_outcome[i]);
                }
            }
            w_var(w, x->nptext);
            w_var(w, x->npre);
            w_var(w, x->npost);
            for (uint32_t i = 0; i < x->ntok; ++i) {
                w_var(w, b->ptok[x->base + i]);
            }
        }
        w_byte(w, b->has_dreport);
        w_blob(w, b->dreport, b->ndreport);
    }
}

/* A level-2 span (5.85, 5.92): its effect and guards as the unit that stands for it holds it, its input set as the varints it is kept
 * as, and its units' far record with the token lists they name. */
static void w_span(Saver *v, W *w, const Unit *u) {
    const Span *f = u->span;
    w_var(w, f->nunits);
    w_var(w, f->npieces);
    w_var(w, f->pages);
    w_writes(w, f->w, f->nw);
    w_var(w, f->low);
    w_entries(w, f->s_in, f->n_in);
    w_entries(w, f->s_out, f->n_out);
    w_vops(v, w, f->vops, f->nvops);
    w_var(w, f->nmarks);
    for (uint32_t k = 0; k < f->nmarks; ++k) {
        w_var(w, f->marks[k].id);
        w_sig(w, f->marks[k].value);
        w_byte(w, f->marks[k].absolute);
    }
    w_var(w, f->npmacros);
    for (uint32_t k = 0; k < f->npmacros; ++k) {
        w_var(w, f->pmacros[k]);
    }
    w_blob(w, f->tr, f->ntr);
    w_scal(w, &f->in);
    w_scal(w, &f->out);
    w_sig(w, f->hist_in);
    w_sig(w, f->hist_out);
    w_byte(w, f->failed_in);
    w_byte(w, f->failed_out);
    w_byte(w, f->uses_line);
    w_byte(w, f->save_line);
    w_byte(w, f->d_blind);
    w_var(w, f->npcells);
    w_blob(w, f->pcells, f->npcells_bytes);
    w_sig(w, f->max_print_line);
    w_sig(w, f->line);
    w_sig(w, f->end_lines);
    w_var(w, f->ncells);
    w_blob(w, f->cells, f->ncells_bytes);
    w_blob(w, f->cmask, f->ncells);
    w_byte(w, f->kids == SPAN_FAR);
    if (f->kids == SPAN_FAR) {
        w_var(w, f->ntoks);
        uint32_t previous = 0;
        for (uint32_t k = 0; k < f->ntoks; ++k) {
            w_var(w, f->toks[k] - previous);       /* (sorted and unique, from 1) */
            previous = f->toks[k];
        }
        w_far_ref(v, w, &f->far);
    }
    w_byte(w, u->span_sl != NULL);
    if (u->span_sl != NULL) {
        for (uint32_t k = 0; k < f->n_in_bounds; ++k) {
            w_sig(w, u->span_sl[k]);
        }
    }
    w_var(w, u->nadj);
    for (uint32_t k = 0; k < u->nadj; ++k) {
        const SpanAdj *a = &u->span_adj[k];
        w_var(w, a->cell);
        w_var(w, a->start_l);
        w_sig(w, a->start_v);
        w_var(w, a->end_l);
        w_sig(w, a->end_v);
    }
}

/* A unit of a timeline; `frame_ref`: its frame's reference (a session's pool of frames, or a far record's one frame). */
static void w_unit(Saver *v, W *w, const Unit *u, uint64_t frame_ref) {
    w_var(w, u->np);
    for (uint32_t p = 0; p < u->np; ++p) {
        const Piece *pc = &u->pc[p];
        w_var(w, pool_ref(&v->bodies, pc->body) - 1);
        size_t at = 0;
        for (int part = 0; part < 2; ++part) {
            uint32_t count = pc->nov;
            if (part == 1) {
                count = pc->nnv;
            }
            w_var(w, count);
            for (uint32_t k = 0; k < count; ++k) {
                const Ov *o = &pc->ov[at];
                at += 1;
                w_var(w, o->index);
                w_var(w, o->level);
                w_sig(w, o->value);
            }
        }
        size_t nb = 0;
        for (uint32_t k = 0; k < pc->body->nstart; ++k) {
            if (pc->body->sstart[k].kind == SAVE_BOUNDARY) {
                w_sig(w, pc->sl[nb]);
                nb += 1;
            }
        }
    }
    w_var(w, u->src_start);
    w_var(w, u->src_end);
    w_sig(w, u->line);
    w_var(w, frame_ref);
    w_byte(w, u->moves);
    w_byte(w, u->fresh);
    w_sig(w, u->fresh_limit);
    w_byte(w, u->fresh_char);
    w_byte(w, u->closer);
    w_var(w, u->end_depth);
    w_sig(w, u->end_line);
    w_var(w, u->ahead_end);
    w_byte(w, u->gives_back);
    w_var(w, u->ahead_tok);
    w_byte(w, u->opens);
    w_var(w, u->opens_base);
    w_var(w, u->log_start);
    w_scal(w, &u->start);
    w_sig(w, u->history);
    w_byte(w, u->failed);
    w_byte(w, u->refused);
    w_var(w, pool_ref(&v->boxsets, u->boxes));
    w_var(w, pool_ref(&v->loops, u->loop));
    w_var(w, u->loop_keep);
    w_byte(w, u->loop_end);
    w_byte(w, u->loop_ctx);
    w_byte(w, u->cond_reads);
    if (u->cond_reads) {
        w_conds(w, u->cond_in);
        w_conds(w, u->cond_out);
    }
    w_byte(w, u->span != NULL);
    if (u->span != NULL) {
        w_span(v, w, u);
    }
}

static void w_units(Saver *v, W *w) {
    const Rec *R = v->R;
    w_var(w, R->nunits);
    for (size_t i = 0; i < R->nunits; ++i) {
        const Unit *u = &R->units[i];
        w_unit(v, w, u, pool_ref(&v->frames, u->frame));
    }
}

/* The payload of the session file: false (with v->err) when the session holds something that is not saved. */
/* The PDF writer's cache (pdfout.c): the serialised pages, images and font blocks of the last file written. */
static void w_pdf_cache(Saver *v, W *w) {
    const TexState *s = v->s;
    size_t npages = pdf_cached_pages(s);
    w_var(w, npages);
    for (size_t i = 0; i < npages; ++i) {
        PdfCachedPage e;
        pdf_cached_page(s, i, &e);
        w_var(w, pool_ref(&v->items, e.item) - 1);
        w_var(w, e.nf);
        for (size_t k = 0; k < e.nf; ++k) {
            w_sig(w, e.fid[k]);
            w_sig(w, e.fnum[k]);
        }
        w_blob(w, e.body, e.len);
        w_bytes(w, e.digest, sizeof e.digest);
    }
    size_t nimages = pdf_cached_images(s);
    w_var(w, nimages);
    for (size_t i = 0; i < nimages; ++i) {
        PdfCachedImage e;
        pdf_cached_image(s, i, &e);
        w_var(w, pool_ref(&v->items, e.item) - 1);
        w_sig(w, e.level);
        w_sig(w, e.num);
        w_sig(w, e.num2);
        w_sig(w, e.count0);
        w_blob(w, e.body, e.len);
        w_bytes(w, e.digest, sizeof e.digest);
        w_var(w, e.nobj);
        w_var(w, e.objnum[0]);
        w_var(w, e.objnum[1]);
        w_var(w, e.off[0]);
        w_var(w, e.off[1]);
        if (e.pdf_off == NULL) {
            w_byte(w, 0);
        } else {
            w_byte(w, 1);
            for (size_t k = 0; k < e.nobj; ++k) {
                w_var(w, e.pdf_off[k]);
            }
        }
    }
    size_t nfonts = pdf_cached_fonts(s);
    w_var(w, nfonts);
    for (size_t i = 0; i < nfonts; ++i) {
        PdfCachedFont e;
        pdf_cached_font(s, i, &e);
        w_opt_str(w, e.tfm);
        w_sig(w, e.level);
        w_sig(w, e.tfont);
        w_var(w, e.obj);
        w_var(w, e.desc_obj);
        w_var(w, e.tu_obj);
        w_byte(w, e.owner);
        w_byte(w, e.subset);
        w_byte(w, e.all_glyphs);
        w_bytes(w, e.tag, sizeof e.tag);
        w_bytes(w, e.chars, sizeof e.chars);
        w_bytes(w, e.enc_chars, sizeof e.enc_chars);
        w_blob(w, e.names, e.names_length);
        w_blob(w, e.attr, e.attr_length);
        w_blob(w, e.body, e.len);
        w_bytes(w, e.digest, sizeof e.digest);
        for (int k = 0; k < 3; ++k) {
            w_var(w, e.offs[k]);
        }
    }
    /* the stream memo (5.50); the deflate its bytes were made with is part of the identity */
    size_t nstreams = pdf_cached_streams(s);
    w_var(w, nstreams);
    for (size_t i = 0; i < nstreams; ++i) {
        PdfCachedStream e;
        pdf_cached_stream(s, i, &e);
        w_byte(w, (uint8_t)e.kind);
        w_byte(w, (uint8_t)e.level);
        w_var(w, e.last_use);
        w_blob(w, e.plain, e.plain_length);
        w_blob(w, e.packed, e.packed_length);
    }
}

/* Writes the sections of the payload (SEC_*), and the counts they share. */
static bool session_encode(Saver *v, W *sections, uint64_t *shared) {
    Rec *R = v->R;
    W *w = &sections[SEC_MAIN];
    TexState *s = v->s;
    if (s->cond_length != 0 || s->input_length != 0 || s->oscript.count != 0 || s->nest_len > 1) {
        v->err = "the interpreter is inside a command";
        return false;
    }
    collect_all(v);
    if (v->err != NULL) {
        return false;
    }
    W id = {0};
    identity_bytes(R, &id);
    w_blob(w, id.d, id.n);
    free(id.d);
    /* the moment the session started (5.44: a session of another day is not used without SOURCE_DATE_EPOCH) */
    w_sig(w, s->start_time);
    w_byte(w, s->start_utc);
    /* what the format brought */
    w_var(w, v->names0);
    w_var(w, v->glue0);
    w_var(w, v->blobs0);
    w_var(w, v->vchains0);
    w_var(w, v->fonts0);
    w_var(w, v->fid0);
    w_var(w, v->fcs0);
    w_var(w, v->hyph0);
    w_var(w, v->ident0);
    /* the recorder's names: line marks and file names, which tokens and frames refer to */
    w_var(w, R->nline_ids);
    w_var(w, R->nfnames);
    for (uint32_t i = 0; i <= R->nline_ids; ++i) {
        uint32_t file = 0;
        if (i > 0 && i < R->line_file_cap) {
            file = R->line_file[i];         /* (id 0 names no line: its entry was never set) */
        }
        w_var(w, file);
    }
    for (size_t i = 0; i < R->nfnames; ++i) {
        w_opt_str(w, R->fnames[i]);
    }
    /* names */
    w_var(w, s->names.count);
    for (size_t i = v->names0; i < s->names.count; ++i) {
        NameId nid = (NameId)(NAME_FIRST_MULTI + i);
        size_t length = 0;
        const uint8_t *text = name_text(&s->names, nid, &length);
        bool hidden = name_find(&s->names, text, length) != nid;
        w_byte(w, hidden);
        w_blob(w, text, length);
    }
    /* glue */
    w_var(w, s->gluetab.count);
    for (size_t i = v->glue0; i < s->gluetab.count; ++i) {
        const GlueSpec *g = &s->gluetab.specs[i];
        w_sig(w, g->width);
        w_sig(w, g->stretch);
        w_sig(w, g->shrink);
        w_byte(w, g->stretch_order);
        w_byte(w, g->shrink_order);
        w_byte(w, g->fresh);
    }
    /* file contents, virtual-file chains, paths, virtual files */
    w_var(w, s->blobs.count);
    for (size_t i = v->blobs0; i < s->blobs.count; ++i) {
        if (i == 0) {
            continue;
        }
        w_blob(w, s->blobs.items[i].data, s->blobs.items[i].length);
    }
    w_var(w, s->vchains.count);
    for (size_t i = v->vchains0; i < s->vchains.count; ++i) {
        if (i == 0) {
            continue;
        }
        w_var(w, s->vchains.items[i].parent);
        w_blob(w, s->vchains.items[i].bytes, s->vchains.items[i].length);
    }
    w_var(w, s->fpath_count);
    for (size_t i = 0; i < s->fpath_count; ++i) {
        w_opt_str(w, s->fpaths[i]);
        w_byte(w, s->fpath_kinds[i]);
    }
    w_var(w, s->vfile_count);
    for (size_t i = 0; i < s->vfile_count; ++i) {
        w_opt_str(w, s->vfiles[i].name);
        w_blob(w, s->vfiles[i].data.data, s->vfiles[i].data.length);
    }
    /* fonts */
    w_var(w, s->nfonts);
    for (size_t i = v->fonts0; i < s->nfonts; ++i) {
        w_font(w, s->fonts[i]);
    }
    /* the format's fonts are not written, but the control sequence that stands for one in \the\font is made the first time it is
     * asked for (font_cs) and kept in the font */
    for (size_t i = 0; i < v->fonts0; ++i) {
        if (s->fonts[i]->cs == NAME_NONE) {
            w_var(w, 0);
        } else {
            w_var(w, (uint64_t)s->fonts[i]->cs + 1);
        }
    }
    w_var(w, s->nfid);
    for (size_t i = v->fid0; i < s->nfid; ++i) {
        w_opt_str(w, s->fid_text[i]);
    }
    w_var(w, s->nfcs);
    for (size_t i = v->fcs0; i < s->nfcs; ++i) {
        w_var(w, s->fcs[i].id);
        w_sig(w, s->fcs[i].font);
    }
    /* hyphenation and identity nodes */
    w_node_table(v, w, &s->hyph, v->hyph0);
    w_node_table(v, w, &s->ident, v->ident0);
    /* shared objects, in sections of their own */
    w_tok_pool(v, &sections[SEC_TOKS]);
    w_node_pool(v, &sections[SEC_NODES]);
    w_item_pool(v, &sections[SEC_ITEMS]);
    shared[SHARED_NAMES] = s->names.count;
    shared[SHARED_LINE_IDS] = R->nline_ids;
    shared[SHARED_FONTS] = s->nfonts;
    shared[SHARED_GLUE] = s->gluetab.count;
    /* the holder table of token lists and boxes */
    const TokTable *t = &s->toktab;
    w_var(w, t->count);
    for (size_t i = 1; i < t->count; ++i) {
        if (t->lists[i] != NULL) {
            w_byte(w, 1);
            w_var(w, pool_ref(&v->toks, t->lists[i]) - 1);
        } else if (t->boxes[i] != NULL) {
            w_byte(w, 2);
            w_var(w, pool_ref(&v->objs, t->boxes[i]) - 1);
        } else {
            w_byte(w, 0);
            continue;
        }
        w_var(w, t->refs[i]);
        w_var(w, t->rrefs[i]);
    }
    w_var(w, t->free_count);
    for (size_t i = 0; i < t->free_count; ++i) {
        w_var(w, t->free_list[i]);
    }
    /* cells, as they differ from a state fresh from the format */
    TexState *base = rec_format_state(R);
    if (base == NULL) {
        v->err = "the format does not load again";
        return false;
    }
    for (int r = 0; r < REGION_COUNT_; ++r) {
        const Region *reg = &s->regions[r];
        w_var(w, reg->size);
        w_cells(w, reg, &base->regions[r]);
    }
    state_free(base);
    /* the save stack, the transcript, the interpreter's scalars */
    w_var(w, s->save_length);
    for (size_t i = 0; i < s->save_length; ++i) {
        w_entry(w, &s->save[i]);
    }
    w_blob(w, s->logbuf.data, s->logbuf.length);
    w_sig(w, s->file_offset);
    w_sig(w, s->term_offset);
    w_sig(w, s->open_parens);
    w_sig(w, s->align_state);
    w_sig(w, s->group_depth);
    w_sig(w, s->cur_group);
    w_sig(w, s->error_count);
    w_sig(w, s->history);
    w_byte(w, s->failed);
    w_opt_str(w, s->terminal_line);
    w_byte(w, s->terminal_read);
    w_sig(w, s->terminal_endline);
    w_byte(w, s->terminal_endline_known);
    w_var(w, s->file_serial);
    /* the shipped items */
    size_t nitems = 0;
    PdfItem *const *items = pdf_items(s, &nitems);
    w_var(w, nitems);
    for (size_t i = 0; i < nitems; ++i) {
        w_var(w, pool_ref(&v->items, items[i]) - 1);
    }
    w_pdf_cache(v, w);
    /* the timeline */
    w_frames(v, w);
    w_loops(v, w);
    w_boxsets(v, w);
    w_bodies(v, &sections[SEC_BODIES]);
    w_units(v, w);
    w_var(w, R->header_len);
    w_sig(w, R->committed_history);
    w_sig(w, R->committed_status);
    w_blob(w, R->source, R->source_len);
    w_var(w, R->nfcommit);
    for (size_t i = 0; i < R->nfcommit; ++i) {
        w_sig(w, R->fcommit[i]);
    }
    w_var(w, R->nline_commit);
    for (size_t i = 0; i < R->nline_commit; ++i) {
        w_sig(w, R->line_commit[i]);
    }
    return true;
}

/* Writes the parts of the file atomically: a temporary file in the same directory, renamed over the old one. */
/* Writes the parts one after the other to `fd` from where it stands, then the far section: each far item's record copied from the far
 * store, checked as it is read (5.87). */
static bool write_parts(int fd, const uint8_t *const *parts, const size_t *lengths, size_t nparts, const StoreRef *const *far, size_t nfar,
                        uint64_t far_bytes, const char **why) {
    bool ok = true;
    for (size_t k = 0; k < nparts && ok; ++k) {
        size_t done = 0;
        while (done < lengths[k]) {
            ssize_t n = write(fd, parts[k] + done, lengths[k] - done);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                *why = strerror(errno);
                ok = false;
                break;
            }
            done += (size_t)n;
        }
    }
    /* the far section: each far item's record copied from the far store, checked as it is read (5.87) */
    uint64_t base = 0;
    for (size_t k = 0; k < nparts; ++k) {
        base += lengths[k];
    }
    uint64_t at = 0;
    for (size_t k = 0; k < nfar && ok; ++k) {
        if (!store_copy_out(far[k], fd, base, &at)) {
            *why = "a far record could not be read back or written";
            ok = false;
        }
    }
    if (ok && at != far_bytes) {
        *why = "the far section is not the length its records say";
        ok = false;
    }
    return ok;
}

static bool write_file(const char *path, const uint8_t *const *parts, const size_t *lengths, size_t nparts, const StoreRef *const *far,
                       size_t nfar, uint64_t far_bytes, const char **why) {
    size_t size = strlen(path) + 32;
    char *temp = xmalloc(size);
    snprintf(temp, size, "%s.%ld.tmp", path, (long)getpid());
    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        *why = strerror(errno);
        free(temp);
        return false;
    }
    bool ok = write_parts(fd, parts, lengths, nparts, far, nfar, far_bytes, why);
    if (close(fd) != 0 && ok) {
        *why = strerror(errno);
        ok = false;
    }
    if (ok && rename(temp, path) != 0) {
        *why = strerror(errno);
        ok = false;
    }
    if (!ok && unlink(temp) != 0 && errno != ENOENT) {
        fprintf(stderr, "NuTeX: cannot remove %s: %s\n", temp, strerror(errno));
    }
    free(temp);
    return ok;
}

/* Keeps the sessions of the cache directory within SESSION_CACHE_FILES files and SESSION_CACHE_BYTES bytes, the least recently used
 * going first (a load touches its file), and removes sessions unused for SESSION_MAX_AGE_S and temporary files left a day ago by a
 * writer that died. `keep` is never removed. */
static void session_cache_trim(const char *dir, const char *keep) {
    CacheBound bound;
    bound.prefix = "session-";
    bound.max_files = SESSION_CACHE_FILES;
    bound.max_bytes = SESSION_CACHE_BYTES;
    bound.max_age_s = SESSION_MAX_AGE_S;
    cache_trim(dir, &bound, keep);
}

static void base_counts_of(const TexState *s, BaseCounts *b) {
    b->names = s->names.count;
    b->glue = s->gluetab.count;
    b->blobs = s->blobs.count;
    b->vchains = s->vchains.count;
    b->fonts = s->nfonts;
    b->fid = s->nfid;
    b->fcs = s->nfcs;
    b->hyph = s->hyph.count;
    b->ident = s->ident.count;
}

void rec_base_counts(Rec *R) {
    base_counts_of(R->s, &R->base);
}

/* Saves the session in the calling process: to `path` (written beside it, then renamed), or, for a repack (path NULL), to `fd` with
 * far references in place (Saver.far_in_place) and no far section. Returns false with *why when it was not written. */
static bool save_now(Rec *R, const char *path, int fd, const BaseCounts *base, const char **why, size_t *bytes) {
    rec_shadow_drop(R);
    Saver v;
    memset(&v, 0, sizeof v);
    v.far_in_place = path == NULL;
    v.R = R;
    v.s = R->s;
    v.names0 = base->names;
    v.glue0 = base->glue;
    v.blobs0 = base->blobs;
    v.vchains0 = base->vchains;
    v.fonts0 = base->fonts;
    v.fid0 = base->fid;
    v.fcs0 = base->fcs;
    v.hyph0 = base->hyph;
    v.ident0 = base->ident;
    W sections[SEC_COUNT];
    memset(sections, 0, sizeof sections);
    uint64_t shared[SHARED_COUNT] = {0};
    bool ok = session_encode(&v, sections, shared);
    pool_free(&v.toks);
    pool_free(&v.objs);
    pool_free(&v.items);
    pool_free(&v.bodies);
    pool_free(&v.frames);
    pool_free(&v.loops);
    pool_free(&v.boxsets);
    if (!ok) {
        *why = v.err;
        for (int k = 0; k < SEC_COUNT; ++k) {
            free(sections[k].d);
        }
        free(v.far);
        return false;
    }
    uint8_t table[SESSION_TABLE_BYTES];
    uint64_t offset = SESSION_TABLE_BYTES;
    for (int k = 0; k < SEC_COUNT; ++k) {
        put_u64le(table + 24 * k, offset);
        put_u64le(table + 24 * k + 8, sections[k].n);
        put_u64le(table + 24 * k + 16, checksum(sections[k].d, sections[k].n));
        offset += sections[k].n;
    }
    for (int k = 0; k < SHARED_COUNT; ++k) {
        put_u64le(table + SEC_COUNT * 24 + 8 * k, shared[k]);
    }
    uint8_t header[SESSION_HEADER_BYTES];
    memcpy(header, SESSION_MAGIC, 8);
    for (int i = 0; i < 4; ++i) {
        header[8 + i] = (uint8_t)((uint32_t)SESSION_VERSION >> (8 * i));
    }
    put_u64le(header + 12, offset);
    put_u64le(header + 20, checksum(table, sizeof table));
    put_u64le(header + 28, v.far_bytes);
    const uint8_t *parts[2 + SEC_COUNT];
    size_t lengths[2 + SEC_COUNT];
    parts[0] = header;
    lengths[0] = sizeof header;
    parts[1] = table;
    lengths[1] = sizeof table;
    for (int k = 0; k < SEC_COUNT; ++k) {
        parts[2 + k] = sections[k].d;
        lengths[2 + k] = sections[k].n;
    }
    if (path != NULL) {
        ok = write_file(path, parts, lengths, 2 + SEC_COUNT, v.far, v.nfar, v.far_bytes, why);
    } else {
        ok = write_parts(fd, parts, lengths, 2 + SEC_COUNT, v.far, v.nfar, v.far_bytes, why);
    }
    free(v.far);
    *bytes = sizeof header + (size_t)offset + (size_t)v.far_bytes;
    for (int k = 0; k < SEC_COUNT; ++k) {
        free(sections[k].d);
    }
    return ok;
}

/* ---- loading ---- */

/* What a body refers to that only the main thread can check (settle_bodies): its writes, save entries, script and file operations
 * are counted in the body only once they are checked, so that a body freed before then gives back nothing it does not hold. */
typedef struct {
    uint32_t nwrites, nstart, nend, nscript, nvops;
    size_t refs_at;                 /* its file operations' item references, then its script's node references, in Part.refs */
} BodyPending;

/* A part of the payload decoded on a thread of its own (5.47): the pools of token lists, nodes and shipped items (one after the other,
 * the nodes once the state exists), or the bodies. It is checked against the counts of the table, which the main section must give
 * alike (shared_ok). */
typedef struct {
    Rd r;
    const char *why;
    size_t names_count;
    uint32_t nline_ids;
    size_t nfonts, nglue;
    NodeRegistry *nodes;            /* the state's, for the node pool */
    const uint8_t *sections[SEC_COUNT];
    size_t lengths[SEC_COUNT];
    uint64_t sums[SEC_COUNT];
    /* the pools */
    TokList **toks;
    size_t ntoks;
    void **objs;
    uint8_t *obj_kinds;
    size_t nobjs;
    PdfItem **items;
    size_t nitems;
    /* Only the body reader uses the recorder's read pool until it is joined. */
    Rec *read_owner;
    Body **bodies;
    BodyPending *pending;
    size_t nbodies;
    uint64_t *refs;
    size_t nrefs, refcap;
    uint16_t far_file;              /* the session's far section in the far store (5.87), 0 without one, and its length */
    uint64_t far_length;
    bool far_in_place;              /* a repack's: far references name the far store's files and places (Saver.far_in_place) */
    bool heap;                      /* the sections are in a buffer of the heap (a far record's units, 5.92): never given back by page */
} Part;

typedef struct {
    Rec *R;
    TexState *s;
    Rd r;
    const char *why;
    size_t ntoks, nobjs, nitems, nframes, nboxsets, nbodies, nloops;
    TokList **toks;
    void **objs;
    uint8_t *obj_kinds;
    PdfItem **items;
    Frame **frames;
    Loop **loops;
    BoxSet **boxsets;
    Body **bodies;
    BodyPending *pending;
    uint64_t *refs;
    size_t nrefs;
    uint32_t nline_ids;
    /* the parts decoded on threads of their own, and the threads (a thread not started did its work in the main thread) */
    Part tok_part, node_part, item_part, body_part;
    pthread_t tok_thread, node_thread, item_thread, body_thread;
    bool tok_started, node_started, item_started, body_started;
    bool pools_taken, bodies_taken;
    /* NUTEX_SESSION_DEBUG: the time each part of the load took */
    bool debug;
    double lap_start;
    char laps[512];
    size_t laps_length;
    uint16_t far_file;              /* (as in Part) */
    uint64_t far_length;
    bool far_in_place;
    /* a far record of a span's units (span_children_decode): the boxes of the table its values named where it was made (box_old,
     * rising) and where the same boxes are now (box_new); none for a session */
    uint32_t *box_old, *box_new;
    size_t nbox;
} Loader;

/* Notes the time since the last lap under `part` (NUTEX_SESSION_DEBUG). */
static void lap(Loader *L, const char *part) {
    if (!L->debug) {
        return;
    }
    double now = now_ms();
    size_t room = sizeof L->laps - L->laps_length;
    int n = snprintf(L->laps + L->laps_length, room, " %s %.1f", part, now - L->lap_start);
    if (n > 0 && (size_t)n < room) {
        L->laps_length += (size_t)n;
    }
    L->lap_start = now;
}

static bool fail(Loader *L, const char *why) {
    if (L->why == NULL) {
        L->why = why;
    }
    L->r.bad = true;
    return false;
}

static ALWAYS_INLINE bool tok_ok(size_t names_count, uint32_t nline_ids, Token t) {
    if (TOK_IS_CS(t)) {
        uint32_t id = TOK_CS_ID(t);
        return id < NAME_FIRST_MULTI + names_count;
    }
    if (TOK_IS_LINE_MARK(t)) {
        uint32_t id = TOK_LINE_MARK_ID(t);
        return id >= 1 && id <= nline_ids;
    }
    return true;
}

static bool token_ok(const Loader *L, Token t) {
    return tok_ok(L->s->names.count, L->nline_ids, t);
}

/* Tokens in the main section (a frame's token levels): a copy the caller owns, NULL when damaged. */
static Token *r_tokens(Loader *L, size_t *count) {
    Rd *r = &L->r;
    size_t n = r_count(r, SIZE_MAX, 1);
    *count = 0;
    if (r->bad) {
        return NULL;
    }
    Token *tokens = xmalloc((n + 1) * sizeof *tokens);
    for (size_t i = 0; i < n; ++i) {
        uint64_t t = r_uptr(r, UINT32_MAX);
        if (!token_ok(L, (Token)t)) {
            r->bad = true;
        }
        tokens[i] = (Token)t;
    }
    if (r->bad) {
        free(tokens);
        return NULL;
    }
    *count = n;
    return tokens;
}

static bool part_fail(Part *p, const char *why) {
    if (p->why == NULL) {
        p->why = why;
    }
    p->r.bad = true;
    return false;
}

static bool name_ok(const Loader *L, uint64_t id) {
    if (id == NAME_NONE) {
        return true;
    }
    return id < NAME_FIRST_MULTI + L->s->names.count;
}

/* Bounds on what PSEUDO cells and nodes hold, which the engine indexes by (5.52): pdfTeX's largest object number; insertion classes
 * (\insert255 is an error); mark classes (e-TeX's \marks); colour stacks, whose cells PS_CSTACK_BASE + 2n and + 2n + 1 lie below
 * PS_CSTACK_END; the position in the random batch (55 values, then the position, state.h). */
enum { OBJ_NUM_MAX = 8388607, INSERT_CLASS_MAX = 254, MARK_CLASS_MAX = 32767, RANDOM_BATCH_WORDS = 55 };
#define CSTACK_COUNT_MAX ((PS_CSTACK_END - PS_CSTACK_BASE) / 2 - 1)

/* An insertion record (page.c, PageIns: class, type, height, then four positions, each an index plus one or 0): a class that
 * exists, a type that does, positions that are not negative. Whether they lie in the page is checked against the page list
 * (page_positions_ok) for the state the session holds; a record a replay puts back is checked where it is used (page.c, fire_up). */
static bool insertion_record_ok(const Token *words) {
    int32_t n = (int32_t)words[0];
    int32_t type = (int32_t)words[1];
    if (n < 0 || n > INSERT_CLASS_MAX) {
        return false;
    }
    if (type != 0 && type != 1) {
        return false;
    }
    for (int k = 3; k < PAGE_INS_WORDS; ++k) {
        if ((int32_t)words[k] < 0) {
            return false;
        }
    }
    return true;
}

/* Whether a list of values has the form the cell's readers rely on: a shape n, then n pairs of dimensions; a penalty array n, then
 * n numbers (both with n at least 1: a shape of no lines is entry 0); whole insertion records, each one that can be. */
static bool values_fit(Cell cell, const TokList *list) {
    uint32_t which = CELL_INDEX(cell);
    if (list->length == 0) {
        return false;
    }
    uint64_t n = list->tokens[0];
    if (which == PS_PARSHAPE) {
        return n >= 1 && list->length == 2 * n + 1;
    }
    if (which >= PS_INTERLINEPENALTIES && which <= PS_DISPLAYWIDOWPENALTIES) {
        return n >= 1 && list->length == n + 1;
    }
    if (which == PS_PAGE_INS) {
        if (list->length % PAGE_INS_WORDS != 0) {
            return false;
        }
        for (uint32_t at = 0; at < list->length; at += PAGE_INS_WORDS) {
            if (!insertion_record_ok(list->tokens + at)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool ident_id_ok(const TexState *s, Value value) {
    return value >= 0 && (uint64_t)value < s->ident.count;
}

/* The PSEUDO cells whose values the engine indexes by: each in its range. The tables they index (fonts, identity nodes) only grow,
 * so the bound holds for a value of any time, the state's or one a record puts back. */
static bool pseudo_value_ok(const TexState *s, uint32_t which, Value value) {
    if (which == PS_MARK_MAX) {
        return value >= 0 && value <= MARK_CLASS_MAX;
    }
    if (which == PS_FONT_PTR || which == PS_BADFONT || which == PS_PDF_USED_TOP) {
        return value >= 0 && (uint64_t)value <= s->nfonts;
    }
    if (which == PS_FONTBIG_TOP) {
        return value >= 0 && value < (Value)FONTBIG_MAX;
    }
    if (which == PS_CPCODE_TOP) {
        return value >= 0 && value <= (Value)CPCODE_MAX;
    }
    if (which == PS_CSTACK_COUNT) {
        return value >= 0 && value <= CSTACK_COUNT_MAX;
    }
    if (which == PS_RANDOM_STATE + RANDOM_BATCH_WORDS) {
        return value >= 0 && value <= RANDOM_BATCH_WORDS;
    }
    if (which == PS_BEST_PAGE_BREAK) {
        return value >= 0 && value <= INT32_MAX;
    }
    if (which == PS_OBJPTR || which == PS_OBJSTM_OBJS) {
        return value >= 0 && value <= OBJ_NUM_MAX;
    }
    if (which == PS_OBJCOMPRESS) {
        return value >= 0 && value <= 4;
    }
    if (which == PS_TGROUP) {
        return value >= 0 && value <= 2;
    }
    if (which == PS_LINKTOP || which == PS_LASTMATCH || which == PS_SHIPCARRY) {
        return ident_id_ok(s, value);
    }
    if (which >= PS_CSTACK_BASE && which < PS_CSTACK_END) {
        return ident_id_ok(s, value);
    }
    if (which >= PS_PAGEOBJ_BASE && which < PS_DESTSEEN_BASE) {
        /* (the object numbers reserved for pages and numbered destinations, PS_PAGEOBJ_BASE and PS_DESTOBJ_BASE) */
        return value >= 0 && value <= OBJ_NUM_MAX;
    }
    if (which >= PS_DESTSEEN_BASE && which < PS_DESTSEEN_BASE + PS_DESTSEEN_BUCKETS) {
        return ident_id_ok(s, value);
    }
    if (which >= PS_DESTNUM_BASE && which < PS_DESTNUM_BASE + PS_DESTSEEN_BUCKETS) {
        return ident_id_ok(s, value);
    }
    if (which >= PS_PDFDOC_BASE && which < PS_PDFDOC_BASE + PS_PDFDOC_BUCKETS) {
        return ident_id_ok(s, value);
    }
    if (which >= PS_DVNAMED_BASE && which < PS_DVNAMED_BASE + PS_DVNAMED_BUCKETS) {
        return ident_id_ok(s, value);
    }
    if (which >= PS_FORMTEXT_BASE && which < PS_FORMTEXT_BASE + PS_FORM_LIMIT) {
        return ident_id_ok(s, value);
    }
    if (which >= PS_MAPSEEN_BASE && which < PS_MAPSEEN_BASE + PS_MAPSEEN_BUCKETS) {
        return ident_id_ok(s, value);
    }
    return true;
}

/* The table entry a cell's value refers to (or 0): a live entry of the kind the cell holds (cell_entry_kind), so that tokens are
 * never read from a list of values (whose numbers are not checked as tokens) nor a list from a box. */
static bool entry_index_ok(const TexState *s, Cell cell, uint32_t index) {
    if (index == 0) {
        return true;
    }
    const TokTable *t = &s->toktab;
    if (index >= t->count) {
        return false;
    }
    const TokList *list = t->lists[index];
    switch (cell_entry_kind(cell)) {
    case ENTRY_NONE:
        return false;
    case ENTRY_TOKENS:
        return list != NULL && list->kind == TOKLIST_TOKENS;
    case ENTRY_VALUES:
        return list != NULL && list->kind == TOKLIST_VALUES && values_fit(cell, list);
    case ENTRY_BOX:
        return t->boxes[index] != NULL;
    }
    return false;
}

static bool value_ok(const TexState *s, Cell cell, Value value) {
    CellRegion region = CELL_REGION(cell);
    if ((int)region >= REGION_COUNT_) {
        return false;
    }
    const Region *reg = &s->regions[region];
    if (reg->holds_toks) {
        uint32_t index = cell_tok_index(cell, value);
        if (!entry_index_ok(s, cell, index)) {
            return false;
        }
    }
    uint32_t i = CELL_INDEX(cell);
    switch (region) {
    case REGION_GLUE:
    case REGION_MUGLUE:
    case REGION_SKIP:
    case REGION_MUSKIP:
        return value >= 0 && (uint64_t)value < s->gluetab.count;
    case REGION_FONTSEL:
        return value >= 0 && (uint64_t)value < s->nfonts;
    case REGION_FILE:
        if (i % 2 == 0) {
            return value == 0 || (value > 0 && (uint64_t)value < s->blobs.count);
        }
        return true;
    case REGION_VFILE:
        return value == 0 || (value > 0 && (uint64_t)value < s->vchains.count);
    case REGION_PSEUDO:
        return pseudo_value_ok(s, i, value);
    case REGION_MEANING:
    case REGION_INT:
    case REGION_DIMEN:
    case REGION_TOKS:
    case REGION_COUNT:
    case REGION_DIMENREG:
    case REGION_TOKSREG:
    case REGION_BOX:
    case REGION_CATCODE:
    case REGION_LCCODE:
    case REGION_UCCODE:
    case REGION_SFCODE:
    case REGION_MATHCODE:
    case REGION_DELCODE:
    case REGION_FONTPAR:
    case REGION_HYPH:
    case REGION_STREAM:
    case REGION_FONTBIG:
    case REGION_FONTCODE:
    case REGION_FONTEF:
    case REGION_FONTEXP:
    case REGION_LINE:
    case REGION_CHARCLASS:
    case REGION_INTERCHAR:
    case REGION_CPCODE:
    case REGION_COUNT_:
        return true;
    }
    return true;
}

/* A cell of a write, a save entry or a box record: one that exists. */
static bool cell_ok(const TexState *s, uint64_t cell) {
    if (cell > UINT32_MAX) {
        return false;
    }
    CellRegion region = CELL_REGION((Cell)cell);
    if ((int)region >= REGION_COUNT_) {
        return false;
    }
    return CELL_INDEX((Cell)cell) < s->regions[region].size;
}

/* A conditional stack written by w_conds (one reference), or NULL when it is damaged: a limit is one of TeX's (0 below the outermost
 * conditional, IF_CODE to OR_CODE), a type is a code of \if... with or without \unless, a line is not negative. */
static Conds *r_conds(Rd *r) {
    size_t n = r_count(r, MAX_COUNT, 3);
    if (r->bad) {
        return NULL;
    }
    Conds *c = xcalloc(1, sizeof *c);
    c->refs = 1;
    if (n > 0) {
        c->entries = xmalloc(n * sizeof *c->entries);
    }
    c->length = n;
    for (size_t i = 0; i < n; ++i) {
        c->entries[i].limit = (int)r_range(r, 0, OR_CODE);
        c->entries[i].cur_if = (int)r_range(r, 0, 2 * UNLESS_CODE - 1);
        c->entries[i].line = (long)r_range(r, 0, LONG_MAX);
    }
    c->if_limit = (int)r_range(r, 0, OR_CODE);
    c->cur_if = (int)r_range(r, 0, 2 * UNLESS_CODE - 1);
    c->if_line = (long)r_range(r, 0, LONG_MAX);
    if (r->bad) {
        rec_conds_release(c);
        return NULL;
    }
    return c;
}

static void r_scal(Rd *r, Scal *c) {
    c->file_off = (int)r_range(r, INT_MIN, INT_MAX);
    c->term_off = (int)r_range(r, INT_MIN, INT_MAX);
    c->parens = (int)r_range(r, INT_MIN, INT_MAX);
    c->depth = (int)r_range(r, 0, INT_MAX);
    c->group = (int)r_range(r, 0, 255);
    c->align = (long)r_range(r, LONG_MIN, LONG_MAX);
    c->errors = (int)r_range(r, INT_MIN, INT_MAX);
}

static void r_write_raw(Rd *r, WriteRec *x) {
    x->cell = (Cell)r_uptr(r, UINT32_MAX);
    x->old_v = r_sig(r);
    x->new_v = r_sig(r);
    x->old_l = (uint32_t)r_uptr(r, UINT32_MAX);
    x->new_l = (uint32_t)r_uptr(r, UINT32_MAX);
}

/* A file operation (w_vops) but its item: the reference to it in the pool is returned. */
static uint64_t r_vop_raw(Rd *r, VOp *op, bool *has_name) {
    op->is_new = r_bool(r);
    op->vfile = (uint32_t)r_uptr(r, UINT32_MAX);
    *has_name = false;
    op->name = r_opt_str(r, has_name);
    op->bytes = r_blob_copy(r, &op->n);
    return r_var(r);
}

static void r_entry_raw(Rd *r, SaveEntry *e) {
    e->kind = r_byte(r);
    e->group = r_byte(r);
    e->level = (uint32_t)r_uptr(r, UINT32_MAX);
    e->cell = (Cell)r_uptr(r, UINT32_MAX);
    e->value = r_sig(r);
}

/* Whether a save entry decoded by r_entry_raw names what exists. */
static bool entry_ok(Loader *L, const SaveEntry *e) {
    if (e->kind == SAVE_RESTORE) {
        if (!cell_ok(L->s, e->cell) || !value_ok(L->s, e->cell, e->value)) {
            return fail(L, "a save entry names a cell or a value that does not exist");
        }
        return true;
    }
    if (e->kind == SAVE_TOKEN) {
        if (e->value < 0 || e->value > UINT32_MAX || !token_ok(L, (Token)e->value)) {
            return fail(L, "a save entry holds a token that does not exist");
        }
        return true;
    }
    if (e->kind == SAVE_BOUNDARY) {
        if (e->level != SAVE_LINE_OTHER && e->level != SAVE_LINE_UNIT) {
            return fail(L, "a group boundary of another kind");
        }
        return true;
    }
    return fail(L, "a save entry of no kind");
}

static bool r_entry(Loader *L, SaveEntry *e) {
    r_entry_raw(&L->r, e);
    if (L->r.bad) {
        return false;
    }
    return entry_ok(L, e);
}

/* The first n cells of a region (w_cells) over those of a state fresh from the format; each value it gives is checked. */
static bool r_cells(Loader *L, Region *reg, int reg_i, size_t n) {
    Rd *r = &L->r;
    size_t i = 0;
    for (;;) {
        size_t same = r_count(r, n - i, 0);
        size_t differ = r_count(r, n - i - same, 2);
        if (r->bad) {
            return false;
        }
        if (differ == 0) {
            return same == 0;
        }
        i += same;
        for (size_t k = 0; k < differ; ++k) {
            Value v = r_sig(r) + reg->deflt;
            uint32_t level = (uint32_t)r_uptr(r, UINT32_MAX);
            bool plain = v == 0 || v == reg->deflt;
            if (r->bad || (!plain && !value_ok(L->s, CELL(reg_i, i), v))) {
                return false;
            }
            reg->data[i] = v;
            reg->level[i] = level;
            i += 1;
        }
    }
}

static Font *r_font(Loader *L) {
    Rd *r = &L->r;
    TexState *s = L->s;
    Font *f = xcalloc(1, sizeof *f);
    f->name = r_str(r);
    f->area = r_str(r);
    f->size = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    f->dsize = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    f->blob = (uint32_t)r_uptr(r, UINT32_MAX);
    f->from_tree = r_bool(r);
    f->bc = (int)r_range(r, 0, 256);
    f->ec = (int)r_range(r, -1, 255);
    f->np = (int)r_range(r, 0, 100000);
    if (r->bad || f->blob >= s->blobs.count) {
        fail(L, "a font is damaged");
        return f;
    }
    f->param = xcalloc((size_t)f->np + 1, sizeof *f->param);
    for (int k = 0; k < f->np; ++k) {
        f->param[k] = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    }
    int nchars = 0;
    if (f->ec >= f->bc) {
        nchars = f->ec - f->bc + 1;
    }
    f->info = xcalloc((size_t)nchars + 1, sizeof *f->info);
    for (int k = 0; k < nchars; ++k) {
        CharInfo *c = &f->info[k];
        c->wd = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        c->ht = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        c->dp = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        c->ic = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        c->tag = r_byte(r);
        c->rem = r_byte(r);
        c->exists = r_bool(r);
        if (c->tag > EXT_TAG) {
            r->bad = true;
        }
    }
    f->nl = (int)r_range(r, 0, 1000000);
    if (r->bad) {
        fail(L, "a font is damaged");
        return f;
    }
    f->lk = xcalloc((size_t)f->nl + 1, sizeof *f->lk);
    for (int k = 0; k < f->nl; ++k) {
        f->lk[k].skip = r_byte(r);
        f->lk[k].next = r_byte(r);
        f->lk[k].op = r_byte(r);
        f->lk[k].rem = r_byte(r);
    }
    f->nk = (int)r_range(r, 0, 1000000);
    if (r->bad) {
        fail(L, "a font is damaged");
        return f;
    }
    f->kerns = xcalloc((size_t)f->nk + 1, sizeof *f->kerns);
    for (int k = 0; k < f->nk; ++k) {
        f->kerns[k] = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    }
    f->ne = (int)r_range(r, 0, 1000000);
    if (r->bad) {
        fail(L, "a font is damaged");
        return f;
    }
    f->ext = xcalloc((size_t)f->ne + 1, sizeof *f->ext);
    for (int k = 0; k < f->ne; ++k) {
        f->ext[k].top = r_byte(r);
        f->ext[k].mid = r_byte(r);
        f->ext[k].bot = r_byte(r);
        f->ext[k].rep = r_byte(r);
    }
    f->bchar_label = (long)r_range(r, -1, f->nl);
    f->bchar = (int)r_range(r, 0, NON_CHAR);
    f->false_bchar = (int)r_range(r, 0, NON_CHAR);
    uint64_t cs = r_var(r);
    if (cs == 0) {
        f->cs = NAME_NONE;
    } else {
        f->cs = (NameId)(cs - 1);
        if (!name_ok(L, cs - 1)) {
            r->bad = true;
        }
    }
    f->base1 = (int32_t)r_range(r, 0, MAX_FONTS);
    f->ratio = (int32_t)r_range(r, -EXP_OFFSET, EXP_RANGE - EXP_OFFSET - 1);
    f->src1 = (int32_t)r_range(r, 0, MAX_FONTS);
    f->copy_key = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    f->letterspace = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    f->ls_extra = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    f->is_ls = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
    f->vf1 = (int32_t)r_range(r, 0, MAX_FONTS);
    f->vf_local = (int32_t)r_range(r, 0, INT32_MAX);
    bool native = r_bool(r);
    if (r->bad) {
        fail(L, "a font is damaged");
        return f;
    }
    if (native) {
        uint32_t blob = (uint32_t)r_uptr(r, UINT32_MAX);
        int index = (int)r_uptr(r, 0xFFFF);
        uint32_t mapping_blob = (uint32_t)r_uptr(r, UINT32_MAX);
        char *path = r_str(r);
        if (r->bad || path == NULL) {
            free(path);
            fail(L, "a font is damaged");
            return f;
        }
        f->ot = otfont_saved(blob, index, mapping_blob, path);
        free(path);
        if (!otfont_reopen(s, f)) {
            fail(L, "a native font of the session cannot be opened again");
        }
    }
    return f;
}

static void font_drop(Font *f) {
    free(f->name);
    free(f->area);
    free(f->param);
    free(f->info);
    free(f->lk);
    free(f->kerns);
    free(f->ext);
    free(f);
}

static bool r_node_table(Loader *L, HyphTable *t, size_t base) {
    Rd *r = &L->r;
    size_t count = r_count(r, MAX_COUNT, 0);
    if (r->bad || t->count != base || count < base) {
        return fail(L, "the hyphenation or identity nodes do not follow the format's");
    }
    for (size_t i = base; i < count; ++i) {
        if (i == 0) {
            continue;
        }
        uint64_t parent = r_uptr(r, i - 1);
        uint8_t kind = r_byte(r);
        uint8_t lang = r_byte(r);
        size_t length = r_count(r, SIZE_MAX, 1);
        const uint8_t *data = r_bytes(r, length);
        if (r->bad || data == NULL) {
            return fail(L, "a hyphenation or identity node is damaged");
        }
        uint32_t id = hyph_table_append(t, (uint32_t)parent, kind, lang, data, length);
        if (id != i) {
            return fail(L, "a hyphenation or identity node is out of place");
        }
    }
    return true;
}

/* Object `ref` (1-based; 0 is none) of a pool, which must be of `kind` and come before object `below`; NULL with *why when it is not. */
static void *pool_obj_ref(void *const *objs, const uint8_t *kinds, uint64_t ref, uint8_t kind, size_t below, const char **why) {
    *why = NULL;
    if (ref == 0) {
        return NULL;
    }
    if (ref > below || kinds[ref - 1] != kind) {
        *why = "a node refers to an object that does not come before it";
        return NULL;
    }
    return objs[ref - 1];
}

/* A reference to a list of tokens of a pool of `ntoks` (never one of values); NULL with *why when it is not one. */
static TokList *pool_tok_ref(TokList *const *toks, size_t ntoks, uint64_t ref, const char **why) {
    *why = NULL;
    if (ref == 0) {
        return NULL;
    }
    if (ref > ntoks) {
        *why = "a reference to a token list that does not exist";
        return NULL;
    }
    TokList *list = toks[ref - 1];
    if (list->kind != TOKLIST_TOKENS) {
        *why = "a reference to a token list that holds values";
        return NULL;
    }
    return list;
}

static void *obj_ref(Loader *L, uint64_t ref, uint8_t kind, size_t below) {
    const char *why = NULL;
    void *obj = pool_obj_ref(L->objs, L->obj_kinds, ref, kind, below, &why);
    if (why != NULL) {
        fail(L, why);
    }
    return obj;
}

static TokList *tok_ref(Loader *L, uint64_t ref) {
    const char *why = NULL;
    TokList *list = pool_tok_ref(L->toks, L->ntoks, ref, &why);
    if (why != NULL) {
        fail(L, why);
    }
    return list;
}

/* ---- the parts decoded on threads of their own ---- */

static void *part_obj_ref(Part *p, uint64_t ref, uint8_t kind, size_t below) {
    const char *why = NULL;
    void *obj = pool_obj_ref(p->objs, p->obj_kinds, ref, kind, below, &why);
    if (why != NULL) {
        part_fail(p, why);
    }
    return obj;
}

static TokList *part_tok_ref(Part *p, uint64_t ref) {
    const char *why = NULL;
    TokList *list = pool_tok_ref(p->toks, p->ntoks, ref, &why);
    if (why != NULL) {
        part_fail(p, why);
    }
    return list;
}

static bool node_fields_ok(const Part *p, const Node *n) {
    bool known = n->type <= N_UNSET || n->type == N_CHAR;
    if (!known) {
        return false;
    }
    if (n->type == N_CHAR || n->type == N_LIGATURE || (n->type == N_KERN && n->subtype == SUB_MARGIN)) {
        if (n->font >= p->nfonts) {
            return false;
        }
    }
    if (n->type == N_GLUE) {
        if (n->b < 0 || (uint64_t)n->b >= p->nglue) {
            return false;
        }
    }
    if (n->type == N_RULE && n->subtype == RULE_IMAGE) {
        /* (the image's object number, which names the cell PS_IMGWRITTEN_BASE + a) */
        if (n->a < 1 || n->a > OBJ_NUM_MAX) {
            return false;
        }
    }
    return true;
}

/* Starts decoding a section: false when its checksum does not hold. */
static bool part_open(Part *p, int section) {
    p->r = (Rd){p->sections[section], p->lengths[section], 0, false};
    if (checksum(p->sections[section], p->lengths[section]) != p->sums[section]) {
        return part_fail(p, "damaged (the checksum of a section)");
    }
    return true;
}

/* A section must be read to its end. */
static bool part_close(Part *p, const char *why) {
    if (p->r.bad || p->r.pos != p->r.n) {
        return part_fail(p, why);
    }
    if (p->heap) {
        return true;
    }
#ifdef MADV_DONTNEED
    /* Decoded sections have their own storage. Drop only whole file-backed
     * pages: the neighbouring section may still be in another reader. */
    long page = sysconf(_SC_PAGESIZE);
    if (page > 0) {
        uintptr_t begin = (uintptr_t)p->r.d;
        uintptr_t end = begin + p->r.n;
        uintptr_t first = begin + ((uintptr_t)page - begin % (uintptr_t)page) % (uintptr_t)page;
        end -= end % (uintptr_t)page;
        if (end > first) {
            (void)madvise((void *)first, end - first, MADV_DONTNEED);
        }
    }
#endif
    return true;
}

/* The token lists (SEC_TOKS), each read straight into its list: the tokens of a token list are checked, the numbers of a list of
 * values are not (every reference to a list says which kind it needs, and gets only that kind). */
static bool r_tok_pool(Part *p) {
    if (!part_open(p, SEC_TOKS)) {
        return false;
    }
    Rd *r = &p->r;
    size_t ntoks = r_count(r, MAX_COUNT, 1);
    p->toks = xcalloc(ntoks + 1, sizeof *p->toks);
    for (size_t i = 0; i < ntoks && !r->bad; ++i) {
        uint8_t kind = r_byte(r);
        size_t n = r_count(r, UINT32_MAX, 1);
        if (r->bad) {
            break;
        }
        if (kind != TOKLIST_TOKENS && kind != TOKLIST_VALUES) {
            return part_fail(p, "a token list of no kind");
        }
        TokList *list = toklist_alloc(n);
        list->kind = kind;
        p->toks[i] = list;
        p->ntoks = i + 1;
        if (kind == TOKLIST_VALUES) {
            list->marks = MARKS_NONE;
            for (size_t k = 0; k < n; ++k) {
                list->tokens[k] = (Token)r_uptr(r, UINT32_MAX);
            }
            continue;
        }
        for (size_t k = 0; k < n; ++k) {
            uint64_t t = r_uptr(r, UINT32_MAX);
            if (!tok_ok(p->names_count, p->nline_ids, (Token)t)) {
                r->bad = true;
            }
            list->tokens[k] = (Token)t;
        }
    }
    return part_close(p, "the token lists are damaged");
}

/* The nodes and node lists (SEC_NODES), into the state's registry. */
static bool r_node_pool(Part *p) {
    if (!part_open(p, SEC_NODES)) {
        return false;
    }
    Rd *r = &p->r;
    size_t nobjs = r_count(r, MAX_COUNT, 1);
    p->objs = xcalloc(nobjs + 1, sizeof *p->objs);
    p->obj_kinds = xcalloc(nobjs + 1, 1);
    for (size_t i = 0; i < nobjs && !r->bad; ++i) {
        uint8_t kind = r_byte(r);
        if (kind == OBJ_LIST) {
            uint64_t tag = r_var(r);
            NodeList *prefix = NULL;
            uint32_t room = 0;
            if (tag > 1) {
                prefix = part_obj_ref(p, tag - 1, OBJ_LIST, i);
            } else if (tag == 1) {
                room = PAGE_LIST_ROOM;
            }
            size_t count = r_count(r, MAX_COUNT, 1);
            if (r->bad || count == 0 || (tag > 1 && (!prefix || prefix->room < count || prefix->count > MAX_COUNT - count))) {
                return part_fail(p, "a node list is damaged");
            }
            Node **items = xcalloc(count, sizeof *items);
            for (size_t k = 0; k < count; ++k) {
                Node *item = part_obj_ref(p, r_var(r), OBJ_NODE, i);
                if (item == NULL) {
                    for (size_t q = 0; q < k; ++q) {
                        node_release(items[q]);
                    }
                    free(items);
                    return part_fail(p, "a node list is damaged");
                }
                items[k] = node_retain(item);
            }
            p->objs[i] = nodelist_extend(prefix, items, count, room);
            p->obj_kinds[i] = OBJ_LIST;
            p->nobjs = i + 1;
            free(items);
            continue;
        }
        if (kind != OBJ_NODE) {
            return part_fail(p, "an object of no kind");
        }
        uint8_t type = r_byte(r);
        Node *n = node_new(p->nodes, type);
        p->objs[i] = n;
        p->obj_kinds[i] = OBJ_NODE;
        p->nobjs = i + 1;
        uint64_t mask = r_uptr(r, (1u << NF_COUNT) - 1);
        if (mask & (1u << NF_SUBTYPE)) {
            n->subtype = r_byte(r);
        }
        if (mask & (1u << NF_GLUE_SIGN)) {
            n->glue_sign = r_byte(r);
        }
        if (mask & (1u << NF_GLUE_ORDER)) {
            n->glue_order = r_byte(r);
        }
        if (mask & (1u << NF_FONT)) {
            n->font = (uint16_t)r_uptr(r, UINT16_MAX);
        }
        if (mask & (1u << NF_CHR)) {
            n->chr = (uint16_t)r_uptr(r, UINT16_MAX);
        }
        int32_t dims[6] = {0, 0, 0, 0, 0, 0};
        for (int k = 0; k < 6; ++k) {
            if (mask & (1u << (NF_WIDTH + k))) {
                dims[k] = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
            }
        }
        n->width = dims[0];
        n->height = dims[1];
        n->depth = dims[2];
        n->shift = dims[3];
        n->a = dims[4];
        n->b = dims[5];
        if (mask & (1u << NF_GLUE_SET)) {
            const uint8_t *g = r_bytes(r, sizeof n->glue_set);
            if (g != NULL) {
                memcpy(&n->glue_set, g, sizeof n->glue_set);
            }
        }
        uint64_t refs[4] = {0, 0, 0, 0};
        for (int k = 0; k < 4; ++k) {
            if (mask & (1u << (NF_LIST + k))) {
                refs[k] = r_var(r);
            }
        }
        NodeList *list = part_obj_ref(p, refs[0], OBJ_LIST, i);
        NodeList *list2 = part_obj_ref(p, refs[1], OBJ_LIST, i);
        Node *leader = part_obj_ref(p, refs[2], OBJ_NODE, i);
        TokList *toks = part_tok_ref(p, refs[3]);
        char *text = NULL;
        if (mask & (1u << NF_TEXT)) {
            bool has_text = false;
            text = r_opt_str(r, &has_text);
        }
        if (list != NULL) {
            n->list = nodelist_retain(list);
        }
        if (list2 != NULL) {
            n->list2 = nodelist_retain(list2);
        }
        if (leader != NULL) {
            n->leader = node_retain(leader);
        }
        if (toks != NULL) {
            n->toks = toklist_retain(toks);
        }
        n->text = text;
        if (mask & (1u << NF_SYNC)) {
            /* indices that do not decrease, within the list (a pair may stand at its end: material that never came), ids in range */
            size_t count = r_count(r, UINT32_MAX / 2, 2);
            uint32_t list_count = 0;
            if (n->list != NULL) {
                list_count = n->list->count;
            }
            if (count > 0 && !r->bad) {
                uint32_t *pairs = xmalloc(2 * count * sizeof *pairs);
                uint64_t at = 0;
                for (size_t k = 0; k < count; ++k) {
                    at += r_uptr(r, UINT32_MAX);
                    uint64_t id = r_uptr(r, LINE_MARK_ID_MAX);
                    if (at > list_count || id == 0) {
                        r->bad = true;
                    }
                    pairs[2 * k] = (uint32_t)at;
                    pairs[2 * k + 1] = (uint32_t)id;
                }
                /* the column entries: increasing indices of the list, column words that are none, or below 2^31 with the inexact bit */
                size_t ncol = r_count(r, UINT32_MAX / 2, 2);
                uint32_t *cols = NULL;
                if (ncol > 0 && !r->bad) {
                    cols = xmalloc(2 * ncol * sizeof *cols);
                    uint64_t col_at = 0;
                    for (size_t k = 0; k < ncol; ++k) {
                        uint64_t step = r_uptr(r, UINT32_MAX);
                        if (k > 0 && step == 0) {
                            r->bad = true;
                        }
                        col_at += step;
                        uint64_t word = r_uptr(r, UINT32_MAX);
                        if (col_at >= list_count) {
                            r->bad = true;
                        }
                        cols[2 * k] = (uint32_t)col_at;
                        cols[2 * k + 1] = (uint32_t)word;
                    }
                }
                if (!r->bad) {
                    n->sync = node_sync_new(pairs, (uint32_t)count, cols, (uint32_t)ncol);
                }
                free(pairs);
                free(cols);
            } else {
                r->bad = true;
            }
        }
        if (r->bad || !node_fields_ok(p, n)) {
            return part_fail(p, "a node is damaged");
        }
    }
    return part_close(p, "the nodes are damaged");
}

/* Reads `nops` operations into `ops` (w_item_ops); how many were read before one was damaged (r->bad is then set): a kind past the last,
 * a position out of range, a character in a font at or past `nfonts`. */
static void r_item_op(Rd *r, POp *op, POp *before, size_t nfonts) {
    op->kind = r_byte(r);
    uint64_t mask = r_uptr(r, (1u << OF_COUNT) - 1);
    if (mask & (1u << OF_MODE)) {
        op->mode = r_byte(r);
    }
    if (mask & (1u << OF_CODE)) {
        op->code = (uint16_t)r_uptr(r, UINT16_MAX);
    }
    int64_t font = before->font;
    int64_t x = before->x;
    int64_t y = before->y;
    if (mask & (1u << OF_FONT)) {
        font += r_range(r, -((int64_t)1 << 33), (int64_t)1 << 33);
    }
    if (mask & (1u << OF_X)) {
        x += r_range(r, -((int64_t)1 << 33), (int64_t)1 << 33);
    }
    if (mask & (1u << OF_Y)) {
        y += r_range(r, -((int64_t)1 << 33), (int64_t)1 << 33);
    }
    if (font < INT32_MIN || font > INT32_MAX || x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX) {
        r->bad = true;
    } else {
        op->font = (int32_t)font;
        op->x = (int32_t)x;
        op->y = (int32_t)y;
    }
    int32_t sizes[4] = {0, 0, 0, 0};
    for (int f = 0; f < 4; ++f) {
        if (mask & (1u << (OF_W + f))) {
            sizes[f] = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        }
    }
    op->w = sizes[0];
    op->h = sizes[1];
    op->d = sizes[2];
    op->m = sizes[3];
    if (mask & (1u << OF_OFF)) {
        op->off = (uint32_t)r_uptr(r, UINT32_MAX);
    }
    if (mask & (1u << OF_LEN)) {
        op->len = (uint32_t)r_uptr(r, UINT32_MAX);
    }
    *before = *op;
    if (op->kind > PO_REFXIMAGE) {
        r->bad = true;
    }
    if (op->kind == PO_CHAR && (op->font < 0 || (uint64_t)op->font >= nfonts)) {
        r->bad = true;
    }
}

static size_t r_item_ops(Rd *r, POp *ops, size_t nops, size_t nfonts) {
    POp before;
    memset(&before, 0, sizeof before);
    size_t done = 0;
    for (size_t k = 0; k < nops && !r->bad; ++k) {
        r_item_op(r, &ops[k], &before, nfonts);
        done = k + 1;
    }
    return done;
}

/* A far item's record (pdfout.c, 5.87): all its operations as the pool writes them. The buffer is the caller's to free. */
uint8_t *pdf_far_encode(const PdfItem *it, size_t *length) {
    W w = {0};
    w_item_ops(&w, it);
    *length = w.n;
    return w.d;
}

/* Reads a far item's record into `ops` (room for `nops`): false when it is damaged, holds fewer or more operations, or names a font at
 * or past `nfonts`, or an operation's text lies past `ntext`. */
bool pdf_far_decode(const uint8_t *data, size_t length, POp *ops, size_t nops, size_t nfonts, size_t ntext) {
    Rd r = {data, length, 0, false};
    size_t got = r_item_ops(&r, ops, nops, nfonts);
    if (r.bad || got != nops || r.pos != length) {
        return false;
    }
    for (size_t k = 0; k < nops; ++k) {
        if ((uint64_t)ops[k].off + ops[k].len > ntext) {
            return false;
        }
    }
    return true;
}

/* A far item (w_far_item): what stayed in RAM, its record in the session's far section (Part.far_file, which must hold it whole) or,
 * for a repack, in the far store where it stands (a file that is open, which must hold it whole), its hash and fonts. False when any
 * of it is out of range; the glyphs themselves are checked when they are read back (pdf_item_need). */
/* A reference to a far record (w_far_ref): in a session's far section (file `far_file`, `far_length` bytes), or for a repack where it
 * is; false when it is damaged or does not lie inside its file. */
static bool r_far_ref(Rd *r, uint16_t far_file, uint64_t far_length, bool in_place, StoreRef *ref) {
    if (far_file == 0 && !in_place) {
        return false;
    }
    uint64_t file = far_file;
    if (in_place) {
        file = r_uptr(r, UINT16_MAX);
    }
    uint64_t off = r_uptr(r, UINT64_MAX >> 1);
    uint64_t len = r_uptr(r, STORE_RECORD_MAX);
    const uint8_t *sum = r_bytes(r, 8);
    if (r->bad || sum == NULL) {
        return false;
    }
    if (!in_place && off + STORE_HEADER_BYTES + len > far_length) {
        return false;
    }
    ref->file = (uint16_t)file;
    ref->off = off;
    ref->len = (uint32_t)len;
    memcpy(&ref->sum, sum, 8);
    return store_ref_fits(ref);
}

static bool r_far_item(Part *p, PdfItem *it, size_t nops) {
    Rd *r = &p->r;
    if (it->kind != PI_PAGE || nops > UINT32_MAX) {
        return false;
    }
    if (p->far_file == 0 && !p->far_in_place) {
        return false;
    }
    size_t nfull = r_count(r, nops, 2);
    it->ops = xcalloc(nfull + 1, sizeof *it->ops);
    it->full_pos = xcalloc(nfull + 1, sizeof *it->full_pos);
    it->nops = nops;
    it->nfull = nfull;
    it->far = true;
    POp before;
    memset(&before, 0, sizeof before);
    uint64_t at = 0;
    for (size_t k = 0; k < nfull && !r->bad; ++k) {
        uint64_t step = r_uptr(r, UINT32_MAX);
        if (k > 0 && step == 0) {
            return false;                   /* (positions rise) */
        }
        at += step;
        if (at >= nops) {
            return false;
        }
        it->full_pos[k] = (uint32_t)at;
        r_item_op(r, &it->ops[k], &before, p->nfonts);
    }
    uint64_t limit = r_uptr(r, p->nfonts);
    it->far_font_limit = (int32_t)limit;
    for (size_t k = 0; k < nfull; ++k) {
        if (it->ops[k].kind == PO_CHAR && (uint64_t)it->ops[k].font >= limit) {
            return false;
        }
    }
    if (!r_far_ref(r, p->far_file, p->far_length, p->far_in_place, &it->far_ref)) {
        return false;
    }
    const uint8_t *hash = r_bytes(r, 8);
    if (hash == NULL) {
        return false;
    }
    memcpy(&it->hash, hash, 8);
    it->hashed = true;
    size_t nf = r_count(r, p->nfonts, 33);
    it->fonts = xcalloc(nf + 1, sizeof *it->fonts);
    it->font_chars = xcalloc(nf + 1, 32);
    uint64_t font_max = 0;
    if (p->nfonts > 0) {
        font_max = p->nfonts - 1;
    }
    it->nfonts = nf;
    for (size_t k = 0; k < nf && !r->bad; ++k) {
        it->fonts[k] = (int32_t)r_uptr(r, font_max);
        const uint8_t *chars = r_bytes(r, 32);
        if (chars == NULL) {
            return false;
        }
        memcpy(it->font_chars + 32 * k, chars, 32);
    }
    /* the glyph ids from 256 up: each of a font of the item, in increasing order */
    size_t ng = r_count(r, SIZE_MAX, 1);
    it->font_glyphs = xcalloc(ng + 1, sizeof *it->font_glyphs);
    it->nfont_glyphs = ng;
    uint64_t glyph_max = 0;
    if (nf > 0) {
        glyph_max = (uint64_t)nf * 65536 - 1;
    }
    for (size_t k = 0; k < ng && !r->bad; ++k) {
        uint64_t g = r_uptr(r, glyph_max);
        if (g % 65536 < 256 || (k > 0 && g <= it->font_glyphs[k - 1])) {
            return false;
        }
        it->font_glyphs[k] = g;
    }
    it->fonts_known = true;
    return !r->bad;
}

/* The shipped items (SEC_ITEMS). */
static bool r_item_pool(Part *p) {
    if (!part_open(p, SEC_ITEMS)) {
        return false;
    }
    Rd *r = &p->r;
    size_t nitems = r_count(r, MAX_COUNT, 1);
    p->items = xcalloc(nitems + 1, sizeof *p->items);
    for (size_t i = 0; i < nitems && !r->bad; ++i) {
        int kind = (int)r_range(r, PI_PAGE, PI_FONTATTR);
        PdfItem *it = pdf_item_new(kind);
        p->items[i] = it;
        p->nitems = i + 1;
        it->width = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        it->height = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        it->h_origin = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        it->v_origin = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        it->compress = (int)r_range(r, INT_MIN, INT_MAX);
        it->minor = (int)r_range(r, INT_MIN, INT_MAX);
        for (int k = 0; k < 10; ++k) {
            it->count[k] = (long)r_range(r, LONG_MIN, LONG_MAX);
        }
        it->attr_off = (uint32_t)r_uptr(r, UINT32_MAX);
        it->attr_len = (uint32_t)r_uptr(r, UINT32_MAX);
        it->res_off = (uint32_t)r_uptr(r, UINT32_MAX);
        it->res_len = (uint32_t)r_uptr(r, UINT32_MAX);
        it->digits = (int)r_range(r, INT_MIN, INT_MAX);
        it->num2 = (long)r_range(r, LONG_MIN, LONG_MAX);
        it->num = (long)r_range(r, LONG_MIN, LONG_MAX);
        it->flags = (uint32_t)r_uptr(r, UINT32_MAX);
        for (int k = 0; k < 4; ++k) {
            it->bbox[k] = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        }
        it->lab_off = (uint32_t)r_uptr(r, UINT32_MAX);
        it->lab_len = (uint32_t)r_uptr(r, UINT32_MAX);
        size_t blob_len = 0;
        uint8_t *blob = r_blob_copy(r, &blob_len);
        if (blob_len > 0) {
            it->blob = blob;
            it->blob_len = blob_len;
        } else {
            free(blob);
        }
        bool far = r_bool(r);
        size_t nops = 0;
        if (far) {
            nops = r_count(r, UINT32_MAX, 0);       /* (a far item's glyphs are in the far section: 5.87) */
        } else {
            nops = r_count(r, MAX_COUNT, 2);        /* (an operation is its kind and its mask at least) */
        }
        if (r->bad) {
            return part_fail(p, "a shipped item is damaged");
        }
        if (far && !r_far_item(p, it, nops)) {
            r->bad = true;
        }
        if (!far) {
            it->ops = xcalloc(nops + 1, sizeof *it->ops);
            it->cap = nops + 1;
            it->nops = r_item_ops(r, it->ops, nops, p->nfonts);
        }
        size_t ntext = 0;
        uint8_t *text = r_blob_copy(r, &ntext);
        it->text = text;
        it->ntext = ntext;
        it->tcap = ntext + 1;
        size_t nsync = r_count(r, MAX_COUNT, 6);
        if (nsync > 0 && !r->bad) {
            if (kind != PI_PAGE) {
                return part_fail(p, "a shipped item other than a page has rectangles of source lines");
            }
            PdfSync *sync = xmalloc(nsync * sizeof *sync);
            int64_t x = 0;
            int64_t y = 0;
            for (size_t k = 0; k < nsync; ++k) {
                sync[k].id = (uint32_t)r_uptr(r, LINE_MARK_ID_MAX);
                x += r_sig(r);
                y += r_sig(r);
                if (x < INT32_MIN || x > INT32_MAX || y < INT32_MIN || y > INT32_MAX) {
                    r->bad = true;
                }
                sync[k].x = (int32_t)x;
                sync[k].y = (int32_t)y;
                sync[k].w = (int32_t)r_range(r, 0, INT32_MAX);
                sync[k].h = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
                sync[k].d = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
            }
            pdf_item_set_sync(it, sync, nsync);
        }
        size_t ngcodes = r_count(r, MAX_COUNT, 0);
        if (ngcodes > 0 && !r->bad) {
            if (kind != PI_PAGE) {
                return part_fail(p, "a shipped item other than a page has glyph columns");
            }
            size_t nbytes = 0;
            uint8_t *codes = r_blob_copy(r, &nbytes);
            size_t ngx = r_count(r, MAX_COUNT, 2);
            uint32_t *gx = NULL;
            if (!r->bad && ngx > 0) {
                gx = xmalloc(2 * ngx * sizeof *gx);
                for (size_t k = 0; k < 2 * ngx; ++k) {
                    gx[k] = (uint32_t)r_uptr(r, UINT32_MAX);
                }
            }
            size_t others = 0;
            if (codes != NULL && nbytes == (ngcodes + 3) / 4) {
                for (size_t k = 0; k < ngcodes; ++k) {
                    if (((codes[k / 4] >> (2 * (k % 4))) & 3) == GCODE_OTHER) {
                        others += 1;
                    }
                }
            }
            if (codes == NULL || nbytes != (ngcodes + 3) / 4 || others != ngx) {
                r->bad = true;
            }
            it->gcodes = codes;
            it->ngcodes = ngcodes;
            it->gx = gx;
            it->ngx = ngx;
            if (r->bad) {
                pdf_item_trim_gcodes(it, false);
            }
        }
        if (r->bad) {
            return part_fail(p, "a shipped item is damaged");
        }
        size_t kept_ops = it->nops;
        if (it->far) {
            kept_ops = it->nfull;           /* (a far item's glyphs are checked when they are read back: pdf_item_need) */
        }
        for (size_t k = 0; k < kept_ops; ++k) {
            const POp *op = &it->ops[k];
            if ((uint64_t)op->off + op->len > it->ntext) {
                return part_fail(p, "an operation of a shipped item lies outside its text");
            }
        }
        if ((uint64_t)it->attr_off + it->attr_len > it->ntext || (uint64_t)it->res_off + it->res_len > it->ntext ||
            (uint64_t)it->lab_off + it->lab_len > it->ntext) {
            return part_fail(p, "a shipped item's text is cut short");
        }
        if (!it->far) {
            pdf_item_pack(it);
        }
    }
    return part_close(p, "the shipped items are damaged");
}

/* The threads of the parts: the token lists, the shipped items and the bodies from the start, the nodes once the state exists (and the
 * token lists are there, which nodes refer to). */
static void *tok_thread_main(void *arg) {
    Part *p = arg;
    if (r_tok_pool(p)) {
        /* (the hashes the table of token lists is made with, here rather than in the main thread) */
        for (size_t i = 0; i < p->ntoks; ++i) {
            toklist_hash(p->toks[i]);
        }
    }
    return NULL;
}

static void *item_thread_main(void *arg) {
    Part *p = arg;
    r_item_pool(p);
    return NULL;
}

static void *node_thread_main(void *arg) {
    Loader *L = arg;
    Part *p = &L->node_part;
    if (L->tok_started) {
        int e = pthread_join(L->tok_thread, NULL);
        L->tok_started = false;
        if (e != 0) {
            fprintf(stderr, "NuTeX: waiting for a thread of the session's load: %s\n", strerror(e));
            part_fail(&L->tok_part, "a thread of the load was lost");
        }
    }
    if (L->tok_part.why != NULL) {
        return NULL;
    }
    /* (the token lists stay the token part's: the nodes only refer to them) */
    p->toks = L->tok_part.toks;
    p->ntoks = L->tok_part.ntoks;
    r_node_pool(p);
    return NULL;
}

/* The writer's cache (w_pdf_cache). */
static bool r_pdf_cache(Loader *L) {
    Rd *r = &L->r;
    TexState *s = L->s;
    size_t npages = r_count(r, MAX_COUNT, 18);
    for (size_t i = 0; i < npages && !r->bad; ++i) {
        PdfCachedPage e;
        memset(&e, 0, sizeof e);
        uint64_t ref = r_var(r);
        size_t nf = r_count(r, MAX_COUNT, 2);
        if (r->bad || ref >= L->nitems) {
            return fail(L, "a page of the writer's cache is damaged");
        }
        int32_t *fid = xmalloc((nf + 1) * sizeof *fid);
        int *fnum = xmalloc((nf + 1) * sizeof *fnum);
        for (size_t k = 0; k < nf; ++k) {
            fid[k] = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
            fnum[k] = (int)r_range(r, INT_MIN, INT_MAX);
        }
        size_t len = r_count(r, SIZE_MAX, 1);
        const uint8_t *body = r_bytes(r, len);
        const uint8_t *digest = r_bytes(r, sizeof e.digest);
        if (r->bad || body == NULL || digest == NULL) {
            free(fid);
            free(fnum);
            return fail(L, "a page of the writer's cache is damaged");
        }
        e.item = L->items[ref];
        e.fid = fid;
        e.fnum = fnum;
        e.nf = nf;
        e.body = body;
        e.len = len;
        memcpy(e.digest, digest, sizeof e.digest);
        pdf_cache_put_page(s, &e);
        free(fid);
        free(fnum);
    }
    size_t nimages = r_count(r, MAX_COUNT, 30);
    for (size_t i = 0; i < nimages && !r->bad; ++i) {
        PdfCachedImage e;
        memset(&e, 0, sizeof e);
        uint64_t ref = r_var(r);
        e.level = (int)r_range(r, INT_MIN, INT_MAX);
        e.num = (long)r_range(r, LONG_MIN, LONG_MAX);
        e.num2 = (long)r_range(r, LONG_MIN, LONG_MAX);
        e.count0 = (long)r_range(r, LONG_MIN, LONG_MAX);
        size_t len = r_count(r, SIZE_MAX, 1);
        const uint8_t *body = r_bytes(r, len);
        const uint8_t *digest = r_bytes(r, sizeof e.digest);
        e.nobj = r_count(r, MAX_COUNT, 0);
        e.objnum[0] = (size_t)r_uptr(r, SIZE_MAX);
        e.objnum[1] = (size_t)r_uptr(r, SIZE_MAX);
        e.off[0] = (size_t)r_uptr(r, SIZE_MAX);
        e.off[1] = (size_t)r_uptr(r, SIZE_MAX);
        bool has_offsets = r_bool(r);
        if (r->bad || ref >= L->nitems || body == NULL || digest == NULL) {
            return fail(L, "an image of the writer's cache is damaged");
        }
        size_t *offsets = NULL;
        if (has_offsets) {
            if (e.nobj > r->n - r->pos) {
                return fail(L, "an image of the writer's cache is damaged");
            }
            offsets = xmalloc((e.nobj + 1) * sizeof *offsets);
            for (size_t k = 0; k < e.nobj; ++k) {
                offsets[k] = (size_t)r_uptr(r, SIZE_MAX);
            }
        }
        e.item = L->items[ref];
        e.body = body;
        e.len = len;
        memcpy(e.digest, digest, sizeof e.digest);
        e.pdf_off = offsets;
        bool ok = !r->bad && pdf_cache_put_image(s, &e);
        free(offsets);
        if (!ok) {
            return fail(L, "an image of the writer's cache is damaged");
        }
    }
    size_t nfonts = r_count(r, MAX_COUNT, 100);
    for (size_t i = 0; i < nfonts && !r->bad; ++i) {
        PdfCachedFont e;
        memset(&e, 0, sizeof e);
        char *tfm = r_str(r);
        e.level = (int)r_range(r, INT_MIN, INT_MAX);
        e.tfont = (long)r_range(r, LONG_MIN, LONG_MAX);
        e.obj = (size_t)r_uptr(r, SIZE_MAX);
        e.desc_obj = (size_t)r_uptr(r, SIZE_MAX);
        e.tu_obj = (size_t)r_uptr(r, SIZE_MAX);
        e.owner = r_bool(r);
        e.subset = r_bool(r);
        e.all_glyphs = r_bool(r);
        const uint8_t *tag = r_bytes(r, sizeof e.tag);
        const uint8_t *chars = r_bytes(r, sizeof e.chars);
        const uint8_t *enc_chars = r_bytes(r, sizeof e.enc_chars);
        size_t names_length = r_count(r, SIZE_MAX, 1);
        const uint8_t *names = r_bytes(r, names_length);
        size_t attr_length = r_count(r, SIZE_MAX, 1);
        const uint8_t *attr = r_bytes(r, attr_length);
        size_t len = r_count(r, SIZE_MAX, 1);
        const uint8_t *body = r_bytes(r, len);
        const uint8_t *digest = r_bytes(r, sizeof e.digest);
        for (int k = 0; k < 3; ++k) {
            e.offs[k] = (size_t)r_uptr(r, SIZE_MAX);
        }
        if (r->bad || tfm == NULL || tag == NULL || chars == NULL || enc_chars == NULL || names == NULL || attr == NULL || body == NULL ||
            digest == NULL) {
            free(tfm);
            return fail(L, "a font of the writer's cache is damaged");
        }
        e.tfm = tfm;
        memcpy(e.tag, tag, sizeof e.tag);
        memcpy(e.chars, chars, sizeof e.chars);
        memcpy(e.enc_chars, enc_chars, sizeof e.enc_chars);
        e.names = names;
        e.names_length = names_length;
        e.attr = attr;
        e.attr_length = attr_length;
        e.body = body;
        e.len = len;
        memcpy(e.digest, digest, sizeof e.digest);
        bool ok = pdf_cache_put_font(s, &e);
        free(tfm);
        if (!ok) {
            return fail(L, "a font of the writer's cache is damaged");
        }
    }
    /* the stream memo (the identity compared says that this engine's deflate made the bytes it holds) */
    size_t nstreams = r_count(r, MAX_COUNT, 5);
    for (size_t i = 0; i < nstreams && !r->bad; ++i) {
        PdfCachedStream e;
        memset(&e, 0, sizeof e);
        uint8_t kind = r_byte(r);
        e.level = (int)r_byte(r);
        e.last_use = r_var(r);
        e.plain_length = r_count(r, SIZE_MAX, 1);
        e.plain = r_bytes(r, e.plain_length);
        e.packed_length = r_count(r, SIZE_MAX, 1);
        e.packed = r_bytes(r, e.packed_length);
        if (r->bad || e.plain == NULL || e.packed == NULL || kind >= PDF_STREAM_KINDS) {
            return fail(L, "a stream of the writer's memo is damaged");
        }
        e.kind = (PdfStreamKind)kind;
        if (!pdf_cache_put_stream(s, &e)) {
            return fail(L, "a stream of the writer's memo is damaged");
        }
    }
    if (r->bad) {
        return fail(L, "the writer's cache is damaged");
    }
    return true;
}

static bool r_box_level(Loader *L, BoxLevel *l) {
    Rd *r = &L->r;
    memset(l, 0, sizeof *l);
    l->token_type = (int)r_range(r, 0, 255);
    uint64_t name = r_uptr(r, UINT32_MAX);
    if (!name_ok(L, name)) {
        return fail(L, "a box record names a control sequence that does not exist");
    }
    l->macro_name = (NameId)name;
    TokList *list = tok_ref(L, r_var(r));
    l->count = r_count(r, MAX_COUNT, 0);
    if (r->bad) {
        return fail(L, "a box record is damaged");
    }
    if (list != NULL) {
        l->list = toklist_retain(list);
        if (l->count != list->length) {
            return fail(L, "a box record's level does not fit its list");
        }
    } else {
        if (l->count > 2) {
            return fail(L, "a box record's short level is long");
        }
        for (size_t i = 0; i < l->count; ++i) {
            uint64_t t = r_uptr(r, UINT32_MAX);
            if (!token_ok(L, (Token)t)) {
                return fail(L, "a box record holds a token that does not exist");
            }
            l->one[i] = (Token)t;
        }
    }
    l->index = r_count(r, l->count, 0);
    l->end = r_count(r, l->count, 0);
    l->sync_col = (uint32_t)r_uptr(r, UINT32_MAX);
    l->param_count = (int)r_range(r, 0, 9);
    if (r->bad || l->index > l->end) {
        return fail(L, "a box record is damaged");
    }
    if (l->param_count == 0) {
        return true;
    }
    l->arg_lengths = xcalloc((size_t)l->param_count + 1, sizeof *l->arg_lengths);
    size_t total = 0;
    for (int a = 0; a < l->param_count; ++a) {
        l->arg_lengths[a] = r_count(r, MAX_COUNT, 0);
        total += l->arg_lengths[a];
    }
    if (r->bad || total > r->n - r->pos) {
        return fail(L, "a box record is damaged");
    }
    l->args = xcalloc(total + 1, sizeof *l->args);
    for (size_t i = 0; i < total; ++i) {
        uint64_t t = r_uptr(r, UINT32_MAX);
        if (!token_ok(L, (Token)t)) {
            return fail(L, "a box record holds a token that does not exist");
        }
        l->args[i] = (Token)t;
    }
    return !r->bad;
}

static bool r_frames(Loader *L) {
    Rd *r = &L->r;
    Rec *R = L->R;
    L->nframes = 0;
    size_t n = r_count(r, MAX_COUNT, 1);
    L->frames = xcalloc(n + 1, sizeof *L->frames);
    for (size_t i = 0; i < n && !r->bad; ++i) {
        Frame *f = xcalloc(1, sizeof *f);
        f->refs = 1;
        L->frames[i] = f;
        L->nframes = i + 1;
        size_t depth = r_count(r, INPUT_STACK_MAX, 1);
        f->params = (long)r_range(r, 0, LONG_MAX);
        f->tokens = r_count(r, SIZE_MAX, 0);
        f->nplaces = (uint32_t)r_count(r, INPUT_STACK_MAX, 2);
        if (r->bad || depth == 0) {
            return fail(L, "a frame is damaged");
        }
        f->places = xcalloc((size_t)f->nplaces + 1, sizeof *f->places);
        for (uint32_t k = 0; k < f->nplaces; ++k) {
            f->places[k].name = (uint32_t)r_uptr(r, R->nfnames - 1);
            f->places[k].pos = r_count(r, SIZE_MAX, 0);
        }
        f->anchor = (uint32_t)r_uptr(r, R->nfnames - 1);
        f->lv = xcalloc(depth, sizeof *f->lv);
        f->depth = 1;                   /* (levels are counted in as they are read, so that a damaged frame frees what it has) */
        for (size_t k = 0; k + 1 < depth && !r->bad; ++k) {
            FrameLevel *l = &f->lv[k];
            f->depth = k + 2;
            l->kind = (int)r_range(r, LV_FILE, LV_TOKENS);
            if (l->kind == LV_FILE) {
                l->name = (uint32_t)r_uptr(r, R->nfnames - 1);
                l->serial = (uint32_t)r_uptr(r, UINT32_MAX);
                l->position = r_count(r, SIZE_MAX, 0);
                l->line_number = (long)r_range(r, LONG_MIN, LONG_MAX);
                l->loc = (long)r_range(r, LONG_MIN, LONG_MAX);
                l->limit = (long)r_range(r, -1, (int64_t)(r->n - r->pos));
                l->state = (int)r_range(r, INT_MIN, INT_MAX);
                l->eof_seen = r_bool(r);
                if (!r->bad && l->limit >= 0) {
                    const uint8_t *line = r_bytes(r, (size_t)l->limit + 1);
                    if (line != NULL) {
                        l->line = xmalloc((size_t)l->limit + 1);
                        memcpy(l->line, line, (size_t)l->limit + 1);
                    }
                }
                continue;
            }
            l->token_type = (int)r_range(r, 0, 255);
            uint64_t name = r_uptr(r, UINT32_MAX);
            if (!name_ok(L, name)) {
                return fail(L, "a frame names a control sequence that does not exist");
            }
            l->macro_name = (NameId)name;
            l->index = r_count(r, SIZE_MAX, 0);
            size_t count = 0;
            l->tokens = r_tokens(L, &count);
            l->count = count;
            if (l->tokens == NULL || l->index > l->count) {
                return fail(L, "a frame's token level is damaged");
            }
            l->param_count = (int)r_range(r, 0, 9);
            if (r->bad || l->param_count == 0) {
                continue;
            }
            l->arg_lengths = xcalloc((size_t)l->param_count + 1, sizeof *l->arg_lengths);
            size_t total = 0;
            for (int a = 0; a < l->param_count; ++a) {
                l->arg_lengths[a] = r_count(r, MAX_COUNT, 0);
                total += l->arg_lengths[a];
            }
            if (r->bad || total > r->n - r->pos) {
                return fail(L, "a frame's token level is damaged");
            }
            l->args = xcalloc(total + 1, sizeof *l->args);
            for (size_t a = 0; a < total; ++a) {
                uint64_t t = r_uptr(r, UINT32_MAX);
                if (!token_ok(L, (Token)t)) {
                    return fail(L, "a frame holds a token that does not exist");
                }
                l->args[a] = (Token)t;
            }
        }
        if (!r->bad && f->depth != depth) {
            f->depth = depth;
        }
    }
    if (r->bad) {
        return fail(L, "a frame is damaged");
    }
    return true;
}

/* The loop stacks (w_loops). The lists they name hold the recorder's holder counts the file gave (no retain here: holders_ok counts
 * them again); an index that names no list fails the session before anything is kept. */
static bool r_loops(Loader *L) {
    Rd *r = &L->r;
    TexState *s = L->s;
    const TokTable *t = &s->toktab;
    L->nloops = 0;
    size_t n = r_count(r, MAX_COUNT, 2);
    L->loops = xcalloc(n + 1, sizeof *L->loops);
    for (size_t i = 0; i < n && !r->bad; ++i) {
        Loop *l = xcalloc(1, sizeof *l);
        l->refs = 1;
        L->loops[i] = l;
        L->nloops = i + 1;
        l->loc = (long)r_range(r, -1, LONG_MAX);
        l->limit = (long)r_range(r, -1, (int64_t)(r->n - r->pos));
        l->state = (int)r_range(r, INT_MIN, INT_MAX);
        if (!r->bad && l->limit >= 0) {
            const uint8_t *line = r_bytes(r, (size_t)l->limit + 1);
            if (line != NULL) {
                l->line = xmalloc((size_t)l->limit + 1);
                memcpy(l->line, line, (size_t)l->limit + 1);
            }
        }
        l->sync_file_at = (uint32_t)r_uptr(r, UINT32_MAX);
        l->sync_cs_at = (uint32_t)r_uptr(r, UINT32_MAX);
        size_t nlv = r_count(r, INPUT_STACK_MAX, 8);
        if (r->bad || (l->limit >= 0 && l->line == NULL)) {
            return fail(L, "a loop stack is damaged");
        }
        l->lv = xcalloc(nlv + 1, sizeof *l->lv);
        for (size_t k = 0; k < nlv && !r->bad; ++k) {
            LoopLevel *x = &l->lv[k];
            x->token_type = (int)r_range(r, 0, 255);
            uint64_t name = r_uptr(r, UINT32_MAX);
            if (!name_ok(L, name)) {
                return fail(L, "a loop stack names a control sequence that does not exist");
            }
            x->macro_name = (NameId)name;
            uint64_t list = r_uptr(r, UINT32_MAX);
            if (r->bad || list >= t->count) {
                return fail(L, "a loop stack names a token list that does not exist");
            }
            x->list = (uint32_t)list;
            x->index = (uint32_t)r_uptr(r, UINT32_MAX);
            x->count = (uint32_t)r_uptr(r, UINT32_MAX);
            x->sync_col = (uint32_t)r_uptr(r, UINT32_MAX);
            x->interchar_char = r_bool(r);
            x->one = r_bool(r);
            size_t np = r_count(r, 9, 1);
            if (r->bad) {
                return fail(L, "a loop stack is damaged");
            }
            x->args = xcalloc(np + 1, sizeof *x->args);
            for (size_t a = 0; a < np; ++a) {
                uint64_t arg = r_uptr(r, UINT32_MAX);
                if (r->bad || arg >= t->count) {
                    return fail(L, "a loop stack names a token list that does not exist");
                }
                x->args[a] = (uint32_t)arg;
                x->param_count = (uint32_t)a + 1;
            }
            l->nlv = (uint32_t)k + 1;
        }
        if (r->bad || l->nlv != nlv || !loop_well_formed(s, l)) {
            return fail(L, "a loop stack is damaged");
        }
    }
    if (r->bad) {
        return fail(L, "a loop stack is damaged");
    }
    return true;
}

static bool r_boxsets(Loader *L) {
    Rd *r = &L->r;
    TexState *s = L->s;
    L->nboxsets = 0;
    size_t n = r_count(r, MAX_COUNT, 1);
    L->boxsets = xcalloc(n + 1, sizeof *L->boxsets);
    for (size_t i = 0; i < n && !r->bad; ++i) {
        BoxSet *set = xcalloc(1, sizeof *set);
        set->refs = 1;
        L->boxsets[i] = set;
        L->nboxsets = i + 1;
        size_t nm = r_count(r, MAX_COUNT, 8);
        if (r->bad) {
            return fail(L, "a box record is damaged");
        }
        set->m = xcalloc(nm + 1, sizeof *set->m);
        set->cap = (uint32_t)nm + 1;
        for (size_t k = 0; k < nm; ++k) {
            BoxMemo *m = &set->m[k];
            set->n = (uint32_t)k + 1;
            m->ordinal = (uint32_t)r_uptr(r, UINT32_MAX);
            m->inner = (uint32_t)r_uptr(r, UINT32_MAX);
            m->piece0 = (uint32_t)r_uptr(r, UINT32_MAX);
            m->npieces = (uint32_t)r_count(r, MAX_COUNT, 1);
            if (r->bad) {
                return fail(L, "a box record is damaged");
            }
            m->raw_start = xcalloc((size_t)m->npieces + 1, sizeof *m->raw_start);
            for (uint32_t p = 0; p <= m->npieces; ++p) {
                m->raw_start[p] = (uint32_t)r_uptr(r, UINT32_MAX);
                if (p > 0 && m->raw_start[p] < m->raw_start[p - 1]) {
                    r->bad = true;
                }
            }
            uint32_t nraw = m->raw_start[m->npieces];
            if (r->bad || nraw > r->n - r->pos) {
                return fail(L, "a box record is damaged");
            }
            m->raw = xcalloc((size_t)nraw + 1, sizeof *m->raw);
            for (uint32_t q = 0; q < nraw; ++q) {
                uint64_t cell = r_uptr(r, UINT32_MAX);
                if (!cell_ok(s, cell)) {
                    return fail(L, "a box record names a cell that does not exist");
                }
                m->raw[q].cell = (Cell)cell;
                m->raw[q].blind = r_bool(r);
                m->raw[q].dropped = r_bool(r);
            }
            m->group = (int)r_range(r, 0, 255);
            m->spec_code = (long)r_range(r, LONG_MIN, LONG_MAX);
            m->dimen = (long)r_range(r, LONG_MIN, LONG_MAX);
            m->file = r_bool(r);
            size_t above = r_count(r, INPUT_STACK_MAX, 0);
            if (r->bad) {
                return fail(L, "a box record is damaged");
            }
            m->orig = xcalloc(above + 1, sizeof *m->orig);
            for (size_t a = 0; a < above; ++a) {
                m->above = a + 1;
                if (a == 0 && m->file) {
                    continue;
                }
                if (!r_box_level(L, &m->orig[a])) {
                    return false;
                }
            }
            m->above = above;
            if (m->file) {
                BoxFile *bf = &m->bf;
                bf->loc = (long)r_range(r, LONG_MIN, LONG_MAX);
                bf->limit = (long)r_range(r, LONG_MIN, LONG_MAX);
                bf->line_number = (long)r_range(r, LONG_MIN, LONG_MAX);
                bf->rel_lines = r_bool(r);
                bf->state = (int)r_range(r, INT_MIN, INT_MAX);
                bf->position = r_count(r, SIZE_MAX, 0);
                bf->same_line = r_bool(r);
                bf->peek_to_limit = r_bool(r);
                bf->rest = r_blob_copy(r, &bf->nrest);
                bf->end_position = r_count(r, SIZE_MAX, 0);
                if (r->bad || bf->end_position < bf->position) {
                    return fail(L, "a box record's file is damaged");
                }
                size_t nbytes = bf->end_position - bf->position;
                const uint8_t *bytes = r_bytes(r, nbytes);
                if (bytes == NULL) {
                    return fail(L, "a box record's file is damaged");
                }
                bf->bytes = xmalloc(nbytes + 1);
                if (nbytes > 0) {
                    memcpy(bf->bytes, bytes, nbytes);
                }
                bf->end_loc = (long)r_range(r, LONG_MIN, LONG_MAX);
                bf->end_limit = (long)r_range(r, -1, (int64_t)(r->n - r->pos));
                bf->end_line_number = (long)r_range(r, LONG_MIN, LONG_MAX);
                bf->end_state = (int)r_range(r, INT_MIN, INT_MAX);
                size_t nend = 0;
                if (bf->end_limit >= 0) {
                    nend = (size_t)bf->end_limit + 1;
                }
                const uint8_t *end_line = r_bytes(r, nend);
                if (r->bad || end_line == NULL) {
                    return fail(L, "a box record's file is damaged");
                }
                bf->end_line = xmalloc(nend + 1);
                if (nend > 0) {
                    memcpy(bf->end_line, end_line, nend);
                }
            }
            size_t nleft = r_count(r, INPUT_STACK_MAX, 1);
            if (r->bad) {
                return fail(L, "a box record is damaged");
            }
            m->left = xcalloc(nleft + 1, sizeof *m->left);
            for (size_t a = 0; a < nleft; ++a) {
                m->nleft = a + 1;
                if (!r_box_level(L, &m->left[a])) {
                    return false;
                }
            }
            Node *box = obj_ref(L, r_var(r), OBJ_NODE, L->nobjs);
            if (box != NULL) {
                m->box = node_retain(box);
            }
            m->at.rel = r_bool(r);
            m->at.line = (long)r_range(r, LONG_MIN, LONG_MAX);
            m->sync_cs_at = (uint32_t)r_uptr(r, UINT32_MAX);
            m->end_cs_at = (uint32_t)r_uptr(r, UINT32_MAX);
            if (r->bad) {
                return fail(L, "a box record is damaged");
            }
        }
    }
    if (r->bad) {
        return fail(L, "a box record is damaged");
    }
    return true;
}

/* A reference a body makes to the pools, kept until the main thread checks it (settle_bodies). */
static void part_ref(Part *p, uint64_t ref) {
    p->refs = xgrow(p->refs, &p->refcap, p->nrefs + 1, sizeof *p->refs, 1024);
    p->refs[p->nrefs] = ref;
    p->nrefs += 1;
}

/* The bodies (SEC_BODIES), on a thread of their own: what they hold is read and checked here as far as the table's counts allow; what
 * refers to the state or the pools (cells, values, save entries, the nodes of a script, the items of a file operation) is checked by
 * settle_bodies, and until then not counted in the body (BodyPending). */
/* A token of a READ_PROJ record (5.51): a control sequence the table knows, or a character; never a special token. */
static bool proj_tok_ok(const Part *p, Token t) {
    if (!tok_ok(p->names_count, p->nline_ids, t)) {
        return false;
    }
    if (!TOK_IS_CS(t) && TOK_CAT(t) == 0) {
        return false;
    }
    return true;
}

/* The READ_PROJ records of a body (5.51), as untrusted input: the macro a meaning cell of a known name, a macro command, its body after
 * its end_match (and a \protected mark), a parameter text that is match and delimiter tokens ending with its only end_match and has
 * one match per parameter, at most PROJ_PARAMS of them, an argument kept for each parameter used and none for one unused, an \ifx's
 * argument of one token, and every other token a plain one. False when anything is damaged. */
static bool r_projs(Part *p, Body *b) {
    Rd *r = &p->r;
    size_t n = r_count(r, UINT32_MAX, 8);
    if (r->bad) {
        return false;
    }
    if (n == 0) {
        return true;                            /* (most bodies have none: no allocation) */
    }
    b->projs = xcalloc(n + 1, sizeof *b->projs);
    b->ptok = xmalloc(sizeof *b->ptok);
    size_t ntok_all = 0;
    size_t tokcap = 0;
    for (size_t k = 0; k < n; ++k) {
        ProjRec *x = &b->projs[k];
        x->cell = (Cell)r_uptr(r, UINT32_MAX);
        x->cmd = (int)r_range(r, CMD_CALL, CMD_LONG_OUTER_CALL);
        x->first = (uint32_t)r_uptr(r, 2);
        x->c_long = r_bool(r);
        x->nparams = (uint8_t)r_uptr(r, PROJ_PARAMS);
        if (r->bad || x->first < 1 || CELL_REGION(x->cell) != REGION_MEANING) {
            return false;
        }
        if (CELL_INDEX(x->cell) >= NAME_FIRST_MULTI + p->names_count) {
            return false;
        }
        size_t nargs = 0;
        for (uint8_t i = 0; i < x->nparams; ++i) {
            x->use[i] = (uint8_t)r_uptr(r, PARAM_IFX);
            x->narg[i] = (uint32_t)r_count(r, UINT32_MAX, 1);
            if (r->bad) {
                return false;
            }
            if (x->use[i] == PARAM_UNUSED && x->narg[i] != 0) {
                return false;
            }
            if (x->use[i] == PARAM_IFX) {
                x->ifx_other[i] = (Token)r_uptr(r, UINT32_MAX);
                x->ifx_first[i] = r_bool(r);
                x->ifx_outcome[i] = r_bool(r);
                if (r->bad || x->narg[i] != 1 || !proj_tok_ok(p, x->ifx_other[i])) {
                    return false;
                }
            }
            nargs += x->narg[i];
        }
        x->nptext = (uint32_t)r_count(r, UINT32_MAX, 1);
        x->npre = (uint32_t)r_count(r, PROJ_PRE_MAX, 1);
        x->npost = (uint32_t)r_count(r, UINT32_MAX, 1);
        if (r->bad || x->nptext < 1) {
            return false;
        }
        size_t ntok = (size_t)x->nptext + x->npre + x->npost + nargs;
        if (ntok > MAX_COUNT || ntok > r->n - r->pos || ntok_all + ntok >= UINT32_MAX) {
            return false;
        }
        if (ntok_all + ntok > tokcap) {
            tokcap = (ntok_all + ntok) * 2;
            b->ptok = xrealloc(b->ptok, (tokcap + 1) * sizeof *b->ptok);
        }
        x->base = (uint32_t)ntok_all;
        x->ntok = (uint32_t)ntok;
        uint8_t nmatch = 0;
        for (size_t i = 0; i < ntok; ++i) {
            Token t = (Token)r_uptr(r, UINT32_MAX);
            if (r->bad || !tok_ok(p->names_count, p->nline_ids, t)) {
                return false;
            }
            bool special = !TOK_IS_CS(t) && TOK_CAT(t) == 0;
            if (i + 1 < x->nptext) {
                /* the parameter text before its end: match tokens and delimiters */
                if (special && TOK_SPECIAL_KIND(t) == SPEC_MATCH) {
                    nmatch += 1;
                } else if (special) {
                    return false;
                }
            } else if (i + 1 == x->nptext) {
                if (!special || TOK_SPECIAL_KIND(t) != SPEC_END_MATCH) {
                    return false;
                }
            } else if (special) {
                return false;
            }
            b->ptok[ntok_all + i] = t;
        }
        if (nmatch != x->nparams) {
            return false;
        }
        ntok_all += ntok;
        b->nproj = (uint32_t)k + 1;
        b->nptok = (uint32_t)ntok_all;
    }
    return true;
}

static bool r_body_part(Part *p) {
    if (!part_open(p, SEC_BODIES)) {
        return false;
    }
    Rd *r = &p->r;
    size_t n = r_count(r, MAX_COUNT, 8);
    p->bodies = xcalloc(n + 1, sizeof *p->bodies);
    p->pending = xcalloc(n + 1, sizeof *p->pending);
    for (size_t i = 0; i < n && !r->bad; ++i) {
        Body *b = xcalloc(1, sizeof *b);
        BodyPending *pend = &p->pending[i];
        b->refs = 1;
        p->bodies[i] = b;
        p->nbodies = i + 1;
        b->flags = (uint16_t)r_uptr(r, UINT16_MAX);
        b->line0 = (long)r_range(r, LONG_MIN, LONG_MAX);
        b->hist_floor = (int)r_range(r, HISTORY_SPOTLESS, HISTORY_FATAL);
        b->in_history = (int)r_range(r, HISTORY_SPOTLESS, HISTORY_FATAL);
        r_scal(r, &b->in);
        r_scal(r, &b->out);
        size_t nreads = r_count(r, UINT32_MAX, 1);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        b->reads = rec_reads_alloc(nreads);
        uint64_t key = 0;
        for (size_t k = 0; k < nreads; ++k) {
            uint64_t step = r_var(r);
            if (k > 0 && step == 0) {
                r->bad = true;
            }
            uint64_t previous = key;
            key += step;
            if (k > 0 && key <= previous) {
                r->bad = true;                  /* (a step that wraps around: the keys must rise, which the filter's search needs, 5.68) */
            }
            uint64_t cell = (key >> 1) & 0xFFFFFFFFull;
            uint64_t flags = key >> 33 << 33;   /* (above the cell: one of the READ_FLAGS or none) */
            bool flags_ok = flags == 0 || flags == READ_KIND || flags == READ_CMP || flags == READ_SKIP || flags == READ_PROJ;
            if (flags == READ_FSIZE) {
                /* (a read of a file's length: of the content cell of a path, an even index of REGION_FILE, never of a level) */
                flags_ok = CELL_REGION((Cell)cell) == REGION_FILE && CELL_INDEX((Cell)cell) % 2 == 0 && (key & 1) == 0;
            }
            if (!flags_ok || (int)CELL_REGION((Cell)cell) >= REGION_COUNT_) {
                r->bad = true;
            }
            b->reads[k] = key;
        }
        b->nreads = (uint32_t)nreads;
        if (rec_fault_session_reads()) {
            b->nreads = b->nreads / 2;      /* fault `sessionread`: a loaded body forgets half of what it read */
        }
        size_t nwrites = r_count(r, UINT32_MAX, 5);
        if (r->bad) {
            return part_fail(p, "a body's reads are damaged");
        }
        /* Pool now, rather than keeping every duplicate until settle_bodies. */
        rec_reads_pool(p->read_owner, b);
        b->writes = body_array(nwrites, sizeof *b->writes);
        for (size_t k = 0; k < nwrites; ++k) {
            r_write_raw(r, &b->writes[k]);
        }
        pend->nwrites = (uint32_t)nwrites;
        size_t nstart = r_count(r, UINT32_MAX, 5);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        b->sstart = body_array(nstart, sizeof *b->sstart);
        for (size_t k = 0; k < nstart; ++k) {
            r_entry_raw(r, &b->sstart[k]);
        }
        pend->nstart = (uint32_t)nstart;
        size_t nend = r_count(r, UINT32_MAX, 5);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        b->send = body_array(nend, sizeof *b->send);
        for (size_t k = 0; k < nend; ++k) {
            r_entry_raw(r, &b->send[k]);
        }
        pend->nend = (uint32_t)nend;
        b->low = (uint32_t)r_uptr(r, UINT32_MAX);
        b->tr = r_body_blob(r, &b->ntr, (uint8_t *)rec_no_elements);
        size_t nvops = r_count(r, UINT32_MAX, 4);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        if (!rec_transcript_well_formed(b->tr, b->ntr)) {
            return part_fail(p, "a body's transcript is damaged");
        }
        pend->refs_at = p->nrefs;
        b->vops = body_array_zeroed(nvops, sizeof *b->vops);
        for (size_t k = 0; k < nvops; ++k) {
            VOp *op = &b->vops[k];
            b->nvops = (uint32_t)k + 1;     /* (its item comes in settle_bodies; its name and bytes are its own already) */
            bool has_name = false;
            part_ref(p, r_vop_raw(r, op, &has_name));
            if (r->bad) {
                return part_fail(p, "a body's file operation is damaged");
            }
        }
        pend->nvops = (uint32_t)nvops;
        size_t nscript = r_count(r, UINT32_MAX, 2);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        if (nscript) {
            b->script = xcalloc(nscript, sizeof *b->script);
            b->sline = xcalloc(nscript, sizeof *b->sline);
        }
        for (size_t k = 0; k < nscript; ++k) {
            part_ref(p, r_var(r));
            b->sline[k] = (long)r_range(r, LONG_MIN, LONG_MAX);
            if (r->bad) {
                return part_fail(p, "a body's script is damaged");
            }
        }
        pend->nscript = (uint32_t)nscript;
        /* a run's piece placed after typesetting pieces (5.66): where each entry was made among them, in order */
        b->nadmit = (uint32_t)r_uptr(r, UINT32_MAX);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        if (b->nadmit > 0) {
            b->cslot = xcalloc(nscript + 1, sizeof *b->cslot);
            uint32_t previous = 0;
            for (size_t k = 0; k < nscript; ++k) {
                b->cslot[k] = (uint32_t)r_uptr(r, b->nadmit);
                if (r->bad || b->cslot[k] < previous) {
                    return part_fail(p, "a body's script is damaged");
                }
                previous = b->cslot[k];
            }
        }
        size_t nmade = r_count(r, UINT32_MAX, 3);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        b->made = body_array_zeroed(nmade, sizeof *b->made);
        for (size_t k = 0; k < nmade; ++k) {
            b->made[k].id = (uint32_t)r_uptr(r, p->nline_ids);
            b->made[k].offset = (long)r_range(r, LONG_MIN, LONG_MAX);
            b->made[k].absolute = r_bool(r);
            b->nmade = (uint32_t)k + 1;
        }
        size_t ncmp = r_count(r, UINT32_MAX, 4);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
        b->cmps = body_array_zeroed(ncmp, sizeof *b->cmps);
        for (size_t k = 0; k < ncmp; ++k) {
            CmpRec *c = &b->cmps[k];
            c->test = (char)r_byte(r);
            c->absolute = r_bool(r);
            c->outcome = r_bool(r);
            c->nops = (int)r_range(r, 0, 2);
            for (int o = 0; o < c->nops; ++o) {
                c->op[o].kind = (CmpSrcKind)r_range(r, CMP_SRC_NONE, CMP_SRC_DIGITS);
                c->op[o].cell = (Cell)r_uptr(r, UINT32_MAX);
                c->op[o].cmd = (int)r_range(r, INT_MIN, INT_MAX);
                c->op[o].value = (long)r_range(r, LONG_MIN, LONG_MAX);
            }
            bool test_ok = c->test == '<' || c->test == '=' || c->test == '>' || c->test == 'o';
            if (!test_ok) {
                r->bad = true;
            }
            b->ncmp = (uint32_t)k + 1;
        }
        if (!r_projs(p, b)) {
            return part_fail(p, "a body's macro bodies read whole are damaged");
        }
        b->has_dreport = r_bool(r);
        b->dreport = r_body_blob(r, &b->ndreport, NULL);
        if (r->bad) {
            return part_fail(p, "a body is damaged");
        }
    }
    return part_close(p, "a body is damaged");
}

static void *body_thread_main(void *arg) {
    Part *p = arg;
    r_body_part(p);
    return NULL;
}

/* The checks of the bodies that need the state and the pools (r_body_part), in the main thread once both are there: each part a body
 * holds is counted in it once it is checked, so that a body freed after a failure gives back only what it holds. */
/* A value of a far record of a span's units (L->nbox > 0) that names a box of the table, made to name where that box is now
 * (span_children_decode); false when the record does not hold the box. Any other value, and every value of a session, is left. */
static bool box_remap(const Loader *L, Cell cell, Value *v) {
    if (L->nbox == 0 || *v == 0 || !cell_ok(L->s, cell) || cell_entry_kind(cell) != ENTRY_BOX) {
        return true;
    }
    if (*v < 0 || cell_tok_index(cell, *v) != (uint32_t)*v) {
        return false;
    }
    uint32_t index = (uint32_t)*v;
    size_t lo = 0;
    size_t hi = L->nbox;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (L->box_old[mid] < index) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == L->nbox || L->box_old[lo] != index) {
        return false;
    }
    *v = (Value)L->box_new[lo];
    return true;
}

/* box_remap for the old value a save entry restores */
static bool entry_box_remap(Loader *L, SaveEntry *e) {
    if (e->kind != SAVE_RESTORE) {
        return true;
    }
    if (!box_remap(L, e->cell, &e->value)) {
        return fail(L, "a save entry names a box the record does not hold");
    }
    return true;
}

static bool settle_bodies(Loader *L) {
    TexState *s = L->s;
    for (size_t i = 0; i < L->nbodies; ++i) {
        Body *b = L->bodies[i];
        const BodyPending *pend = &L->pending[i];
        for (uint32_t k = 0; k < pend->nwrites; ++k) {
            WriteRec *x = &b->writes[k];
            if (!box_remap(L, x->cell, &x->old_v) || !box_remap(L, x->cell, &x->new_v)) {
                return fail(L, "a body's write names a box the record does not hold");
            }
            if (!cell_ok(s, x->cell) || !value_ok(s, x->cell, x->old_v) || !value_ok(s, x->cell, x->new_v)) {
                return fail(L, "a body's write is damaged");
            }
            b->nwrites = k + 1;
        }
        for (uint32_t k = 0; k < pend->nstart; ++k) {
            if (!entry_box_remap(L, &b->sstart[k]) || !entry_ok(L, &b->sstart[k])) {
                return false;
            }
            b->nstart = k + 1;
        }
        for (uint32_t k = 0; k < pend->nend; ++k) {
            if (!entry_box_remap(L, &b->send[k]) || !entry_ok(L, &b->send[k])) {
                return false;
            }
            b->nend = k + 1;
        }
        /* (the body thread put them there in this order: a bound stated rather than assumed) */
        if (pend->refs_at > L->nrefs || (size_t)pend->nvops + pend->nscript > L->nrefs - pend->refs_at) {
            return fail(L, "a body's references are out of place");
        }
        const uint64_t *refs = L->refs + pend->refs_at;
        for (uint32_t k = 0; k < pend->nvops; ++k) {
            uint64_t ref = refs[k];
            if (ref > L->nitems) {
                return fail(L, "a body refers to a shipped item that does not exist");
            }
            if (ref > 0) {
                b->vops[k].item = pdf_item_retain(L->items[ref - 1]);
            }
        }
        refs += pend->nvops;
        for (uint32_t k = 0; k < pend->nscript; ++k) {
            uint64_t ref = refs[k];
            Node *node = obj_ref(L, ref, OBJ_NODE, L->nobjs);
            if (ref != 0 && node == NULL) {
                return fail(L, "a body's script is damaged");
            }
            if (node != NULL) {
                b->script[k] = node_retain(node);
            }
            b->nscript = k + 1;
        }
    }
    return true;
}

/* The level-2 span of the unit being loaded (5.85, 5.92), checked as the bodies are: cells and values that exist, entries of their kinds,
 * items of the pool, line marks of ids handed out, macros that are meanings, an input set that rises. Its holders are those the file
 * counted (holders_ok). */
static bool r_span(Loader *L, Unit *u) {
    Rd *r = &L->r;
    TexState *s = L->s;
    Span *f = xcalloc(1, sizeof *f);
    f->refs = 1;
    f->level = 2;
    f->kids = SPAN_NONE;
    f->owned = true;
    u->span = f;
    f->nunits = (uint32_t)r_uptr(r, UINT32_MAX);
    f->npieces = (uint32_t)r_uptr(r, UINT32_MAX);
    f->pages = (uint32_t)r_uptr(r, UINT32_MAX);
    size_t nw = r_count(r, UINT32_MAX, 5);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    f->w = xcalloc(nw + 1, sizeof *f->w);
    for (size_t k = 0; k < nw; ++k) {
        WriteRec *x = &f->w[k];
        r_write_raw(r, x);
        if (r->bad || !cell_ok(s, x->cell) || !value_ok(s, x->cell, x->old_v) || !value_ok(s, x->cell, x->new_v)) {
            return fail(L, "a level-2 span's write is damaged");
        }
        f->nw = (uint32_t)k + 1;
    }
    f->low = r_count(r, SIZE_MAX, 0);
    size_t n_in = r_count(r, UINT32_MAX, 5);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    f->s_in = xcalloc(n_in + 1, sizeof *f->s_in);
    for (size_t k = 0; k < n_in; ++k) {
        if (!r_entry(L, &f->s_in[k])) {
            return false;
        }
        f->n_in = (uint32_t)k + 1;
        if (f->s_in[k].kind == SAVE_BOUNDARY) {
            f->n_in_bounds += 1;
        }
    }
    size_t n_out = r_count(r, UINT32_MAX, 5);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    f->s_out = xcalloc(n_out + 1, sizeof *f->s_out);
    for (size_t k = 0; k < n_out; ++k) {
        if (!r_entry(L, &f->s_out[k])) {
            return false;
        }
        f->n_out = (uint32_t)k + 1;
    }
    size_t nvops = r_count(r, UINT32_MAX, 4);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    f->vops = xcalloc(nvops + 1, sizeof *f->vops);
    for (size_t k = 0; k < nvops; ++k) {
        VOp *op = &f->vops[k];
        f->nvops = (uint32_t)k + 1;
        bool has_name = false;
        uint64_t ref = r_vop_raw(r, op, &has_name);
        if (r->bad || ref > L->nitems) {
            return fail(L, "a level-2 span's file operation is damaged");
        }
        if (ref > 0) {
            op->item = pdf_item_retain(L->items[ref - 1]);
        }
        if (op->item == NULL && op->is_new != has_name) {
            return fail(L, "a level-2 span's file operation is damaged");
        }
        if (op->item == NULL && !op->is_new && op->vfile >= s->vfile_count) {
            return fail(L, "a level-2 span appends to a file that does not exist");
        }
    }
    size_t nmarks = r_count(r, UINT32_MAX, 3);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    f->marks = xcalloc(nmarks + 1, sizeof *f->marks);
    for (size_t k = 0; k < nmarks; ++k) {
        f->marks[k].id = (uint32_t)r_uptr(r, L->nline_ids);
        f->marks[k].value = r_sig(r);
        f->marks[k].absolute = r_bool(r);
        f->nmarks = (uint32_t)k + 1;
    }
    size_t npmacros = r_count(r, UINT32_MAX, 1);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    f->pmacros = xcalloc(npmacros + 1, sizeof *f->pmacros);
    for (size_t k = 0; k < npmacros; ++k) {
        f->pmacros[k] = (Cell)r_uptr(r, UINT32_MAX);
        if (r->bad || CELL_REGION(f->pmacros[k]) != REGION_MEANING || !cell_ok(s, f->pmacros[k])) {
            return fail(L, "a level-2 span's macro is damaged");
        }
        f->npmacros = (uint32_t)k + 1;
    }
    f->tr = r_blob_copy(r, &f->ntr);
    if (r->bad || !rec_transcript_well_formed(f->tr, f->ntr) || span_tr_has_mark(f->tr, f->ntr)) {
        return fail(L, "a level-2 span's transcript is damaged");
    }
    r_scal(r, &f->in);
    r_scal(r, &f->out);
    f->hist_in = (int)r_range(r, HISTORY_SPOTLESS, HISTORY_FATAL);
    f->hist_out = (int)r_range(r, HISTORY_SPOTLESS, HISTORY_FATAL);
    f->failed_in = r_bool(r);
    f->failed_out = r_bool(r);
    f->uses_line = r_bool(r);
    f->save_line = r_bool(r);
    f->d_blind = r_bool(r);
    f->npcells = (uint32_t)r_uptr(r, UINT32_MAX);
    f->pcells = r_blob_copy(r, &f->npcells_bytes);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    size_t pat = 0;
    Cell pcell = 0;
    uint32_t pcount = 0;
    Cell pprevious = 0;
    while (pat < f->npcells_bytes) {
        if (!cells_decode_next(f->pcells, f->npcells_bytes, &pat, &pcell)) {
            return fail(L, "a level-2 span's bodies read whole are damaged");
        }
        if ((pcount > 0 && pcell <= pprevious) || CELL_REGION(pcell) != REGION_MEANING) {
            return fail(L, "a level-2 span's bodies read whole are damaged");
        }
        pprevious = pcell;
        pcount += 1;
    }
    if (pcount != f->npcells) {
        return fail(L, "a level-2 span's bodies read whole are damaged");
    }
    f->max_print_line = (int)r_range(r, INT_MIN, INT_MAX);
    f->line = (long)r_range(r, LONG_MIN, LONG_MAX);
    f->end_lines = (long)r_range(r, LONG_MIN, LONG_MAX);
    f->ncells = (uint32_t)r_uptr(r, UINT32_MAX);
    f->cells = r_blob_copy(r, &f->ncells_bytes);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    size_t at = 0;
    Cell cell = 0;
    uint32_t count = 0;
    Cell previous = 0;
    while (at < f->ncells_bytes) {
        if (!cells_decode_next(f->cells, f->ncells_bytes, &at, &cell)) {
            return fail(L, "a level-2 span's input set is damaged");
        }
        if ((count > 0 && cell <= previous) || (int)CELL_REGION(cell) >= REGION_COUNT_) {
            return fail(L, "a level-2 span's input set is damaged");
        }
        if (CELL_REGION(cell) == REGION_FILE || CELL_REGION(cell) == REGION_LINE) {
            f->reads_files = true;
        }
        previous = cell;
        count += 1;
    }
    if (count != f->ncells) {
        return fail(L, "a level-2 span's input set is damaged");
    }
    /* (what its pieces do with each cell of the input set: one byte each, of the CM_ bits) */
    size_t ncmask = 0;
    f->cmask = r_blob_copy(r, &ncmask);
    if (r->bad || ncmask != f->ncells) {
        return fail(L, "a level-2 span's reads of its input set are damaged");
    }
    for (size_t k = 0; k < ncmask; ++k) {
        if ((f->cmask[k] & ~(CM_WRITE | CM_VALUE | CM_LEVEL | CM_KIND | CM_SKIP | CM_FSIZE | CM_REFUSE)) != 0) {
            return fail(L, "a level-2 span's reads of its input set are damaged");
        }
    }
    bool far = r_bool(r);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    if (far) {
        /* (the token lists its units name: entries of the table, rising; counted by holders_ok with the span's other holders) */
        size_t ntoks = r_count(r, UINT32_MAX, 1);
        if (r->bad) {
            return fail(L, "a level-2 span is damaged");
        }
        f->toks = xcalloc(ntoks + 1, sizeof *f->toks);
        uint64_t index = 0;
        for (size_t k = 0; k < ntoks; ++k) {
            uint64_t step = r_var(r);
            index += step;
            if (r->bad || step == 0 || index >= s->toktab.count) {
                return fail(L, "a level-2 span's token lists are damaged");
            }
            f->toks[k] = (uint32_t)index;
            f->ntoks = (uint32_t)k + 1;
        }
        if (!r_far_ref(r, L->far_file, L->far_length, L->far_in_place, &f->far)) {
            return fail(L, "a level-2 span's far record is damaged");
        }
        f->kids = SPAN_FAR;
    }
    bool has_sl = r_bool(r);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    if (has_sl) {
        u->span_sl = xcalloc((size_t)f->n_in_bounds + 1, sizeof *u->span_sl);
        for (uint32_t k = 0; k < f->n_in_bounds; ++k) {
            u->span_sl[k] = (long)r_range(r, LONG_MIN, LONG_MAX);
        }
    }
    size_t nadj = r_count(r, SPAN_ADJ_MAX, 5);
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    if (nadj > 0) {
        u->span_adj = xcalloc(nadj, sizeof *u->span_adj);
    }
    for (size_t k = 0; k < nadj; ++k) {
        SpanAdj *a = &u->span_adj[k];
        a->cell = (Cell)r_uptr(r, UINT32_MAX);
        a->start_l = (uint32_t)r_uptr(r, UINT32_MAX);
        a->start_v = r_sig(r);
        a->end_l = (uint32_t)r_uptr(r, UINT32_MAX);
        a->end_v = r_sig(r);
        if (r->bad || (int)CELL_REGION(a->cell) >= REGION_COUNT_ || !value_ok(s, a->cell, a->start_v) ||
            !value_ok(s, a->cell, a->end_v)) {
            return fail(L, "a level-2 span's placement is damaged");
        }
        for (size_t x = 0; x < k; ++x) {
            if (u->span_adj[x].cell == a->cell) {
                return fail(L, "a level-2 span's placement is damaged");
            }
        }
        u->nadj = (uint32_t)k + 1;
    }
    if (r->bad) {
        return fail(L, "a level-2 span is damaged");
    }
    u->span = span_pack(f);                 /* (one allocation, as the freeze pass makes it: 5.86) */
    return true;
}

/* A unit of a timeline (w_unit) into `u` (zeroed): what it holds is counted in it as it is checked, so that a unit that fails gives back
 * only what it holds (units_free). `last`: no unit comes after it; `spans`: it may stand for a level-2 span (a session's; a far
 * record's units are plain). */
static bool r_unit(Loader *L, Unit *u, bool last, bool spans) {
    Rd *r = &L->r;
    TexState *s = L->s;
    size_t np = r_count(r, MAX_COUNT, 3);
    if (r->bad) {
        return fail(L, "a unit is damaged");
    }
    u->pc = xcalloc(np + 1, sizeof *u->pc);
    u->pcap = (uint32_t)np + 1;
    for (size_t p = 0; p < np; ++p) {
        Piece *pc = &u->pc[p];
        uint64_t body = r_var(r);
        if (r->bad || body >= L->nbodies) {
            return fail(L, "a piece refers to a body that does not exist");
        }
        pc->body = L->bodies[body];
        pc->body->refs += 1;
        u->np = (uint32_t)p + 1;
        /* The two counted runs on disk stay separate. Publish only checked entries, even on a partial read. */
        size_t at = 0;
        for (int part = 0; part < 2; ++part) {
            size_t count = r_count(r, pc->body->nwrites, 3);
            if (r->bad || count > SIZE_MAX / sizeof *pc->ov - at) {
                return fail(L, "a piece is damaged");
            }
            if (count > 0) {
                pc->ov = xrealloc(pc->ov, (at + count) * sizeof *pc->ov);
            }
            for (size_t k = 0; k < count; ++k) {
                Ov *o = &pc->ov[at];
                at += 1;
                o->index = (uint32_t)r_uptr(r, pc->body->nwrites - 1);
                o->level = (uint32_t)r_uptr(r, UINT32_MAX);
                o->value = r_sig(r);
                if (part == 0 && !r->bad && !box_remap(L, pc->body->writes[o->index].cell, &o->value)) {
                    return fail(L, "a piece's value names a box the record does not hold");
                }
                if (r->bad || !value_ok(s, pc->body->writes[o->index].cell, o->value)) {
                    return fail(L, "a piece's value is damaged");
                }
                if (part == 0) {
                    pc->nov += 1;
                } else {
                    pc->nnv += 1;
                }
            }
        }
        size_t nb = 0;
        for (uint32_t k = 0; k < pc->body->nstart; ++k) {
            if (pc->body->sstart[k].kind == SAVE_BOUNDARY) {
                nb += 1;
            }
        }
        pc->sl = NULL;
        if (nb > 0) {
            pc->sl = xmalloc(nb * sizeof *pc->sl);
            for (size_t k = 0; k < nb; ++k) {
                pc->sl[k] = (long)r_range(r, LONG_MIN, LONG_MAX);
            }
        }
    }
    u->src_start = r_count(r, SIZE_MAX, 0);
    u->src_end = r_count(r, SIZE_MAX, 0);
    u->line = (long)r_range(r, LONG_MIN, LONG_MAX);
    uint64_t frame = r_var(r);
    if (r->bad || frame > L->nframes) {
        return fail(L, "a unit refers to a frame that does not exist");
    }
    if (frame > 0) {
        u->frame = rec_frame_retain(L->frames[frame - 1]);
    }
    u->moves = r_bool(r);
    u->fresh = r_bool(r);
    u->fresh_limit = (long)r_range(r, LONG_MIN, LONG_MAX);
    u->fresh_char = r_byte(r);
    u->closer = r_bool(r);
    u->end_depth = r_count(r, INPUT_STACK_MAX, 0);
    u->end_line = (long)r_range(r, LONG_MIN, LONG_MAX);
    u->ahead_end = r_count(r, SIZE_MAX, 0);
    u->gives_back = r_bool(r);
    u->ahead_tok = (Token)r_uptr(r, UINT32_MAX);
    u->opens = r_bool(r);
    u->opens_base = r_count(r, INPUT_STACK_MAX, 0);
    u->log_start = r_count(r, SIZE_MAX, 0);
    r_scal(r, &u->start);
    u->history = (int)r_range(r, HISTORY_SPOTLESS, HISTORY_FATAL);
    u->failed = r_bool(r);
    u->refused = r_bool(r);
    uint64_t boxes = r_var(r);
    if (r->bad || boxes > L->nboxsets) {
        return fail(L, "a unit refers to box records that do not exist");
    }
    if (boxes > 0) {
        u->boxes = rec_boxset_retain(L->boxsets[boxes - 1]);
    }
    uint64_t loop = r_var(r);
    if (r->bad || loop > L->nloops) {
        return fail(L, "a unit refers to a loop stack that does not exist");
    }
    if (loop > 0) {
        u->loop = loop_retain(L->loops[loop - 1]);
    }
    u->loop_keep = (uint32_t)r_uptr(r, INPUT_STACK_MAX);
    u->loop_end = r_bool(r);
    u->loop_ctx = r_bool(r);
    if (r->bad) {
        return fail(L, "a unit is damaged");
    }
    /* (5.94) a closer that ends on a loop stack: it began at a line end of an included file and ends on a file level of its frame,
     * having kept loop_keep token levels of the frame above that file (whose next unit's loop stack holds them: r_units) */
    bool loop_closer = u->loop_end && u->closer;
    if (loop_closer) {
        if (!u->moves || u->opens || u->loop != NULL || u->frame == NULL || u->end_depth == 0 || u->end_depth >= u->frame->depth ||
            u->frame->lv[u->end_depth - 1].kind != LV_FILE || (size_t)u->loop_keep + u->end_depth >= u->frame->depth) {
            return fail(L, "a closer that ends on a loop stack does not fit its frame");
        }
        for (size_t k = u->end_depth; k < u->end_depth + u->loop_keep; ++k) {
            if (u->frame->lv[k].kind != LV_TOKENS) {
                return fail(L, "a closer that ends on a loop stack keeps a level of its frame that is not a token list");
            }
        }
    }
    if (!loop_closer && ((u->loop == NULL && (u->loop_keep != 0 || u->loop_ctx)) || (u->loop != NULL && u->loop_keep > u->loop->nlv))) {
        return fail(L, "a unit keeps levels of a loop stack it did not begin on");
    }
    if (loop_closer && u->loop_ctx) {
        return fail(L, "a unit keeps levels of a loop stack it did not begin on");
    }
    /* (one that began on a loop stack may end in another file, never replayed: Unit.moves; one that ends on one ends in its file, or
     * is a closer) */
    if (u->loop != NULL && (u->closer || u->opens || u->fresh)) {
        return fail(L, "a unit that began on a loop stack is a closer or an opener, or began before the first line of a file");
    }
    if (u->loop_end && !loop_closer && (u->moves || u->closer || u->opens)) {
        return fail(L, "a unit that ends on a loop stack leaves its file or opens one");
    }
    if (u->loop_end && last) {
        return fail(L, "the last unit ends on a loop stack");
    }
    u->cond_reads = r_bool(r);
    if (u->cond_reads) {
        u->cond_in = r_conds(r);
        if (u->cond_in == NULL) {
            return fail(L, "a unit's conditionals are damaged");
        }
        u->cond_out = r_conds(r);
        if (u->cond_out == NULL) {
            return fail(L, "a unit's conditionals are damaged");
        }
        if (u->frame == NULL && u->loop == NULL && u->cond_in->length != 0) {
            return fail(L, "a unit of the root file begins inside a conditional");
        }
    }
    bool is_span = r_bool(r);
    if (r->bad) {
        return fail(L, "a unit is damaged");
    }
    if (is_span) {
        if (!spans || u->np != 0 || u->moves || u->closer || u->opens || u->fresh || u->cond_reads || u->boxes != NULL || last ||
            u->loop != NULL || u->loop_end) {
            return fail(L, "a unit standing for a level-2 span with pieces, one that leaves its file or opens one, conditionals, box records, or "
                        "nothing after it");
        }
        if (!r_span(L, u)) {
            return false;
        }
    } else if (u->np == 0) {
        return fail(L, "a unit without pieces");
    }
    return true;
}

static bool r_units(Loader *L) {
    Rd *r = &L->r;
    Rec *R = L->R;
    size_t n = r_count(r, MAX_COUNT, 8);
    if (r->bad) {
        return fail(L, "the units are damaged");
    }
    R->units = xcalloc(n + 1, sizeof *R->units);
    R->ucap = n + 1;
    R->nunits = 0;
    for (size_t i = 0; i < n; ++i) {
        R->nunits = i + 1;
        if (!r_unit(L, &R->units[i], i + 1 == n, true)) {
            return false;
        }
    }
    return true;
}

/* The holder counts of the token lists and boxes, counted again from the cells, the save stack and the records, and compared with
 * those the file gave (state.c, toktab_check, without aborting). */
/* The positions the page builder keeps (5.52). The best break (PS_BEST_PAGE_BREAK) outlives the page it was found in (as in TeX, it
 * is set again before it is used), and fire_up never reads past the page for it; the places of an insertion record are only compared
 * with places in the page, except a split insertion's break, which indexes the list of the insertion node of its class at the place
 * the record names. Whether it lies in that list depends on the page the records go with: `page_value` and `ins_value` are values of
 * PS_PAGE_LIST and PS_PAGE_INS of one moment, each already checked to be an entry of its kind (value_ok). */
static bool split_breaks_fit(const TexState *s, Value page_value, Value ins_value) {
    const TokTable *t = &s->toktab;
    uint32_t ins_index = (uint32_t)ins_value;
    if (ins_index == 0) {
        return true;
    }
    uint32_t page_index = (uint32_t)page_value;
    const NodeList *page = NULL;
    if (page_index != 0) {
        page = t->boxes[page_index]->list;
    }
    uint64_t count = 0;
    if (page != NULL) {
        count = page->count;
    }
    const TokList *records = t->lists[ins_index];
    for (uint32_t at = 0; at < records->length; at += PAGE_INS_WORDS) {
        const Token *r = records->tokens + at;
        int32_t n = (int32_t)r[0];
        int32_t type = (int32_t)r[1];
        int32_t broken_ptr = (int32_t)r[5];
        int32_t broken_ins = (int32_t)r[6];
        if (type != 1 || broken_ptr == 0) {
            continue;                   /* (not split: type 1 is page.c's SPLIT_UP) */
        }
        if (broken_ins < 1 || (uint64_t)broken_ins > count) {
            continue;                   /* (no place of the page: never used) */
        }
        const Node *ins = page->items[broken_ins - 1];
        if (ins->type != N_INS || ins->subtype != n) {
            continue;                   /* (another class's insertion or none: the record is not applied there) */
        }
        uint64_t length = 0;
        if (ins->list != NULL) {
            length = ins->list->count;
        }
        if ((uint64_t)broken_ptr - 1 > length) {
            return false;
        }
    }
    return true;
}

/* The value a piece's replay undoes a write to (its override, else the body's). */
static Value piece_old_value(const Piece *pc, uint32_t index) {
    for (uint32_t k = 0; k < pc->nov; ++k) {
        if (pc->ov[k].index == index) {
            return pc->ov[k].value;
        }
    }
    return pc->body->writes[index].old_v;
}

/* split_breaks_fit for every moment the session can put back: its state, and the values before and after each piece that writes the
 * page and its insertion records (the page builder stores both together, pb_flush). */
static bool page_positions_ok(Loader *L) {
    TexState *s = L->s;
    Value page_now = cell_peek(s, CELL(REGION_PSEUDO, PS_PAGE_LIST));
    Value ins_now = cell_peek(s, CELL(REGION_PSEUDO, PS_PAGE_INS));
    if (!split_breaks_fit(s, page_now, ins_now)) {
        return fail(L, "a split insertion breaks outside its list");
    }
    const Rec *R = L->R;
    const Cell page_cell = CELL(REGION_PSEUDO, PS_PAGE_LIST);
    const Cell ins_cell = CELL(REGION_PSEUDO, PS_PAGE_INS);
    for (size_t u = 0; u < R->nunits; ++u) {
        const Unit *unit = &R->units[u];
        if (unit->span != NULL) {
            /* (a level-2 span, 5.85: the values where it begins and ends) */
            const Span *f = unit->span;
            uint32_t page_at = UINT32_MAX;
            uint32_t ins_at = UINT32_MAX;
            for (uint32_t k = 0; k < f->nw; ++k) {
                if (f->w[k].cell == page_cell) {
                    page_at = k;
                }
                if (f->w[k].cell == ins_cell) {
                    ins_at = k;
                }
            }
            if (ins_at != UINT32_MAX && page_at != UINT32_MAX) {
                /* (the values its placement keeps, where it keeps them: Unit.span_adj) */
                Value page_old = f->w[page_at].old_v;
                Value page_new = f->w[page_at].new_v;
                Value ins_old = f->w[ins_at].old_v;
                Value ins_new = f->w[ins_at].new_v;
                for (uint32_t k = 0; k < unit->nadj; ++k) {
                    const SpanAdj *a = &unit->span_adj[k];
                    if (a->cell == page_cell) {
                        page_old = a->start_v;
                        page_new = a->end_v;
                    }
                    if (a->cell == ins_cell) {
                        ins_old = a->start_v;
                        ins_new = a->end_v;
                    }
                }
                if (!split_breaks_fit(s, page_new, ins_new) || !split_breaks_fit(s, page_old, ins_old)) {
                    return fail(L, "a split insertion breaks outside its list");
                }
            }
        }
        for (uint32_t p = 0; p < unit->np; ++p) {
            const Piece *pc = &unit->pc[p];
            const Body *b = pc->body;
            uint32_t page_at = UINT32_MAX;
            uint32_t ins_at = UINT32_MAX;
            for (uint32_t k = 0; k < b->nwrites; ++k) {
                if (b->writes[k].cell == page_cell) {
                    page_at = k;
                }
                if (b->writes[k].cell == ins_cell) {
                    ins_at = k;
                }
            }
            if (ins_at == UINT32_MAX || page_at == UINT32_MAX) {
                continue;
            }
            if (!split_breaks_fit(s, b->writes[page_at].new_v, b->writes[ins_at].new_v)) {
                return fail(L, "a split insertion breaks outside its list");
            }
            if (!split_breaks_fit(s, piece_old_value(pc, page_at), piece_old_value(pc, ins_at))) {
                return fail(L, "a split insertion breaks outside its list");
            }
        }
    }
    return true;
}

static bool holders_ok(Loader *L) {
    TexState *s = L->s;
    TokTable *t = &s->toktab;
    uint32_t *seen = xcalloc(t->count + 1, sizeof *seen);
    uint32_t *seen_rec = xcalloc(t->count + 1, sizeof *seen_rec);
    for (int r = 0; r < REGION_COUNT_; ++r) {
        const Region *region = &s->regions[r];
        if (!region->holds_toks) {
            continue;
        }
        size_t limit = region->size;
        if (r == REGION_PSEUDO && limit > PS_CSTACK_BASE) {
            limit = PS_CSTACK_BASE;
        }
        /* (the cells the session did not change hold the format's values, which were not checked against the session's table:
         * each must refer to an entry that exists and is of the kind the cell holds) */
        for (size_t i = 0; i < limit; ++i) {
            uint32_t index = cell_tok_index(CELL(r, i), region->data[i]);
            if (!entry_index_ok(s, CELL(r, i), index)) {
                free(seen);
                free(seen_rec);
                return fail(L, "a cell refers to a token list that does not exist or is of another kind");
            }
            seen[index] += 1;
        }
    }
    for (size_t i = 0; i < s->save_length; ++i) {
        const SaveEntry *e = &s->save[i];
        if (e->kind == SAVE_RESTORE && s->regions[CELL_REGION(e->cell)].holds_toks) {
            seen[cell_tok_index(e->cell, e->value)] += 1;
        }
    }
    rec_count_holders(s, seen_rec);
    bool ok = true;
    size_t tokens = 0;
    size_t rec_only = 0;
    for (size_t i = 1; i < t->count; ++i) {
        bool live = t->lists[i] != NULL || t->boxes[i] != NULL;
        if (!live) {
            if (seen[i] != 0 || seen_rec[i] != 0) {
                ok = false;
            }
            continue;
        }
        size_t length = 0;
        if (t->lists[i] != NULL) {
            length = t->lists[i]->length;
        }
        tokens += length;
        if (seen[i] != t->refs[i] || seen_rec[i] != t->rrefs[i] || (seen[i] == 0 && seen_rec[i] == 0)) {
            ok = false;
        }
        if (seen[i] == 0) {
            rec_only += length;
        }
    }
    t->tokens = tokens;
    t->rec_only = rec_only;
    free(seen);
    free(seen_rec);
    if (!ok) {
        return fail(L, "the holders of the token lists do not add up");
    }
    return true;
}

/* What a load sets in R besides the state and the units, put back as session_new made it (the root file's name alone). */
static void loaded_fields_clear(Rec *R) {
    free(R->source);
    R->source = NULL;
    R->source_len = 0;
    R->source_version = 0;
    free(R->fcommit);
    R->fcommit = NULL;
    R->nfcommit = 0;
    free(R->line_commit);
    R->line_commit = NULL;
    R->nline_commit = 0;
    R->nline_ids = 0;
    free(R->line_file);
    R->line_file = NULL;
    R->line_file_cap = 0;
    while (R->nfnames > 1) {
        R->nfnames -= 1;
        free(R->fnames[R->nfnames]);
    }
}

/* The pools hold one reference to each object: given up once every holder has its own. */
static void loader_release_pools(Loader *L) {
    for (size_t i = 0; i < L->nbodies; ++i) {
        rec_body_release(L->R, L->bodies[i]);
    }
    for (size_t i = 0; i < L->nframes; ++i) {
        rec_frame_release(L->frames[i]);
    }
    for (size_t i = 0; i < L->nboxsets; ++i) {
        rec_boxset_release(L->boxsets[i]);
    }
    for (size_t i = 0; i < L->nloops; ++i) {
        loop_release(L->s, L->loops[i]);
    }
    for (size_t i = 0; i < L->nitems; ++i) {
        pdf_item_release(L->items[i]);
    }
    for (size_t i = 0; i < L->nobjs; ++i) {
        if (L->obj_kinds[i] == OBJ_LIST) {
            nodelist_release(L->objs[i]);
        } else {
            node_release(L->objs[i]);
        }
    }
    for (size_t i = 0; i < L->ntoks; ++i) {
        toklist_release(L->toks[i]);
    }
    L->nbodies = 0;
    L->nframes = 0;
    L->nboxsets = 0;
    L->nloops = 0;
    L->nitems = 0;
    L->nobjs = 0;
    L->ntoks = 0;
}

/* Frees what a load that failed made, so that the session is as it was (no state: the first build is cold). */
static void loader_drop(Loader *L) {
    Rec *R = L->R;
    TexState *s = L->s;
    if (s != NULL) {
        rec_units_free(R, R->units, R->nunits);
    }
    free(R->units);
    R->units = NULL;
    R->nunits = 0;
    R->ucap = 0;
    loader_release_pools(L);
    if (s != NULL) {
        s->rec = NULL;
        state_free(s);
        R->s = NULL;
    }
    L->s = NULL;
    loaded_fields_clear(R);
}

static void loader_free_arrays(Loader *L) {
    free(L->toks);
    free(L->objs);
    free(L->obj_kinds);
    free(L->items);
    free(L->frames);
    free(L->boxsets);
    free(L->loops);
    free(L->bodies);
    free(L->pending);
    free(L->refs);
}

/* The table at the head of the payload: the sections tile the payload in order, and both parts are given their sections and the counts
 * they are checked against. */
static bool read_table(Loader *L, const uint8_t *payload, size_t length) {
    Part parts[1];
    memset(parts, 0, sizeof parts);
    Part *t = &parts[0];
    uint64_t at = SESSION_TABLE_BYTES;
    for (int k = 0; k < SEC_COUNT; ++k) {
        uint64_t offset = get_u64le(payload + 24 * k);
        uint64_t size = get_u64le(payload + 24 * k + 8);
        if (offset != at || size > length - at) {
            return false;
        }
        t->sections[k] = payload + offset;
        t->lengths[k] = (size_t)size;
        t->sums[k] = get_u64le(payload + 24 * k + 16);
        at += size;
    }
    if (at != length) {
        return false;
    }
    uint64_t shared[SHARED_COUNT];
    for (int k = 0; k < SHARED_COUNT; ++k) {
        shared[k] = get_u64le(payload + SEC_COUNT * 24 + 8 * k);
    }
    if (shared[SHARED_NAMES] > MAX_COUNT || shared[SHARED_LINE_IDS] > LINE_MARK_ID_MAX || shared[SHARED_FONTS] > MAX_FONTS ||
        shared[SHARED_GLUE] > MAX_COUNT) {
        return false;
    }
    t->names_count = (size_t)shared[SHARED_NAMES];
    t->nline_ids = (uint32_t)shared[SHARED_LINE_IDS];
    t->nfonts = (size_t)shared[SHARED_FONTS];
    t->nglue = (size_t)shared[SHARED_GLUE];
    t->far_file = L->far_file;
    t->far_length = L->far_length;
    t->far_in_place = L->far_in_place;
    L->tok_part = *t;
    L->node_part = *t;
    L->item_part = *t;
    L->body_part = *t;
    return true;
}

/* Starts a thread of the load; when it cannot be started its work is done here and now. */
static void start_part(pthread_t *thread, bool *started, void *(*work)(void *), void *arg) {
    int e = pthread_create(thread, NULL, work, arg);
    if (e == 0) {
        *started = true;
        return;
    }
    *started = false;
    work(arg);
}

static void join_thread(pthread_t *thread, bool *started, Part *p) {
    if (!*started) {
        return;
    }
    *started = false;
    int e = pthread_join(*thread, NULL);
    if (e != 0) {
        fprintf(stderr, "NuTeX: waiting for a thread of the session's load: %s\n", strerror(e));
        part_fail(p, "a thread of the load was lost");
    }
}

/* Waits for the pools (the node thread waits for the token lists; without it they are waited for here) and takes them over: false
 * with L->why when a part failed, or an item's dump is not a node. */
static bool join_pools(Loader *L) {
    join_thread(&L->node_thread, &L->node_started, &L->node_part);
    join_thread(&L->tok_thread, &L->tok_started, &L->tok_part);
    join_thread(&L->item_thread, &L->item_started, &L->item_part);
    if (L->pools_taken) {
        return true;
    }
    L->pools_taken = true;
    L->toks = L->tok_part.toks;
    L->ntoks = L->tok_part.ntoks;
    L->objs = L->node_part.objs;
    L->obj_kinds = L->node_part.obj_kinds;
    L->nobjs = L->node_part.nobjs;
    L->items = L->item_part.items;
    L->nitems = L->item_part.nitems;
    L->tok_part.toks = NULL;
    L->tok_part.ntoks = 0;
    L->node_part.toks = NULL;
    L->node_part.ntoks = 0;
    L->node_part.objs = NULL;
    L->node_part.obj_kinds = NULL;
    L->node_part.nobjs = 0;
    L->item_part.items = NULL;
    L->item_part.nitems = 0;
    const Part *parts[3] = {&L->tok_part, &L->node_part, &L->item_part};
    for (int k = 0; k < 3; ++k) {
        if (parts[k]->why != NULL) {
            return fail(L, parts[k]->why);
        }
    }
    return true;
}

/* Waits for the bodies and takes them over. */
static void join_bodies(Loader *L) {
    join_thread(&L->body_thread, &L->body_started, &L->body_part);
    if (L->bodies_taken) {
        return;
    }
    L->bodies_taken = true;
    Part *p = &L->body_part;
    L->bodies = p->bodies;
    L->pending = p->pending;
    L->nbodies = p->nbodies;
    L->refs = p->refs;
    L->nrefs = p->nrefs;
    p->bodies = NULL;
    p->pending = NULL;
    p->nbodies = 0;
    p->refs = NULL;
    p->nrefs = 0;
}

/* Reads the payload over a state fresh from the format. */
static bool session_decode(Loader *L, const uint8_t *identity, size_t identity_length) {
    Rd *r = &L->r;
    Rec *R = L->R;
    size_t id_length = r_count(r, SIZE_MAX, 1);
    const uint8_t *id = r_bytes(r, id_length);
    if (id == NULL || id_length != identity_length || memcmp(id, identity, identity_length) != 0) {
        return fail(L, "it was saved by another build, tree, format, directory or set of options");
    }
    long start_time = (long)r_range(r, LONG_MIN, LONG_MAX);
    bool start_utc = r_bool(r);
    if (r->bad) {
        return fail(L, "damaged");
    }
    if (!start_utc) {
        /* the date a build sees is the session's (\year, \month, \day, as `nutex serve` keeps it): a session of another day would put an old
         * date where a cold build puts today's */
        long saved_day = local_day(start_time);
        long today = local_day((long)time(NULL));
        if (saved_day != today) {
            return fail(L, "it was made on another day");
        }
    }
    BaseCounts saved_base;
    saved_base.names = r_count(r, MAX_COUNT, 0);
    saved_base.glue = r_count(r, MAX_COUNT, 0);
    saved_base.blobs = r_count(r, MAX_COUNT, 0);
    saved_base.vchains = r_count(r, MAX_COUNT, 0);
    saved_base.fonts = r_count(r, MAX_COUNT, 0);
    saved_base.fid = r_count(r, MAX_COUNT, 0);
    saved_base.fcs = r_count(r, MAX_COUNT, 0);
    saved_base.hyph = r_count(r, MAX_COUNT, 0);
    saved_base.ident = r_count(r, MAX_COUNT, 0);
    uint32_t nline_ids = (uint32_t)r_count(r, LINE_MARK_ID_MAX, 1);
    if (r->bad) {
        return fail(L, "damaged");
    }
    if (nline_ids != L->tok_part.nline_ids) {
        return fail(L, "the sections do not agree");
    }
    /* the token lists, the shipped items and the bodies are read by threads of their own from here on */
    start_part(&L->tok_thread, &L->tok_started, tok_thread_main, &L->tok_part);
    start_part(&L->item_thread, &L->item_started, item_thread_main, &L->item_part);
    L->body_part.read_owner = R;
    start_part(&L->body_thread, &L->body_started, body_thread_main, &L->body_part);
    lap(L, "header");
    /* the state, fresh from the format as for a cold build */
    rec_state_attach(R);
    TexState *s = R->s;
    L->s = s;
    lap(L, "format");
    /* the nodes and the shipped items (after the token lists), into the state's registry, which nothing else touches until they are
     * done (join_pools) */
    L->node_part.nodes = &s->nodes;
    start_part(&L->node_thread, &L->node_started, node_thread_main, L);
    BaseCounts base = R->base;
    if (memcmp(&base, &saved_base, sizeof base) != 0) {
        return fail(L, "the format's tables are not those it was saved over");
    }
    L->nline_ids = nline_ids;
    R->nline_ids = nline_ids;
    R->line_file = xcalloc((size_t)nline_ids + 1, sizeof *R->line_file);
    R->line_file_cap = (size_t)nline_ids + 1;
    size_t nfnames = r_count(r, MAX_COUNT, 1);
    if (r->bad || nfnames == 0) {
        return fail(L, "damaged");
    }
    for (uint32_t i = 0; i <= nline_ids; ++i) {
        R->line_file[i] = (uint32_t)r_uptr(r, nfnames - 1);
    }
    /* (session_new named the root file; the rest come in their order) */
    for (size_t i = 0; i < nfnames; ++i) {
        char *name = r_str(r);
        if (name == NULL) {
            return fail(L, "a file name is damaged");
        }
        if (i == 0) {
            bool same = R->nfnames == 1 && strcmp(R->fnames[0], name) == 0;
            free(name);
            if (!same) {
                return fail(L, "the root file has another name");
            }
            continue;
        }
        if (R->nfnames == R->fnames_cap) {
            R->fnames_cap = R->fnames_cap * 2 + 8;
            R->fnames = xrealloc(R->fnames, R->fnames_cap * sizeof *R->fnames);
        }
        R->fnames[R->nfnames] = name;
        R->nfnames += 1;
    }
    /* names */
    size_t nnames = r_count(r, MAX_COUNT, 0);
    if (r->bad || nnames < base.names) {
        return fail(L, "the names are damaged");
    }
    for (size_t i = base.names; i < nnames; ++i) {
        bool hidden = r_bool(r);
        size_t length = r_count(r, SIZE_MAX, 1);
        const uint8_t *text = r_bytes(r, length);
        if (text == NULL) {
            return fail(L, "a name is damaged");
        }
        NameId nid = NAME_NONE;
        if (hidden) {
            nid = name_add_hidden(&s->names, text, length);
        } else {
            nid = name_lookup(&s->names, text, length);
        }
        if (nid != (NameId)(NAME_FIRST_MULTI + i)) {
            return fail(L, "a name is out of place");
        }
    }
    lap(L, "names");
    /* glue */
    size_t nglue = r_count(r, MAX_COUNT, 0);
    if (r->bad || nglue < base.glue) {
        return fail(L, "the glue is damaged");
    }
    GlueTable *g = &s->gluetab;
    for (size_t i = base.glue; i < nglue; ++i) {
        if (g->count == g->capacity) {
            g->capacity *= 2;
            g->specs = xrealloc(g->specs, g->capacity * sizeof *g->specs);
        }
        GlueSpec *sp = &g->specs[g->count];
        sp->width = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        sp->stretch = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        sp->shrink = (int32_t)r_range(r, INT32_MIN, INT32_MAX);
        sp->stretch_order = r_byte(r);
        sp->shrink_order = r_byte(r);
        sp->fresh = r_byte(r);
        g->count += 1;
        if (r->bad) {
            return fail(L, "a glue specification is damaged");
        }
    }
    /* blobs, chains, paths, virtual files */
    size_t nblobs = r_count(r, MAX_COUNT, 0);
    if (r->bad || nblobs < base.blobs) {
        return fail(L, "the file contents are damaged");
    }
    for (size_t i = base.blobs; i < nblobs; ++i) {
        if (i == 0) {
            continue;
        }
        size_t length = r_count(r, SIZE_MAX, 1);
        const uint8_t *data = r_bytes(r, length);
        if (data == NULL) {
            return fail(L, "a file content is damaged");
        }
        if (blob_intern(s, data, length) != i) {
            return fail(L, "a file content is out of place");
        }
    }
    size_t nchains = r_count(r, MAX_COUNT, 0);
    if (r->bad || nchains < base.vchains) {
        return fail(L, "the virtual files are damaged");
    }
    for (size_t i = base.vchains; i < nchains; ++i) {
        if (i == 0) {
            continue;
        }
        uint64_t parent = r_uptr(r, i - 1);
        size_t length = r_count(r, SIZE_MAX, 1);
        const uint8_t *bytes = r_bytes(r, length);
        if (bytes == NULL) {
            return fail(L, "a virtual file is damaged");
        }
        if (vchain_intern(s, (uint32_t)parent, bytes, length) != i) {
            return fail(L, "a virtual file is out of place");
        }
    }
    size_t npaths = r_count(r, MAX_COUNT, 1);
    if (r->bad || s->fpath_count != 0) {
        return fail(L, "the paths are damaged");
    }
    s->fpaths = xcalloc(npaths + 1, sizeof *s->fpaths);
    s->fpath_capacity = npaths + 1;
    s->fpath_kinds = xcalloc(npaths + 1, sizeof *s->fpath_kinds);
    s->fpath_kinds_capacity = npaths + 1;
    for (size_t i = 0; i < npaths; ++i) {
        char *path = r_str(r);
        if (path == NULL) {
            return fail(L, "a path is damaged");
        }
        uint8_t kind = r_byte(r);
        if (r->bad || kind >= FPATH_KINDS) {
            free(path);
            return fail(L, "the kind of a path is damaged");
        }
        s->fpaths[i] = path;
        s->fpath_kinds[i] = kind;
        s->fpath_count = i + 1;
    }
    size_t nvfiles = r_count(r, MAX_COUNT, 2);
    if (r->bad || s->vfile_count != 0) {
        return fail(L, "the virtual files are damaged");
    }
    s->vfiles = xcalloc(nvfiles + 1, sizeof *s->vfiles);
    for (size_t i = 0; i < nvfiles; ++i) {
        char *name = r_str(r);
        if (name == NULL) {
            return fail(L, "a virtual file is damaged");
        }
        s->vfiles[i].name = name;
        s->vfile_count = i + 1;
        size_t length = r_count(r, SIZE_MAX, 1);
        const uint8_t *data = r_bytes(r, length);
        if (data == NULL) {
            return fail(L, "a virtual file is damaged");
        }
        strbuf_append_bytes(&s->vfiles[i].data, data, length);
    }
    /* fonts */
    size_t nfonts = r_count(r, MAX_FONTS, 0);
    if (r->bad || nfonts < base.fonts) {
        return fail(L, "the fonts are damaged");
    }
    if (s->fonts_cap < nfonts + 1) {
        s->fonts_cap = nfonts + 16;
        s->fonts = xrealloc(s->fonts, s->fonts_cap * sizeof *s->fonts);
    }
    for (size_t i = base.fonts; i < nfonts; ++i) {
        Font *f = r_font(L);
        if (r->bad) {
            font_drop(f);
            return false;
        }
        s->fonts[i] = f;
        s->nfonts = i + 1;
    }
    for (size_t i = 0; i < base.fonts; ++i) {
        uint64_t cs = r_var(r);
        if (r->bad || (cs > 0 && !name_ok(L, cs - 1))) {
            return fail(L, "the name of a font of the format is damaged");
        }
        if (cs == 0) {
            s->fonts[i]->cs = NAME_NONE;
        } else {
            s->fonts[i]->cs = (NameId)(cs - 1);
        }
    }
    for (size_t i = 0; i < s->nfonts; ++i) {
        const Font *f = s->fonts[i];
        if ((size_t)f->base1 > s->nfonts || (size_t)f->src1 > s->nfonts || (size_t)f->vf1 > s->nfonts) {
            return fail(L, "a font is made from a font that does not exist");
        }
    }
    size_t nfid = r_count(r, MAX_COUNT, 1);
    if (r->bad || nfid < base.fid) {
        return fail(L, "the font names are damaged");
    }
    if (s->fid_cap < nfid + 1) {
        s->fid_cap = nfid + 8;
        s->fid_text = xrealloc(s->fid_text, s->fid_cap * sizeof *s->fid_text);
    }
    for (size_t i = base.fid; i < nfid; ++i) {
        char *text = r_str(r);
        if (text == NULL) {
            return fail(L, "a font name is damaged");
        }
        s->fid_text[i] = text;
        s->nfid = i + 1;
    }
    size_t nfcs = r_count(r, MAX_COUNT, 2);
    if (r->bad || nfcs < base.fcs) {
        return fail(L, "the font names are damaged");
    }
    s->fcs = xrealloc(s->fcs, (nfcs + 1) * sizeof *s->fcs);
    for (size_t i = base.fcs; i < nfcs; ++i) {
        uint64_t fid = r_uptr(r, UINT32_MAX);
        int64_t font = r_range(r, 0, (int64_t)s->nfonts - 1);
        if (r->bad || !name_ok(L, fid)) {
            return fail(L, "a font name is damaged");
        }
        s->fcs[i].id = (NameId)fid;
        s->fcs[i].font = (long)font;
        s->nfcs = i + 1;
    }
    /* hyphenation and identity nodes */
    if (!r_node_table(L, &s->hyph, base.hyph) || !r_node_table(L, &s->ident, base.ident)) {
        return false;
    }
    lap(L, "tables");
    /* the counts the parts were checked against are the state's */
    if (s->names.count != L->tok_part.names_count || s->nfonts != L->tok_part.nfonts || s->gluetab.count != L->tok_part.nglue) {
        return fail(L, "the sections do not agree");
    }
    /* shared objects */
    if (!join_pools(L)) {
        return false;
    }
    lap(L, "wait-pools");
    /* the holder table: the format's entries go, the session's come */
    TokTable *t = &s->toktab;
    size_t count = r_count(r, MAX_COUNT, 0);
    if (r->bad || count == 0) {
        return fail(L, "the token-list table is damaged");
    }
    for (size_t i = 1; i < t->count; ++i) {
        if (t->lists[i] != NULL) {
            toklist_release(t->lists[i]);
        }
        if (t->boxes[i] != NULL) {
            node_release(t->boxes[i]);
        }
        t->lists[i] = NULL;
        t->boxes[i] = NULL;
    }
    t->count = 1;
    t->free_count = 0;
    while (t->capacity < count + 1) {
        t->capacity *= 2;
        t->lists = xrealloc(t->lists, t->capacity * sizeof *t->lists);
        t->boxes = xrealloc(t->boxes, t->capacity * sizeof *t->boxes);
        t->refs = xrealloc(t->refs, t->capacity * sizeof *t->refs);
        t->rrefs = xrealloc(t->rrefs, t->capacity * sizeof *t->rrefs);
    }
    for (size_t i = 1; i < count; ++i) {
        t->lists[i] = NULL;
        t->boxes[i] = NULL;
        t->refs[i] = 0;
        t->rrefs[i] = 0;
        t->count = i + 1;
        uint8_t kind = r_byte(r);
        if (kind == 0) {
            continue;
        }
        uint64_t ref = r_var(r);
        if (kind == 1) {
            if (ref >= L->ntoks || L->toks[ref]->length == 0) {
                return fail(L, "the token-list table refers to a list that does not exist");
            }
            t->lists[i] = toklist_retain(L->toks[ref]);
        } else if (kind == 2) {
            if (ref >= L->nobjs || L->obj_kinds[ref] != OBJ_NODE) {
                return fail(L, "the token-list table refers to a box that does not exist");
            }
            t->boxes[i] = node_retain(L->objs[ref]);
        } else {
            return fail(L, "the token-list table holds an entry of no kind");
        }
        t->refs[i] = (uint32_t)r_uptr(r, UINT32_MAX);
        t->rrefs[i] = (uint32_t)r_uptr(r, UINT32_MAX);
        if (r->bad) {
            return fail(L, "the token-list table is damaged");
        }
    }
    size_t nfree = r_count(r, count, 1);
    if (r->bad) {
        return fail(L, "the token-list table is damaged");
    }
    if (t->free_capacity < nfree + 1) {
        t->free_capacity = nfree + 64;
        t->free_list = xrealloc(t->free_list, t->free_capacity * sizeof *t->free_list);
    }
    for (size_t i = 0; i < nfree; ++i) {
        uint64_t index = r_uptr(r, count - 1);
        if (r->bad || index == 0 || t->lists[index] != NULL || t->boxes[index] != NULL) {
            return fail(L, "the free entries of the token-list table are damaged");
        }
        t->free_list[i] = (uint32_t)index;
        t->free_count = i + 1;
    }
    tables_rehash_after_load(s);
    lap(L, "holder-table");
    /* cells */
    for (int reg_i = 0; reg_i < REGION_COUNT_; ++reg_i) {
        Region *reg = &s->regions[reg_i];
        size_t size = r_count(r, (size_t)1 << 24, 0);
        if (r->bad || size < reg->size) {
            return fail(L, "a region of cells is damaged");
        }
        region_grow(reg, size);         /* (the cells it adds hold the default at level 0) */
        if (!r_cells(L, reg, reg_i, size)) {
            return fail(L, "a region of cells is damaged");
        }
    }
    lap(L, "cells");
    /* the save stack, the transcript, the scalars */
    size_t nsave = r_count(r, MAX_COUNT, 5);
    if (r->bad) {
        return fail(L, "the save stack is damaged");
    }
    for (size_t i = 0; i < nsave; ++i) {
        SaveEntry e;
        if (!r_entry(L, &e)) {
            return false;
        }
        if (s->save_length == s->save_capacity) {
            s->save_capacity = s->save_capacity * 2 + 64;
            s->save = xrealloc(s->save, s->save_capacity * sizeof *s->save);
        }
        s->save[s->save_length] = e;       /* (its holder is in the counts the file gave) */
        s->save_length += 1;
    }
    size_t log_length = r_count(r, SIZE_MAX, 1);
    const uint8_t *log = r_bytes(r, log_length);
    if (log == NULL) {
        return fail(L, "the transcript is damaged");
    }
    s->logbuf.length = 0;
    strbuf_append_bytes(&s->logbuf, log, log_length);
    s->file_offset = (int)r_range(r, 0, INT_MAX);
    s->term_offset = (int)r_range(r, 0, INT_MAX);
    s->open_parens = (int)r_range(r, INT_MIN, INT_MAX);
    s->align_state = (long)r_range(r, LONG_MIN, LONG_MAX);
    s->group_depth = (int)r_range(r, 0, INT_MAX);
    s->cur_group = (int)r_range(r, 0, 255);
    s->error_count = (int)r_range(r, INT_MIN, INT_MAX);
    s->history = (int)r_range(r, HISTORY_SPOTLESS, HISTORY_FATAL);
    s->failed = r_bool(r);
    bool has_terminal = false;
    char *terminal = r_opt_str(r, &has_terminal);
    free(s->terminal_line);
    s->terminal_line = terminal;
    s->terminal_read = r_bool(r);
    s->terminal_endline = (long)r_range(r, LONG_MIN, LONG_MAX);
    s->terminal_endline_known = r_bool(r);
    s->file_serial = (uint32_t)r_uptr(r, UINT32_MAX);
    s->start_time = start_time;
    s->start_utc = start_utc;
    if (r->bad) {
        return fail(L, "the interpreter's state is damaged");
    }
    /* the shipped items */
    size_t nshipped = r_count(r, MAX_COUNT, 1);
    if (r->bad) {
        return fail(L, "the shipped items are damaged");
    }
    for (size_t i = 0; i < nshipped; ++i) {
        uint64_t ref = r_var(r);
        if (r->bad || ref >= L->nitems) {
            return fail(L, "a shipped item does not exist");
        }
        pdf_push(s, pdf_item_retain(L->items[ref]));
    }
    lap(L, "state");
    if (!r_pdf_cache(L)) {
        return false;
    }
    lap(L, "pdf-cache");
    /* the timeline */
    if (!r_frames(L)) {
        return false;
    }
    lap(L, "frames");
    if (!r_loops(L)) {
        return false;
    }
    lap(L, "loops");
    if (!r_boxsets(L)) {
        return false;
    }
    lap(L, "box-records");
    join_bodies(L);
    if (L->body_part.why != NULL) {
        return fail(L, L->body_part.why);
    }
    lap(L, "wait-bodies");
    if (!settle_bodies(L)) {
        return false;
    }
    lap(L, "bodies");
    if (!r_units(L)) {
        return false;
    }
    lap(L, "units");
    R->header_len = r_count(r, SIZE_MAX, 0);
    R->committed_history = (int)r_range(r, HISTORY_SPOTLESS, HISTORY_FATAL);
    R->committed_status = (int)r_range(r, 0, 255);
    R->source = r_blob_copy(r, &R->source_len);
    size_t nfcommit = r_count(r, MAX_COUNT, 1);
    if (r->bad) {
        return fail(L, "the timeline is damaged");
    }
    R->fcommit = xcalloc(nfcommit + 1, sizeof *R->fcommit);
    for (size_t i = 0; i < nfcommit; ++i) {
        R->fcommit[i] = r_sig(r);
    }
    R->nfcommit = nfcommit;
    size_t nline_commit = r_count(r, MAX_COUNT, 1);
    if (r->bad) {
        return fail(L, "the timeline is damaged");
    }
    R->line_commit = xcalloc(nline_commit + 1, sizeof *R->line_commit);
    for (size_t i = 0; i < nline_commit; ++i) {
        R->line_commit[i] = r_sig(r);
    }
    R->nline_commit = nline_commit;
    if (r->bad || r->pos != r->n) {
        return fail(L, "damaged at its end");
    }
    /* what the timeline says about itself (a build abandoned after the last kept one may have named more files: 5.21) */
    if (R->nunits == 0 || R->nfcommit % 2 != 0 || R->nfcommit > 2 * s->fpath_count || R->nline_commit > (size_t)nline_ids + 1) {
        return fail(L, "the timeline does not fit the state");
    }
    for (size_t i = 0; i < R->nunits; ++i) {
        const Unit *u = &R->units[i];
        if (u->log_start > s->logbuf.length) {
            return fail(L, "a unit begins outside the transcript");
        }
        /* (a unit that ends on a loop stack: the next one begins on it, 5.93) */
        if (u->loop_end && (i + 1 >= R->nunits || R->units[i + 1].loop == NULL)) {
            return fail(L, "a unit ends on a loop stack that the unit after it does not begin on");
        }
        if (!u->loop_end && i + 1 < R->nunits && R->units[i + 1].loop != NULL) {
            return fail(L, "a unit begins on a loop stack that the unit before it did not end on");
        }
        /* (5.94) a closer that ends on a loop stack: the next unit begins on it, in the file the closer returned to, with the levels
         * it kept at the bottom */
        if (u->loop_end && u->closer) {
            const Unit *next = &R->units[i + 1];
            const Frame *nf = next->frame;
            size_t next_depth = 1;
            if (nf != NULL) {
                next_depth = nf->depth;
            }
            if (next_depth != u->end_depth || next->loop->nlv < u->loop_keep || next->src_start != u->src_end) {
                return fail(L, "a closer that ends on a loop stack does not fit the unit after it");
            }
        }
        /* (a unit that began in an included file has its places in that file, which the frame names; one that left the file it
         * began in ended in another) */
        if (u->frame == NULL && u->src_start > R->source_len) {
            return fail(L, "a unit begins outside the source");
        }
        /* (a unit that began on a loop stack may find in the buffer a line read ahead before it began, and give it back: it then ends
         * where that line begins, before the place it began at, and its read-ahead lies in that line, 5.93) */
        bool found_line = u->loop != NULL && !u->moves;
        bool ends_before = found_line && u->gives_back;
        if (u->frame == NULL && !u->moves && ((u->src_start > u->src_end && !ends_before) || u->src_end > R->source_len)) {
            return fail(L, "a unit lies outside the source");
        }
        /* (a read-ahead is a place in the file the unit ends in: the one it began in, or the one a closer ended on, 5.74) */
        if (u->ahead_end != 0) {
            bool root_end = u->frame == NULL;
            if (u->closer) {
                root_end = u->end_depth == 1;
            } else if (u->moves || (u->ahead_end < u->src_start && !found_line)) {
                return fail(L, "a unit read ahead outside the source");
            }
            if (root_end && u->ahead_end > R->source_len) {
                return fail(L, "a unit read ahead outside the source");
            }
        }
        if (u->gives_back && (u->ahead_end == 0 || (u->moves && !u->closer) || u->ahead_end <= u->src_end)) {
            return fail(L, "a unit gives back a line it did not read ahead");
        }
        if (!u->gives_back && u->ahead_tok != 0) {
            return fail(L, "a unit keeps a token read ahead it did not give back");
        }
        if (u->opens) {
            /* an opener's replay rebuilds the input stack from the frame of the unit after it (5.57) */
            size_t anchor = 0;
            if (u->frame != NULL) {
                anchor = u->frame->depth - 1;
            }
            const Frame *next = NULL;
            if (i + 1 < R->nunits) {
                next = R->units[i + 1].frame;
            }
            if (!u->moves || u->closer || u->opens_base == 0 || u->opens_base > anchor + 1 || next == NULL ||
                next->depth != u->end_depth || u->opens_base + 1 > next->depth || !R->units[i + 1].fresh) {
                return fail(L, "an opener does not fit the unit after it");
            }
            for (size_t k = u->opens_base; k + 1 < next->depth; ++k) {
                if (next->lv[k].kind != LV_TOKENS) {
                    return fail(L, "an opener does not fit the unit after it");
                }
            }
            if (u->opens_base <= anchor && next->lv[u->opens_base - 1].kind != u->frame->lv[u->opens_base - 1].kind) {
                return fail(L, "an opener does not fit the unit after it");
            }
        }
    }
    if (!holders_ok(L)) {
        return false;
    }
    if (!page_positions_ok(L)) {
        return false;
    }
    lap(L, "checks");
    return true;
}

/* ---- the session's entry points (record.h) ---- */

/* The lock file of a session (session-HASH.lock beside session-HASH.tts): a writer holds it exclusively from before its fork until
 * the file is in place, so that a run starting meanwhile waits for the session rather than read the one before. */
static char *lock_path_of(const char *session_path) {
    size_t length = strlen(session_path);
    char *path = xmalloc(length + 8);
    memcpy(path, session_path, length + 1);
    if (length > 4 && strcmp(path + length - 4, ".tts") == 0) {
        length -= 4;
    }
    memcpy(path + length, ".lock", 6);
    return path;
}

/* Takes the lock of a session (LOCK_EX for a writer, which makes the file and marks it used; LOCK_SH for a reader, for whom a missing
 * file means no writer). Returns the descriptor that holds it, or -1 when there is none to hold: no lock file, or a wait longer than
 * SESSION_LOCK_WAIT_MS (said), or an error (said). */
static int lock_take(const char *path, int how) {
    bool writer = how == LOCK_EX;
    int fd = -1;
    if (writer) {
        fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    } else {
        fd = open(path, O_RDONLY | O_CLOEXEC);
    }
    if (fd < 0) {
        if (writer || errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot open %s: %s\n", path, strerror(errno));
        }
        return -1;
    }
    long waited_ms = 0;
    for (;;) {
        if (flock(fd, how | LOCK_NB) == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EWOULDBLOCK) {
            fprintf(stderr, "NuTeX: cannot lock %s: %s\n", path, strerror(errno));
            close(fd);
            return -1;
        }
        if (waited_ms >= SESSION_LOCK_WAIT_MS) {
            fprintf(stderr, "NuTeX: %s is still held after %d ms; going on without it\n", path, (int)SESSION_LOCK_WAIT_MS);
            close(fd);
            return -1;
        }
        struct timespec pause = {0, 1000000};
        nanosleep(&pause, NULL);           /* (an interrupted pause only shortens the wait) */
        waited_ms += 1;
    }
    if (writer && futimens(fd, NULL) != 0) {
        fprintf(stderr, "NuTeX: cannot touch %s: %s\n", path, strerror(errno));
    }
    return fd;
}

static void lock_drop(int fd) {
    if (fd >= 0 && close(fd) != 0) {
        fprintf(stderr, "NuTeX: closing a session lock: %s\n", strerror(errno));
    }
}

/* Maps the session file's header and payload, their pages read in at once (the load reads all of it, and a fault per page costs
 * more); the far section after them (5.87) is not mapped. The descriptor stays open in `fd_out` (the far store reads the far section
 * through it: the same file, whatever replaces its name later); `file_length` is the whole file's. */
static bool session_file_map(const char *path, uint8_t **data, size_t *length, int *fd_out, uint64_t *file_length) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return false;
    }
    uint64_t total = (uint64_t)st.st_size;
    size_t size = (size_t)total;
    uint8_t header[SESSION_HEADER_BYTES];
    if (total >= SESSION_HEADER_BYTES && pread(fd, header, sizeof header, 0) == (ssize_t)sizeof header) {
        uint64_t payload = get_u64le(header + 12);
        if (payload <= total - SESSION_HEADER_BYTES) {
            size = (size_t)(SESSION_HEADER_BYTES + payload);    /* (a payload past the end is found "cut short" by the caller) */
        }
    }
    int flags = MAP_PRIVATE;
#ifdef MAP_POPULATE
    flags |= MAP_POPULATE;
#endif
    void *map = mmap(NULL, size, PROT_READ, flags, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return false;
    }
    *data = map;
    *length = size;
    *fd_out = fd;
    *file_length = total;
    return true;
}

/* The far section of a session being loaded (5.87) becomes a file of the far store, read through a descriptor of its own. */
static bool far_attach(Loader *L, int fd, const char *path, uint64_t base, uint64_t far_length) {
    int far_fd = dup(fd);
    if (far_fd < 0) {
        fprintf(stderr, "NuTeX: the far section of %s: %s\n", path, strerror(errno));
        return false;
    }
    if (fcntl(far_fd, F_SETFD, FD_CLOEXEC) != 0) {
        fprintf(stderr, "NuTeX: the far section of %s: %s\n", path, strerror(errno));
    }
    uint16_t file = store_attach(far_fd, path, base, far_length);
    if (file == 0) {
        return false;
    }
    L->far_file = file;
    L->far_length = far_length;
    return true;
}

static bool session_debug(void) {
    const char *e = getenv("NUTEX_SESSION_DEBUG");
    return e != NULL && *e != 0 && strcmp(e, "0") != 0;
}

/* Loads a mapped session (`data`, the header and payload, `length` bytes, of the file `fd`, `file_length` bytes long, at `path` for
 * messages) into R, which holds no state. A repack's (`in_place`) has no far section: its far references name the far store's files.
 * Returns whether it was loaded; when not, R is as it was and *why says why. */
static bool load_mapped(Rec *R, const uint8_t *data, size_t length, int fd, uint64_t file_length, const char *path, bool in_place,
                        double t0, const char **why) {
    Loader L;
    memset(&L, 0, sizeof L);
    L.R = R;
    L.debug = session_debug();
    L.lap_start = t0;
    L.far_in_place = in_place;
    bool ok = length >= SESSION_HEADER_BYTES && memcmp(data, SESSION_MAGIC, 8) == 0;
    if (!ok) {
        L.why = "not a session file";
    }
    if (ok) {
        uint32_t version = (uint32_t)data[8] | ((uint32_t)data[9] << 8) | ((uint32_t)data[10] << 16) | ((uint32_t)data[11] << 24);
        uint64_t payload = get_u64le(data + 12);
        uint64_t sum = get_u64le(data + 20);
        uint64_t far_length = get_u64le(data + 28);
        if (version != SESSION_VERSION) {
            ok = false;
            L.why = "of another version";
        } else if (payload != length - SESSION_HEADER_BYTES || payload < SESSION_TABLE_BYTES ||
                   far_length != file_length - length) {
            ok = false;
            L.why = "cut short";
        } else if (in_place && far_length != 0) {
            ok = false;
            L.why = "a repack with a far section";
        } else if (far_length > 0 && !far_attach(&L, fd, path, length, far_length)) {
            ok = false;
            L.why = "its far section cannot be opened";
        } else if (checksum(data + SESSION_HEADER_BYTES, SESSION_TABLE_BYTES) != sum) {
            ok = false;
            L.why = "damaged (its checksum)";
        } else if (!read_table(&L, data + SESSION_HEADER_BYTES, (size_t)payload)) {
            ok = false;
            L.why = "damaged (its table)";
        } else if (checksum(L.tok_part.sections[SEC_MAIN], L.tok_part.lengths[SEC_MAIN]) != L.tok_part.sums[SEC_MAIN]) {
            ok = false;
            L.why = "damaged (its checksum)";
        }
    }
    lap(&L, "map+checksum");
    if (ok) {
        W id = {0};
        identity_bytes(R, &id);
        L.r = (Rd){L.tok_part.sections[SEC_MAIN], L.tok_part.lengths[SEC_MAIN], 0, false};
        ok = session_decode(&L, id.d, id.n);
        free(id.d);
        if (!ok && L.why == NULL) {
            L.why = "damaged";
        }
    }
    /* (a load that failed may have left threads running: what they made is taken over and freed with the rest) */
    if (!join_pools(&L)) {
        ok = false;
    }
    join_bodies(&L);
    if (ok) {
        /* the far items: on the list of items with a record, each record counted live in its file (5.87) */
        for (size_t i = 0; i < L.nitems; ++i) {
            PdfItem *it = L.items[i];
            if (it->far_ref.file != 0) {
                pdf_far_register(it);
                store_live(&it->far_ref);
            }
        }
        for (size_t i = 0; i < R->nunits; ++i) {
            const Span *sp = R->units[i].span;
            if (sp != NULL && sp->far.file != 0) {
                store_live(&sp->far);
            }
        }
        loader_release_pools(&L);
        rec_lines_loaded(R);
        R->s->rec = R;
    } else {
        loader_drop(&L);
        if (L.far_file != 0) {
            store_detach(L.far_file);
        }
    }
    lap(&L, "release");
    loader_free_arrays(&L);
    if (session_debug()) {
        if (ok) {
            fprintf(stderr, "NuTeX: session loaded from %s (%zu bytes) in %.2f ms (%s )\n", path, length, now_ms() - t0, L.laps);
        } else {
            fprintf(stderr, "NuTeX: session %s not used: %s (at byte %zu of the payload)\n", path, L.why, L.r.pos);
        }
    }
    *why = L.why;
    return ok;
}

bool session_restore(Rec *R) {
    if (R->s != NULL || R->cfg.session_dir == NULL) {
        return false;
    }
    double t0 = now_ms();
    char *path = session_path(R);
    /* a process may still be writing this session: wait until it is in place */
    char *lock_path = lock_path_of(path);
    lock_drop(lock_take(lock_path, LOCK_SH));
    free(lock_path);
    uint8_t *data = NULL;
    size_t length = 0;
    int fd = -1;
    uint64_t file_length = 0;
    if (!session_file_map(path, &data, &length, &fd, &file_length)) {
        if (session_debug()) {
            fprintf(stderr, "NuTeX: no session at %s\n", path);
        }
        free(path);
        return false;
    }
    const char *why = NULL;
    bool ok = load_mapped(R, data, length, fd, file_length, path, false, t0, &why);
    if (ok) {
        R->disk_current = false;        /* (the files on disk may be anyone's: the first build writes them) */
        R->session_dirty = false;
        if (utimensat(AT_FDCWD, path, NULL, 0) != 0) {
            fprintf(stderr, "NuTeX: cannot touch %s: %s\n", path, strerror(errno));
        }
    }
    file_unmap(data, length);
    if (close(fd) != 0) {
        fprintf(stderr, "NuTeX: closing %s: %s\n", path, strerror(errno));
    }
    R->session_load_ms = now_ms() - t0;
    R->session_loaded = ok;
    free(path);
    return ok;
}

/* Waits for the process writing the last save, if there is one. */
static void wait_child(Rec *R) {
    if (R->save_child == 0) {
        return;
    }
    int status = 0;
    pid_t pid = (pid_t)R->save_child;
    R->save_child = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "NuTeX: waiting for the session writer: %s\n", strerror(errno));
            return;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "NuTeX: the session writer failed (status %d)\n", status);
    }
}

/* Saves the session here, with its lock held (`lock`, given up after) and the cache trimmed after it; false when it was not written
 * (said). NUTEX_SESSION_SAVE_DELAY_MS (a test aid) holds the writer back that long first, so that a test can start a run while a
 * session is still being written. */
static bool store_here(Rec *R, const char *path, const BaseCounts *base, int lock) {
    const char *delay = getenv("NUTEX_SESSION_SAVE_DELAY_MS");
    if (delay != NULL && *delay != 0) {
        long ms = strtol(delay, NULL, 10);
        if (ms > 0 && ms <= 60000) {
            struct timespec pause = {ms / 1000, (ms % 1000) * 1000000};
            nanosleep(&pause, NULL);
        }
    }
    const char *why = NULL;
    size_t bytes = 0;
    double t0 = now_ms();
    bool ok = save_now(R, path, -1, base, &why, &bytes);
    lock_drop(lock);
    if (!ok) {
        fprintf(stderr, "NuTeX: the session was not saved: %s\n", why);
        return false;
    }
    session_cache_trim(R->cfg.session_dir, path);
    if (session_debug()) {
        fprintf(stderr, "NuTeX: session saved to %s (%zu bytes) in %.2f ms\n", path, bytes, now_ms() - t0);
    }
    return true;
}

void session_store_prepare(Rec *R) {
    if (!session_store_pending(R)) {
        return;
    }
    session_free_replaced(R);               /* (a session holds the timeline alone, 5.64) */
    rec_state_to_end(R);                    /* (it holds the state at the timeline's end) */
    session_freeze_all(R);                  /* (far regions as level-2 spans, 5.85: the file and its reload are smaller) */
}

void session_store(Rec *R, SessionSave how) {
    if (!session_store_pending(R)) {
        return;
    }
    session_store_prepare(R);
    wait_child(R);
    char *path = session_path(R);
    /* the counts the tables had when the format was loaded (rec_base_counts): what is above them is saved */
    BaseCounts base = R->base;
    R->session_dirty = false;
    char *lock_path = lock_path_of(path);
    int lock = lock_take(lock_path, LOCK_EX);
    free(lock_path);
    char fork_why[256];
    pid_t pid = solo_fork(fork_why, sizeof fork_why);
    if (pid < 0) {
        fprintf(stderr, "NuTeX: cannot start the session writer: %s\n", fork_why);
    }
    if (pid > 0) {
        /* the parent: the child holds the lock (the same open file) until its file is in place */
        lock_drop(lock);
        if (how == SESSION_SAVE_CHILD) {
            R->save_child = (long)pid;
        }
        free(path);
        return;
    }
    if (pid == 0) {
        /* the child: write and leave without running anything of the parent's at exit. A detached one is not waited for: it lets go
         * of the parent's output (a pipe the caller reads to its end), unless the session's messages are asked for. */
        if (how == SESSION_SAVE_DETACHED && !session_debug()) {
            int null_fd = open("/dev/null", O_RDWR);
            if (null_fd < 0 || dup2(null_fd, STDIN_FILENO) < 0 || dup2(null_fd, STDOUT_FILENO) < 0 || dup2(null_fd, STDERR_FILENO) < 0) {
                _exit(1);           /* (nothing to say it on: the parent's output is still ours, and it must not wait for us) */
            }
            if (null_fd > STDERR_FILENO) {
                close(null_fd);
            }
        }
        bool ok = store_here(R, path, &base, lock);
        if (!ok) {
            _exit(1);
        }
        _exit(0);
    }
    /* no child (another thread still ran, or fork failed): a detached save is done here instead; one the parent waits for is left
     * for later */
    if (pid < 0 && how == SESSION_SAVE_CHILD) {
        lock_drop(lock);
        R->session_dirty = true;
        free(path);
        return;
    }
    if (!store_here(R, path, &base, lock)) {
        R->session_dirty = true;
    }
    free(path);
}

void session_store_wait(Rec *R) {
    wait_child(R);
}

bool session_store_pending(const Rec *R) {
    return R->cfg.session_dir != NULL && R->s != NULL && R->session_dirty && R->nunits > 0;
}

/* ---- the repack (5.87) ----
 *
 * After the freeze pass the live process holds far more memory than a reload of its session: the pass frees the records of nearly
 * every unit, but malloc's pages stay resident wherever a block that lives on (a token list, a node, a page's operations) was
 * allocated among them during the build, and at 2,586 pages that was 2.5 times the reload. A repack is the reload, made in place:
 * between builds, once the pass is done, the process is larger than REPACK_MIN_MIB and than REPACK_GROWTH of its size after the last
 * repack, and nothing has been asked for REPACK_IDLE_MS since the last request was answered (5.88: the swap blocks, so it waits for
 * a pause in typing), a child process (forked once no other thread runs: solo.c) encodes the state as a session into an unlinked
 * file of the cache directory, with far pages left where they are in the far store (Saver.far_in_place). When the child is done and nothing moved on since it began (the
 * timeline: no build, no freeze; the far store: no file closed, no compaction), the session lets go of its timeline and state and
 * loads the file, which lays the state out afresh; malloc's freed pages go back to the system. What the old state's writer cache
 * hands over is copied after the load (pdf_cache_carry_over), and a long-running process maps its large blocks on their own
 * (core.c, long_running_malloc), so that nothing of the old layout holds a page (5.88). A build that begins first discards it. The loaded state is
 * a saved session's, which a warm build continues exactly as it continues one loaded at start (the session tests and the fuzzers
 * check that every build after a load gives the files of a cold build); the files on disk stay current when they were, and the view
 * keeps its record of the PDF on disk. A load that fails (said) leaves no state: the next build is cold. NUTEX_REPACK_EAGER=1 (a test
 * aid) repacks after every build, in this process, whatever the size. Under NUTEX_PARANOID the child's file is compared, before it
 * is loaded, with the same state saved in this process (repack_paranoid_check). */

#define REPACK_MIN_MIB 48L               /* (NUTEX_REPACK_MIN_MB) */
#define REPACK_GROWTH 1.25
#define REPACK_IDLE_MS 1500L            /* (NUTEX_REPACK_IDLE_MS) */

/* The bytes this process has resident, from /proc/self/statm (its second field, in pages); 0 when it cannot be read. */
static size_t resident_bytes(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (f == NULL) {
        return 0;
    }
    unsigned long long size_pages = 0;
    unsigned long long resident_pages = 0;
    int got = fscanf(f, "%llu %llu", &size_pages, &resident_pages);
    if (fclose(f) != 0) {
        fprintf(stderr, "NuTeX: closing /proc/self/statm: %s\n", strerror(errno));
    }
    if (got != 2 || resident_pages > size_pages) {
        return 0;
    }
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) {
        return 0;
    }
    return (size_t)resident_pages * (size_t)page;
}

bool session_repack_eager(void) {
    const char *e = getenv("NUTEX_REPACK_EAGER");
    return e != NULL && strcmp(e, "1") == 0;
}

static bool repack_possible(const Rec *R) {
    return R->s != NULL && R->nunits > 0 && !store_broken();
}

/* Lets the session go and loads the repack written to R->rp.fd. */
static bool repack_load(Rec *R) {
    double t0 = now_ms();
    int fd = R->rp.fd;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < SESSION_HEADER_BYTES) {
        fprintf(stderr, "NuTeX: the repack file cannot be read; the state stays as it is\n");
        return false;
    }
    size_t length = (size_t)st.st_size;
    int flags = MAP_PRIVATE;
#ifdef MAP_POPULATE
    flags |= MAP_POPULATE;
#endif
    void *map = mmap(NULL, length, PROT_READ, flags, fd, 0);
    if (map == MAP_FAILED) {
        fprintf(stderr, "NuTeX: the repack file cannot be mapped: %s; the state stays as it is\n", strerror(errno));
        return false;
    }
    bool disk_current = R->disk_current;
    bool dirty = R->session_dirty;
    uint64_t source_version = R->source_version;    /* (the source loaded is the same bytes: the client's buffer version it is) */
    bool view_disk = pdf_view_disk_is(R->s);
    if (!view_disk) {
        pdf_view_disk_carry(R->s);
    }
    store_hold(true);                       /* (the loaded files the old state refers to stay open for the new one) */
    struct PdfCache *old_cache = pdf_cache_take(R->s);
    rec_let_go(R);
    free(R->units);
    R->units = NULL;
    R->ucap = 0;
    loaded_fields_clear(R);
#ifdef __GLIBC__
    malloc_trim(0);                         /* (what the old state held goes back before the new one is laid out) */
#endif
    const char *why = NULL;
    bool ok = load_mapped(R, map, length, fd, (uint64_t)length, "(repack)", true, t0, &why);
    if (munmap(map, length) != 0) {
        fprintf(stderr, "NuTeX: unmapping the repack file: %s\n", strerror(errno));
    }
    if (ok) {
        pdf_cache_carry_over(R->s, old_cache);
    } else {
        pdf_cache_carry_over(NULL, old_cache);
    }
    store_hold(false);
    if (!ok) {
        fprintf(stderr, "NuTeX: the repack could not be loaded (%s); the next build starts from the beginning\n", why);
        R->disk_current = false;
        R->session_dirty = true;
        return false;
    }
    R->disk_current = disk_current;
    R->session_dirty = dirty;
    R->source_version = source_version;
    if (view_disk && disk_current) {
        pdf_view_disk_adopt(R->s);
    } else {
        pdf_view_disk_carried(R->s);
    }
    R->trim_owed = UINT32_MAX;
    rec_heap_give_back(R);                  /* (malloc's free pages, and the idle pass's giving back after it) */
    R->rp.count += 1;
    R->rp.ms_load = now_ms() - t0;
    R->rp.measure_owed = true;              /* (the giving back goes on in the quiet: session_repack_slice measures after it) */
    return true;
}

static void repack_close(Rec *R) {
    if (!R->rp.open) {
        return;
    }
    if (close(R->rp.fd) != 0) {
        fprintf(stderr, "NuTeX: closing the repack file: %s\n", strerror(errno));
    }
    R->rp.open = false;
}

/* Ends the child of a repack in progress (a build begins, or the process ends): its file is not loaded. */
void session_repack_cancel(Rec *R) {
    if (R->rp.child != 0) {
        pid_t pid = (pid_t)R->rp.child;
        R->rp.child = 0;
        if (kill(pid, SIGKILL) != 0 && errno != ESRCH) {
            fprintf(stderr, "NuTeX: stopping the repack writer: %s\n", strerror(errno));
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) {
                fprintf(stderr, "NuTeX: waiting for the repack writer: %s\n", strerror(errno));
                break;
            }
        }
        R->rp.discarded += 1;
    }
    repack_close(R);
}

/* Encodes the state into the repack's file (R->rp.fd): the child's work. */
static bool repack_write_here(Rec *R) {
    const char *why = NULL;
    size_t bytes = 0;
    BaseCounts base = R->base;
    if (!save_now(R, NULL, R->rp.fd, &base, &why, &bytes)) {
        fprintf(stderr, "NuTeX: the repack was not written: %s\n", why);
        return false;
    }
    if (store_fault("repackcorrupt") && bytes > SESSION_HEADER_BYTES) {
        /* fault: a byte in the middle of the payload changed on disk; the load must refuse it */
        uint8_t byte = 0;
        off_t at = (off_t)(SESSION_HEADER_BYTES + (bytes - SESSION_HEADER_BYTES) / 2);
        if (pread(R->rp.fd, &byte, 1, at) != 1) {
            return false;
        }
        byte ^= 0x5a;
        if (pwrite(R->rp.fd, &byte, 1, at) != 1) {
            return false;
        }
    }
    return true;
}

/* Starts a repack: the state brought to the timeline's end, a new unlinked file, and the child that encodes the state into it. False
 * (said) when it could not be started. */
static bool repack_begin(Rec *R) {
    session_free_replaced(R);               /* (a session holds the timeline alone, 5.64) */
    rec_state_to_end(R);
    char *path = NULL;
    int fd = store_unlinked_file("repack", &path);
    free(path);
    if (fd < 0) {
        return false;
    }
    R->rp.fd = fd;
    R->rp.open = true;
    R->rp.serial = R->timeline_serial;
    R->rp.epoch = store_epoch();
    char fork_why[256];
    pid_t pid = solo_fork(fork_why, sizeof fork_why);
    if (pid < 0) {
        fprintf(stderr, "NuTeX: cannot start the repack writer: %s\n", fork_why);
        repack_close(R);
        return false;
    }
    if (pid == 0) {
        bool ok = repack_write_here(R);
        if (!ok) {
            _exit(1);
        }
        _exit(0);
    }
    R->rp.child = (long)pid;
    return true;
}

/* NUTEX_PARANOID ends the process here (99) with what failed. */
static void repack_paranoid_fail(const char *what) {
    fprintf(stderr, "NuTeX: PARANOID MISMATCH: the repack written by its child: %s\n", what);
    fflush(stderr);
    exit(99);
}

enum { REPACK_COMPARE_BYTES = 64 * 1024 };

/* NUTEX_PARANOID: the repack's file, written by the child, is compared byte for byte with the same state encoded here as the child
 * encodes it (save_now, far references in place) into a second unlinked file: a child forked once no other thread runs (solo.c)
 * writes what this process writes. Made before the load, while the state is the one the child saw (repack_finish checks that nothing
 * moved on). A difference, or a comparison that cannot be made, ends the process. */
static void repack_paranoid_check(Rec *R) {
    char *path = NULL;
    int fd = store_unlinked_file("repack check", &path);
    free(path);
    if (fd < 0) {
        repack_paranoid_fail("the file to compare it with cannot be made");
    }
    const char *why = NULL;
    size_t bytes = 0;
    BaseCounts base = R->base;
    if (!save_now(R, NULL, fd, &base, &why, &bytes)) {
        repack_paranoid_fail(why);
    }
    struct stat child_st;
    struct stat here_st;
    if (fstat(R->rp.fd, &child_st) != 0 || fstat(fd, &here_st) != 0) {
        repack_paranoid_fail(strerror(errno));
    }
    uint8_t *child_bytes = xmalloc(REPACK_COMPARE_BYTES);
    uint8_t *here_bytes = xmalloc(REPACK_COMPARE_BYTES);
    off_t at = 0;
    off_t shorter = child_st.st_size;
    if (here_st.st_size < shorter) {
        shorter = here_st.st_size;
    }
    char what[160];
    what[0] = 0;
    while (at < shorter && what[0] == 0) {
        size_t want = REPACK_COMPARE_BYTES;
        if ((off_t)want > shorter - at) {
            want = (size_t)(shorter - at);
        }
        ssize_t got_child = pread(R->rp.fd, child_bytes, want, at);
        ssize_t got_here = pread(fd, here_bytes, want, at);
        if (got_child != (ssize_t)want || got_here != (ssize_t)want) {
            snprintf(what, sizeof what, "the files cannot be read at byte %lld", (long long)at);
            break;
        }
        for (size_t k = 0; k < want; ++k) {
            if (child_bytes[k] != here_bytes[k]) {
                snprintf(what, sizeof what, "it differs from the state saved in this process at byte %lld", (long long)(at + (off_t)k));
                break;
            }
        }
        at += (off_t)want;
    }
    free(child_bytes);
    free(here_bytes);
    if (what[0] == 0 && child_st.st_size != here_st.st_size) {
        snprintf(what, sizeof what, "it is %lld bytes long, the state saved in this process %lld", (long long)child_st.st_size,
                 (long long)here_st.st_size);
    }
    if (what[0] != 0) {
        repack_paranoid_fail(what);
    }
    if (close(fd) != 0) {
        repack_paranoid_fail(strerror(errno));
    }
}

/* The child ended with `status`: its file is loaded when it was written and nothing moved on since it began. */
static void repack_finish(Rec *R, int status) {
    R->rp.child = 0;
    bool written = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    bool same = R->rp.serial == R->timeline_serial && R->rp.epoch == store_epoch() && !R->positioned && repack_possible(R);
    if (!written || !same) {
        if (!written) {
            fprintf(stderr, "NuTeX: the repack writer failed (status %d)\n", status);
        }
        R->rp.discarded += 1;
        repack_close(R);
        R->rp.rss_after = resident_bytes();     /* (not again until the process grows further) */
        return;
    }
    if (R->paranoid) {
        repack_paranoid_check(R);
    }
    repack_load(R);
    repack_close(R);
}

void session_repack_now(Rec *R) {
    if (!repack_possible(R) || R->rp.child != 0) {
        return;
    }
    if (!repack_begin(R)) {
        return;
    }
    pid_t pid = (pid_t)R->rp.child;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "NuTeX: waiting for the repack writer: %s\n", strerror(errno));
            R->rp.child = 0;
            repack_close(R);
            return;
        }
    }
    repack_finish(R, status);
}

bool session_repack_settling(const Rec *R) {
    return R->rp.measure_owed;
}

int session_repack_idle_ms(void) {
    static long idle_ms = -1;
    if (idle_ms < 0) {
        idle_ms = env_long("NUTEX_REPACK_IDLE_MS", REPACK_IDLE_MS, 0, 3600000);
    }
    return (int)idle_ms;
}

static size_t repack_min_bytes(void) {
    static long min_mib = -1;
    if (min_mib < 0) {
        min_mib = env_long("NUTEX_REPACK_MIN_MB", REPACK_MIN_MIB, 0, 1048576);
    }
    return (size_t)min_mib << 20;
}

bool session_repack_due(Rec *R) {
    if (R->rp.child != 0) {
        return false;
    }
    if (!repack_possible(R)) {
        return false;
    }
    size_t rss = resident_bytes();
    if (R->rp.measure_owed) {
        R->rp.measure_owed = false;         /* (called once the quiet work is done: the size the next repack is measured against) */
        R->rp.rss_after = rss;
        return false;
    }
    if (rss < repack_min_bytes()) {
        return false;
    }
    if (R->rp.rss_after > 0 && (double)rss < (double)R->rp.rss_after * REPACK_GROWTH) {
        return false;
    }
    return true;
}

bool session_repack_begin(Rec *R) {
    if (!repack_begin(R)) {
        R->rp.rss_after = resident_bytes(); /* (not again until the process grows further) */
        return false;
    }
    return true;
}

bool session_repack_slice(Rec *R) {
    if (R->rp.child == 0) {
        return false;
    }
    int status = 0;
    pid_t pid = (pid_t)R->rp.child;
    pid_t done = waitpid(pid, &status, WNOHANG);
    if (done == 0) {
        return true;
    }
    if (done < 0 && errno == EINTR) {
        return true;
    }
    if (done < 0) {
        fprintf(stderr, "NuTeX: waiting for the repack writer: %s\n", strerror(errno));
        R->rp.child = 0;
        repack_close(R);
        return false;
    }
    repack_finish(R, status);
    return false;
}

/* ---- a level-2 span's units as a far record (5.92) ----
 *
 * The record of the units a level-2 span stands for, written by the idle pass when it makes the span and read back when the span is
 * not reused whole (rec_span.c span_descend). The codec of a session's: a header (a version, then the length and checksum of each
 * section), the token lists the units' nodes and box records hold, the nodes, the bodies, and a main section: the units' count, the
 * place of the first in the source and its line where the span was made, the count of the items, the box records and the units. What the units refer to and the record does not hold is the span's: the items of its output operations (by place, each
 * once in order), the frame of the unit standing for it, and the token lists of the table their values and entries name (Span.toks). */

enum { CHILD_TOKS, CHILD_NODES, CHILD_BODIES, CHILD_MAIN, CHILD_SECTIONS };
enum { CHILD_VERSION = 3, CHILD_HEADER_BYTES = 1 + CHILD_SECTIONS * 16 };
static const int child_section[CHILD_SECTIONS] = {SEC_TOKS, SEC_NODES, SEC_BODIES, SEC_MAIN};

/* The items of the span's output operations, each once, in order, into `pool`. */
static void span_item_pool(const Span *sp, Pool *pool) {
    for (uint32_t k = 0; k < sp->nvops; ++k) {
        PdfItem *item = sp->vops[k].item;
        if (item == NULL) {
            continue;
        }
        uint32_t id = 0;
        if (!pool_find(pool, item, &id)) {
            pool_add(pool, item, 0);
        }
    }
}

uint8_t *span_children_encode(Rec *R, const Unit *units, size_t n, const Span *sp, const uint32_t *boxes, uint32_t nboxes,
                              size_t *length, const char **why) {
    *length = 0;
    if (n == 0) {
        *why = "no units";
        return NULL;
    }
    Saver v;
    memset(&v, 0, sizeof v);
    v.R = R;
    v.s = R->s;
    span_item_pool(sp, &v.items);
    size_t nitems = v.items.n;
    bool frames_one = true;
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            collect_body(&v, u->pc[k].body);
        }
        collect_boxset(&v, u->boxes);
        if ((u->frame == NULL) != (units[0].frame == NULL)) {
            frames_one = false;
        }
    }
    const TokTable *t = &R->s->toktab;
    for (uint32_t k = 0; k < nboxes; ++k) {
        collect_node(&v, t->boxes[boxes[k]]);
    }
    const char *err = v.err;
    if (err == NULL && v.items.n != nitems) {
        err = "a unit ships an item that is not one of the span's";
    }
    if (err == NULL && !frames_one) {
        err = "units over other frames";
    }
    if (err != NULL) {
        *why = err;
        pool_free(&v.toks);
        pool_free(&v.objs);
        pool_free(&v.items);
        pool_free(&v.bodies);
        pool_free(&v.boxsets);
        return NULL;
    }
    W sec[CHILD_SECTIONS];
    memset(sec, 0, sizeof sec);
    w_tok_pool(&v, &sec[CHILD_TOKS]);
    w_node_pool(&v, &sec[CHILD_NODES]);
    w_bodies(&v, &sec[CHILD_BODIES]);
    W *m = &sec[CHILD_MAIN];
    w_var(m, n);
    w_var(m, units[0].src_start);
    w_sig(m, units[0].line);
    w_var(m, nitems);
    w_var(m, nboxes);
    for (uint32_t k = 0; k < nboxes; ++k) {
        w_var(m, boxes[k]);
        w_var(m, pool_ref(&v.objs, t->boxes[boxes[k]]));
    }
    w_boxsets(&v, m);
    for (size_t i = 0; i < n; ++i) {
        uint64_t frame_ref = 0;
        if (units[i].frame != NULL) {
            frame_ref = 1;
        }
        w_unit(&v, m, &units[i], frame_ref);
    }
    size_t total = CHILD_HEADER_BYTES;
    for (int k = 0; k < CHILD_SECTIONS; ++k) {
        total += sec[k].n;
    }
    uint8_t *data = xmalloc(total);
    data[0] = CHILD_VERSION;
    size_t at = CHILD_HEADER_BYTES;
    for (int k = 0; k < CHILD_SECTIONS; ++k) {
        put_u64le(data + 1 + 16 * k, sec[k].n);
        put_u64le(data + 1 + 16 * k + 8, checksum(sec[k].d, sec[k].n));
        if (sec[k].n > 0) {
            memcpy(data + at, sec[k].d, sec[k].n);
        }
        at += sec[k].n;
        free(sec[k].d);
    }
    pool_free(&v.toks);
    pool_free(&v.objs);
    pool_free(&v.items);
    pool_free(&v.bodies);
    pool_free(&v.boxsets);
    *length = total;
    return data;
}

/* What a decode of a far record made and holds, given back (the items and the frame are the span's: only borrowed). */
static void child_loader_release(Loader *L) {
    for (size_t i = 0; i < L->nbodies; ++i) {
        rec_body_release(L->R, L->bodies[i]);
    }
    for (size_t i = 0; i < L->nboxsets; ++i) {
        rec_boxset_release(L->boxsets[i]);
    }
    for (size_t i = 0; i < L->nobjs; ++i) {
        if (L->obj_kinds[i] == OBJ_LIST) {
            nodelist_release(L->objs[i]);
        } else {
            node_release(L->objs[i]);
        }
    }
    for (size_t i = 0; i < L->ntoks; ++i) {
        toklist_release(L->toks[i]);
    }
    free(L->toks);
    free(L->objs);
    free(L->obj_kinds);
    free(L->boxsets);
    free(L->loops);
    free(L->bodies);
    free(L->pending);
    free(L->refs);
}

/* The boxes of a far record (span_children_encode): each index it was at, rising, and the box, interned again (L->box_new). */
static bool r_child_boxes(Loader *L) {
    Rd *r = &L->r;
    size_t nbox = r_count(r, MAX_COUNT, 2);
    if (r->bad) {
        return fail(L, "a record of units with a damaged table of boxes");
    }
    L->box_old = xcalloc(nbox + 1, sizeof *L->box_old);
    L->box_new = xcalloc(nbox + 1, sizeof *L->box_new);
    for (size_t k = 0; k < nbox; ++k) {
        uint32_t old = (uint32_t)r_uptr(r, UINT32_MAX);
        uint64_t ref = r_var(r);
        if (r->bad || old == 0 || (k > 0 && old <= L->box_old[k - 1])) {
            return fail(L, "a record of units with a damaged table of boxes");
        }
        if (ref == 0 || ref > L->nobjs || L->obj_kinds[ref - 1] != OBJ_NODE) {
            return fail(L, "a record of units names a box that does not exist");
        }
        L->box_old[k] = old;
        L->box_new[k] = box_intern(L->s, node_retain(L->objs[ref - 1]));
        L->nbox = k + 1;
    }
    return true;
}

Unit *span_children_decode(Rec *R, const Span *sp, Frame *frame, const uint8_t *data, size_t length, size_t *n_out, size_t *src_start,
                           const char **why) {
    TexState *s = R->s;
    *n_out = 0;
    if (length < CHILD_HEADER_BYTES || data[0] != CHILD_VERSION) {
        *why = "not a record of units";
        return NULL;
    }
    Part p;
    memset(&p, 0, sizeof p);
    p.heap = true;
    size_t at = CHILD_HEADER_BYTES;
    for (int k = 0; k < CHILD_SECTIONS; ++k) {
        uint64_t size = get_u64le(data + 1 + 16 * k);
        if (size > length - at) {
            *why = "a record of units cut short";
            return NULL;
        }
        int sec = child_section[k];
        p.sections[sec] = data + at;
        p.lengths[sec] = (size_t)size;
        p.sums[sec] = get_u64le(data + 1 + 16 * k + 8);
        at += (size_t)size;
    }
    if (at != length) {
        *why = "a record of units with bytes after its sections";
        return NULL;
    }
    p.names_count = s->names.count;
    p.nline_ids = R->nline_ids;
    p.nfonts = s->nfonts;
    p.nglue = s->gluetab.count;
    p.nodes = &s->nodes;
    p.read_owner = R;
    bool ok = r_tok_pool(&p);
    if (ok) {
        ok = r_node_pool(&p);
    }
    if (ok) {
        ok = r_body_part(&p);
    }
    Loader L;
    memset(&L, 0, sizeof L);
    L.R = R;
    L.s = s;
    L.nline_ids = R->nline_ids;
    L.toks = p.toks;
    L.ntoks = p.ntoks;
    L.objs = p.objs;
    L.obj_kinds = p.obj_kinds;
    L.nobjs = p.nobjs;
    L.bodies = p.bodies;
    L.pending = p.pending;
    L.nbodies = p.nbodies;
    L.refs = p.refs;
    L.nrefs = p.nrefs;
    L.why = p.why;
    Pool items;
    memset(&items, 0, sizeof items);
    span_item_pool(sp, &items);
    L.items = (PdfItem **)items.items;
    L.nitems = items.n;
    Frame *frames[1] = {frame};
    L.frames = frames;
    L.nframes = 0;
    if (frame != NULL) {
        L.nframes = 1;
    }
    Unit *units = NULL;
    size_t n = 0;
    size_t nread = 0;
    if (ok) {
        L.r = (Rd){p.sections[SEC_MAIN], p.lengths[SEC_MAIN], 0, false};
        if (checksum(p.sections[SEC_MAIN], p.lengths[SEC_MAIN]) != p.sums[SEC_MAIN]) {
            ok = fail(&L, "damaged (the checksum of a section)");
        }
    }
    if (ok) {
        Rd *r = &L.r;
        n = r_count(r, MAX_COUNT, 8);
        *src_start = r_count(r, SIZE_MAX, 0);
        (void)r_range(r, LONG_MIN, LONG_MAX);           /* (the first unit's line: the units' own say it again) */
        size_t nitems = r_count(r, MAX_COUNT, 0);
        if (r->bad || n == 0 || n != sp->nunits) {
            ok = fail(&L, "a record of another number of units");
        } else if (nitems != L.nitems) {
            ok = fail(&L, "a record of other items");
        }
    }
    if (ok) {
        ok = r_child_boxes(&L);
    }
    if (ok) {
        ok = r_boxsets(&L);
    }
    if (ok) {
        ok = settle_bodies(&L);
    }
    if (ok) {
        units = xcalloc(n + 1, sizeof *units);
        for (size_t i = 0; i < n && ok; ++i) {
            nread = i + 1;
            ok = r_unit(&L, &units[i], false, false);
        }
    }
    if (ok && (L.r.bad || L.r.pos != L.r.n)) {
        ok = fail(&L, "a record of units with bytes after them");
    }
    /* the holders a recorded unit holds, taken for what was read and checked (each body's settled parts, each piece's overrides), so
     * that the units and bodies given back below give back only what they hold */
    for (size_t i = 0; i < L.nbodies; ++i) {
        rec_body_take_holders(R, L.bodies[i]);
    }
    for (size_t i = 0; i < nread; ++i) {
        const Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            const Piece *pc = &u->pc[k];
            for (uint32_t x = 0; x < pc->nov; ++x) {
                toktab_rec_retain(s, val_tok(s, pc->body->writes[pc->ov[x].index].cell, pc->ov[x].value));
            }
        }
    }
    child_loader_release(&L);
    pool_free(&items);
    /* a box interned for the record that no unit read back holds (a record refused part way) leaves the table */
    for (size_t k = 0; k < L.nbox; ++k) {
        toktab_drop_unheld(s, L.box_new[k]);
    }
    free(L.box_old);
    free(L.box_new);
    if (!ok) {
        *why = L.why;
        if (*why == NULL) {
            *why = "damaged";
        }
        if (units != NULL) {
            rec_units_free(R, units, nread);
            free(units);
        }
        return NULL;
    }
    *n_out = n;
    return units;
}
