/* BibTeX 0.99d inside NuTeX (docs/tex-core-roadmap.md 5.72).
 *
 * bibtex_run is a port of bibtex.web with TeX Live's web2c changes (bibtex.ch): it reads an .aux file, the .bst style and the .bib
 * databases it names, and makes the .bbl and the .blg that the bibtex program of TeX Live makes from the same files, byte for byte
 * apart from the version in the first line of the .blg. It touches no file itself: the caller finds and reads every input through
 * BibIO, and gets the outputs back in memory. bibbuild.c is the caller inside a build. */
#ifndef NUTEX_TEX_BIBTEX_H
#define NUTEX_TEX_BIBTEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"


typedef enum {
    BIB_OPEN_TOP_AUX,       /* the top-level .aux file, by the name given to bibtex_run: no search */
    BIB_OPEN_AUX,           /* an .aux file named by \@input: as named, then in the directory of the top-level .aux (web2c) */
    BIB_OPEN_BST,           /* a style: kpathsea's BSTINPUTS search, the name with ".bst" added when it has no such suffix */
    BIB_OPEN_BIB            /* a database: kpathsea's BIBINPUTS search, the name with ".bib" added when it has no such suffix */
} BibOpenKind;

typedef struct {
    void *context;
    /* Finds and reads a file BibTeX opens. `top_aux` is the name of the top-level .aux file as given to bibtex_run. Returns false
     * when there is no such file. On success *data and *length must stay valid until bibtex_run returns. */
    bool (*open)(void *context, BibOpenKind kind, const char *name, const char *top_aux, const uint8_t **data, size_t *length);
} BibIO;

/* The capacities of TeX Live's texmf.cnf that change what BibTeX writes, and its -min-crossrefs option. */
typedef struct {
    int max_print_line;     /* the .bbl line length: 79 (at least 60; bibtex refuses to run at 20000 or more) */
    int ent_str_size;       /* entry strings are cut to this length (with a warning): 500 (at least 100) */
    int glob_str_size;      /* global strings likewise: 200000 (at least 1000) */
    int max_strings;        /* the number of strings, also the hash size (at least 5000): 200000 (at least 4000) */
    int min_crossrefs;      /* 2 */
} BibConfig;

/* TeX Live's values, each replaced from the environment as kpathsea does for the program bibtex: NAME.bibtex, NAME_bibtex or NAME. */
void bibtex_config_default(BibConfig *config);

enum {
    BIB_SPOTLESS = 0,
    BIB_WARNING = 1,
    BIB_ERROR = 2,
    BIB_FATAL = 3
};

typedef struct {
    StrBuf bbl;             /* the .bbl file */
    StrBuf blg;             /* the .blg file */
    StrBuf terminal;        /* what bibtex -terse prints on the terminal: the warnings and errors, and the count of them */
    int history;            /* BIB_SPOTLESS ... BIB_FATAL */
    int err_count;          /* the number of warnings or errors of that history */
    bool aux_found;         /* false: the top-level .aux file could not be opened, and nothing was made */
    bool bad_capacities;    /* the capacities fail bibtex's checks (max_print_line not below 20000 ...): "N is a bad bad", nothing read */
    bool wanted;            /* the .aux files have a \bibdata line: a job without one wants no BibTeX, as latexmk sees it */
} BibResult;

/* Runs BibTeX on the .aux file `aux_name` (with or without ".aux"). Returns the exit status of bibtex: 0 (warnings at most), 1 (the
 * .aux file could not be opened), 2 (errors) or 3 (a fatal error). */
int bibtex_run(const char *aux_name, const BibConfig *config, const BibIO *io, BibResult *result);
void bibtex_result_free(BibResult *result);

/* `nutex bibtex AUX` (bibbuild.c): runs BibTeX on AUX as the bibtex program does, writing the .bbl and the .blg beside it and the
 * warnings and errors on stdout; returns bibtex's exit status. */
int bibtex_cli(const char *aux_name);


#endif
