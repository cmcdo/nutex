/* `nutex mf`: one run of NuTeX's METAFONT from the command line, for the tests (the comparisons of fonts with TeX Live's mf;
 * build/mftrap, the trap test's METAFONT, is this with mf_web.c compiled for the trap test).
 *
 *     nutex mf [--echo] [--pk] [--mem N] [--date MIN,DAY,MONTH,YEAR] [--dir DIR]... [--out DIR] -- LINE...
 *
 * The LINEs are what is typed at the terminal; METAFONT reads the files it names from the DIRs (the first that has it) and
 * writes its files into --out (default: the current directory); with --pk, NuTeX's GFtoPK (gftopk.h) packs each GF file
 * written, NAME.DPIgf, into NAME.DPIpk beside it. What the terminal receives goes to standard output. The
 * exit status is METAFONT's history (0 spotless, 1 warning, 2 error, 3 fatal). */
#include "gftopk.h"
#include "mf.h"
#include "mf_tool.h"
#include "xalloc.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct ToolDirs {
    const char **dirs;
    int count;
} ToolDirs;

static bool read_whole(const char *path, unsigned char **data, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    unsigned char *buf = NULL;
    size_t cap = 0;
    size_t n = 0;
    for (;;) {
        buf = xgrow(buf, &cap, n + 65536, 1, 65536);
        size_t got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (got == 0) {
            break;
        }
    }
    if (ferror(f)) {
        fprintf(stderr, "NuTeX: cannot read %s: %s\n", path, strerror(errno));
        fclose(f);
        free(buf);
        return false;
    }
    if (fclose(f) != 0) {
        fprintf(stderr, "NuTeX: cannot close %s: %s\n", path, strerror(errno));
        free(buf);
        return false;
    }
    *data = buf;
    *len = n;
    return true;
}

static bool tool_read(void *ctx, const char *name, unsigned char **data, size_t *len) {
    const ToolDirs *d = ctx;
    if (strchr(name, '/') || strchr(name, ':')) {
        return false;
    }
    for (int i = 0; i < d->count; i++) {
        size_t size = strlen(d->dirs[i]) + 1 + strlen(name) + 1;
        char *path = xmalloc(size);
        snprintf(path, size, "%s/%s", d->dirs[i], name);
        bool ok = read_whole(path, data, len);
        free(path);
        if (ok) {
            return true;
        }
    }
    return false;
}

static bool write_whole(const char *path, const unsigned char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "NuTeX: cannot write %s: %s\n", path, strerror(errno));
        return false;
    }
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fprintf(stderr, "NuTeX: cannot write %s: %s\n", path, strerror(errno));
        fclose(f);
        return false;
    }
    if (fclose(f) != 0) {
        fprintf(stderr, "NuTeX: cannot write %s: %s\n", path, strerror(errno));
        return false;
    }
    return true;
}

/* NAME.DPIpk from the GF file NAME.DPIgf (nothing for another file). */
static bool write_pk(const char *out, const MfOutput *o) {
    size_t n = strlen(o->name);
    if (n < 3 || strcmp(o->name + n - 2, "gf") != 0) {
        return true;
    }
    uint8_t *pk = NULL;
    size_t pk_len = 0;
    char why[300];
    if (!gftopk_run(o->data, o->len, &pk, &pk_len, why, sizeof why)) {
        fprintf(stderr, "NuTeX: %s: %s\n", o->name, why);
        return false;
    }
    size_t size = strlen(out) + 1 + n + 1;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/%.*spk", out, (int)(n - 2), o->name);
    bool ok = write_whole(path, pk, pk_len);
    free(path);
    free(pk);
    return ok;
}

int mf_tool_main(int argc, char **argv) {
    MfJob job;
    memset(&job, 0, sizeof job);
    job.mem_top = 3000;
    job.date[0] = 12 * 60;
    job.date[1] = 4;
    job.date[2] = 7;
    job.date[3] = 1776;
    ToolDirs dirs;
    dirs.dirs = xcalloc((size_t)argc, sizeof *dirs.dirs);
    dirs.count = 0;
    const char *out = ".";
    bool pk = false;
    int i = 0;
    while (i < argc) {
        const char *a = argv[i];
        bool has_value = i + 1 < argc;
        if (!strcmp(a, "--")) {
            i++;
            break;
        }
        if (!strcmp(a, "--echo")) {
            job.echo = true;
        } else if (!strcmp(a, "--pk")) {
            pk = true;
        } else if (!strcmp(a, "--mem") && has_value) {
            i++;
            job.mem_top = (int32_t)strtol(argv[i], NULL, 10);
        } else if (!strcmp(a, "--date") && has_value) {
            i++;
            if (sscanf(argv[i], "%d,%d,%d,%d", &job.date[0], &job.date[1], &job.date[2], &job.date[3]) != 4) {
                fprintf(stderr, "NuTeX: --date wants MIN,DAY,MONTH,YEAR\n");
                free(dirs.dirs);
                return 2;
            }
        } else if (!strcmp(a, "--dir") && has_value) {
            i++;
            dirs.dirs[dirs.count] = argv[i];
            dirs.count++;
        } else if (!strcmp(a, "--out") && has_value) {
            i++;
            out = argv[i];
        } else {
            fprintf(stderr, "NuTeX: unknown option '%s' for 'nutex mf' (see 'nutex help mf')\n", a);
            free(dirs.dirs);
            return 2;
        }
        i++;
    }
    if (job.mem_top < 1000) {
        fprintf(stderr, "NuTeX: --mem wants at least 1000\n");
        free(dirs.dirs);
        return 2;
    }
    job.lines = (const char *const *)(argv + i);
    job.line_count = argc - i;
    job.read = tool_read;
    job.read_ctx = &dirs;
    MfRun run;
    mf_run(&job, &run);
    int status = run.history;
    if (run.terminal_len > 0 && fwrite(run.terminal, 1, run.terminal_len, stdout) != run.terminal_len) {
        fprintf(stderr, "NuTeX: cannot write the terminal output\n");
        status = 2;
    }
    for (int k = 0; k < run.file_count; k++) {
        size_t size = strlen(out) + 1 + strlen(run.files[k].name) + 1;
        char *path = xmalloc(size);
        snprintf(path, size, "%s/%s", out, run.files[k].name);
        if (!write_whole(path, run.files[k].data, run.files[k].len)) {
            status = 2;
        }
        free(path);
        if (pk && !write_pk(out, &run.files[k])) {
            status = 2;
        }
    }
    mf_run_free(&run);
    free(dirs.dirs);
    return status;
}
