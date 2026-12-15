/* BibTeX in a build (docs/tex-core-roadmap.md 5.72), and the `nutex bibtex` command.
 *
 * After every pass that session_build_settled keeps, bib_after_pass does what latexmk does between two runs of pdfLaTeX: when the
 * .aux file of the job asks for a bibliography (a \bibdata line, in it or in an .aux file it reads with \@input, as latexmk sees it), it
 * runs BibTeX (bibtex.c) on it and writes the .bbl and the .blg beside the .aux. A .bbl that differs from the one the build sees
 * makes another pass, as a changed .aux does; the pass reads it through the FILE cells like any other file.
 *
 * BibTeX is run again only when what it would read has changed: the last run's every file lookup (each .aux, .bst and .bib, with
 * the name asked for, the file found and its full contents) is made again and compared in full, with the capacities, and the .bbl
 * and .blg must still be the bytes that run wrote. Equal inputs give equal outputs, so the run is skipped.
 *
 * In a build, the files are the build's (stage.h): what BibTeX reads, writes and removes is staged with the passes' files and
 * reaches the disk only when the build ends well. So is the record of the last run: the run of the last good build is set aside
 * when a build first changes it (BibState.kept) and comes back when that build fails (bib_build_end).
 *
 * A .bbl is NuTeX's when the .blg beside it begins with the banner bibtex_run writes; any other .bbl came with the document
 * (arXiv papers ship one) and is kept when a style or a database it was made from is missing. A .bbl of NuTeX's that is no
 * longer wanted is removed with its .blg, as a cold build would not make it. When the job asks BibTeX for nothing and its pass
 * wrote a .bcf (biblatex with backend=biber), NuTeX's Biber runs instead (biberbuild.c). */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "record.h"
#include "record_int.h"
#include "bibtex.h"
#include "biberbuild.h"
#include "buffers.h"
#include "stage.h"
#include "xalloc.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char BANNER[] = "This is BibTeX, Version 0.99e (NuTeX)\n";

/* One file BibTeX asked for, and what was found. */
typedef struct {
    BibOpenKind kind;
    char *name;
    char *top_aux;
    bool found;
    char *path;
    uint8_t *data;
    size_t length;
} BibLookup;

/* The indexes of the TeX tree that BibTeX's styles and databases are found in, made when first needed and kept across runs. */
typedef struct {
    TreeIndex *bst_tree;
    TreeIndex *bib_tree;
} BibTrees;

typedef struct {
    BibLookup *items;
    size_t count;
    size_t capacity;
    const char *extra_dir;      /* the output directory, searched after the working directory (NULL: none) */
    BibTrees *trees;            /* the owner's */
    char fetch_error[1024];     /* the first file of the TeX tree that could not be fetched in this run (empty: none) */
} BibFiles;

/* A run of BibTeX and what it gave. */
typedef struct {
    bool valid;                 /* the fields below describe a run (else none is known) */
    BibConfig config;
    BibFiles files;             /* its lookups */
    bool wanted;
    bool kept_shipped;          /* the run's output was not written: a shipped .bbl was kept */
    int status;                 /* what it adds to a build's exit status: 0 or 1 */
    uint8_t *bbl;
    size_t bbl_length;
    uint8_t *blg;
    size_t blg_length;
} BibRun;

struct BibState {
    BibRun run;                 /* the last run */
    BibRun kept;                /* while set_aside: the run of the last build that ended well, which the build in progress replaced */
    bool set_aside;
    BibTrees trees;             /* the tree indexes of every run's lookups */
    BiberBuild *biber;          /* Biber's last run (biberbuild.c) */
    bool kept_reported;         /* so was the note that a shipped .bbl is kept */
    uint8_t *said;              /* the last terminal text of BibTeX printed in this build (NULL: none), not printed again */
    size_t said_length;
};

static void lookups_clear(BibFiles *files) {
    for (size_t i = 0; i < files->count; ++i) {
        free(files->items[i].name);
        free(files->items[i].top_aux);
        free(files->items[i].path);
        free(files->items[i].data);
    }
    free(files->items);
    files->items = NULL;
    files->count = 0;
    files->capacity = 0;
}

static char *join2(const char *dir, const char *name) {
    size_t n = strlen(dir) + strlen(name) + 2;
    char *path = xmalloc(n);
    snprintf(path, n, "%s/%s", dir, name);
    return path;
}

static bool ends_with(const char *text, const char *suffix) {
    size_t n = strlen(text);
    size_t m = strlen(suffix);
    if (m > n) {
        return false;
    }
    return memcmp(text + n - m, suffix, m) == 0;
}

/* Reads `path` when it is a regular file, as the build in progress sees it (stage.h: a file its passes wrote, else the disk's);
 * false when it is not there. */
static bool read_regular(const char *path, uint8_t **data, size_t *length) {
    uint64_t version = 0;
    if (buffer_copy(path, data, length, &version)) {
        return true;                    /* (a file the client buffered: buffers.c) */
    }
    return stage_read(path, data, length);
}

/* kpathsea's search of one directory for one name (texmf_casefold_search = 1 in TeX Live's texmf.cnf): the name as it is, else the
 * first entry of the directory whose name equals it but for the case of ASCII letters (casefold_readable_file). `dir` NULL is the
 * working directory; a name with a directory part is looked for in that directory. Returns the path found or NULL. */
static char *read_in_dir(const char *dir, const char *name, uint8_t **data, size_t *length) {
    char *path = xstrdup(name);
    if (dir != NULL) {
        free(path);
        path = join2(dir, name);
    }
    if (read_regular(path, data, length)) {
        return path;
    }
    /* the case-folded search, of the last component of the path in the directory before it */
    const char *slash = strrchr(path, '/');
    char *parent = NULL;
    const char *base = path;
    if (slash != NULL) {
        size_t parent_length = (size_t)(slash - path);
        if (parent_length == 0) {
            parent_length = 1;     /* (a file in the root directory) */
        }
        parent = xmalloc(parent_length + 1);
        memcpy(parent, path, parent_length);
        parent[parent_length] = 0;
        base = slash + 1;
    }
    const char *open_name = ".";
    if (parent != NULL) {
        open_name = parent;
    }
    DIR *directory = opendir(open_name);
    if (directory == NULL) {
        /* (no such directory: nothing in it to find) */
        free(parent);
        free(path);
        return NULL;
    }
    char *found = NULL;
    for (struct dirent *entry = readdir(directory); entry != NULL; entry = readdir(directory)) {
        if (strcasecmp(entry->d_name, base) != 0) {
            continue;
        }
        char *candidate = xstrdup(entry->d_name);
        if (parent != NULL) {
            free(candidate);
            candidate = join2(parent, entry->d_name);
        }
        if (read_regular(candidate, data, length)) {
            found = candidate;
            break;
        }
        free(candidate);
    }
    if (closedir(directory) != 0) {
        fprintf(stderr, "NuTeX: closing the directory %s: %s\n", open_name, strerror(errno));
    }
    free(parent);
    free(path);
    return found;
}

/* The search of kpathsea for BSTINPUTS (.;$TEXMF/bibtex/{bst,csf}//) or BIBINPUTS (.;$TEXMF/bibtex/bib//): the name with the suffix
 * added first (unless it has it), then (for a style, or a name with the suffix) the name as it is; each in the working directory, the output directory and the tree, in that
 * order, and in the first two the case of letters is ignored when the name is not there as it is (as kpathsea does, directory by
 * directory). */
static bool find_in_path(BibFiles *files, BibOpenKind kind, const char *name, char **path_out, uint8_t **data, size_t *length) {
    const char *suffix = ".bib";
    if (kind == BIB_OPEN_BST) {
        suffix = ".bst";
    }
    char *candidates[2] = {NULL, NULL};
    int ncandidates = 0;
    if (!ends_with(name, suffix)) {
        size_t n = strlen(name) + strlen(suffix) + 1;
        candidates[ncandidates] = xmalloc(n);
        snprintf(candidates[ncandidates], n, "%s%s", name, suffix);
        ncandidates += 1;
    }
    if (kind == BIB_OPEN_BST || ncandidates == 0) {
        /* kpathsea's bst format tries the name as it is after the name with the suffix; its bib format does only for a name that
         * ends in .bib */
        candidates[ncandidates] = xstrdup(name);
        ncandidates += 1;
    }
    bool found = false;
    for (int c = 0; c < ncandidates && !found; ++c) {
        const char *candidate = candidates[c];
        if (candidate[0] == '/' || strchr(candidate, '/') != NULL) {
            /* a name with a directory is looked for there alone */
            char *path = read_in_dir(NULL, candidate, data, length);
            if (path != NULL) {
                *path_out = path;
                found = true;
            }
            continue;
        }
        char *here = read_in_dir(NULL, candidate, data, length);
        if (here != NULL) {
            *path_out = here;
            found = true;
            continue;
        }
        if (files->extra_dir != NULL) {
            char *path = read_in_dir(files->extra_dir, candidate, data, length);
            if (path != NULL) {
                *path_out = path;
                found = true;
                continue;
            }
        }
        char *path = NULL;
        char why[1024];
        TreeResult result = TREE_ABSENT;
        if (kind == BIB_OPEN_BST) {
            result = tree_get(&files->trees->bst_tree, "bibtex/bst", candidate, &path, why, sizeof why);
            if (result == TREE_ABSENT) {
                result = tree_get(&files->trees->bst_tree, "bibtex/csf", candidate, &path, why, sizeof why);
            }
        } else {
            result = tree_get(&files->trees->bib_tree, "bibtex/bib", candidate, &path, why, sizeof why);
        }
        if (result == TREE_FAILED && files->fetch_error[0] == 0) {
            /* (the run goes on as if the file were missing; its outputs are dropped and the failure is the error, bib_after_pass) */
            snprintf(files->fetch_error, sizeof files->fetch_error, "%s", why);
        }
        if (path != NULL && read_regular(path, data, length)) {
            *path_out = path;
            found = true;
            continue;
        }
        free(path);
    }
    for (int c = 0; c < ncandidates; ++c) {
        free(candidates[c]);
    }
    return found;
}

/* Where a file BibTeX opens is, and its bytes. */
static bool resolve(BibFiles *files, BibOpenKind kind, const char *name, const char *top_aux, char **path_out, uint8_t **data,
                    size_t *length) {
    *path_out = NULL;
    *data = NULL;
    *length = 0;
    switch (kind) {
    case BIB_OPEN_TOP_AUX:
        if (!read_regular(name, data, length)) {
            return false;
        }
        *path_out = xstrdup(name);
        return true;
    case BIB_OPEN_AUX: {
        /* web2c: as named, then in the directory of the top-level .aux file */
        if (read_regular(name, data, length)) {
            *path_out = xstrdup(name);
            return true;
        }
        const char *slash = strrchr(top_aux, '/');
        if (slash == NULL || name[0] == '/') {
            return false;
        }
        size_t dir_length = (size_t)(slash - top_aux);
        char *dir = xmalloc(dir_length + 1);
        memcpy(dir, top_aux, dir_length);
        dir[dir_length] = 0;
        char *path = join2(dir, name);
        free(dir);
        if (read_regular(path, data, length)) {
            *path_out = path;
            return true;
        }
        free(path);
        return false;
    }
    case BIB_OPEN_BST:
        return find_in_path(files, kind, name, path_out, data, length);
    case BIB_OPEN_BIB:
        return find_in_path(files, kind, name, path_out, data, length);
    }
    return false;
}

static bool io_open(void *context, BibOpenKind kind, const char *name, const char *top_aux, const uint8_t **data, size_t *length) {
    BibFiles *files = context;
    if (files->count == files->capacity) {
        files->capacity = files->capacity * 2 + 8;
        files->items = xrealloc(files->items, files->capacity * sizeof *files->items);
    }
    BibLookup *l = &files->items[files->count];
    files->count += 1;
    memset(l, 0, sizeof *l);
    l->kind = kind;
    l->name = xstrdup(name);
    l->top_aux = xstrdup(top_aux);
    l->found = resolve(files, kind, name, top_aux, &l->path, &l->data, &l->length);
    if (!l->found) {
        return false;
    }
    *data = l->data;
    *length = l->length;
    return true;
}

/* Whether every lookup of the last run finds the same file with the same contents now. */
static bool lookups_unchanged(BibFiles *files) {
    for (size_t i = 0; i < files->count; ++i) {
        const BibLookup *l = &files->items[i];
        char *path = NULL;
        uint8_t *data = NULL;
        size_t length = 0;
        bool found = resolve(files, l->kind, l->name, l->top_aux, &path, &data, &length);
        bool same = found == l->found;
        if (same && found) {
            if (strcmp(path, l->path) != 0 || length != l->length) {
                same = false;
            } else if (length > 0 && memcmp(data, l->data, length) != 0) {
                same = false;
            }
        }
        free(path);
        free(data);
        if (!same) {
            return false;
        }
    }
    return true;
}

static bool any_input_missing(const BibFiles *files) {
    for (size_t i = 0; i < files->count; ++i) {
        const BibLookup *l = &files->items[i];
        if ((l->kind == BIB_OPEN_BST || l->kind == BIB_OPEN_BIB) && !l->found) {
            return true;
        }
    }
    return false;
}

static void print_missing(const BibFiles *files, FILE *out) {
    for (size_t i = 0; i < files->count; ++i) {
        const BibLookup *l = &files->items[i];
        if ((l->kind == BIB_OPEN_BST || l->kind == BIB_OPEN_BIB) && !l->found) {
            const char *what = "database";
            if (l->kind == BIB_OPEN_BST) {
                what = "style";
            }
            fprintf(out, " %s %s", what, l->name);
        }
    }
}

/* Whether the .blg at `path`, as the build sees it, is one NuTeX wrote (so the .bbl beside it is NuTeX's too). */
static bool blg_is_ours(const char *path) {
    uint8_t *data = NULL;
    size_t length = 0;
    if (!stage_read(path, &data, &length)) {
        return false;
    }
    size_t n = sizeof BANNER - 1;
    bool ours = length >= n && memcmp(data, BANNER, n) == 0;
    free(data);
    return ours;
}

static void run_free(BibRun *run) {
    lookups_clear(&run->files);
    free(run->bbl);
    free(run->blg);
    memset(run, 0, sizeof *run);
}

/* The last run is about to change: the run of the last good build is set aside the first time in a build (bib_build_end gives it
 * back if the build fails); a run of this build is dropped. The run is then empty (not valid), its lookups ready to be made. */
static void run_replace(BibState *state, const char *extra_dir) {
    if (!state->set_aside) {
        state->kept = state->run;
        memset(&state->run, 0, sizeof state->run);
        state->set_aside = true;
    } else {
        run_free(&state->run);
    }
    state->run.files.trees = &state->trees;
    state->run.files.extra_dir = extra_dir;
}

static bool config_equal(const BibConfig *a, const BibConfig *b) {
    if (a->max_print_line != b->max_print_line) {
        return false;
    }
    if (a->ent_str_size != b->ent_str_size) {
        return false;
    }
    if (a->glob_str_size != b->glob_str_size) {
        return false;
    }
    if (a->max_strings != b->max_strings) {
        return false;
    }
    return a->min_crossrefs == b->min_crossrefs;
}

/* The paths of the job's files with this suffix: OUTPUT_DIR/JOBNAME.suffix. */
static char *job_file(const Rec *R, const char *suffix) {
    size_t n = strlen(R->jobname) + strlen(suffix) + 1;
    char *name = xmalloc(n);
    snprintf(name, n, "%s%s", R->jobname, suffix);
    if (R->output_dir == NULL) {
        return name;
    }
    char *path = join2(R->output_dir, name);
    free(name);
    return path;
}

/* Whether this pass wrote the job's .bcf (biblatex asking for Biber). */
static bool pass_wrote_bcf(const Rec *R) {
    size_t n = strlen(R->jobname) + 5;
    char *name = xmalloc(n);
    snprintf(name, n, "%s.bcf", R->jobname);
    bool found = false;
    for (size_t i = 0; i < R->s->vfile_count; ++i) {
        if (strcmp(R->s->vfiles[i].name, name) == 0) {
            found = true;
        }
    }
    free(name);
    return found;
}

void bib_state_free(BibState *state) {
    if (state == NULL) {
        return;
    }
    run_free(&state->run);
    run_free(&state->kept);
    tree_free(state->trees.bst_tree);
    tree_free(state->trees.bib_tree);
    free(state->said);
    biber_build_free(state->biber);
    free(state);
}

void bib_build_begin(Rec *R) {
    if (R->bib != NULL) {
        biber_build_begin(R->bib->biber);
        R->bib->kept_reported = false;
        free(R->bib->said);
        R->bib->said = NULL;
        R->bib->said_length = 0;
    }
}

void bib_build_end(Rec *R, bool good) {
    BibState *state = R->bib;
    if (state == NULL) {
        return;
    }
    biber_build_end(state->biber, good);
    if (!state->set_aside) {
        return;
    }
    if (good) {
        run_free(&state->kept);
    } else {
        run_free(&state->run);
        state->run = state->kept;
        memset(&state->kept, 0, sizeof state->kept);
    }
    state->set_aside = false;
}

/* Biber, for a job that asks BibTeX for nothing (biberbuild.c): 0, 1 or 4. */
static int biber_step(Rec *R) {
    bool changed = false;
    int status = biber_after_pass(&R->bib->biber, R->jobname, R->output_dir, pass_wrote_bcf(R), &changed);
    if (changed) {
        R->outputs_changed = true;
    }
    return status;
}

int bib_after_pass(Rec *R) {
    if (R->bib == NULL) {
        R->bib = xcalloc(1, sizeof *R->bib);
        R->bib->run.files.trees = &R->bib->trees;
    }
    BibState *state = R->bib;
    char *aux_path = job_file(R, ".aux");
    char *bbl_path = job_file(R, ".bbl");
    char *blg_path = job_file(R, ".blg");
    BibConfig config;
    bibtex_config_default(&config);
    int status = 0;
    BibRun *last = &state->run;
    last->files.extra_dir = R->output_dir;
    if (last->valid && config_equal(&config, &last->config) && lookups_unchanged(&last->files)) {
        bool outputs_current = true;
        if (last->wanted && !last->kept_shipped) {
            if (!stage_holds(bbl_path, last->bbl, last->bbl_length) || !stage_holds(blg_path, last->blg, last->blg_length)) {
                outputs_current = false;
            }
        }
        if (outputs_current) {
            status = last->status;
            if (!last->wanted && status == 0) {
                status = biber_step(R);
            }
            free(aux_path);
            free(bbl_path);
            free(blg_path);
            return status;
        }
    }
    run_replace(state, R->output_dir);
    BibRun *run = &state->run;
    BibIO io = {&run->files, io_open};
    BibResult result;
    /* (the exit status bibtex would give is result.history, read below) */
    (void)bibtex_run(aux_path, &config, &io, &result);
    run->config = config;
    if (run->files.fetch_error[0] != 0) {
        /* a file BibTeX needs could not be fetched: nothing is written, and the next build runs BibTeX again */
        fprintf(stderr, "NuTeX: BibTeX on %s: %s\n", aux_path, run->files.fetch_error);
        bibtex_result_free(&result);
        lookups_clear(&run->files);
        run->files.fetch_error[0] = 0;
        free(aux_path);
        free(bbl_path);
        free(blg_path);
        return 4;
    }
    if (result.bad_capacities) {
        /* bibtex stops before it reads anything. Whether the job wants it at all is learnt from a run with TeX Live's line length,
         * whose outputs are dropped: a document without a bibliography is not an error. */
        BibConfig probe = config;
        probe.max_print_line = 79;
        BibResult probed;
        lookups_clear(&run->files);
        /* (only whether it wants a bibliography is read of it) */
        (void)bibtex_run(aux_path, &probe, &io, &probed);
        bool probe_wanted = probed.aux_found && probed.wanted;
        bibtex_result_free(&probed);
        if (!probe_wanted) {
            bibtex_result_free(&result);
            result = (BibResult){0};
            result.aux_found = true;
            result.wanted = false;
        }
    }
    if (result.bad_capacities) {
        /* the job wants BibTeX, and bibtex would stop: so does this, and says why */
        fprintf(stderr, "NuTeX: BibTeX cannot run with these capacities (max_print_line must be below 20000; kpathsea's "
                "max_print_line_bibtex sets it for BibTeX alone): ");
        fwrite(result.terminal.data, 1, result.terminal.length, stderr);
        bibtex_result_free(&result);
        run->wanted = false;
        run->kept_shipped = false;
        run->status = 1;
        run->valid = true;
        free(aux_path);
        free(bbl_path);
        free(blg_path);
        return 1;
    }
    run->wanted = result.aux_found && result.wanted;
    run->kept_shipped = false;
    if (!run->wanted) {
        /* no bibliography asked for: a .bbl of NuTeX's is one a cold build would not have */
        if (blg_is_ours(blg_path)) {
            if (!stage_remove(bbl_path) || !stage_remove(blg_path)) {
                status = 1;
            }
        }
        if (status == 0) {
            status = biber_step(R);
        }
    } else if (any_input_missing(&run->files) && stage_exists(bbl_path) && !blg_is_ours(blg_path)) {
        if (!state->kept_reported) {
            fprintf(stderr, "NuTeX: keeping %s, which came with the document: BibTeX cannot find", bbl_path);
            print_missing(&run->files, stderr);
            fputc('\n', stderr);
            state->kept_reported = true;
        }
        run->kept_shipped = true;
    } else {
        if (!stage_holds(blg_path, result.blg.data, result.blg.length)) {
            if (!stage_put(blg_path, result.blg.data, result.blg.length)) {
                status = 1;
            }
        }
        if (!stage_holds(bbl_path, result.bbl.data, result.bbl.length)) {
            if (stage_put(bbl_path, result.bbl.data, result.bbl.length)) {
                R->outputs_changed = true;
            } else {
                status = 1;
            }
        }
        bool said_before = state->said != NULL && state->said_length == result.terminal.length &&
                           memcmp(state->said, result.terminal.data, result.terminal.length) == 0;
        if (result.terminal.length > 0 && !said_before) {
            /* (the passes of one build run BibTeX again when the .aux changed; what it says is printed once) */
            fprintf(stderr, "NuTeX: BibTeX on %s:\n", aux_path);
            fwrite(result.terminal.data, 1, result.terminal.length, stderr);
            free(state->said);
            state->said = xmalloc(result.terminal.length);
            memcpy(state->said, result.terminal.data, result.terminal.length);
            state->said_length = result.terminal.length;
        }
        if (result.history >= BIB_ERROR) {
            status = 1;
        }
        run->bbl = xmalloc(result.bbl.length + 1);
        if (result.bbl.length > 0) {
            memcpy(run->bbl, result.bbl.data, result.bbl.length);
        }
        run->bbl_length = result.bbl.length;
        run->blg = xmalloc(result.blg.length + 1);
        if (result.blg.length > 0) {
            memcpy(run->blg, result.blg.data, result.blg.length);
        }
        run->blg_length = result.blg.length;
    }
    run->status = status;
    run->valid = true;
    bibtex_result_free(&result);
    free(aux_path);
    free(bbl_path);
    free(blg_path);
    return status;
}

/* `nutex bibtex AUX`: BibTeX alone, as the bibtex program (the oracle's twin): the .bbl and .blg beside the .aux, the warnings and
 * errors on stdout, bibtex's exit status. */
int bibtex_cli(const char *aux_name) {
    char why[1024];
    if (!tree_prepare(why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s\n", why);
        return 4;
    }
    BibTrees trees = {0};
    BibFiles files = {0};
    files.trees = &trees;
    BibIO io = {&files, io_open};
    BibConfig config;
    bibtex_config_default(&config);
    BibResult result;
    int status = bibtex_run(aux_name, &config, &io, &result);
    if (files.fetch_error[0] != 0) {
        fprintf(stderr, "NuTeX: %s\n", files.fetch_error);
        bibtex_result_free(&result);
        lookups_clear(&files);
        tree_free(trees.bst_tree);
        tree_free(trees.bib_tree);
        return 4;
    }
    if (result.terminal.length > 0) {
        fwrite(result.terminal.data, 1, result.terminal.length, stdout);
    }
    if (result.aux_found) {
        size_t n = strlen(aux_name);
        char *base = xstrdup(aux_name);
        if (ends_with(base, ".aux")) {
            base[n - 4] = 0;
        }
        size_t m = strlen(base) + 5;
        char *bbl_path = xmalloc(m);
        char *blg_path = xmalloc(m);
        snprintf(bbl_path, m, "%s.bbl", base);
        snprintf(blg_path, m, "%s.blg", base);
        if (!file_write_or_say(bbl_path, result.bbl.data, result.bbl.length)) {
            status = 3;
        }
        if (!file_write_or_say(blg_path, result.blg.data, result.blg.length)) {
            status = 3;
        }
        free(base);
        free(bbl_path);
        free(blg_path);
    }
    bibtex_result_free(&result);
    lookups_clear(&files);
    tree_free(trees.bst_tree);
    tree_free(trees.bib_tree);
    return status;
}
