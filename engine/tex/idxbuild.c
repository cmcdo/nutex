/* nuindex in a build, and the `nutex nuindex` command (idxbuild.h).
 *
 * After every pass that session_build_settled keeps, idx_after_pass does what a user (or latexmk) does between
 * two runs of pdfLaTeX: it runs nuindex, which behaves as makeindex, on every index the pass wrote whose output the document
 * reads. The rule looks at what the pass wrote and read, never at the names of packages:
 *
 *   - an index is a file the pass wrote (\openout) named STEM.EXT, with EXT idx, or whose every line begins with one control word
 *     and a brace (\wordentry{ ...): that word is its keyword (\indexentry for an .idx that has none);
 *   - its output is STEM.OUT, a file the document read or looked for (a FILE cell its kept timeline reads) that the pass did not
 *     write, nor a shell command of the pass (a document that runs makeindex itself through \write18 has made it), OUT as long
 *     as EXT and beginning with the same letter: .idx gives .ind, .glo .gls, .acn .acr, .nlo .nls. With no such file, or more
 *     than one, the index is not made;
 *   - its transcript is STEM.Xlg, X the first letter of EXT: .ilg, .glg, .alg, .nlg;
 *   - a .ist the pass wrote that sets nuindex's `sort_locale` and nothing else is a setting, not a style: every index of the
 *     pass is sorted by the Unicode collation of that language (-U LANGUAGE). Two such files with different languages fail the
 *     build;
 *   - its style is another .ist the pass wrote whose keyword is the index's (makeindex's default \indexentry when it sets none),
 *     the one named STEM.ist first; else, for another keyword than \indexentry, the style X.ist of the TeX tree's makeindex
 *     directory with that keyword, X the first package or class (X.sty, X.cls) the transcript shows opened that has one; else
 *     none.
 *
 * nuindex runs as if in the output directory (the working directory without one), as `makeindex -s STYLE -o OUT -t LOG INDEX`
 * would there (with -U LANGUAGE under a setting). Its outputs are staged with the passes' files (stage.h) and listed with the
 * files the build wrote (Rec.out.written), so that a build that no longer makes them removes them. An output that differs from
 * what the pass read makes another pass. nuindex runs again only when what it would read has changed: the index, the setting,
 * and every style lookup (the name, the file found and its bytes), compared in full; equal inputs give equal outputs. A fatal
 * error of nuindex fails the build. */
#define _POSIX_C_SOURCE 200809L
#include "idxbuild.h"
#include "nuindex.h"
#include "tex.h"
#include "record.h"
#include "record_int.h"
#include "stage.h"
#include "util.h"
#include "xalloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ---- finding files ---- */

/* Reads the regular file at `path` from disk. */
static bool read_disk(const char *path, uint8_t **data, size_t *length) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    return file_read_all(path, data, length);
}

static bool ends_with(const char *text, const char *suffix) {
    size_t n = strlen(text);
    size_t m = strlen(suffix);
    return n >= m && memcmp(text + n - m, suffix, m) == 0;
}

/* Where kpathsea finds a style file (INDEXSTYLE, .;$TEXMF/makeindex//): the name with .ist added first (when it has another
 * suffix or none), then as it is; each in the working directory (printed "./NAME") and then in the tree. A name with a directory
 * that is absolute or begins with ./ or ../ is looked for there alone. */
typedef bool (*ReadFn)(void *context, const char *path, uint8_t **data, size_t *length);

typedef struct {
    TreeIndex *tree;
    char fetch_error[1024];
    ReadFn read;
    void *read_context;
    const char *dir;            /* where "./NAME" is looked for (NULL: the working directory) */
} StyleFinder;

static bool explicit_path(const char *name) {
    if (name[0] == '/') {
        return true;
    }
    if (strncmp(name, "./", 2) == 0) {
        return true;
    }
    return strncmp(name, "../", 3) == 0;
}

static bool find_style(StyleFinder *f, const char *name, char **path, uint8_t **data, size_t *length) {
    char *candidates[2] = {NULL, NULL};
    int n = 0;
    if (!ends_with(name, ".ist")) {
        size_t size = strlen(name) + 5;
        candidates[n] = xmalloc(size);
        snprintf(candidates[n], size, "%s.ist", name);
        n += 1;
    }
    candidates[n] = xstrdup(name);
    n += 1;
    bool found = false;
    for (int i = 0; i < n && !found; ++i) {
        const char *c = candidates[i];
        if (explicit_path(c)) {
            if (f->read(f->read_context, c, data, length)) {
                *path = xstrdup(c);
                found = true;
            }
            continue;
        }
        size_t size = strlen(c) + 3;
        char *here = xmalloc(size);
        snprintf(here, size, "./%s", c);
        char *disk = here;
        char *joined = NULL;
        if (f->dir != NULL) {
            size_t jsize = strlen(f->dir) + strlen(c) + 2;
            joined = xmalloc(jsize);
            snprintf(joined, jsize, "%s/%s", f->dir, c);
            disk = joined;
        }
        if (f->read(f->read_context, disk, data, length)) {
            *path = here;
            free(joined);
            found = true;
            continue;
        }
        free(joined);
        free(here);
        char why[1024];
        char *tree_path = NULL;
        TreeResult r = tree_get(&f->tree, "makeindex", c, &tree_path, why, sizeof why);
        if (r == TREE_FAILED && f->fetch_error[0] == 0) {
            snprintf(f->fetch_error, sizeof f->fetch_error, "%s", why);
        }
        if (tree_path != NULL && read_disk(tree_path, data, length)) {
            *path = tree_path;
            found = true;
            continue;
        }
        free(tree_path);
    }
    for (int i = 0; i < n; ++i) {
        free(candidates[i]);
    }
    return found;
}

/* ---- `nutex nuindex` ---- */

typedef struct {
    StyleFinder styles;
} CliFiles;

static bool cli_read(void *context, const char *path, uint8_t **data, size_t *length) {
    (void)context;
    return read_disk(path, data, length);
}

static bool cli_find(void *context, NiFindKind kind, const char *name, char **path, uint8_t **data, size_t *length) {
    CliFiles *files = context;
    switch (kind) {
    case NI_FIND_INPUT:
        if (!read_disk(name, data, length)) {
            return false;
        }
        *path = xstrdup(name);
        return true;
    case NI_FIND_STYLE:
        return find_style(&files->styles, name, path, data, length);
    case NI_FIND_LOG:
        if (!read_disk(name, data, length)) {
            return false;
        }
        *path = xstrdup(name);
        return true;
    }
    return false;
}

static bool read_stdin(uint8_t **data, size_t *length) {
    StrBuf b = {0};
    uint8_t chunk[65536];
    for (;;) {
        size_t n = fread(chunk, 1, sizeof chunk, stdin);
        if (n > 0) {
            strbuf_append_bytes(&b, chunk, n);
        }
        if (n < sizeof chunk) {
            if (ferror(stdin)) {
                fprintf(stderr, "NuTeX: cannot read stdin: %s\n", strerror(errno));
                strbuf_free(&b);
                return false;
            }
            break;
        }
    }
    strbuf_append(&b, 0);
    *data = b.data;
    *length = b.length - 1;
    return true;
}

static bool write_stream(FILE *stream, const StrBuf *b, const char *what) {
    if (b->length == 0) {
        return true;
    }
    if (fwrite(b->data, 1, b->length, stream) != b->length) {
        fprintf(stderr, "NuTeX: cannot write nuindex's %s: %s\n", what, strerror(errno));
        return false;
    }
    return true;
}

/* -L: the language of the process's locale for collation (LC_ALL, else LC_COLLATE, else LANG, as setlocale reads them), without
 * its encoding and modifier ("sv_SE" of "sv_SE.UTF-8"); false in the C and POSIX locales (and C.UTF-8), whose order is the bytes',
 * makeindex's own. */
static bool process_language(char *language, size_t size) {
    const char *names[3] = {"LC_ALL", "LC_COLLATE", "LANG"};
    const char *value = NULL;
    for (int i = 0; i < 3 && value == NULL; ++i) {
        const char *v = getenv(names[i]);
        if (v != NULL && v[0] != 0) {
            value = v;
        }
    }
    if (value == NULL) {
        return false;
    }
    size_t n = strcspn(value, ".@");
    if (n == 0 || n >= size) {
        return false;
    }
    memcpy(language, value, n);
    language[n] = 0;
    if (strcmp(language, "C") == 0 || strcmp(language, "POSIX") == 0) {
        return false;
    }
    return true;
}

int nuindex_cli(int count, char **args) {
    NiOptions options;
    StrBuf message = {0};
    if (!nuindex_parse_args(count, args, &options, &message)) {
        (void)write_stream(stderr, &message, "message");
        strbuf_free(&message);
        return 1;
    }
    strbuf_free(&message);
    char language[256];
    if (options.locale && options.sort_locale == NULL && process_language(language, sizeof language)) {
        options.sort_locale = language;
    }
    char why[1024];
    if (!tree_prepare(why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s\n", why);
        free((void *)options.inputs);
        return 4;
    }
    uint8_t *in = NULL;
    size_t in_length = 0;
    if (options.from_stdin || options.ninputs == 0) {
        if (!read_stdin(&in, &in_length)) {
            free((void *)options.inputs);
            return 1;
        }
    }
    CliFiles files;
    memset(&files, 0, sizeof files);
    files.styles.read = cli_read;
    NiIO io = {&files, cli_find};
    NiResult result;
    nuindex_run(&options, in, in_length, &io, &result);
    free(in);
    free((void *)options.inputs);
    int status = result.status;
    if (files.styles.fetch_error[0] != 0) {
        fprintf(stderr, "NuTeX: %s\n", files.styles.fetch_error);
        status = 4;
    } else {
        if (result.ind_made && !file_write_or_say(result.ind_path, result.ind.data, result.ind.length)) {
            status = 1;
        }
        if (result.ilg_made && !file_write_or_say(result.ilg_path, result.ilg.data, result.ilg.length)) {
            status = 1;
        }
        if (!write_stream(stdout, &result.out, "index")) {
            status = 1;
        }
        if (fflush(stdout) != 0) {
            fprintf(stderr, "NuTeX: cannot write nuindex's index: %s\n", strerror(errno));
            status = 1;
        }
        (void)write_stream(stderr, &result.terminal, "terminal text");
    }
    nuindex_result_free(&result);
    tree_free(files.styles.tree);
    return status;
}

/* ---- nuindex in a build ---- */

/* One file a run looked for, and what was found. */
typedef struct {
    NiFindKind kind;
    char *name;
    bool found;
    char *path;
    uint8_t *data;
    size_t length;
} IdxLookup;

/* A run of nuindex in a build: its command line, its lookups and what it made. */
typedef struct {
    char *input;                /* the index, in the directory */
    char *style;                /* -s (NULL: none) */
    char *sort_locale;          /* -U (NULL: none) */
    char *output;               /* -o */
    char *transcript;           /* -t */
    IdxLookup *lookups;
    size_t nlookups;
    int status;                 /* what it adds to a build's exit status: 0 or 1 */
    uint8_t *terminal;          /* what it said on the terminal */
    size_t terminal_length;
    bool said;                  /* its terminal text is printed: it had an error, a warning or a rejected entry */
    bool fresh;                 /* made in this pass (a run found again was printed when it was made) */
    uint8_t *ind;
    size_t ind_length;
    uint8_t *ilg;
    size_t ilg_length;
} IdxRun;

typedef struct {
    IdxRun *items;
    size_t count;
} IdxRuns;

struct IdxState {
    IdxRuns runs;               /* the runs after the last pass */
    IdxRuns kept;               /* while set_aside: the runs of the last build that ended well */
    bool set_aside;
    TreeIndex *tree;            /* the TeX tree's index for the styles, kept across runs */
    char fetch_error[1024];     /* the first style of the tree that could not be fetched in this pass (empty: none) */
};

/* What the rule asks nuindex for: one index of the pass. */
typedef struct {
    char *input;
    char *keyword;
    char *style;
    char *sort_locale;          /* NULL: none */
    char *output;
    char *transcript;
} IdxPlan;

static void lookup_free(IdxLookup *l) {
    free(l->name);
    free(l->path);
    free(l->data);
}

static void idx_run_free(IdxRun *run) {
    free(run->input);
    free(run->style);
    free(run->sort_locale);
    free(run->output);
    free(run->transcript);
    for (size_t i = 0; i < run->nlookups; ++i) {
        lookup_free(&run->lookups[i]);
    }
    free(run->lookups);
    free(run->terminal);
    free(run->ind);
    free(run->ilg);
    memset(run, 0, sizeof *run);
}

static void runs_free(IdxRuns *runs) {
    for (size_t i = 0; i < runs->count; ++i) {
        idx_run_free(&runs->items[i]);
    }
    free(runs->items);
    runs->items = NULL;
    runs->count = 0;
}

static uint8_t *copy_bytes(const uint8_t *data, size_t length) {
    uint8_t *copy = xmalloc(length + 1);
    if (length > 0) {
        memcpy(copy, data, length);
    }
    copy[length] = 0;
    return copy;
}

static char *copy_or_null(const char *text) {
    if (text == NULL) {
        return NULL;
    }
    return xstrdup(text);
}

static IdxRun run_copy(const IdxRun *run) {
    IdxRun c;
    memset(&c, 0, sizeof c);
    c.input = xstrdup(run->input);
    c.style = copy_or_null(run->style);
    c.sort_locale = copy_or_null(run->sort_locale);
    c.output = xstrdup(run->output);
    c.transcript = xstrdup(run->transcript);
    c.lookups = xcalloc(run->nlookups + 1, sizeof *c.lookups);
    c.nlookups = run->nlookups;
    for (size_t i = 0; i < run->nlookups; ++i) {
        const IdxLookup *l = &run->lookups[i];
        c.lookups[i].kind = l->kind;
        c.lookups[i].name = xstrdup(l->name);
        c.lookups[i].found = l->found;
        c.lookups[i].path = copy_or_null(l->path);
        c.lookups[i].data = NULL;
        if (l->found) {
            c.lookups[i].data = copy_bytes(l->data, l->length);
        }
        c.lookups[i].length = l->length;
    }
    c.status = run->status;
    c.terminal = copy_bytes(run->terminal, run->terminal_length);
    c.terminal_length = run->terminal_length;
    c.said = run->said;
    c.fresh = false;
    c.ind = copy_bytes(run->ind, run->ind_length);
    c.ind_length = run->ind_length;
    c.ilg = copy_bytes(run->ilg, run->ilg_length);
    c.ilg_length = run->ilg_length;
    return c;
}

static char *dir_path(const char *dir, const char *name) {
    if (dir == NULL) {
        return xstrdup(name);
    }
    size_t n = strlen(dir) + strlen(name) + 2;
    char *path = xmalloc(n);
    snprintf(path, n, "%s/%s", dir, name);
    return path;
}

/* "./x" is "x" */
static const char *without_dot_slash(const char *name) {
    while (name[0] == '.' && name[1] == '/') {
        name += 2;
        while (name[0] == '/') {
            name += 1;
        }
    }
    return name;
}

/* ---- the rule ---- */

static bool is_letter(uint8_t c) {
    if (c >= 'a' && c <= 'z') {
        return true;
    }
    if (c >= 'A' && c <= 'Z') {
        return true;
    }
    return c == '@';
}

/* The keyword of an index file: true with it (malloc'd) when every line begins with the same control word and a brace. An empty
 * file has none. */
static bool index_keyword(const uint8_t *data, size_t length, char **keyword) {
    *keyword = NULL;
    size_t at = 0;
    size_t lines = 0;
    bool good = true;
    while (at < length && good) {
        size_t end = at;
        while (end < length && data[end] != '\n') {
            end += 1;
        }
        size_t k = at + 1;
        while (k < end && is_letter(data[k])) {
            k += 1;
        }
        if (end == at || data[at] != '\\' || k == at + 1 || k >= end || data[k] != '{') {
            good = false;
            continue;
        }
        size_t word_length = k - at;
        if (*keyword == NULL) {
            *keyword = xmalloc(word_length + 1);
            memcpy(*keyword, data + at, word_length);
            (*keyword)[word_length] = 0;
        } else if (strlen(*keyword) != word_length || memcmp(*keyword, data + at, word_length) != 0) {
            good = false;
            continue;
        }
        lines += 1;
        at = end + 1;
    }
    if (!good || lines == 0) {
        free(*keyword);
        *keyword = NULL;
        return false;
    }
    return true;
}

/* The path of virtual file i in the working directory (its name without the mark of a shell command's, state.h). */
static const char *vfile_name(const TexState *s, size_t i) {
    return without_dot_slash(vfile_path(s->vfiles[i].name));
}

/* Whether the pass wrote a file of this name, or a shell command of the pass wrote or removed one: such a file is the pass's own, so
 * it is not an output for nuindex to make (a document that runs makeindex itself through \write18 has made it). */
static bool pass_wrote(const TexState *s, const char *name) {
    for (size_t i = 0; i < s->vfile_count; ++i) {
        if (strcmp(vfile_name(s, i), name) == 0) {
            return true;
        }
    }
    return false;
}

/* Whether a later virtual file of the pass has the path of virtual file i (the later one is what the path holds). */
static bool shadowed(const TexState *s, size_t i) {
    const char *name = vfile_name(s, i);
    for (size_t k = i + 1; k < s->vfile_count; ++k) {
        if (strcmp(vfile_name(s, k), name) == 0) {
            return true;
        }
    }
    return false;
}

/* The name of a disk path that TeX looked up, in the directory nuindex runs in (NULL: elsewhere). */
static const char *name_in_dir(const char *path, const char *dir) {
    if (dir != NULL) {
        size_t n = strlen(dir);
        if (strncmp(path, dir, n) != 0 || path[n] != '/') {
            return NULL;
        }
        path += n + 1;
    }
    path = without_dot_slash(path);
    if (path[0] == '/' || strchr(path, '/') != NULL) {
        return NULL;
    }
    return path;
}

/* The output of the index STEM.EXT: the one extension OUT (malloc'd), as long as EXT and beginning with its letter, of a file
 * STEM.OUT the kept timeline reads and the pass did not write; NULL when there is none or more than one. */
static char *index_output(Rec *R, const char *stem, const char *ext) {
    const TexState *s = R->s;
    size_t stem_length = strlen(stem);
    char *found = NULL;
    bool several = false;
    for (size_t id = 0; id < s->fpath_count; ++id) {
        const char *name = name_in_dir(s->fpaths[id], R->output_dir);
        if (name == NULL) {
            continue;
        }
        if (strncmp(name, stem, stem_length) != 0 || name[stem_length] != '.') {
            continue;
        }
        const char *out = name + stem_length + 1;
        if (out[0] != ext[0] || strlen(out) != strlen(ext) || strcmp(out, ext) == 0) {
            continue;
        }
        if (found != NULL && strcmp(found, out) == 0) {
            continue;
        }
        if (pass_wrote(s, name)) {
            continue;
        }
        if (!rec_timeline_reads_fpath(R, id)) {
            continue;
        }
        if (found != NULL) {
            several = true;
            continue;
        }
        found = xstrdup(out);
    }
    if (several) {
        free(found);
        return NULL;
    }
    return found;
}

/* Whether a style whose keyword is `style_keyword` (NULL: it sets none) reads entries with `keyword`. */
static bool keyword_is(const char *style_keyword, const char *keyword) {
    if (style_keyword == NULL) {
        return strcmp(keyword, "\\indexentry") == 0;
    }
    return strcmp(style_keyword, keyword) == 0;
}

/* Whether virtual file i is a .ist of the working directory that the pass wrote (and no later file of the pass replaced). */
static bool written_ist(const TexState *s, size_t i) {
    if (shadowed(s, i)) {
        return false;
    }
    if (!vfile_is_file(s->vfiles[i].name)) {
        return false;
    }
    const char *name = vfile_name(s, i);
    return strchr(name, '/') == NULL && ends_with(name, ".ist");
}

/* The sort locale of the pass: the one of the settings it wrote (a .ist that sets sort_locale alone), in *language (malloc'd;
 * NULL: none). False, said, when two settings name different languages. */
static bool written_sort_locale(const TexState *s, char **language) {
    *language = NULL;
    const char *from = NULL;
    for (size_t i = 0; i < s->vfile_count; ++i) {
        if (!written_ist(s, i)) {
            continue;
        }
        const StrBuf *b = &s->vfiles[i].data;
        NiStyleInfo info;
        nuindex_style_info(b->data, b->length, &info);
        if (!info.only_sort_locale) {
            nuindex_style_info_free(&info);
            continue;
        }
        if (*language == NULL) {
            *language = xstrdup(info.sort_locale);
            from = vfile_name(s, i);
        } else if (strcmp(*language, info.sort_locale) != 0) {
            fprintf(stderr, "NuTeX: nuindex: the document sorts its indexes by two languages: %s (%s) and %s (%s)\n", *language,
                    from, info.sort_locale, vfile_name(s, i));
            nuindex_style_info_free(&info);
            free(*language);
            *language = NULL;
            return false;
        }
        nuindex_style_info_free(&info);
    }
    return true;
}

/* A style the pass wrote (a .ist, not a setting) with the index's keyword: STEM.ist first, else the one there is (NULL: none, or
 * several). */
static char *written_style(const TexState *s, const char *stem, const char *keyword) {
    char *own = NULL;
    char *other = NULL;
    size_t others = 0;
    for (size_t i = 0; i < s->vfile_count; ++i) {
        if (!written_ist(s, i)) {
            continue;
        }
        const char *name = vfile_name(s, i);
        const StrBuf *b = &s->vfiles[i].data;
        NiStyleInfo info;
        nuindex_style_info(b->data, b->length, &info);
        bool match = !info.only_sort_locale && keyword_is(info.keyword, keyword);
        nuindex_style_info_free(&info);
        if (!match) {
            continue;
        }
        size_t n = strlen(name) - 4;
        if (strlen(stem) == n && memcmp(name, stem, n) == 0) {
            free(own);
            own = xstrdup(name);
            continue;
        }
        others += 1;
        if (other == NULL) {
            other = xstrdup(name);
        }
    }
    if (own != NULL) {
        free(other);
        return own;
    }
    if (others == 1) {
        return other;
    }
    free(other);
    return NULL;
}

/* The style of the TeX tree for a keyword other than makeindex's default: X.ist of the tree's makeindex directory with that
 * keyword, X the first package or class the transcript shows opened (a path ending in /X.sty or /X.cls; the transcript's lines are
 * read joined, as TeX breaks a long path) that has one. NULL: none. */
static char *tree_style(Rec *R, IdxState *state, const char *keyword) {
    const StrBuf *log = &R->s->logbuf;
    char *joined = xmalloc(log->length + 1);
    size_t n = 0;
    for (size_t i = 0; i < log->length; ++i) {
        if (log->data[i] != '\n') {
            joined[n] = (char)log->data[i];
            n += 1;
        }
    }
    joined[n] = 0;
    char **tried = NULL;
    size_t ntried = 0;
    char *style = NULL;
    for (size_t i = 0; i + 4 <= n && style == NULL; ++i) {
        bool sty = memcmp(joined + i, ".sty", 4) == 0;
        bool cls = memcmp(joined + i, ".cls", 4) == 0;
        if (!sty && !cls) {
            continue;
        }
        size_t start = i;
        while (start > 0 && joined[start - 1] != '/' && joined[start - 1] != '(' && joined[start - 1] != ' ') {
            start -= 1;
        }
        if (start == 0 || joined[start - 1] != '/' || start == i) {
            continue;
        }
        size_t length = i - start;
        char *name = xmalloc(length + 5);
        memcpy(name, joined + start, length);
        memcpy(name + length, ".ist", 5);
        bool seen = false;
        for (size_t k = 0; k < ntried; ++k) {
            if (strcmp(tried[k], name) == 0) {
                seen = true;
            }
        }
        if (seen) {
            free(name);
            continue;
        }
        tried = xrealloc(tried, (ntried + 1) * sizeof *tried);
        tried[ntried] = name;
        ntried += 1;
        char why[1024];
        char *path = NULL;
        TreeResult r = tree_get(&state->tree, "makeindex", name, &path, why, sizeof why);
        if (r == TREE_FAILED) {
            if (state->fetch_error[0] == 0) {
                snprintf(state->fetch_error, sizeof state->fetch_error, "%s", why);
            }
            free(path);
            continue;
        }
        if (r != TREE_FOUND) {
            free(path);
            continue;
        }
        uint8_t *data = NULL;
        size_t data_length = 0;
        if (read_disk(path, &data, &data_length)) {
            NiStyleInfo info;
            nuindex_style_info(data, data_length, &info);
            if (info.keyword != NULL && strcmp(info.keyword, keyword) == 0) {
                style = xstrdup(name);
            }
            nuindex_style_info_free(&info);
            free(data);
        }
        free(path);
    }
    for (size_t k = 0; k < ntried; ++k) {
        free(tried[k]);
    }
    free(tried);
    free(joined);
    return style;
}

static void plan_free(IdxPlan *plan) {
    free(plan->input);
    free(plan->keyword);
    free(plan->style);
    free(plan->sort_locale);
    free(plan->output);
    free(plan->transcript);
}

/* The plan for the pass's file `name` (STEM.EXT) with these bytes, sorted by `sort_locale` (NULL: none): false when it is not an
 * index the document reads. */
static bool plan_file(Rec *R, IdxState *state, const char *name, const StrBuf *b, const char *sort_locale, IdxPlan *plan) {
    memset(plan, 0, sizeof *plan);
    if (strchr(name, '/') != NULL) {
        return false;
    }
    const char *dot = strrchr(name, '.');
    if (dot == NULL || dot == name || dot[1] == 0) {
        return false;
    }
    const char *ext = dot + 1;
    char *keyword = NULL;
    bool is_index = index_keyword(b->data, b->length, &keyword);
    if (strcmp(ext, "idx") == 0) {
        if (keyword == NULL) {
            keyword = xstrdup("\\indexentry");
        }
        is_index = true;
    }
    if (!is_index) {
        free(keyword);
        return false;
    }
    size_t stem_length = (size_t)(dot - name);
    char *stem = xmalloc(stem_length + 1);
    memcpy(stem, name, stem_length);
    stem[stem_length] = 0;
    char *output = index_output(R, stem, ext);
    if (output == NULL) {
        free(stem);
        free(keyword);
        return false;
    }
    plan->input = xstrdup(name);
    plan->keyword = keyword;
    plan->sort_locale = copy_or_null(sort_locale);
    size_t size = stem_length + strlen(output) + 2;
    plan->output = xmalloc(size);
    snprintf(plan->output, size, "%s.%s", stem, output);
    free(output);
    size = stem_length + 6;
    plan->transcript = xmalloc(size);
    snprintf(plan->transcript, size, "%s.%clg", stem, ext[0]);
    plan->style = written_style(R->s, stem, keyword);
    if (plan->style == NULL && strcmp(keyword, "\\indexentry") != 0) {
        plan->style = tree_style(R, state, keyword);
    }
    free(stem);
    if (strcmp(plan->transcript, plan->input) == 0 || strcmp(plan->transcript, plan->output) == 0 ||
        pass_wrote(R->s, plan->transcript)) {
        /* (a transcript that would be a file of the document's: the index is not made) */
        plan_free(plan);
        return false;
    }
    return true;
}

/* The indexes of the pass, by the rule (at the top of this file), sorted by `sort_locale` (NULL: none). */
static IdxPlan *make_plans(Rec *R, IdxState *state, const char *sort_locale, size_t *count) {
    const TexState *s = R->s;
    IdxPlan *plans = NULL;
    size_t n = 0;
    for (size_t i = 0; i < s->vfile_count; ++i) {
        if (shadowed(s, i) || !vfile_is_file(s->vfiles[i].name)) {
            continue;
        }
        IdxPlan plan;
        if (!plan_file(R, state, vfile_name(s, i), &s->vfiles[i].data, sort_locale, &plan)) {
            continue;
        }
        plans = xrealloc(plans, (n + 1) * sizeof *plans);
        plans[n] = plan;
        n += 1;
    }
    *count = n;
    return plans;
}

/* ---- running it ---- */

typedef struct {
    IdxRun *run;                /* where the lookups are noted (NULL: not noted) */
    StyleFinder styles;
    const char *dir;
} BuildFiles;

static bool stage_read_fn(void *context, const char *path, uint8_t **data, size_t *length) {
    (void)context;
    return stage_read(path, data, length);
}

static void build_files_init(BuildFiles *files, IdxState *state, IdxRun *run, const char *dir) {
    memset(files, 0, sizeof *files);
    files->run = run;
    files->dir = dir;
    files->styles.tree = state->tree;
    files->styles.read = stage_read_fn;
    files->styles.dir = dir;
}

static void build_files_done(BuildFiles *files, IdxState *state) {
    state->tree = files->styles.tree;
    if (files->styles.fetch_error[0] != 0 && state->fetch_error[0] == 0) {
        snprintf(state->fetch_error, sizeof state->fetch_error, "%s", files->styles.fetch_error);
    }
}

/* Finds a file as nuindex in the directory would, through the build's files. */
static bool find_now(BuildFiles *files, NiFindKind kind, const char *name, char **path, uint8_t **data, size_t *length) {
    switch (kind) {
    case NI_FIND_INPUT: {
        char *disk = dir_path(files->dir, name);
        bool found = stage_read(disk, data, length);
        free(disk);
        if (found) {
            *path = xstrdup(name);
        }
        return found;
    }
    case NI_FIND_STYLE:
        return find_style(&files->styles, name, path, data, length);
    case NI_FIND_LOG:
        /* (the build runs nuindex without -p) */
        return false;
    }
    return false;
}

static bool build_find(void *context, NiFindKind kind, const char *name, char **path, uint8_t **data, size_t *length) {
    BuildFiles *files = context;
    bool found = find_now(files, kind, name, path, data, length);
    IdxRun *run = files->run;
    run->lookups = xrealloc(run->lookups, (run->nlookups + 1) * sizeof *run->lookups);
    IdxLookup *l = &run->lookups[run->nlookups];
    run->nlookups += 1;
    memset(l, 0, sizeof *l);
    l->kind = kind;
    l->name = xstrdup(name);
    l->found = found;
    if (found) {
        l->path = xstrdup(*path);
        l->data = copy_bytes(*data, *length);
        l->length = *length;
    }
    return found;
}

/* Whether every lookup of `run` finds the same file with the same bytes now. */
static bool lookups_same(IdxState *state, const char *dir, const IdxRun *run) {
    BuildFiles files;
    build_files_init(&files, state, NULL, dir);
    bool same = true;
    for (size_t i = 0; i < run->nlookups && same; ++i) {
        const IdxLookup *l = &run->lookups[i];
        char *path = NULL;
        uint8_t *data = NULL;
        size_t length = 0;
        bool found = find_now(&files, l->kind, l->name, &path, &data, &length);
        if (found != l->found) {
            same = false;
        } else if (found) {
            if (strcmp(path, l->path) != 0 || length != l->length) {
                same = false;
            } else if (length > 0 && memcmp(data, l->data, length) != 0) {
                same = false;
            }
        }
        free(path);
        free(data);
    }
    build_files_done(&files, state);
    return same;
}

static bool same_text(const char *a, const char *b) {
    if (a == NULL || b == NULL) {
        return a == b;
    }
    return strcmp(a, b) == 0;
}

static bool run_is_plan(const IdxRun *run, const IdxPlan *plan) {
    if (strcmp(run->input, plan->input) != 0) {
        return false;
    }
    if (!same_text(run->style, plan->style)) {
        return false;
    }
    if (!same_text(run->sort_locale, plan->sort_locale)) {
        return false;
    }
    if (strcmp(run->output, plan->output) != 0) {
        return false;
    }
    return strcmp(run->transcript, plan->transcript) == 0;
}

/* A run of nuindex for `plan`. */
static IdxRun run_plan(IdxState *state, const char *dir, const IdxPlan *plan) {
    IdxRun run;
    memset(&run, 0, sizeof run);
    run.input = xstrdup(plan->input);
    run.style = copy_or_null(plan->style);
    run.sort_locale = copy_or_null(plan->sort_locale);
    run.output = xstrdup(plan->output);
    run.transcript = xstrdup(plan->transcript);
    NiOptions options;
    memset(&options, 0, sizeof options);
    options.style = plan->style;
    options.sort_locale = plan->sort_locale;
    options.output = plan->output;
    options.transcript = plan->transcript;
    const char *inputs[1] = {plan->input};
    options.inputs = inputs;
    options.ninputs = 1;
    BuildFiles files;
    build_files_init(&files, state, &run, dir);
    NiIO io = {&files, build_find};
    NiResult result;
    nuindex_run(&options, NULL, 0, &io, &result);
    build_files_done(&files, state);
    run.status = result.status;
    run.terminal = copy_bytes(result.terminal.data, result.terminal.length);
    run.terminal_length = result.terminal.length;
    run.said = result.status != 0 || result.warnings > 0 || result.rejected > 0;
    run.fresh = true;
    run.ind = copy_bytes(result.ind.data, result.ind.length);
    run.ind_length = result.ind.length;
    run.ilg = copy_bytes(result.ilg.data, result.ilg.length);
    run.ilg_length = result.ilg.length;
    nuindex_result_free(&result);
    return run;
}

/* Whether these bytes differ from what the pass read at `path` (its FILE cell, when TeX looked the file up there; else what the
 * build sees). */
static bool differs_from_read(Rec *R, const char *path, const uint8_t *data, size_t length) {
    TexState *s = R->s;
    for (size_t id = 0; id < s->fpath_count; ++id) {
        if (strcmp(s->fpaths[id], path) != 0) {
            continue;
        }
        uint32_t content = (uint32_t)cell_peek(s, CELL(REGION_FILE, 2 * id));
        if (content == 0) {
            return true;
        }
        const Blob *blob = blob_get(s, content);
        if (blob->length != length) {
            return true;
        }
        return length > 0 && memcmp(blob->data, data, length) != 0;
    }
    return !stage_holds(path, data, length);
}

/* Lists `path` with the files the build wrote (Rec.out.written), so that a build that does not make it again removes it. */
static void note_written(Rec *R, const char *path) {
    for (size_t i = 0; i < R->out.nwritten; ++i) {
        if (strcmp(R->out.written[i], path) == 0) {
            return;
        }
    }
    R->out.written = xrealloc(R->out.written, (R->out.nwritten + 1) * sizeof *R->out.written);
    R->out.written[R->out.nwritten] = xstrdup(path);
    R->out.nwritten += 1;
}

/* Stages a run's outputs: true when the output differs from what the pass read there (another pass follows). *ok is made false
 * when one could not be staged. */
static bool stage_outputs(Rec *R, const IdxRun *run, bool *ok) {
    bool changed = false;
    char *ind_path = dir_path(R->output_dir, run->output);
    char *ilg_path = dir_path(R->output_dir, run->transcript);
    if (differs_from_read(R, ind_path, run->ind, run->ind_length)) {
        changed = true;
    }
    if (!stage_holds(ind_path, run->ind, run->ind_length) && !stage_put(ind_path, run->ind, run->ind_length)) {
        *ok = false;
    }
    if (!stage_holds(ilg_path, run->ilg, run->ilg_length) && !stage_put(ilg_path, run->ilg, run->ilg_length)) {
        *ok = false;
    }
    note_written(R, ind_path);
    note_written(R, ilg_path);
    free(ind_path);
    free(ilg_path);
    return changed;
}

/* Whether `path` is an output of one of the runs. */
static bool runs_make(const Rec *R, const IdxRuns *runs, const char *path) {
    for (size_t i = 0; i < runs->count; ++i) {
        const IdxRun *run = &runs->items[i];
        char *ind_path = dir_path(R->output_dir, run->output);
        char *ilg_path = dir_path(R->output_dir, run->transcript);
        bool made = strcmp(ind_path, path) == 0 || strcmp(ilg_path, path) == 0;
        free(ind_path);
        free(ilg_path);
        if (made) {
            return true;
        }
    }
    return false;
}

bool idx_output(const Rec *R, const char *path) {
    if (R->idx == NULL) {
        return false;
    }
    return runs_make(R, &R->idx->runs, path);
}

/* Whether the pass that has just ended (the kept timeline) read the file at `path`, under any spelling of it (stage_path_key). */
static bool pass_read(Rec *R, const char *path) {
    const TexState *s = R->s;
    char *key = stage_path_key(path);
    bool found = false;
    for (size_t id = 0; id < s->fpath_count && !found; ++id) {
        if ((FpathKind)s->fpath_kinds[id] != FPATH_FILE) {
            continue;
        }
        char *other = stage_path_key(s->fpaths[id]);
        if (strcmp(other, key) == 0 && rec_timeline_reads_fpath(R, id)) {
            found = true;
        }
        free(other);
    }
    free(key);
    return found;
}

/* Removes the outputs of the runs no longer made, as a cold build would not make them; but one the pass read stays, listed with the
 * build's files, as any file a pass reads that the build held (rec_build.c, write_outputs): a cold build started from the files the
 * last good build left finds it there and reads it, as pdfLaTeX does. False when one could not be staged. */
static bool remove_unmade(Rec *R, const IdxRuns *old, const IdxRuns *next) {
    bool ok = true;
    for (size_t i = 0; i < old->count; ++i) {
        const IdxRun *run = &old->items[i];
        char *paths[2];
        paths[0] = dir_path(R->output_dir, run->output);
        paths[1] = dir_path(R->output_dir, run->transcript);
        const char *names[2];
        names[0] = run->output;
        names[1] = run->transcript;
        for (int k = 0; k < 2; ++k) {
            if (!runs_make(R, next, paths[k]) && !pass_wrote(R->s, names[k])) {
                if (stage_exists(paths[k]) && pass_read(R, paths[k])) {
                    note_written(R, paths[k]);
                    free(paths[k]);
                    continue;
                }
                if (!stage_remove(paths[k])) {
                    ok = false;
                }
            }
            free(paths[k]);
        }
    }
    return ok;
}

int idx_after_pass(Rec *R) {
    if (R->idx == NULL) {
        R->idx = xcalloc(1, sizeof *R->idx);
    }
    IdxState *state = R->idx;
    state->fetch_error[0] = 0;
    char *sort_locale = NULL;
    if (!written_sort_locale(R->s, &sort_locale)) {
        return 1;
    }
    size_t nplans = 0;
    IdxPlan *plans = make_plans(R, state, sort_locale, &nplans);
    free(sort_locale);
    IdxRuns next;
    next.items = xcalloc(nplans + 1, sizeof *next.items);
    next.count = 0;
    bool same_runs = nplans == state->runs.count;
    for (size_t p = 0; p < nplans; ++p) {
        const IdxPlan *plan = &plans[p];
        const IdxRun *last = NULL;
        for (size_t i = 0; i < state->runs.count && last == NULL; ++i) {
            const IdxRun *candidate = &state->runs.items[i];
            if (run_is_plan(candidate, plan) && lookups_same(state, R->output_dir, candidate)) {
                last = candidate;
            }
        }
        if (last != NULL) {
            next.items[next.count] = run_copy(last);
        } else {
            same_runs = false;
            next.items[next.count] = run_plan(state, R->output_dir, plan);
        }
        next.count += 1;
    }
    for (size_t p = 0; p < nplans; ++p) {
        plan_free(&plans[p]);
    }
    free(plans);
    if (state->fetch_error[0] != 0) {
        /* a style of the TeX tree could not be fetched: nothing is written, and the next build runs nuindex again */
        fprintf(stderr, "NuTeX: nuindex: %s\n", state->fetch_error);
        runs_free(&next);
        return 4;
    }
    int status = 0;
    bool ok = remove_unmade(R, &state->runs, &next);
    for (size_t j = 0; j < next.count; ++j) {
        const IdxRun *run = &next.items[j];
        if (stage_outputs(R, run, &ok)) {
            R->outputs_changed = true;
        }
        if (run->said && run->fresh) {
            fprintf(stderr, "NuTeX: nuindex on %s:\n", run->input);
            fwrite(run->terminal, 1, run->terminal_length, stderr);
        }
        if (run->status != 0) {
            status = 1;
        }
    }
    if (!ok) {
        status = 1;                     /* (said: the build cannot be committed, stage_broken) */
    }
    /* the runs of the last good build are set aside the first time a build changes them (idx_build_end gives them back when it
     * fails) */
    if (!same_runs && !state->set_aside) {
        state->kept = state->runs;
        state->set_aside = true;
    } else {
        runs_free(&state->runs);
    }
    state->runs = next;
    return status;
}

void idx_build_end(Rec *R, bool good) {
    IdxState *state = R->idx;
    if (state == NULL || !state->set_aside) {
        return;
    }
    if (good) {
        runs_free(&state->kept);
    } else {
        runs_free(&state->runs);
        state->runs = state->kept;
        state->kept.items = NULL;
        state->kept.count = 0;
    }
    state->set_aside = false;
}

void idx_state_free(IdxState *state) {
    if (state == NULL) {
        return;
    }
    runs_free(&state->runs);
    runs_free(&state->kept);
    tree_free(state->tree);
    free(state);
}
