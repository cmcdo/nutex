/* Biber in a build, and the `nutex biber` command (biberbuild.h).
 *
 * After a pass that wrote JOB.bcf (biblatex with backend=biber, its default), NuTeX's Biber (the nutex-biber library in biber/,
 * nutex_biber.h) runs on it, as
 * latexmk runs biber between two runs of LaTeX, and writes JOB.bbl and JOB.blg. A .bbl that differs from the one the build sees
 * makes another pass. Biber runs again only when what it read has changed: every question its last run asked of the file system
 * (the control file, each data file, each existence check and kpsewhich lookup; biberio.c) is asked again and the answers
 * compared in full, and the .bbl and .blg must still be the bytes that run wrote.
 *
 * In a build, the files are the build's (stage.h): what Biber reads, writes and removes is staged with the passes' files and
 * reaches the disk only when the build ends well. So is the record of the last run: the run of the last good build is set aside
 * when a build first changes it (BiberBuild.kept) and comes back when that build fails (biber_build_end), so that the build after
 * a failed one finds the run whose files are on disk, and does not run Biber again for them.
 *
 * A .bbl is NuTeX's Biber's when the .blg beside it begins with BANNER (the .blg's first line, which says "(NuTeX)"); any other
 * .bbl came with the document and is kept when Biber stops with an error (a data file missing, say), as it is when real Biber
 * stops. A .bbl of NuTeX's that is no longer wanted is removed with its .blg. */
#define _POSIX_C_SOURCE 200809L
#include "biberbuild.h"
#include "biberio.h"
#include "nutex_biber.h"
#include "stage.h"
#include "tex.h"
#include "util.h"
#include "xalloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char BANNER[] = "[0] Config.pm:328> INFO - This is Biber 2.21 (NuTeX)\n";

/* A run of Biber and what it gave. */
typedef struct {
    bool valid;                 /* the fields below describe a run (else none is known) */
    BioRecord record;
    int status;
    bool wrote;                 /* the run's .bbl and .blg were written (else a shipped .bbl was kept, or the run failed) */
    uint8_t *bbl;
    size_t bbl_length;
    uint8_t *blg;
    size_t blg_length;
} BiberRun;

struct BiberBuild {
    BiberRun run;               /* the last run */
    BiberRun kept;              /* while set_aside: the run of the last build that ended well, which the build in progress replaced */
    bool set_aside;
    BioTrees trees;             /* the tree indexes of every run's record */
    char *said;                 /* what was printed in this build (NULL: nothing) */
};

static char *job_file(const char *jobname, const char *output_dir, const char *suffix) {
    size_t n = strlen(jobname) + strlen(suffix) + 2;
    if (output_dir != NULL) {
        n += strlen(output_dir);
    }
    char *path = xmalloc(n);
    if (output_dir == NULL) {
        snprintf(path, n, "%s%s", jobname, suffix);
    } else {
        snprintf(path, n, "%s/%s%s", output_dir, jobname, suffix);
    }
    return path;
}

/* Whether the .blg at `path`, as the build sees it, is one NuTeX's Biber wrote. */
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

static void run_free(BiberRun *run) {
    bio_free(&run->record);
    free(run->bbl);
    free(run->blg);
    memset(run, 0, sizeof *run);
}

/* The last run is about to change: the run of the last good build is set aside the first time in a build (biber_build_end gives it
 * back if the build fails); a run of this build is dropped. The run is then empty (not valid). */
static void run_replace(BiberBuild *state) {
    if (!state->set_aside) {
        state->kept = state->run;
        memset(&state->run, 0, sizeof state->run);
        state->set_aside = true;
    } else {
        run_free(&state->run);
    }
    state->run.record.trees = &state->trees;
}

/* The lines of Biber's terminal text that are not INFO (malloc'd, NUL-terminated). */
static char *noteworthy(const char *screen, size_t n) {
    /* each line kept is copied with its newline: at most n + 1 bytes with the NUL */
    char *out = xmalloc(n + 2);
    size_t out_length = 0;
    size_t i = 0;
    while (i < n) {
        size_t end = i;
        while (end < n && screen[end] != '\n') {
            end += 1;
        }
        bool info = end - i >= 7 && memcmp(screen + i, "INFO - ", 7) == 0;
        if (!info) {
            memcpy(out + out_length, screen + i, end - i);
            out_length += end - i;
            out[out_length] = '\n';
            out_length += 1;
        }
        i = end + 1;
    }
    out[out_length] = 0;
    return out;
}

/* The .blg with NuTeX's banner as its first line. */
static void mark_blg(NbRunResult *result) {
    static const char plain[] = "[0] Config.pm:328> INFO - This is Biber 2.21\n";
    size_t m = sizeof plain - 1;
    if (result->blg_length < m || memcmp(result->blg, plain, m) != 0) {
        return;
    }
    size_t banner_length = sizeof BANNER - 1;
    size_t length = banner_length + result->blg_length - m;
    char *marked = xmalloc(length + 1);
    memcpy(marked, BANNER, banner_length);
    memcpy(marked + banner_length, result->blg + m, result->blg_length - m);
    marked[length] = 0;
    free(result->blg);
    result->blg = marked;
    result->blg_length = length;
}

void biber_build_begin(BiberBuild *state) {
    if (state == NULL) {
        return;
    }
    free(state->said);
    state->said = NULL;
}

void biber_build_end(BiberBuild *state, bool good) {
    if (state == NULL || !state->set_aside) {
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

void biber_build_free(BiberBuild *state) {
    if (state == NULL) {
        return;
    }
    run_free(&state->run);
    run_free(&state->kept);
    bio_trees_free(&state->trees);
    free(state->said);
    free(state);
}

static void say_once(BiberBuild *state, const char *bcf_path, const char *text) {
    if (text[0] == 0) {
        return;
    }
    if (state->said != NULL && strcmp(state->said, text) == 0) {
        return;
    }
    fprintf(stderr, "NuTeX: Biber on %s:\n%s", bcf_path, text);
    free(state->said);
    state->said = xstrdup(text);
}

/* Stages `path` with these bytes, unless the build sees them there already. False when they cannot be staged (stage_put). */
static bool stage_unless_held(const char *path, const uint8_t *data, size_t length, bool *changed) {
    *changed = false;
    if (stage_holds(path, data, length)) {
        return true;
    }
    if (!stage_put(path, data, length)) {
        return false;
    }
    *changed = true;
    return true;
}

int biber_after_pass(BiberBuild **statep, const char *jobname, const char *output_dir, bool bcf_written, bool *bbl_changed) {
    *bbl_changed = false;
    char *bcf_path = job_file(jobname, output_dir, ".bcf");
    char *bbl_path = job_file(jobname, output_dir, ".bbl");
    char *blg_path = job_file(jobname, output_dir, ".blg");
    int status = 0;
    if (*statep == NULL) {
        *statep = xcalloc(1, sizeof **statep);
        (*statep)->run.record.trees = &(*statep)->trees;
    }
    BiberBuild *state = *statep;
    if (!bcf_written) {
        if (blg_is_ours(blg_path)) {
            if (!stage_remove(bbl_path) || !stage_remove(blg_path)) {
                status = 1;
            }
        }
        if (state->run.valid) {
            run_replace(state);
        }
        free(bcf_path);
        free(bbl_path);
        free(blg_path);
        return status;
    }
    BiberRun *last = &state->run;
    if (last->valid && bio_unchanged(&last->record)) {
        bool current = true;
        if (last->wrote) {
            current = stage_holds(bbl_path, last->bbl, last->bbl_length) && stage_holds(blg_path, last->blg, last->blg_length);
        }
        if (current) {
            status = last->status;
            free(bcf_path);
            free(bbl_path);
            free(blg_path);
            return status;
        }
    }
    run_replace(state);
    BiberRun *run = &state->run;
    NbIo io;
    bio_io(&run->record, &io);
    NbRunResult result;
    nutex_biber_run(bcf_path, output_dir, &io, &result);
    if (run->record.fetch_error[0] != 0) {
        /* a file Biber needs could not be fetched: nothing is written, and the next build runs Biber again */
        fprintf(stderr, "NuTeX: Biber on %s: %s\n", bcf_path, run->record.fetch_error);
        nutex_biber_result_free(&result);
        bio_clear(&run->record);
        free(bcf_path);
        free(bbl_path);
        free(blg_path);
        return 4;
    }
    mark_blg(&result);
    char *said = noteworthy(result.screen, result.screen_length);
    switch (result.status) {
    case NB_RUN_OK: {
        say_once(state, bcf_path, said);
        bool blg_changed = false;
        if (!stage_unless_held(blg_path, (const uint8_t *)result.blg, result.blg_length, &blg_changed)) {
            status = 1;
        }
        if (!stage_unless_held(bbl_path, (const uint8_t *)result.bbl, result.bbl_length, bbl_changed)) {
            status = 1;
        }
        run->wrote = true;
        run->bbl_length = result.bbl_length;
        run->bbl = xmalloc(result.bbl_length + 1);
        memcpy(run->bbl, result.bbl, result.bbl_length);
        run->blg_length = result.blg_length;
        run->blg = xmalloc(result.blg_length + 1);
        memcpy(run->blg, result.blg, result.blg_length);
        break;
    }
    case NB_RUN_ERROR: {
        say_once(state, bcf_path, said);
        status = 1;
        if (stage_exists(bbl_path) && !blg_is_ours(blg_path)) {
            fprintf(stderr, "NuTeX: keeping %s, which came with the document\n", bbl_path);
            status = 0;
        } else if (blg_is_ours(blg_path) || !stage_exists(blg_path)) {
            /* Biber writes its .blg and no .bbl; the .bbl of an earlier run stays, as with Biber */
            if (!stage_put(blg_path, (const uint8_t *)result.blg, result.blg_length)) {
                status = 1;
            }
        }
        break;
    }
    case NB_RUN_NOT_IMPLEMENTED: {
        if (stage_exists(bbl_path) && !blg_is_ours(blg_path)) {
            fprintf(stderr, "NuTeX: keeping %s, which came with the document (NuTeX's Biber: Not implemented: %s)\n", bbl_path,
                    result.feature);
        } else {
            char text[sizeof result.feature + 32];
            snprintf(text, sizeof text, "Not implemented: %s\n", result.feature);
            say_once(state, bcf_path, text);
            status = 1;
        }
        break;
    }
    }
    free(said);
    run->status = status;
    run->valid = true;
    nutex_biber_result_free(&result);
    free(bcf_path);
    free(bbl_path);
    free(blg_path);
    return status;
}

/* `nutex biber FILE.bcf`: Biber alone, as the biber program: the .bbl and the .blg beside the control file (or in the output
 * directory), Biber's terminal text on stdout, its exit status (0, or 2 for an error). */
int biber_cli(const char *bcf_name, const char *output_dir) {
    char why[1024];
    if (!tree_prepare(why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s\n", why);
        return 4;
    }
    BioTrees trees = {0};
    BioRecord record = {0};
    record.trees = &trees;
    NbIo io;
    bio_io(&record, &io);
    NbRunResult result;
    nutex_biber_run(bcf_name, output_dir, &io, &result);
    int status = 0;
    if (record.fetch_error[0] != 0) {
        fprintf(stderr, "NuTeX: %s\n", record.fetch_error);
        nutex_biber_result_free(&result);
        bio_free(&record);
        bio_trees_free(&trees);
        return 4;
    }
    mark_blg(&result);
    if (result.screen_length > 0 && fwrite(result.screen, 1, result.screen_length, stdout) != result.screen_length) {
        fprintf(stderr, "NuTeX: cannot write Biber's terminal text: %s\n", strerror(errno));
    }
    switch (result.status) {
    case NB_RUN_OK:
        if (!file_write_or_say(result.bbl_path, (const uint8_t *)result.bbl, result.bbl_length)) {
            status = 2;
        }
        if (!file_write_or_say(result.blg_path, (const uint8_t *)result.blg, result.blg_length)) {
            status = 2;
        }
        break;
    case NB_RUN_ERROR:
        /* Biber opened (truncated) the .bbl before reading the control file, and deletes it when that file is malformed */
        if (result.remove_bbl) {
            if (remove(result.bbl_path) != 0 && errno != ENOENT) {
                fprintf(stderr, "NuTeX: cannot remove %s: %s\n", result.bbl_path, strerror(errno));
            }
        } else {
            if (!file_write_or_say(result.bbl_path, (const uint8_t *)"", 0)) {
                status = 2;
            }
        }
        if (!file_write_or_say(result.blg_path, (const uint8_t *)result.blg, result.blg_length)) {
            status = 2;
        }
        status = 2;
        break;
    case NB_RUN_NOT_IMPLEMENTED:
        fprintf(stderr, "NuTeX: Not implemented: %s\n", result.feature);
        status = 2;
        break;
    }
    nutex_biber_result_free(&result);
    bio_free(&record);
    bio_trees_free(&trees);
    return status;
}
