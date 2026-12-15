/* Fonts that only METAFONT makes (mfont.h). */
#define _POSIX_C_SOURCE 200809L
#include "mfont.h"
#include "gftopk.h"
#include "mf.h"
#include "sha512.h"
#include "tex.h"
#include "util.h"
#include "xalloc.h"

#include <dirent.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* What the cache's identities say of the programs: a change to either change file that changes what they write changes this. */
#define MFONT_VERSION "nutex-mf 1: METAFONT 2.71828182 (mf-nutex.ch), GFtoPK 2.4 (gftopk-nutex.ch)"
#define MFONT_MAGIC "nutex-mf-cache 1\n"

enum {
    MFONT_MEM_TOP = 500000,         /* mem of TeX Live's mf (main_memory) */
    MFONT_MAX_READS = 1000,         /* files a run may read and still be cached (a font reads a dozen) */
    MFONT_NAME_MAX = 200,           /* the longest font name looked for */
    MFONT_CACHE_FILES = 2000,
    MFONT_FIELD_MAX = 64 * 1024 * 1024
};
#define MFONT_CACHE_BYTES ((uint64_t)512 * 1024 * 1024)
#define MFONT_MAX_AGE_S (90L * 24 * 3600)

/* The date METAFONT writes into its GF files (and GFtoPK into the PK files): fixed, so that a font made again is the same bytes.
 * Nothing of a document shows it. */
static const int32_t MFONT_DATE[4] = {0, 1, 1, 2000};

typedef struct {
    char *name;                 /* as METAFONT asked for it */
    bool found;
    uint8_t *data;              /* (NULL when not found) */
    size_t length;
} MfRead;

typedef struct {
    MfRead *items;
    size_t count;
    size_t cap;
    bool overflow;              /* more than MFONT_MAX_READS: not a cacheable identity */
} MfReads;

static void reads_add(MfReads *r, const char *name, bool found, const uint8_t *data, size_t length) {
    if (r->count >= MFONT_MAX_READS) {
        r->overflow = true;
        return;
    }
    r->items = xgrow(r->items, &r->cap, r->count + 1, sizeof *r->items, 16);
    MfRead *e = &r->items[r->count];
    e->name = xstrdup(name);
    e->found = found;
    e->data = NULL;
    e->length = 0;
    if (found) {
        e->data = xmalloc(length + 1);
        if (length > 0) {
            memcpy(e->data, data, length);
        }
        e->length = length;
    }
    r->count += 1;
}

static void reads_free(MfReads *r) {
    for (size_t i = 0; i < r->count; i++) {
        free(r->items[i].name);
        free(r->items[i].data);
    }
    free(r->items);
    memset(r, 0, sizeof *r);
}

/* ---- finding METAFONT's files ---- */

typedef struct {
    bool failed;                /* the tree could not give a file it lists (a fetch failed): said after the run */
    char why[1024];
} LookupFailure;

/* A file METAFONT asks for, as kpathsea's MFINPUTS finds it: the working directory (unless `tree_only`, for the base), then
 * metafont/ and fonts/source/ of the tree. True with a fresh copy in *data. A read of the tree is noted for the recorder when
 * `note`. */
static bool mf_lookup(TexState *s, bool tree_only, bool note, const char *name, uint8_t **data, size_t *length,
                      LookupFailure *failure) {
    *data = NULL;
    *length = 0;
    if (name[0] == 0 || strchr(name, ':') != NULL) {
        return false;
    }
    if (!tree_only || name[0] == '/') {
        if (read_file_any(s, name, data, length)) {
            return true;
        }
    }
    if (strchr(name, '/') != NULL) {
        return false;
    }
    static const char *const subs[2] = {"metafont", "fonts/source"};
    for (int i = 0; i < 2; i++) {
        char *path = NULL;
        char why[1024];
        TreeResult result = tree_get(&s->mf_trees[i], subs[i], name, &path, why, sizeof why);
        switch (result) {
        case TREE_ABSENT:
            break;
        case TREE_FAILED:
            if (!failure->failed) {
                failure->failed = true;
                snprintf(failure->why, sizeof failure->why, "%s", why);
            }
            return false;
        case TREE_FOUND: {
            bool ok = file_read_all(path, data, length);
            if (ok && note) {
                manifest_note(s, path, *data, *length, false);
            }
            if (!ok) {
                fprintf(stderr, "NuTeX: cannot read %s, a METAFONT source of the TeX tree\n", path);
            }
            free(path);
            return ok;
        }
        }
    }
    return false;
}

/* ---- mktexmf ---- */

/* A shell pattern of mktexmf's: literal characters and [sets], matched against the start of `text` when `prefix` (the pattern ends
 * in `*`), else against all of it. */
static bool shell_match(const char *text, const char *pattern, bool prefix) {
    const char *t = text;
    const char *p = pattern;
    while (*p != 0) {
        if (*t == 0) {
            return false;
        }
        if (*p == '[') {
            const char *close = strchr(p, ']');
            if (close == NULL) {
                return false;
            }
            bool in_set = false;
            for (const char *q = p + 1; q < close; q++) {
                if (*q == *t) {
                    in_set = true;
                }
            }
            if (!in_set) {
                return false;
            }
            p = close + 1;
        } else {
            if (*p != *t) {
                return false;
            }
            p++;
        }
        t++;
    }
    if (prefix) {
        return true;
    }
    return *t == 0;
}

static bool match_any_prefix(const char *text, const char *const *patterns, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (shell_match(text, patterns[i], true)) {
            return true;
        }
    }
    return false;
}

static const char *const CS_PATTERNS[5] = {"cs", "lcsss", "icscsc", "icstt", "ilcsss"};

/* Whether `name` is an lh (or wncy, rx) font: mktexmf's `wn[bcdfirstuv]*|rx[bcdfiorstuvx][bcfhilmostx]...|l[abcdhl][bcdfiorstuvx]*`,
 * the rx pattern whole (`rx_whole`) as mktexmf matches the root name, or as a prefix as it matches the font name. */
static bool lh_match(const char *name, bool rx_whole) {
    if (shell_match(name, "wn[bcdfirstuv]", true)) {
        return true;
    }
    if (shell_match(name, "rx[bcdfiorstuvx][bcfhilmostx]", !rx_whole)) {
        return true;
    }
    return shell_match(name, "l[abcdhl][bcdfiorstuvx]", true);
}

/* The source mktexmf writes for `file` (NAME.mf) when no file of that name is found, as TeX Live's mktexmf: the font name split
 * into a root and a point size, the root's file looked for (b-ROOT.mf of the Sauter fonts, cscode.mf, the lh fonts' XXcodes.mf,
 * else ROOT.mf), then a driver by the name's family. False when mktexmf makes nothing. The root file's lookup is the run's own
 * (working directory and tree, noted). */
static bool mktexmf(TexState *s, const char *file, uint8_t **data, size_t *length, LookupFailure *failure) {
    *data = NULL;
    *length = 0;
    size_t file_length = strlen(file);
    if (file_length <= 3 || file_length > MFONT_NAME_MAX || strcmp(file + file_length - 3, ".mf") != 0) {
        return false;
    }
    if (strchr(file, '/') != NULL) {
        return false;
    }
    char name[MFONT_NAME_MAX + 1];
    memcpy(name, file, file_length - 3);
    name[file_length - 3] = 0;
    size_t root_length = strlen(name);
    while (root_length > 0 && name[root_length - 1] >= '0' && name[root_length - 1] <= '9') {
        root_length--;
    }
    char rootname[MFONT_NAME_MAX + 3];
    memcpy(rootname, name, root_length);
    rootname[root_length] = 0;
    const char *pointsize = name + root_length;

    char rootfile[MFONT_NAME_MAX + 16];
    char sauter[MFONT_NAME_MAX + 16];
    snprintf(sauter, sizeof sauter, "b-%s.mf", rootname);
    uint8_t *probe = NULL;
    size_t probe_length = 0;
    bool have_sauter = mf_lookup(s, false, true, sauter, &probe, &probe_length, failure);
    free(probe);
    if (failure->failed) {
        return false;
    }
    if (have_sauter) {
        /* (the root is b-ROOT: two characters more, which rootname has room for) */
        memmove(rootname + 2, rootname, root_length + 1);
        rootname[0] = 'b';
        rootname[1] = '-';
        snprintf(rootfile, sizeof rootfile, "%s", sauter);
    } else {
        if (shell_match(name, "csso12[0-5][0-9]", false)) {
            return false;       /* (fonts of the CJK package that mktexmf does not make) */
        }
        if (match_any_prefix(rootname, CS_PATTERNS, 5)) {
            snprintf(rootfile, sizeof rootfile, "cscode.mf");
        } else if (lh_match(rootname, true)) {
            snprintf(rootfile, sizeof rootfile, "%.2scodes.mf", name);
        } else {
            snprintf(rootfile, sizeof rootfile, "%s.mf", rootname);
        }
        bool have_root = mf_lookup(s, false, true, rootfile, &probe, &probe_length, failure);
        free(probe);
        if (failure->failed || !have_root) {
            return false;
        }
    }
    if (pointsize[0] == 0) {
        return false;
    }
    /* mktexmf's realsize: the magsteps of the old two-digit names, a decimal point before the last two of four or five digits */
    char realsize[MFONT_NAME_MAX + 2];
    size_t digits = strlen(pointsize);
    if (strcmp(pointsize, "11") == 0) {
        snprintf(realsize, sizeof realsize, "10.95");
    } else if (strcmp(pointsize, "14") == 0) {
        snprintf(realsize, sizeof realsize, "14.4");
    } else if (strcmp(pointsize, "17") == 0) {
        snprintf(realsize, sizeof realsize, "17.28");
    } else if (strcmp(pointsize, "20") == 0) {
        snprintf(realsize, sizeof realsize, "20.74");
    } else if (strcmp(pointsize, "25") == 0) {
        snprintf(realsize, sizeof realsize, "24.88");
    } else if (strcmp(pointsize, "30") == 0) {
        snprintf(realsize, sizeof realsize, "29.86");
    } else if (strcmp(pointsize, "36") == 0) {
        snprintf(realsize, sizeof realsize, "35.83");
    } else if (digits == 4 || digits == 5) {
        snprintf(realsize, sizeof realsize, "%.*s.%s", (int)(digits - 2), pointsize, pointsize + digits - 2);
    } else {
        snprintf(realsize, sizeof realsize, "%s", pointsize);
    }
    StrBuf text = {0};
    static const char *const EC_PATTERNS[2] = {"ec", "tc"};
    static const char *const DC_PATTERNS[1] = {"dc"};
    if (match_any_prefix(name, EC_PATTERNS, 2)) {
        strbuf_printf(&text, "if unknown exbase: input exbase fi;\ngensize:=%s;\ngenerate %s;\n", realsize, rootname);
    } else if (match_any_prefix(name, DC_PATTERNS, 1)) {
        strbuf_printf(&text, "if unknown dxbase: input dxbase fi;\ngensize:=%s;\ngenerate %s;\n", realsize, rootname);
    } else if (match_any_prefix(name, CS_PATTERNS, 5)) {
        strbuf_printf(&text, "input cscode\nuse_driver;\n");
    } else if (lh_match(name, false)) {
        strbuf_printf(&text, "input fikparm;\n");
    } else if (shell_match(name, "g[lmorst][bijmtwx][cilnoru]", true)) {
        strbuf_printf(&text, "%% generated by mktexmf\ninput cbgreek;\n");
    } else {
        strbuf_printf(&text, "design_size := %s;\ninput %s;\n", realsize, rootname);
    }
    *length = text.length;
    *data = xmalloc(text.length + 1);
    memcpy(*data, text.data, text.length);
    strbuf_free(&text);
    return true;
}

/* A file METAFONT asks for, as kpathsea finds it with MKTEXMF on: mf_lookup, else what mktexmf makes for it. */
static bool mf_find(TexState *s, bool tree_only, bool note, const char *name, uint8_t **data, size_t *length,
                    LookupFailure *failure) {
    if (mf_lookup(s, tree_only, note, name, data, length, failure)) {
        return true;
    }
    if (failure->failed || tree_only) {
        return false;
    }
    return mktexmf(s, name, data, length, failure);
}

typedef struct {
    TexState *s;
    bool base_run;              /* making the base: the tree only, no notes */
    const uint8_t *base;
    size_t base_length;
    MfReads reads;
    LookupFailure failure;
} MfCtx;

static bool mf_read(void *ctx, const char *name, unsigned char **data, size_t *len) {
    MfCtx *c = ctx;
    if (!c->base_run && strcmp(name, "mf.base") == 0) {
        *data = xmalloc(c->base_length + 1);
        memcpy(*data, c->base, c->base_length);
        *len = c->base_length;
        return true;
    }
    uint8_t *bytes = NULL;
    size_t length = 0;
    bool found = mf_find(c->s, c->base_run, !c->base_run, name, &bytes, &length, &c->failure);
    reads_add(&c->reads, name, found, bytes, length);
    if (!found) {
        return false;
    }
    *data = bytes;
    *len = length;
    return true;
}

/* ---- the base ---- */

/* plain METAFONT with modes.mf, as TeX Live's fmtutil makes mf.base (`mf -ini -jobname=mf mf.ini'), from the tree (immutable while a
 * process lives, texlive.c): made once per set of roots. */
static pthread_mutex_t base_lock = PTHREAD_MUTEX_INITIALIZER;
static char *base_roots;
static uint8_t *base_data;
static size_t base_length;
static MfReads base_reads;

/* The base and the files it was made from (the caller holds base_lock). False when it cannot be made. */
static bool base_get(TexState *s, LookupFailure *failure) {
    const char *roots = tree_roots();
    if (roots == NULL) {
        roots = "";
    }
    if (base_data != NULL && base_roots != NULL && strcmp(base_roots, roots) == 0) {
        return true;
    }
    free(base_data);
    base_data = NULL;
    base_length = 0;
    free(base_roots);
    base_roots = NULL;
    reads_free(&base_reads);
    MfCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.s = s;
    ctx.base_run = true;
    const char *lines[1] = {"mf.ini"};
    MfJob job;
    memset(&job, 0, sizeof job);
    job.mem_top = MFONT_MEM_TOP;
    job.lines = lines;
    job.line_count = 1;
    memcpy(job.date, MFONT_DATE, sizeof job.date);
    job.read = mf_read;
    job.read_ctx = &ctx;
    MfRun run;
    mf_run(&job, &run);
    const MfOutput *base = mf_run_output(&run, "mf.base");
    bool ok = base != NULL && run.history <= 1 && !ctx.failure.failed && !ctx.reads.overflow;
    if (ctx.failure.failed) {
        *failure = ctx.failure;
    }
    if (ok) {
        base_data = xmalloc(base->len + 1);
        memcpy(base_data, base->data, base->len);
        base_length = base->len;
        base_roots = xstrdup(roots);
        base_reads = ctx.reads;
        memset(&ctx.reads, 0, sizeof ctx.reads);
    } else if (!ctx.failure.failed) {
        fprintf(stderr, "NuTeX: METAFONT's base (mf.ini, plain.mf, modes.mf of the TeX tree) cannot be made\n");
    }
    reads_free(&ctx.reads);
    mf_run_free(&run);
    return ok;
}

/* ---- the cache ---- */

static void put_u64(StrBuf *b, uint64_t v) {
    uint8_t bytes[8];
    for (int i = 0; i < 8; i++) {
        bytes[i] = (uint8_t)(v >> (8 * i));
    }
    strbuf_append_bytes(b, bytes, 8);
}

static void put_field(StrBuf *b, const void *data, size_t length) {
    put_u64(b, length);
    if (length > 0) {
        strbuf_append_bytes(b, (const uint8_t *)data, length);
    }
}

static void put_reads(StrBuf *b, const MfReads *r) {
    put_u64(b, r->count);
    for (size_t i = 0; i < r->count; i++) {
        put_field(b, r->items[i].name, strlen(r->items[i].name));
        put_u64(b, r->items[i].found);
        put_field(b, r->items[i].data, r->items[i].length);
    }
}

/* What a run is asked: the programs, the command line, what it makes, and the base's sources (their bytes). */
static void put_question(StrBuf *b, const char *line, const char *kind) {
    put_field(b, MFONT_VERSION, strlen(MFONT_VERSION));
    put_field(b, line, strlen(line));
    put_field(b, kind, strlen(kind));
    put_reads(b, &base_reads);
}

typedef struct {
    const uint8_t *p;
    size_t left;
    bool bad;
} Cursor;

static uint64_t get_u64(Cursor *c) {
    if (c->bad || c->left < 8) {
        c->bad = true;
        return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v |= (uint64_t)c->p[i] << (8 * i);
    }
    c->p += 8;
    c->left -= 8;
    return v;
}

static const uint8_t *get_field(Cursor *c, size_t *length) {
    uint64_t n = get_u64(c);
    if (c->bad || n > c->left || n > MFONT_FIELD_MAX) {
        c->bad = true;
        *length = 0;
        return NULL;
    }
    const uint8_t *at = c->p;
    c->p += n;
    c->left -= (size_t)n;
    *length = (size_t)n;
    return at;
}

static char *cache_directory(void) {
    char *root = nutex_cache_dir();
    if (root == NULL) {
        return NULL;
    }
    size_t size = strlen(root) + 4;
    char *dir = xmalloc(size);
    snprintf(dir, size, "%s/mf", root);
    free(root);
    return dir;
}

/* The digest of `data` as 32 hexadecimal digits (a file name: never what authorises a reuse). */
static void short_hex(const uint8_t *data, size_t length, char out[33]) {
    char hex[SHA512_HEX_BYTES];
    sha512_hex(data, length, hex);
    memcpy(out, hex, 32);
    out[32] = 0;
}

/* An entry of the cache, checked: the question is the one asked (byte for byte), and every file the run read is what the same
 * lookup gives now. True with the entry's status and file. */
static bool entry_check(TexState *s, const uint8_t *entry, size_t entry_length, const StrBuf *question, MfontStatus *status,
                        uint8_t **data, size_t *length, LookupFailure *failure) {
    size_t magic = strlen(MFONT_MAGIC);
    if (entry_length < magic || memcmp(entry, MFONT_MAGIC, magic) != 0) {
        return false;
    }
    Cursor c = {entry + magic, entry_length - magic, false};
    size_t qlen = 0;
    const uint8_t *q = get_field(&c, &qlen);
    if (c.bad || qlen != question->length || memcmp(q, question->data, qlen) != 0) {
        return false;
    }
    uint64_t count = get_u64(&c);
    if (c.bad || count > MFONT_MAX_READS) {
        return false;
    }
    for (uint64_t i = 0; i < count; i++) {
        size_t nlen = 0;
        const uint8_t *name = get_field(&c, &nlen);
        uint64_t found = get_u64(&c);
        size_t dlen = 0;
        const uint8_t *bytes = get_field(&c, &dlen);
        if (c.bad || nlen == 0 || nlen > MFONT_NAME_MAX + 64 || memchr(name, 0, nlen) != NULL || found > 1) {
            return false;
        }
        char *n = xmalloc(nlen + 1);
        memcpy(n, name, nlen);
        n[nlen] = 0;
        uint8_t *now = NULL;
        size_t now_length = 0;
        bool now_found = mf_find(s, false, true, n, &now, &now_length, failure);
        free(n);
        bool same = now_found == (found == 1);
        if (same && now_found) {
            same = now_length == dlen && (dlen == 0 || memcmp(now, bytes, dlen) == 0);
        }
        free(now);
        if (!same) {
            return false;
        }
    }
    uint64_t st = get_u64(&c);
    size_t olen = 0;
    const uint8_t *out = get_field(&c, &olen);
    if (c.bad || c.left != 0 || (st != MFONT_MADE && st != MFONT_FAILED)) {
        return false;
    }
    if (st == MFONT_MADE) {
        *status = MFONT_MADE;
        *data = xmalloc(olen + 1);
        memcpy(*data, out, olen);
        *length = olen;
    } else {
        *status = MFONT_FAILED;
    }
    return true;
}

/* Looks through the entries made for this question (named mf-KEY-...). */
static bool cache_find(TexState *s, const char *dir, const char *key, const StrBuf *question, MfontStatus *status, uint8_t **data,
                       size_t *length, LookupFailure *failure) {
    DIR *d = opendir(dir);
    if (d == NULL) {
        return false;
    }
    char prefix[64];
    snprintf(prefix, sizeof prefix, "mf-%s-", key);
    size_t prefix_length = strlen(prefix);
    bool hit = false;
    for (;;) {
        struct dirent *e = readdir(d);
        if (e == NULL) {
            break;
        }
        if (strncmp(e->d_name, prefix, prefix_length) != 0 || strstr(e->d_name, ".tmp") != NULL) {
            continue;
        }
        size_t size = strlen(dir) + strlen(e->d_name) + 2;
        char *path = xmalloc(size);
        snprintf(path, size, "%s/%s", dir, e->d_name);
        uint8_t *entry = NULL;
        size_t entry_length = 0;
        if (file_read_all(path, &entry, &entry_length)) {
            hit = entry_check(s, entry, entry_length, question, status, data, length, failure);
            free(entry);
            if (hit) {
                cache_touch(path);
            }
        }
        free(path);
        if (hit || failure->failed) {
            break;
        }
    }
    if (closedir(d) != 0) {
        fprintf(stderr, "NuTeX: cannot close the directory %s\n", dir);
    }
    return hit;
}

static void cache_store(const char *dir, const char *key, const StrBuf *question, const MfReads *reads, MfontStatus status,
                        const uint8_t *data, size_t length) {
    StrBuf entry = {0};
    strbuf_append_bytes(&entry, (const uint8_t *)MFONT_MAGIC, strlen(MFONT_MAGIC));
    put_field(&entry, question->data, question->length);
    put_reads(&entry, reads);
    put_u64(&entry, (uint64_t)status);
    put_field(&entry, data, length);
    char whole[33];
    short_hex(entry.data, entry.length, whole);
    char why[1024];
    if (!make_directories(dir, why, sizeof why)) {
        fprintf(stderr, "NuTeX: the METAFONT cache: %s\n", why);
        strbuf_free(&entry);
        return;
    }
    size_t size = strlen(dir) + 100;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/mf-%s-%s", dir, key, whole);
    if (!file_write_atomic(path, entry.data, entry.length, why, sizeof why)) {
        fprintf(stderr, "NuTeX: the METAFONT cache: %s\n", why);
    }
    CacheBound bound;
    bound.prefix = "mf-";
    bound.max_files = MFONT_CACHE_FILES;
    bound.max_bytes = MFONT_CACHE_BYTES;
    bound.max_age_s = MFONT_MAX_AGE_S;
    cache_trim(dir, &bound, path);
    free(path);
    strbuf_free(&entry);
}

/* ---- a run ---- */

/* mktexpk's test of a run that failed: every error in the transcript is one of the three it lets pass. */
static bool errors_pass(const MfOutput *log) {
    if (log == NULL) {
        return false;
    }
    static const char *const passing[3] = {"! Strange path", "! bad pos.", "! angle(0,0) is taken as zero."};
    size_t at = 0;
    while (at < log->len) {
        size_t end = at;
        while (end < log->len && log->data[end] != '\n') {
            end++;
        }
        if (log->data[at] == '!') {
            bool ok = false;
            for (int k = 0; k < 3; k++) {
                size_t n = strlen(passing[k]);
                if (end - at >= n && memcmp(log->data + at, passing[k], n) == 0) {
                    ok = true;
                }
            }
            if (!ok) {
                return false;
            }
        }
        at = end + 1;
    }
    return true;
}

/* Font names kpathsea would hand to mktexpk and that can stand in METAFONT's command line. */
static bool name_ok(const char *name) {
    size_t n = strlen(name);
    if (n == 0 || n > MFONT_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = name[i];
        bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        bool digit = c >= '0' && c <= '9';
        if (!letter && !digit && c != '_' && c != '-' && c != '+' && c != '.') {
            return false;
        }
    }
    return true;
}

/* Runs METAFONT on `line` (cached), keeping the output named `want` (packed by GFtoPK when `pack`). */
static MfontStatus mf_make(TexState *s, const char *name, const char *line, const char *want, bool pack, uint8_t **data,
                           size_t *length) {
    *data = NULL;
    *length = 0;
    if (!name_ok(name)) {
        return MFONT_NO_SOURCE;
    }
    LookupFailure failure;
    memset(&failure, 0, sizeof failure);
    /* mktextfm and mktexpk run METAFONT only when NAME.mf is found or mktexmf makes it (`kpsewhich NAME.mf') */
    char source[MFONT_NAME_MAX + 8];
    snprintf(source, sizeof source, "%s.mf", name);
    uint8_t *probe = NULL;
    size_t probe_length = 0;
    bool have_source = mf_find(s, false, true, source, &probe, &probe_length, &failure);
    free(probe);
    if (failure.failed) {
        tex_fetch_failed(s, failure.why);
        return MFONT_FAILED;
    }
    if (!have_source) {
        return MFONT_NO_SOURCE;
    }
    if (pthread_mutex_lock(&base_lock) != 0) {
        fprintf(stderr, "NuTeX: cannot lock METAFONT's base\n");
        return MFONT_FAILED;
    }
    if (!base_get(s, &failure)) {
        if (pthread_mutex_unlock(&base_lock) != 0) {
            fprintf(stderr, "NuTeX: cannot unlock METAFONT's base\n");
        }
        if (failure.failed) {
            tex_fetch_failed(s, failure.why);
        }
        return MFONT_FAILED;
    }
    StrBuf question = {0};
    put_question(&question, line, want);
    char key[33];
    short_hex(question.data, question.length, key);
    char *dir = cache_directory();
    MfontStatus status = MFONT_FAILED;
    bool hit = false;
    if (dir != NULL) {
        hit = cache_find(s, dir, key, &question, &status, data, length, &failure);
    }
    if (!hit && !failure.failed) {
        MfCtx ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.s = s;
        ctx.base = base_data;
        ctx.base_length = base_length;
        size_t size = strlen(line) + 8;
        char *typed = xmalloc(size);
        snprintf(typed, size, "&mf %s", line);
        const char *lines[1] = {typed};
        MfJob job;
        memset(&job, 0, sizeof job);
        job.mem_top = MFONT_MEM_TOP;
        job.lines = lines;
        job.line_count = 1;
        memcpy(job.date, MFONT_DATE, sizeof job.date);
        job.read = mf_read;
        job.read_ctx = &ctx;
        MfRun run;
        mf_run(&job, &run);
        free(typed);
        char log_name[MFONT_NAME_MAX + 8];
        snprintf(log_name, sizeof log_name, "%s.log", name);
        const MfOutput *log = NULL;
        const MfOutput *made = NULL;
        for (int i = 0; i < run.file_count; i++) {
            if (strcmp(run.files[i].name, log_name) == 0) {
                log = &run.files[i];
            }
            if (strcmp(run.files[i].name, want) == 0) {
                made = &run.files[i];
            }
        }
        bool ok = made != NULL && (run.history <= 1 || errors_pass(log));
        status = MFONT_FAILED;
        if (ok && pack) {
            char why[300];
            if (gftopk_run(made->data, made->len, data, length, why, sizeof why)) {
                status = MFONT_MADE;
            } else {
                fprintf(stderr, "NuTeX: %s: %s\n", want, why);
            }
        } else if (ok) {
            *data = xmalloc(made->len + 1);
            memcpy(*data, made->data, made->len);
            *length = made->len;
            status = MFONT_MADE;
        }
        if (ctx.failure.failed) {
            failure = ctx.failure;
        } else if (dir != NULL && !ctx.reads.overflow) {
            cache_store(dir, key, &question, &ctx.reads, status, *data, *length);
        }
        reads_free(&ctx.reads);
        mf_run_free(&run);
    }
    if (pthread_mutex_unlock(&base_lock) != 0) {
        fprintf(stderr, "NuTeX: cannot unlock METAFONT's base\n");
    }
    free(dir);
    strbuf_free(&question);
    if (failure.failed) {
        free(*data);
        *data = NULL;
        *length = 0;
        tex_fetch_failed(s, failure.why);
        return MFONT_FAILED;
    }
    return status;
}

MfontStatus mfont_tfm(TexState *s, const char *name, uint8_t **data, size_t *length) {
    /* mktextfm: MAKETEX_MODE ljfour at MAKETEX_BASE_DPI 600 (mktex.cnf), and `$mf_extra_info;' empty */
    size_t size = strlen(name) + 64;
    char *line = xmalloc(size);
    snprintf(line, size, "\\mode:=ljfour; mag:=1; ; nonstopmode; input %s", name);
    char want[MFONT_NAME_MAX + 8];
    snprintf(want, sizeof want, "%s.tfm", name);
    MfontStatus status = mf_make(s, name, line, want, false, data, length);
    free(line);
    return status;
}

/* mktexpk's guess of the mode from the base resolution (pdfTeX gives no mode unless \pdfpkmode does). */
static const char *mode_for(long bdpi) {
    switch (bdpi) {
    case 85:
        return "sun";
    case 100:
        return "nextscrn";
    case 180:
        return "toshiba";
    case 300:
        return "cx";
    case 360:
        return "epstylus";
    case 400:
        return "nexthi";
    case 600:
        return "ljfour";
    case 720:
        return "epscszz";
    case 1200:
        return "ultre";
    case 1270:
        return "linoone";
    case 8000:
        return "dpdfezzz";
    default:
        return NULL;
    }
}

MfontStatus mfont_pk(TexState *s, const char *name, long bdpi, long dpi, uint8_t **data, size_t *length, const char **mode) {
    *data = NULL;
    *length = 0;
    *mode = mode_for(bdpi);
    if (*mode == NULL || dpi <= 0 || bdpi <= 0 || bdpi > 4000) {
        /* mktexpk: "Can't guess mode for BDPI dpi devices" (and kpathsea's other form of mag above 4000 dpi is not made) */
        return MFONT_FAILED;
    }
    /* kpathsea's MAKETEX_MAG: its magstep test never succeeds (kpathsea_magstep_fix's m_ret), so it is always D+R/BDPI */
    size_t size = strlen(name) + 128;
    char *line = xmalloc(size);
    snprintf(line, size, "\\mode:=%s; mag:=%ld+%ld/%ld; nonstopmode; input %s", *mode, dpi / bdpi, dpi % bdpi, bdpi, name);
    char want[MFONT_NAME_MAX + 32];
    snprintf(want, sizeof want, "%s.%ldgf", name, dpi);
    MfontStatus status = mf_make(s, name, line, want, true, data, length);
    free(line);
    return status;
}
