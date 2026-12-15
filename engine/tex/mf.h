/* METAFONT inside NuTeX: Knuth's mf.web (version 2.71828182) translated to C by tools/web2c.py (mf_web.c), run on files in
 * memory (mf.c). nutex has TeX Live's capacities; the same sources compiled with MF_TRAP are the trap test's METAFONT
 * (build/mftrap, mf_sys.h).
 *
 * A run is one job of METAFONT, INIMF as it is in TeX Live (every run can dump a base): the lines typed at the terminal (the
 * first is the command line, "&mf \mode:=ljfour; ..." or "\input trap"), the files it reads asked for by name through a
 * callback, and every file it writes (transcript, TFM, GF, base) kept in memory with what the terminal received. Runs are
 * serialised: METAFONT's state is the static state of mf_web.c. */
#ifndef NUTEX_TEX_MF_H
#define NUTEX_TEX_MF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Reads the file METAFONT names (as it names it: "trap.mf", "plain.base", "MFinputs:foo.mf"): true with a new malloc'd copy
 * in *data, false when there is no such file. */
typedef bool (*MfReadFn)(void *ctx, const char *name, unsigned char **data, size_t *len);

typedef struct MfJob {
    int32_t mem_top;            /* the size of mem (mem_max is the same) */
    const char *const *lines;   /* what is typed at the terminal, line by line */
    int line_count;
    bool echo;                  /* the terminal's output shows the lines typed, as a terminal does */
    int32_t date[4];            /* minutes since midnight, day, month, year */
    MfReadFn read;
    void *read_ctx;
} MfJob;

typedef struct MfOutput {
    char *name;                 /* as METAFONT named it: "bbm10.tfm", "bbm10.657gf", "bbm10.log", "mf.base" */
    unsigned char *data;
    size_t len;
} MfOutput;

typedef struct MfRun {
    int history;                /* 0 spotless, 1 warning issued, 2 error message issued, 3 fatal error */
    unsigned char *terminal;    /* what was written on the terminal */
    size_t terminal_len;
    MfOutput *files;
    int file_count;
} MfRun;

/* Runs METAFONT once; *run receives the results (mf_run_free releases them). */
void mf_run(const MfJob *job, MfRun *run);
void mf_run_free(MfRun *run);
/* The file written whose name ends with `suffix` (".tfm", "gf", ".log"), or NULL. */
const MfOutput *mf_run_output(const MfRun *run, const char *suffix);

#endif
