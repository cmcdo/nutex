/* nuindex, NuTeX's index program (nuindex.c): by default it behaves as TeX Live 2026's makeindex 2.18, made from its documentation
 * and its behaviour, run in memory; with a sort locale (-U, the style's sort_locale, -L) it sorts and groups by Unicode collation.
 * The build runs it between passes (idxbuild.c), and `nutex nuindex` alone as a program. */
#ifndef NUTEX_TEX_NUINDEX_H
#define NUTEX_TEX_NUINDEX_H

#include "util.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The kinds of file a run looks for. */
typedef enum {
    NI_FIND_INPUT,      /* an input file, as named (makeindex adds .idx itself) */
    NI_FIND_STYLE,      /* a style file (-s): kpathsea's INDEXSTYLE search, the working directory first ("./NAME") */
    NI_FIND_LOG         /* the transcript of the document, for -p any/odd/even */
} NiFindKind;

/* How a run finds what it reads. `find` gives the name to print (malloc'd) and the bytes (malloc'd) of the file found, or false
 * when there is none. */
typedef struct {
    void *context;
    bool (*find)(void *context, NiFindKind kind, const char *name, char **path, uint8_t **data, size_t *length);
} NiIO;

/* The options: makeindex's, and -U. */
typedef struct {
    bool compress;          /* -c: blanks of a key compressed */
    bool german;            /* -g: DIN 5007 ordering */
    bool from_stdin;        /* -i: the input on stdin (stdin_data) */
    bool letter;            /* -l: letter ordering */
    bool quiet;             /* -q: nothing on the terminal but fatal errors */
    bool no_ranges;         /* -r: no implicit page ranges */
    bool locale;            /* -L: the order of the process's locale; the caller resolves it into sort_locale (nuindex_cli) */
    const char *sort_locale;    /* -U (NULL: none, makeindex's order): the Unicode collation of a language or locale; it wins
                                 * over the style's sort_locale */
    const char *style;      /* -s (NULL: none) */
    const char *output;     /* -o (NULL: the first input's base name with .ind) */
    const char *transcript; /* -t (NULL: the first input's base name with .ilg) */
    const char *start_page; /* -p (NULL: none) */
    const char *const *inputs;
    size_t ninputs;
} NiOptions;

/* What a run gave: the files it wrote and what it said. A file named here is one makeindex would have created (its bytes are what
 * makeindex would have left in it, empty when it stopped before writing). */
typedef struct {
    int status;             /* the exit status: 0, or 1 for a fatal error */
    StrBuf terminal;        /* stderr */
    StrBuf out;             /* stdout (the index, with -i and no -o) */
    bool ind_made;
    char *ind_path;
    StrBuf ind;
    bool ilg_made;
    char *ilg_path;
    StrBuf ilg;
    size_t entries;         /* the entries accepted */
    size_t rejected;
    size_t warnings;
} NiResult;

/* Parses the command line (`args`, without the program's name) into `options`: false with makeindex's message (and its usage
 * line) in `message` when it is not one nuindex accepts. The strings stay those of `args`; free options->inputs alone. */
bool nuindex_parse_args(int count, char **args, NiOptions *options, StrBuf *message);
/* A run with `options`, reading through `io` (and `stdin_data` for -i). */
void nuindex_run(const NiOptions *options, const uint8_t *stdin_data, size_t stdin_length, const NiIO *io, NiResult *result);
void nuindex_result_free(NiResult *result);

/* What a style file sets that the build's rule looks at (idxbuild.c). */
typedef struct {
    char *keyword;          /* the `keyword` specifier, NULL when the style does not set it */
    char *sort_locale;      /* the `sort_locale` specifier, NULL when it sets none (or "") */
    bool only_sort_locale;  /* it sets sort_locale and nothing else, without an error: a setting, not a style */
} NiStyleInfo;

/* Reads a style file as a run would (malloc'd strings in `info`; free with nuindex_style_info_free). */
void nuindex_style_info(const uint8_t *data, size_t length, NiStyleInfo *info);
void nuindex_style_info_free(NiStyleInfo *info);

#endif
