/* The driver behind main.c: `nutex FILE` and `nutex --ini FILE [--log FILE]`.
 *
 * Runs in INITEX style with batch interaction, like the oracle invocation in the
 * roadmap (6.2), and writes a pdfTeX-shaped log. See docs/tex-core-roadmap.md. */
#define _POSIX_C_SOURCE 200809L
#include "core.h"
#include "record.h"
#include "tex.h"
#include "glyphs.h"
#include "pagefiles.h"
#include "stop.h"
#include "diag.h"
#include "buffers.h"
#include "dockind.h"
#include "texlive.h"

#include <stdlib.h>
#include <errno.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <string.h>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Options that main.c passes before tex_core_run (wiring only). */
static const char *g_fmt_path, *g_dump_path;
static bool g_watch;
static bool g_draft;
static bool g_shell_escape;

/* A long-running process saves its session (roadmap 5.44) once nothing has asked for a build for this long: a burst of edits is not
 * slowed by the writer's fork, nor by the copies of the pages it shares with the process. */
enum { SESSION_IDLE_MS = 300 };
/* While a repack's child writes, the input is looked at this often. */
enum { REPACK_POLL_MS = 2 };
/* The freeze pass (roadmap 5.85) begins once nothing has been asked for this long after a reply. A slice of the pass cannot stop
 * inside a span it composes (about 2 ms at 4,096 paragraphs), so a pass begun at once lands on a request sent right after the
 * reply: a burst of builds paid a slice each (the word edit of tools/bench/structural.py, 1.8 to 3.8 ms). */
enum { FREEZE_QUIET_MS = 50 };

/* Whether `fd` has input (or an error, said) within `wait_ms` (0: now), or a signal came (stop.h); false at once when fd is -1 and
 * no signal has come. */
static bool input_within(int fd, int wait_ms) {
    if (fd < 0) {
        return stop_signal() != 0;
    }
    struct pollfd p = {fd, POLLIN, 0};
    int ready = stop_poll(&p, wait_ms);
    if (ready == 0) {
        return false;
    }
    if (ready < 0 && errno == EINTR) {
        return true;                        /* (a signal: the caller looks again later, or ends) */
    }
    if (ready < 0) {
        fprintf(stderr, "NuTeX: polling for input: %s\n", strerror(errno));
    }
    return true;
}

/* Waits until `idle_since_ms` + `idle_ms` with no input on `fd` (roadmap 5.88): false as soon as input comes. Without an input to
 * watch (fd -1) the rest of the period is slept. */
static bool quiet_until(int fd, double idle_since_ms, int idle_ms) {
    for (;;) {
        double left_ms = idle_since_ms + (double)idle_ms - now_ms();
        if (left_ms <= 0.0) {
            return true;
        }
        int wait_ms = (int)left_ms + 1;
        if (fd < 0) {
            struct pollfd none = {-1, 0, 0};
            if (stop_poll(&none, wait_ms) < 0) {
                if (errno != EINTR) {
                    fprintf(stderr, "NuTeX: sleeping until the repack: %s\n", strerror(errno));
                    return false;
                }
                if (stop_signal() != 0) {
                    return false;           /* (a signal: the process ends) */
                }
            }
            continue;
        }
        if (input_within(fd, wait_ms)) {
            return false;
        }
    }
}

/* Saves the session in the background once `fd` (stdin of `nutex serve`, the change notifications of `nutex watch`, or -1: none) has had nothing
 * to read for SESSION_IDLE_MS; returns at once when it has, the next build saving later. */
static void session_store_when_idle(Rec *rec, int fd) {
    double idle_since_ms = now_ms();  /* (the last request was answered just now) */
    do {
        if (input_within(fd, 0)) {
            return;
        }
    } while (session_release_slice(rec));
    /* once nothing has been asked for FREEZE_QUIET_MS, the regions far from the author are frozen (roadmap 5.85), a slice at a time
     * while nothing is asked; then the state is put back compactly, if the process grew enough (roadmap 5.87) and nothing has been
     * asked for the repack's idle period (5.88): a child encodes it, and it is loaded once the child is done, unless input came first.
     * After a load the freeze pass runs again over the loaded state (its far pass and giving back), and session_repack_due then takes
     * the size the next one is measured against. */
    if (!quiet_until(fd, idle_since_ms, FREEZE_QUIET_MS)) {
        return;
    }
    for (;;) {
        for (;;) {
            bool more = session_freeze_slice(rec);
            if (!more) {
                break;
            }
            if (input_within(fd, 0)) {
                return;
            }
        }
        bool settling = session_repack_settling(rec);
        if (session_repack_due(rec)) {
            if (!quiet_until(fd, idle_since_ms, session_repack_idle_ms())) {
                return;
            }
            session_repack_begin(rec);
        }
        for (;;) {
            bool more = session_repack_slice(rec);
            if (!more) {
                break;
            }
            if (fd >= 0) {
                if (input_within(fd, REPACK_POLL_MS)) {
                    return;
                }
            } else {
                struct pollfd none = {-1, 0, 0};
                if (stop_poll(&none, REPACK_POLL_MS) < 0 && errno != EINTR) {
                    fprintf(stderr, "NuTeX: waiting for the repack writer: %s\n", strerror(errno));
                }
                if (stop_signal() != 0) {
                    return;                 /* (a signal: the process ends, and cancels the repack) */
                }
            }
        }
        if (settling || !session_repack_settling(rec)) {
            break;                          /* (nothing loaded, or the size after the load taken) */
        }
    }
    if (!session_store_pending(rec)) {
        return;
    }
    if (fd >= 0) {
        struct pollfd p = {fd, POLLIN, 0};
        int ready = 0;
        do {
            ready = stop_poll(&p, SESSION_IDLE_MS);
        } while (ready < 0 && errno == EINTR && stop_signal() == 0);
        if (stop_signal() != 0) {
            return;                         /* (a signal: the process ends, and saves the session as it does) */
        }
        if (ready < 0) {
            fprintf(stderr, "NuTeX: waiting for input: %s\n", strerror(errno));
        }
        if (ready > 0) {
            return;
        }
    }
    session_store(rec, SESSION_SAVE_CHILD);
}
static int g_session;
static int (*g_watch_open)(const char *);
static void (*g_watch_wait)(int);
void tex_core_options(const char *fmt, const char *dump, bool watch, bool draft, bool shell_escape, int session, int (*watch_open)(const char *),
                      void (*watch_wait)(int)) {
    g_fmt_path = fmt; g_dump_path = dump; g_watch = watch; g_draft = draft; g_watch_open = watch_open; g_watch_wait = watch_wait;
    g_shell_escape = shell_escape;
    g_session = session;
}

#define BUILD_ID "NuTeX " __DATE__ " " __TIME__


/* ---- census: unimplemented primitives met in a document, with use counts ---- */

typedef struct { char *name; long count; } CensusEntry;
static CensusEntry *census_entries;
static size_t census_count;

void census_note(TexState *s, const char *what) {
    (void)s;
    for (size_t i = 0; i < census_count; ++i)
        if (!strcmp(census_entries[i].name, what)) { ++census_entries[i].count; return; }
    census_entries = xrealloc(census_entries, (census_count + 1) * sizeof *census_entries);
    census_entries[census_count].name = xstrdup(what);
    census_entries[census_count++].count = 1;
}

/* One row of the primitive list: P, the name, done or missing, and the set (prims.c: 0 TeX, 1 e-TeX, 2 pdfTeX, 3 XeTeX). The soup
 * modes of tools/core_box_fuzz.py and tools/core_math_fuzz.py take their primitives from these rows. */
static void list_one(void *context, const char *name, bool implemented, int set) {
    (void)context;
    const char *status = "missing";
    if (implemented) {
        status = "done";
    }
    const char *set_name = NULL;
    switch (set) {
    case 0:
        set_name = "tex";
        break;
    case 1:
        set_name = "etex";
        break;
    case 2:
        set_name = "pdftex";
        break;
    case 3:
        set_name = "xetex";
        break;
    }
    if (!set_name) {
        fprintf(stderr, "NuTeX: the primitive \\%s has an unknown set %d\n", name, set);
        abort();
    }
    printf("P\t%s\t%s\t%s\n", name, status, set_name);
}

void census_report(TexState *s) {
    (void)s;
    prims_list(list_one, NULL);
    for (size_t i = 0; i < census_count; ++i) {
        printf("%ld\t%s\n", census_entries[i].count, census_entries[i].name);
        free(census_entries[i].name);
    }
    free(census_entries);
    census_entries = NULL;
    census_count = 0;
}

/* One run without recording: the census diagnostic mode, and the build with tracking compiled out. */
static int plain_run(const char *input, const char *log_path, bool etex, bool unicode, bool census, const char *jobname,
                     const char *output_dir, const char *pdf_path, const char *dump_path) {
    uint8_t *data;
    size_t length;
    if (!file_read_all(input, &data, &length)) { fprintf(stderr, "NuTeX: cannot read %s\n", input); return 2; }
    TexState *s = state_new(etex, unicode);
    s->census = census;
    /* (a format is made from the TeX tree alone: main.c refuses --shell-escape with --dump-format, and the LaTeX format is made without) */
    if (dump_path == NULL) {
        s->shell_escape = g_shell_escape;
    }
    if (dump_path) {
        s->fmt_path = xstrdup(dump_path);
        s->fmt_build_id = xmalloc(sizeof BUILD_ID);
        memcpy(s->fmt_build_id, BUILD_ID, sizeof BUILD_ID);
        s->tree_only = true;
        s->man_on = true;
    }
    s->max_print_line = env_width("max_print_line", 79);
    s->check_refs = getenv("NUTEX_CHECK_REFS") != NULL;
    s->error_line = env_width("error_line", 79);
    s->half_error_line = env_width("half_error_line", 50);
    if (jobname) {
        s->jobname = xstrdup(jobname);
    } else {
        const char *base = strrchr(input, '/');
        base = base ? base + 1 : input;
        const char *dot = strrchr(base, '.');
        size_t n = dot ? (size_t)(dot - base) : strlen(base);
        s->jobname = xmalloc(n + 1);
        memcpy(s->jobname, base, n);
        s->jobname[n] = 0;
    }
    if (output_dir) {
        s->output_dir = xstrdup(output_dir);
    }
    strbuf_append_text(&s->logbuf, "This is NuTeX (INITEX)\n");
    if (etex) strbuf_append_text(&s->logbuf, "entering extended mode\n");
    if (s->shell_escape) {
        strbuf_append_text(&s->logbuf, " \\write18 enabled.\n");          /* (pdfTeX's line for -shell-escape) */
    }
    strbuf_append_text(&s->logbuf, "**");
    strbuf_append_text(&s->logbuf, input);
    strbuf_append(&s->logbuf, '\n');

    if (!setjmp(s->jump)) {
        print_char(s, '(');
        ++s->open_parens;
        print_text_codes(s, (const uint8_t *)(input), strlen(input));
        mouth_open_file(s, input, data, length, data);
        {
            uint32_t every_job = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYJOB));
            if (every_job) begin_token_list(s, toklist_retain(toktab_get(s, every_job)), TT_EVERY_JOB);
        }
        main_control(s);
        final_cleanup(s);
        if (pdf_path) {
            ship_blank_page(s);
        }
    } else {
        /* a fatal error or unsupported feature: no ` )` for files still open, as in TeX */
        node_note_unwind(&s->nodes);
    }
    print_pages_written(s);
    int status = s->exit_status ? s->exit_status : (s->failed ? 1 : 0);
    FILE *log = log_path ? fopen(log_path, "w") : stdout;
    if (!log) {
        fprintf(stderr, "NuTeX: cannot write %s\n", log_path);
        state_free(s);
        return 2;
    }
    if (s->logbuf.length) fwrite(s->logbuf.data, 1, s->logbuf.length, log);
    if (log != stdout) fclose(log);
    files_flush(s);
    if (pdf_path && pdf_page_count(s) && !pdf_output_failed(s)) {
        if (!pdf_write_file(s, pdf_path, NULL)) { fprintf(stderr, "NuTeX: cannot write %s\n", pdf_path); status = 2; }
    }
    if (census) census_report(s);
    state_free(s);
    return status;
}

/* ---- the format: where it lives, whether it is still valid, how it is built (docs/tex-core-roadmap.md 5.8, 5.16) ---- */

/* The cache keeps at most this many formats of each kind (pdflatex, xelatex) and bytes of them, the least recently used going first;
 * one unused for FORMAT_MAX_AGE_S goes. A format is a few megabytes and is made again in a few seconds; the formats of one NuTeX
 * and tree are all a machine needs, and a few more serve builds of NuTeX switched between. */
enum { FORMAT_CACHE_FILES = 4 };
#define FORMAT_CACHE_BYTES ((uint64_t)256 << 20)
#define FORMAT_MAX_AGE_S (14L * 24 * 3600)


static void make_dirs(const char *dir) {
    char *copy = xstrdup(dir);
    for (char *p = copy + 1; *p; ++p)
        if (*p == '/') { *p = 0; mkdir(copy, 0777); *p = '/'; }
    mkdir(copy, 0777);
    free(copy);
}

/* tex_tree: the index of the TeX tree, when checking the manifest needed one (a name that must still be absent); the session
 * takes it, so that the 100,000 entries of a full tree are read once per run and not twice. */
typedef struct { uint8_t *data; size_t length, payload; TreeIndex *tex_tree; } FmtFile;

/* gcc and clang say in different ways that the address sanitizer is on */
#if defined(__SANITIZE_ADDRESS__)
#define NUTEX_FREE_AT_EXIT 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define NUTEX_FREE_AT_EXIT 1
#else
#define NUTEX_FREE_AT_EXIT 0
#endif
#else
#define NUTEX_FREE_AT_EXIT 0
#endif

static bool manifest_check(void *context, bool missing, const char *name, uint64_t hash, uint64_t size, int64_t mtime) {
    TreeIndex **idx = context;
    if (!missing) {
        /* the size and the modification time of a file that has not been touched are as they were: its content is not read again */
        struct stat st;
        if (size && stat(name, &st) == 0 && (uint64_t)st.st_size == size &&
            (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec == mtime) return true;
        uint8_t *data;
        size_t length;
        if (!file_read_all(name, &data, &length)) return false;
        bool same = fnv1a64(FNV1A64_START, data, length) == hash;
        free(data);
        return same;
    }
    /* a name that was looked for in vain must still be absent (an index that cannot be had: the format is made again, and says why) */
    size_t n = strlen(name);
    char *with_tex = xmalloc(n + 5);
    sprintf(with_tex, "%s.tex", name);
    char why[1024];
    TreeResult a = tree_probe(idx, "tex", name, why, sizeof why);
    TreeResult b = TREE_FAILED;
    if (a == TREE_ABSENT) {
        b = tree_probe(idx, "tex", with_tex, why, sizeof why);
    }
    free(with_tex);
    return a == TREE_ABSENT && b == TREE_ABSENT;
}

/* Reads a format file and checks that it was made by this build from files that have not changed since. */
static bool fmt_open(const char *path, FmtFile *out, bool validate) {
    uint8_t *data;
    size_t length;
    if (!file_map_readonly(path, &data, &length)) return false;
    char *build = NULL;
    const uint8_t *manifest;
    size_t mlen;
    size_t payload = fmt_read_header(data, length, &build, &manifest, &mlen);
    bool ok = payload != 0 && build && !strcmp(build, BUILD_ID);
    free(build);
    TreeIndex *idx = NULL;
    if (ok && validate) {
        ok = fmt_manifest_walk(manifest, mlen, manifest_check, &idx);
    }
    if (!ok) {
        tree_free(idx);
        file_unmap(data, length);
        return false;
    }
    out->data = data; out->length = length; out->payload = payload;
    out->tex_tree = idx;
    return true;
}

/* The LaTeX format of a document of each kind: pdflatex, or xelatex for a Unicode document (docs/tex-core-roadmap.md 5.92). */
static const char *format_name(bool unicode) {
    if (unicode) {
        return "xelatex";
    }
    return "pdflatex";
}

/* Builds the LaTeX format the way the distribution does: INITEX on pdflatex.ini (pdftexconfig.tex, then latex.ltx, which ends
 * in \dump), or for a Unicode document on xelatex.ini, reading the TeX tree only. */
static int format_build(const char *out_path, bool unicode) {
    char why[1024];
    if (!tree_prefetch_format(format_name(unicode), why, sizeof why)) {
        fprintf(stderr, "NuTeX: cannot build the %s format: %s\n", format_name(unicode), why);
        return 4;
    }
    TreeIndex *idx = NULL;
    char ini_name[32];
    snprintf(ini_name, sizeof ini_name, "%s.ini", format_name(unicode));
    char *ini = NULL;
    TreeResult found = tree_get(&idx, "tex", ini_name, &ini, why, sizeof why);
    tree_free(idx);
    switch (found) {
    case TREE_FOUND:
        break;
    case TREE_ABSENT:
        fprintf(stderr, "NuTeX: cannot find %s in the TeX tree %s\n", ini_name, tree_roots());
        return 2;
    case TREE_FAILED:
        fprintf(stderr, "NuTeX: cannot build the %s format: %s\n", format_name(unicode), why);
        return 4;
    }
    size_t n = strlen(out_path) + 32;
    char *tmp = xmalloc(n), *log = xmalloc(n);
    snprintf(tmp, n, "%s.%ld.tmp", out_path, (long)getpid());
    snprintf(log, n, "%s.log", out_path);
    /* The kernel writes a file while it is made (texsys.aux, to find out how the system names the current directory): the
     * cache directory is the output directory, so that nothing lands where the user is working. */
    char *cache = xstrdup(out_path);
    char *cache_slash = strrchr(cache, '/');
    const char *build_dir = NULL;
    if (cache_slash) {
        *cache_slash = 0;
        build_dir = cache;
    }
    int status = plain_run(ini, log, true, unicode, false, format_name(unicode), build_dir, NULL, tmp);
    if (build_dir) {
        size_t aux_size = strlen(build_dir) + sizeof "/texsys.aux";
        char *aux = xmalloc(aux_size);
        snprintf(aux, aux_size, "%s/texsys.aux", build_dir);
        unlink(aux);                        /* (absent when the kernel wrote none: nothing to remove) */
        free(aux);
    }
    free(cache);
    free(ini);
    struct stat st;
    if (stat(tmp, &st) != 0 || rename(tmp, out_path) != 0) {
        fprintf(stderr, "NuTeX: building the LaTeX format failed (status %d); the transcript is in %s\n", status, log);
        unlink(tmp);
        free(tmp); free(log);
        return 2;
    }
    unlink(log);
    tree_record_format(format_name(unicode));
    /* formats of other builds and trees pile up in the cache (a new build of NuTeX makes its own): a few are kept, the least recently
     * used going first */
    {
        char *dir = xstrdup(out_path);
        char *slash = strrchr(dir, '/');
        if (slash != NULL) {
            *slash = 0;
            char prefix[32];
            snprintf(prefix, sizeof prefix, "%s-", format_name(unicode));
            CacheBound bound;
            bound.prefix = prefix;
            bound.max_files = FORMAT_CACHE_FILES;
            bound.max_bytes = FORMAT_CACHE_BYTES;
            bound.max_age_s = FORMAT_MAX_AGE_S;
            cache_trim(dir, &bound, out_path);
        }
        free(dir);
    }
    free(tmp); free(log);
    return 0;
}

/* The format given with --fmt FILE. */
static bool format_given(FmtFile *out) {
    if (!fmt_open(g_fmt_path, out, false)) {
        fprintf(stderr, "NuTeX: %s is not a format made by this build\n", g_fmt_path);
        return false;
    }
    return true;
}

/* The LaTeX format of a document of the kind `unicode` from the cache (built first if it is missing or stale). */
static bool format_acquire(FmtFile *out, bool unicode) {
    char *dir = nutex_cache_dir();
    if (!dir) { fputs("NuTeX: no cache directory (set HOME or NUTEX_CACHE_DIR)\n", stderr); return false; }
    make_dirs(dir);
    const char *roots = tree_roots();
    char key[64];
    snprintf(key, sizeof key, "%016llx", (unsigned long long)fnv1a64(FNV1A64_START, (const uint8_t *)roots, strlen(roots)) ^ fnv1a64(FNV1A64_START, (const uint8_t *)BUILD_ID, sizeof BUILD_ID));
    char *path = xmalloc(strlen(dir) + 64);
    sprintf(path, "%s/%s-%s.fmt", dir, format_name(unicode), key);
    free(dir);
    bool ok = fmt_open(path, out, true);
    if (ok) {
        cache_touch(path);              /* (the least recently used formats go first: format_build) */
    }
    if (!ok) {
        if (format_build(path, unicode) != 0) { free(path); return false; }
        ok = fmt_open(path, out, false);
        if (!ok) fputs("NuTeX: the format just built cannot be read back\n", stderr);
    }
    free(path);
    return ok;
}

/* Prints the errors of the transcript the last build wrote (session_transcript_path: LOG, or LOG.failed for a build with an error in
 * `nutex serve` or `nutex watch`) on stderr: each block from its "! " line to the blank line that ends it, which is the message and the context
 * lines. Nothing when the transcript went to stdout (the errors are there) or was not written (an interrupted build). */
#define REPORTED_ERRORS_MAX 10
static void report_errors(const char *path) {
    if (!path) {
        return;
    }
    FILE *log = fopen(path, "r");
    if (!log) {
        fprintf(stderr, "NuTeX: the build failed and its transcript %s cannot be read: %s\n", path, strerror(errno));
        return;
    }
    char line[1024];
    int errors = 0;
    bool in_block = false;
    while (fgets(line, sizeof line, log)) {
        if (line[0] == '!') {
            errors += 1;
            in_block = errors <= REPORTED_ERRORS_MAX;
        } else if (line[0] == '\n') {
            if (in_block) {
                fputc('\n', stderr);
            }
            in_block = false;
        }
        if (in_block) {
            fputs(line, stderr);
        }
    }
    if (ferror(log)) {
        fprintf(stderr, "NuTeX: reading %s failed: %s\n", path, strerror(errno));
    }
    fclose(log);
    if (errors > REPORTED_ERRORS_MAX) {
        fprintf(stderr, "NuTeX: %d more errors not shown\n", errors - REPORTED_ERRORS_MAX);
    }
    fprintf(stderr, "NuTeX: the transcript is in %s\n", path);
}

/* A `view` request of `nutex serve` (docs/nutex.md, "The serve protocol"): "view FIRST LAST", "view FIRST LAST glyphs" or "view none".
 * The answer is one line: "view first=FIRST last=LAST" (with " glyphs" when asked), "view none", or "error view ..." (the pages
 * shown stay as they were). */
static void serve_view(const char *line) {
    char word[16];
    char extra[2];
    long first = 0;
    long last = 0;
    char error[128];
    int fields = sscanf(line, "view %ld %ld %15s %1s", &first, &last, word, extra);
    bool glyphs = false;
    bool range_ok = false;
    if (fields == 2) {
        range_ok = true;
    } else if (fields == 3 && strcmp(word, "glyphs") == 0) {
        range_ok = true;
        glyphs = true;
    }
    if (sscanf(line, "view %15s %1s", word, extra) == 1 && strcmp(word, "none") == 0) {
        if (!pdf_view_set(0, 0, false, error, sizeof error)) {
            printf("error view: %s\n", error);
        } else {
            printf("view none\n");
        }
    } else if (!range_ok) {
        printf("error view: expected \"view FIRST LAST\", \"view FIRST LAST glyphs\" or \"view none\"\n");
    } else if (first == 0 && last == 0) {
        printf("error view: the first page is 1\n");
    } else if (!pdf_view_set(first, last, glyphs, error, sizeof error)) {
        printf("error view: %s\n", error);
    } else if (glyphs) {
        printf("view first=%ld last=%ld glyphs\n", first, last);
    } else {
        printf("view first=%ld last=%ld\n", first, last);
    }
    if (fflush(stdout) != 0) {
        fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
    }
}

/* A `diagnostics` request of `nutex serve` (docs/nutex.md, "Diagnostics"): "diagnostics on" or "diagnostics off". The answer is the
 * line "diagnostics on" followed by the diagnostics block of the last build, or "diagnostics off", or "error diagnostics: ..." (the
 * setting stays as it was). */
static void serve_diagnostics(const char *line, bool *on, const char *transcript, int max_print_line) {
    if (strcmp(line, "diagnostics on\n") == 0) {
        *on = true;
        printf("diagnostics on\n");
        diag_send(stdout, transcript, max_print_line);
    } else if (strcmp(line, "diagnostics off\n") == 0) {
        *on = false;
        printf("diagnostics off\n");
    } else {
        printf("error diagnostics: expected \"diagnostics on\" or \"diagnostics off\"\n");
    }
    if (fflush(stdout) != 0) {
        fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
    }
}

/* Whether the build writes `name` (a buffered name: buffers.c refuses to buffer it). */
static bool serve_writes(void *context, const char *name) {
    return session_writes_file((const Rec *)context, name);
}

/* ---- the serve loop (docs/nutex.md, "The serve protocol"; lazy builds: "Lazy builds", roadmap 5.84) ---- */

/* The default quiet (ms) after which a paused build finishes in the background, and the largest a client may ask for. */
enum { LAZY_IDLE_DEFAULT_MS = 250, LAZY_IDLE_MAX_MS = 600000 };

typedef struct {
    Rec *rec;
    bool stats;
    bool diagnostics;               /* `diagnostics on` (docs/nutex.md, "Diagnostics") */
    int max_print_line;             /* the line width the engine wrote the transcript with (rec_build.c) */
    bool lazy;                      /* `lazy on`: a build pauses after the last page shown */
    long lazy_idle_ms;              /* the quiet after which a paused build goes on in the background */
    bool paused;                    /* the build in progress paused and waits: it has not gone on since */
    char pending[256];              /* a request the lazy hook read that the loop handles once the build has ended */
    bool has_pending;
    bool pending_eof;               /* the hook met the end of input: the server ends once the build has ended */
} Serve;

static void serve_flush(void) {
    if (fflush(stdout) != 0) {
        fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
    }
}

/* " pages=T" on the replies of a lazy client: the pages of the PDF the kept build made (roadmap 5.84). */
static void serve_pages_field(const Serve *c) {
    if (!c->lazy) {
        return;
    }
    printf(" pages=%ld", session_pages(c->rec));
}

/* The reply of a build that ended (the diagnostics block first, when they are on; one line of statistics after, with --stats). */
static void serve_reply(const Serve *c, int status, bool committed) {
    if (c->diagnostics) {
        diag_send(stdout, session_transcript_path(c->rec), c->max_print_line);
    }
    int committed_flag = 0;
    if (committed) {
        committed_flag = 1;
    }
    printf("build status=%d committed=%d", status, committed_flag);
    serve_pages_field(c);
    printf("\n");
    if (c->stats) {
        session_stats_json(c->rec, stdout);
    }
    serve_flush();
}

/* The reply of a paused build: the diagnostics of its transcript so far, then "build status=S committed=0 paused=N". */
static void serve_paused_reply(const Serve *c) {
    if (c->diagnostics) {
        const uint8_t *data = NULL;
        size_t length = 0;
        session_transcript_now(c->rec, &data, &length);
        long line = 0;
        const char *file = session_place_now(c->rec, &line);
        diag_send_partial(stdout, data, length, c->max_print_line, file, line);
    }
    printf("build status=%d committed=0 paused=%ld\n", session_status_now(c->rec), session_pages(c->rec));
    if (c->stats) {
        session_stats_json(c->rec, stdout);
    }
    serve_flush();
}

/* The reply of a paused build that a request discarded: it wrote nothing, and the client keeps its diagnostics. */
static void serve_discarded_reply(const Serve *c) {
    if (c->diagnostics) {
        printf("diags none\n");
    }
    printf("build status=130 committed=0");
    serve_pages_field(c);
    printf(" discarded=1\n");
    if (c->stats) {
        session_stats_json(c->rec, stdout);
    }
    serve_flush();
}

/* A `lazy` request: "lazy on", "lazy on IDLE" (ms) or "lazy off". The answer is "lazy on idle=IDLE", "lazy off" or "error lazy: ...". */
static void serve_lazy(Serve *c, const char *line) {
    char word[8];
    char extra[2];
    long idle = 0;
    int fields = sscanf(line, "lazy %7s %ld %1s", word, &idle, extra);
    if (fields == 1 && strcmp(word, "off") == 0 && strcmp(line, "lazy off\n") == 0) {
        c->lazy = false;
        printf("lazy off\n");
    } else if (fields == 1 && strcmp(line, "lazy on\n") == 0) {
        c->lazy = true;
        c->lazy_idle_ms = LAZY_IDLE_DEFAULT_MS;
        printf("lazy on idle=%ld\n", c->lazy_idle_ms);
    } else if (fields == 2 && strcmp(word, "on") == 0 && idle >= 0 && idle <= LAZY_IDLE_MAX_MS) {
        c->lazy = true;
        c->lazy_idle_ms = idle;
        printf("lazy on idle=%ld\n", c->lazy_idle_ms);
    } else {
        printf("error lazy: expected \"lazy on\", \"lazy on IDLE\" (0 to %d ms) or \"lazy off\"\n", (int)LAZY_IDLE_MAX_MS);
    }
    serve_flush();
}

/* Whether input is waiting on stdin now, or a signal has come (stop.h). */
static bool serve_input_now(void) {
    struct pollfd p = {STDIN_FILENO, POLLIN, 0};
    int ready = stop_poll(&p, 0);
    if (stop_signal() != 0) {
        return true;
    }
    if (ready < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "NuTeX: polling for input: %s\n", strerror(errno));
        }
        return false;
    }
    return ready > 0;
}

/* A paused build waits up to idle_ms for a request, giving back retired units meanwhile (5.76); true when one is waiting, or a
 * signal has come (stop.h). */
static bool serve_wait_input(Rec *rec, long idle_ms) {
    double t0 = now_ms();
    for (;;) {
        if (serve_input_now()) {
            return true;
        }
        if (now_ms() - t0 >= (double)idle_ms) {
            return false;
        }
        if (!session_release_slice(rec)) {
            break;
        }
    }
    double left = (double)idle_ms - (now_ms() - t0);
    if (left <= 0) {
        return serve_input_now();
    }
    struct pollfd p = {STDIN_FILENO, POLLIN, 0};
    int ready = 0;
    do {
        ready = stop_poll(&p, (int)left);
    } while (ready < 0 && errno == EINTR && stop_signal() == 0);
    if (stop_signal() != 0) {
        return true;
    }
    if (ready < 0) {
        fprintf(stderr, "NuTeX: waiting for input: %s\n", strerror(errno));
        return false;
    }
    return ready > 0;
}

/* The requests of the serve protocol (docs/nutex.md, "The serve protocol"), as both the serve loop and the lazy hook read them. A
 * request of several forms (sync, diagnostics, lazy, view) is recognised by its first word and its own parser answers a malformed one
 * with an error; build, quit, fonts and finish are lines of their own. */
typedef enum {
    REQ_BLANK,
    REQ_FONTS,
    REQ_SYNC,
    REQ_DIAGNOSTICS,
    REQ_LAZY,
    REQ_FINISH,
    REQ_VIEW,
    REQ_QUIT,
    REQ_BUILD,
    REQ_BUFFER,                     /* put, edit, drop: the client's buffers (buffers.c) */
    REQ_UNKNOWN,
} ServeRequest;

static ServeRequest serve_request_of(const char *line) {
    if (strcmp(line, "\n") == 0) {
        return REQ_BLANK;
    }
    if (strcmp(line, "fonts\n") == 0) {
        return REQ_FONTS;
    }
    if (strncmp(line, "sync", 4) == 0 && (line[4] == ' ' || line[4] == '\n')) {
        return REQ_SYNC;
    }
    if (strncmp(line, "diagnostics", 11) == 0) {
        return REQ_DIAGNOSTICS;
    }
    if (strncmp(line, "lazy", 4) == 0) {
        return REQ_LAZY;
    }
    if (strcmp(line, "finish\n") == 0) {
        return REQ_FINISH;
    }
    if (strncmp(line, "view", 4) == 0) {
        return REQ_VIEW;
    }
    if (strcmp(line, "quit\n") == 0) {
        return REQ_QUIT;
    }
    if (strcmp(line, "build\n") == 0) {
        return REQ_BUILD;
    }
    if (buffer_request_is(line)) {
        return REQ_BUFFER;
    }
    return REQ_UNKNOWN;
}

static void serve_keep_pending(Serve *c, const char *line) {
    size_t n = strlen(line);
    if (n >= sizeof c->pending) {
        n = sizeof c->pending - 1;
    }
    memcpy(c->pending, line, n);
    c->pending[n] = 0;
    c->has_pending = true;
}

/* The lazy hook (record.h): the build paused (`reached`), or input is waiting while it finishes. Answers the requests that leave the
 * build alone; a request that changes what is built (build, put, edit, drop) discards it and is handled once it has ended; quit and
 * the end of input let it finish first. A paused build goes on in the background after c->lazy_idle_ms without a request. A signal
 * (stop.h) discards the build: the process ends. */
static LazyAction serve_lazy_hook(void *context, bool reached) {
    Serve *c = context;
    if (stop_signal() != 0) {
        c->paused = false;
        return LAZY_DISCARD;
    }
    if (reached) {
        c->paused = true;
        serve_paused_reply(c);
    }
    for (;;) {
        if (c->paused) {
            if (!serve_wait_input(c->rec, c->lazy_idle_ms)) {
                c->paused = false;              /* (quiet: the rest of the build is made now) */
                return LAZY_GO_ON;
            }
        } else if (!serve_input_now()) {
            return LAZY_GO_ON;
        }
        if (stop_signal() != 0) {
            c->paused = false;
            return LAZY_DISCARD;
        }
        char line[256];
        if (fgets(line, sizeof line, stdin) == NULL) {
            c->pending_eof = true;
            c->paused = false;
            return LAZY_GO_ON;
        }
        switch (serve_request_of(line)) {
        case REQ_BLANK:
            break;
        case REQ_FONTS:
            glyphs_fonts_again();
            break;
        case REQ_SYNC:
            session_sync_request(c->rec, line, true);        /* (the pages so far, then the PDF on disk's: roadmap 5.90) */
            serve_flush();
            break;
        case REQ_DIAGNOSTICS:
            if (strcmp(line, "diagnostics on\n") == 0) {
                c->diagnostics = true;
                printf("diagnostics on\n");
                const uint8_t *data = NULL;
                size_t length = 0;
                session_transcript_now(c->rec, &data, &length);
                long at_line = 0;
                const char *file = session_place_now(c->rec, &at_line);
                diag_send_partial(stdout, data, length, c->max_print_line, file, at_line);
            } else if (strcmp(line, "diagnostics off\n") == 0) {
                c->diagnostics = false;
                printf("diagnostics off\n");
            } else {
                printf("error diagnostics: expected \"diagnostics on\" or \"diagnostics off\"\n");
            }
            serve_flush();
            break;
        case REQ_LAZY:
            serve_lazy(c, line);
            if (!c->lazy) {
                c->paused = false;              /* (lazy off: the build is finished now) */
                session_lazy_target(c->rec, 0);
                return LAZY_GO_ON;
            }
            break;
        case REQ_FINISH:
            c->paused = false;
            session_lazy_target(c->rec, 0);
            return LAZY_GO_ON;
        case REQ_VIEW: {
            serve_view(line);
            session_view_sync(c->rec);
            serve_flush();
            long last = pdf_view_last();
            if (c->paused && last > session_pages(c->rec)) {
                c->paused = false;              /* (the build goes on to the last page shown, and pauses there again) */
                session_lazy_target(c->rec, last);
                return LAZY_GO_ON;
            }
            break;
        }
        case REQ_QUIT:
            serve_keep_pending(c, line);
            c->paused = false;
            session_lazy_target(c->rec, 0);
            return LAZY_GO_ON;
        case REQ_BUILD:
        case REQ_BUFFER:
            serve_keep_pending(c, line);
            c->paused = false;
            return LAZY_DISCARD;
        case REQ_UNKNOWN:
            printf("error unknown command\n");
            serve_flush();
            if (c->paused) {
                serve_paused_reply(c);
            }
            break;
        }
    }
}

/* The next request: the one the lazy hook kept, or the next line of stdin. False at the end of input, or once a signal has come
 * (stop.h): the wait for a line is a poll the signal wakes (stdin is unbuffered, so the poll sees what fgets would read). */
static bool serve_next_line(Serve *c, char *line, size_t cap) {
    if (stop_signal() != 0) {
        return false;
    }
    if (c->has_pending) {
        c->has_pending = false;
        snprintf(line, cap, "%s", c->pending);
        return true;
    }
    if (c->pending_eof) {
        return false;
    }
    struct pollfd p = {STDIN_FILENO, POLLIN, 0};
    for (;;) {
        int ready = stop_poll(&p, -1);
        if (stop_signal() != 0) {
            return false;
        }
        if (ready > 0) {
            break;
        }
        if (ready < 0 && errno != EINTR) {
            fprintf(stderr, "NuTeX: waiting for a request: %s\n", strerror(errno));
            break;                          /* (fgets reads, and says the end of input or an error) */
        }
    }
    return fgets(line, (int)cap, stdin) != NULL;
}

/* A process that lives on (`nutex serve`, `nutex watch`) gives large blocks back as they are freed (roadmap 5.88): every block of MMAP_BLOCK_BYTES
 * or more is a mapping of its own, unmapped when freed. glibc otherwise raises that limit to the largest mapped block freed so far
 * (up to 32 MB), and from then on its large blocks come from the heap, where they stay resident wherever something small lives on
 * beside them (at 2,586 pages, the threshold alone took a repacked server from 112 to 83 MiB against a reload's 75). */
enum { MMAP_BLOCK_BYTES = 128 * 1024 };

static void long_running_malloc(void) {
#ifdef __GLIBC__
    if (mallopt(M_MMAP_THRESHOLD, MMAP_BLOCK_BYTES) != 1) {
        fputs("NuTeX: malloc's mapping threshold could not be set; large blocks may stay resident after they are freed\n", stderr);
    }
#endif
}

/* A Unicode kind found at run time (an 8-bit build opened a package file of dockind.c's table, session_wants_unicode), and what it
 * depends on (doc_kind_fingerprint): while that is unchanged the document stays a Unicode document although the preamble's scan
 * says 8-bit. When it changes, the next build starts from the scan's kind again, and is made Unicode again if it opens such a file.
 * Process state: one document per process. */
static bool g_found_unicode;
static uint64_t g_found_fingerprint;

/* `nutex serve`: a build is about to wait for packages of TeX Live to be downloaded. The client is told before the build's reply, on a line
 * of its own: "fetch bytes=N packages=NAME NAME ..." (the stderr of every run says it too). */
static void serve_fetch_progress(void *context, const char *packages, uint64_t bytes) {
    (void)context;
    printf("fetch bytes=%llu packages=%s\n", (unsigned long long)bytes, packages);
    if (fflush(stdout) != 0) {
        fprintf(stderr, "NuTeX: writing to stdout: %s\n", strerror(errno));
    }
}

/* Replaces the session by a new one of the kind `unicode`, started from that kind's format. False when the format cannot be had. */
static bool session_switch(Rec **rec, CoreConfig *config, FmtFile *fmt, bool ini, bool unicode) {
    FmtFile next = {0};
    if (!ini && !format_acquire(&next, unicode)) {
        return false;
    }
    session_repack_cancel(*rec);
    session_store_wait(*rec);
    char **written = NULL;
    size_t nwritten = 0;
    session_take_written(*rec, &written, &nwritten);
    session_free(*rec);
    file_unmap(fmt->data, fmt->length);
    *fmt = next;
    config->unicode = unicode;
    config->fmt_data = next.data;
    config->fmt_len = next.length;
    config->fmt_payload = next.payload;
    config->tex_tree = next.tex_tree;
    *rec = session_new(config);
    session_restore(*rec);
    session_add_written(*rec, written, nwritten);
    return true;
}

/* Before a build of `nutex serve` or `nutex watch` after the first: when the document's kind (dockind.h) is not the session's any more (an edit
 * added or removed a package that needs a Unicode engine, or changed the magic comment), the session is replaced by a new one of the
 * other kind, started from that kind's format as at the start of the process, so the build is cold and the ones after it are warm.
 * A format given with --fmt fixes the kind. False when the other kind's format cannot be had (said on stderr): the session stays as
 * it was and the build is not made. A Unicode kind found at run time is kept while its fingerprint is (g_found_unicode). */
static bool session_follow_kind(Rec **rec, CoreConfig *config, FmtFile *fmt, bool ini) {
    if (!ini && g_fmt_path != NULL) {
        return true;
    }
    bool forced = false;
    bool unicode = doc_kind_unicode(config->input, !ini, &forced);
    bool from_files = !ini && !forced;
    if (!unicode && from_files && g_found_unicode) {
        if (doc_kind_fingerprint(config->input) == g_found_fingerprint) {
            unicode = true;
        } else {
            g_found_unicode = false;
        }
    }
    if (unicode == config->unicode && from_files == config->kind_from_files) {
        return true;
    }
    config->kind_from_files = from_files;
    return session_switch(rec, config, fmt, ini, unicode);
}

/* A build, made again as a Unicode document when the 8-bit build gave way (session_wants_unicode): the abandoned build wrote nothing,
 * so the last good PDF stays until the Unicode build writes its own. `sv`: the server whose hook and session follow the new one. */
static int build_following_files(int (*build)(Rec *, bool *), Rec **rec, CoreConfig *config, FmtFile *fmt, bool ini, Serve *sv,
                                 bool *committed) {
    int status = build(*rec, committed);
    if (!session_wants_unicode(*rec)) {
        return status;
    }
    g_found_unicode = true;
    g_found_fingerprint = doc_kind_fingerprint(config->input);
    if (!session_switch(rec, config, fmt, ini, true)) {
        *committed = false;
        return 2;
    }
    if (sv != NULL) {
        sv->rec = *rec;
        session_lazy_hook(*rec, serve_lazy_hook, sv);
    }
    return build(*rec, committed);
}

/* `nutex build --ini FILE`: one build. With `serve` (`nutex serve --ini`), the process stays alive and builds
 * again whenever stdin says "build" (tools/core_fuzz.py drives it this way). Without --ini the
 * build starts from the LaTeX format. main.c has checked how the options combine (--census and --dump-format only with --ini
 * in `nutex build`, ...). */
int tex_core_run(const char *input, const char *log_path, bool ini, bool etex, bool census,
                 const char *jobname, const char *output_dir, bool serve, bool stats, const char *pdf_path) {
    char tree_why[1024];
    if (!tree_prepare(tree_why, sizeof tree_why)) {
        fprintf(stderr, "NuTeX: %s\n", tree_why);
        return 4;
    }
    if (serve) {
        texlive_set_progress(serve_fetch_progress, NULL);
    }
    /* the kind of the document (dockind.h) decides the format and the engine: a Unicode document or an 8-bit one */
    FmtFile fmt = {0};
    bool unicode = false;
    bool forced = false;
    if (!ini) {
        if (g_fmt_path) {
            if (!format_given(&fmt)) return 2;
            unicode = fmt_unicode(fmt.data, fmt.length, fmt.payload);
        } else {
            unicode = doc_kind_unicode(input, true, &forced);
            if (!format_acquire(&fmt, unicode)) return 2;
        }
        etex = true;
    } else {
        unicode = doc_kind_unicode(input, false, &forced);
        if (g_dump_path) {
            return plain_run(input, log_path, true, unicode, false, jobname, output_dir, NULL, g_dump_path);
        }
    }
#ifdef NUTEX_NO_TRACKING
    if (serve || stats) { fputs("NuTeX: built without tracking (NUTEX_NO_TRACKING)\n", stderr); return 2; }
    return plain_run(input, log_path, etex, unicode, census, jobname, output_dir, pdf_path, NULL);
#else
    if (census) {
        return plain_run(input, log_path, etex, unicode, census, jobname, output_dir, pdf_path, NULL);
    }
    /* One path for every kind of run (docs/tex-core-roadmap.md 5.21). A document run settles its .aux in process (passes); an INITEX
     * test (--ini) is one build. Only `nutex serve` and `nutex watch` are long-running: their builds can be interrupted. A build with an
     * error leaves every file of the last good build alone in every kind of run (rec_build.c, build_failed). */
    /* Saved sessions (docs/tex-core-roadmap.md 5.44): on for a document, off for an INITEX test unless asked for; --no-session or
     * NUTEX_SESSION=0 turns them off, --session on. They live in the cache directory with the formats. */
    bool want_session = !ini;
    const char *session_env = getenv("NUTEX_SESSION");
    if (session_env != NULL && strcmp(session_env, "0") == 0) {
        want_session = false;
    }
    if (g_session == 0) {
        want_session = false;
    } else if (g_session == 1) {
        want_session = true;
    }
    char *session_dir = NULL;
    if (want_session) {
        session_dir = nutex_cache_dir();
        if (session_dir == NULL) {
            fputs("NuTeX: no cache directory for the session (set HOME or NUTEX_CACHE_DIR); it is not saved\n", stderr);
        } else {
            make_dirs(session_dir);
        }
    }
    if (serve || g_watch) {
        long_running_malloc();
        stop_install();                     /* (SIGTERM, SIGHUP, SIGINT, SIGPIPE: the process ends as at `quit`, stop.c) */
    }
    CoreConfig config = {input, log_path, jobname, output_dir, etex, stats, unicode, !ini && g_fmt_path == NULL && !forced, serve || g_watch, pdf_path,
                         fmt.data, fmt.length, fmt.payload, g_draft, g_shell_escape, fmt.tex_tree, BUILD_ID, session_dir};
    Rec *rec = session_new(&config);
    session_restore(rec);
    session_outputs_adopt(rec);
    /* the page files a server of this document left when it was killed or crashed are removed before the first build, in every
     * kind of run; a server records those it writes from here on, and removes them when it ends (pagefiles.c) */
    char *pages_list = session_pages_list_path(rec);
    pagefiles_start(session_dir, pages_list, pdf_path, serve);
    free(pages_list);
    bool committed;
    int (*build)(Rec *, bool *) = session_build_settled;
    if (ini) {
        build = session_build;
    }
    if (serve) {
        pdf_view_open(pdf_path);        /* (before the first build: the view keeps what it writes on disk) */
    }
    int status = build_following_files(build, &rec, &config, &fmt, ini, NULL, &committed);
    if (g_watch && !serve) {
        int fd = g_watch_open ? g_watch_open(input) : -1;
        for (;;) {
            if (stop_signal() != 0) {
                break;                      /* (a signal: an interrupted build wrote nothing, and its errors are not said) */
            }
            if (status != 0) {
                report_errors(session_transcript_path(rec));
            }
            fprintf(stderr, "NuTeX: build status=%d committed=%d; watching %s\n", status, committed ? 1 : 0, input);
            if (stats) session_stats_json(rec, stderr);
            if (session_freeze_eager(rec)) {
                session_freeze_all(rec);
            }
            if (session_repack_eager()) {
                session_repack_now(rec);
            }
            session_store_when_idle(rec, fd);
            if (g_watch_wait) g_watch_wait(fd);
            if (stop_signal() != 0) {
                break;
            }
            if (!session_follow_kind(&rec, &config, &fmt, ini)) {
                status = 2;
                committed = false;
                continue;
            }
            status = build_following_files(build, &rec, &config, &fmt, ini, NULL, &committed);
        }
    }
    if (!serve) {
        /* the statistics before the detached writer starts: it shares stderr when NUTEX_SESSION_DEBUG is set, and its messages
         * must not land inside the statistics line */
        session_store_prepare(rec);
        if (stats && stop_signal() == 0) {
            session_stats_json(rec, stderr);
        }
        session_store(rec, SESSION_SAVE_DETACHED);
        if (stop_signal() != 0) {
            status = 128 + stop_signal();   /* (`nutex watch` ended by a signal: stop.h) */
        } else if (status != 0) {
            report_errors(session_transcript_path(rec));
        }
        /* The run is over and its files are written. Freeing the session of a 56-page document takes 6 ms, 8% of the run, which
         * the end of the process does at no cost; under the address sanitizer (the one build where it matters that every
         * allocation is given back and the teardown itself is exercised) everything is freed as before. */
#if NUTEX_FREE_AT_EXIT
        session_free(rec);
        file_unmap(fmt.data, fmt.length);
        free(session_dir);
#endif
        return status;
    }
    char line[256];
    if (setvbuf(stdin, NULL, _IONBF, 0) != 0) {
        fputs("NuTeX: cannot disable buffering on command input\n", stderr);
        status = 2;
        goto done;
    }
    Serve sv = {0};
    sv.rec = rec;
    sv.stats = stats;
    sv.max_print_line = env_width("max_print_line", 79);
    sv.lazy_idle_ms = LAZY_IDLE_DEFAULT_MS;
    session_lazy_hook(rec, serve_lazy_hook, &sv);
    bool reply = true;
    for (;;) {
        if (stop_signal() != 0) {
            goto done;                      /* (a signal: no reply; an interrupted build wrote nothing) */
        }
        if (reply) {
            serve_reply(&sv, status, committed);
        }
        if (session_freeze_eager(rec)) {
            session_freeze_all(rec);        /* (NUTEX_FREEZE_EAGER: the whole freeze pass before the next request, roadmap 5.85) */
        }
        if (session_repack_eager()) {
            session_repack_now(rec);        /* (NUTEX_REPACK_EAGER: a repack before the next request, roadmap 5.87) */
        }
        reply = true;
        /* requests that are not builds are answered here, without a build or its reply; finish (no build is paused) and an unknown
         * request are answered with the reply of the last build again */
        bool build_now = false;
        bool reply_again = false;
        while (!build_now && !reply_again) {
            if (!sv.has_pending && !sv.pending_eof) {
                session_store_when_idle(rec, STDIN_FILENO);
            }
            if (!serve_next_line(&sv, line, sizeof line)) {
                goto done;
            }
            switch (serve_request_of(line)) {
            case REQ_BLANK:
                break;
            case REQ_FONTS:
                glyphs_fonts_again();       /* (the glyph pages' fonts, announced again: roadmap 5.75) */
                break;
            case REQ_SYNC:
                session_sync_request(rec, line, false);     /* (cursor sync: roadmap 5.90) */
                serve_flush();
                break;
            case REQ_DIAGNOSTICS:
                serve_diagnostics(line, &sv.diagnostics, session_transcript_path(rec), sv.max_print_line);
                break;
            case REQ_LAZY:
                serve_lazy(&sv, line);
                break;
            case REQ_FINISH:
                reply_again = true;
                break;
            case REQ_VIEW:
                serve_view(line);
                break;
            case REQ_QUIT:
                goto done;
            case REQ_BUILD:
                build_now = true;
                break;
            case REQ_BUFFER:
                if (!buffer_request(line, stdin, stdout, serve_writes, rec)) {
                    goto done;
                }
                break;
            case REQ_UNKNOWN:
                printf("error unknown command\n");
                serve_flush();
                reply_again = true;
                break;
            }
        }
        if (reply_again) {
            continue;
        }
        if (!session_follow_kind(&rec, &config, &fmt, ini)) {
            status = 2;
            committed = false;
            continue;
        }
        sv.rec = rec;
        session_lazy_hook(rec, serve_lazy_hook, &sv);
        pdf_view_build_begin();
        long target = 0;
        if (sv.lazy) {
            target = pdf_view_last();       /* (no page shown: the build is made whole, roadmap 5.84) */
        }
        session_lazy_target(rec, target);
        sv.paused = false;
        status = build_following_files(build, &rec, &config, &fmt, ini, &sv, &committed);
        session_lazy_target(rec, 0);
        if (stop_signal() != 0) {
            goto done;
        }
        bool discarded = session_lazy_discarded(rec);
        pdf_view_build_end(pdf_path, discarded);
        if (discarded) {
            serve_discarded_reply(&sv);
            reply = false;
        }
    }
done:
    session_repack_cancel(rec);
    pdf_view_close();
    pagefiles_end();
    buffers_free();
    session_store_wait(rec);
    session_store(rec, SESSION_SAVE_DETACHED);  /* (a session the idle wait did not save yet: nothing when there is none) */
    session_free(rec);
    file_unmap(fmt.data, fmt.length);
    free(session_dir);
    if (stop_signal() != 0) {
        return 128 + stop_signal();         /* (ended by a signal, stop.h: as a shell reports a process killed by it) */
    }
    return 0;
#endif
}
