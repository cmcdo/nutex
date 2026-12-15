/* METAFONT's system-dependent part (mf.h): files in memory for mf_web.c, which tools/web2c.py makes from engine/web/mf.web
 * and engine/web/mf-nutex.ch.
 *
 * Every file METAFONT opens is an MfFile: a text file being read is the bytes of the file with Pascal's file buffer over them
 * (eof, eoln, f^ and get); the terminal's input is the lines of the job, as if each had been typed; a file being written grows
 * in memory and becomes one of the run's outputs when it is closed (or when the run ends). The state lives in this file's
 * statics and in mf_web.c's, so a mutex serialises the runs. */
#include "mf.h"
#include "mf_sys.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MODE_TEXT_IN = 0, MODE_TEXT_OUT = 1, MODE_BYTE_OUT = 2, MODE_WORD_IN = 3, MODE_WORD_OUT = 4, MODE_TERM_IN = 5,
       MODE_TERM_OUT = 6 };

struct MfFile {
    struct MfFile *next;        /* every file of the run, to be released at its end */
    int32_t mode;
    bool open;
    char *name;
    unsigned char *data;
    size_t len;
    size_t cap;
    size_t pos;                 /* the file buffer: a byte of a text file, a word (8 bytes) of a base file */
    bool kept;                  /* written: already among the run's outputs */
};

jmp_buf mfsys_jmp;

static pthread_mutex_t mf_lock = PTHREAD_MUTEX_INITIALIZER;
static const MfJob *cur_job;
static MfRun *cur_run;
static struct MfFile *all_files;
static struct MfFile *terminal_out;

static struct MfFile *new_file(int32_t mode) {
    struct MfFile *f = xcalloc(1, sizeof *f);
    f->mode = mode;
    f->next = all_files;
    all_files = f;
    return f;
}

static void append_bytes(struct MfFile *f, const void *bytes, size_t n) {
    f->data = xgrow(f->data, &f->cap, f->len + n, 1, 256);
    memcpy(f->data + f->len, bytes, n);
    f->len += n;
}

/* A written file becomes an output of the run, replacing an earlier one of the same name. */
static void keep_output(struct MfFile *f) {
    if (f->kept) {
        return;
    }
    f->kept = true;
    for (int i = 0; i < cur_run->file_count; i++) {
        if (!strcmp(cur_run->files[i].name, f->name)) {
            free(cur_run->files[i].data);
            cur_run->files[i].data = f->data;
            cur_run->files[i].len = f->len;
            f->data = NULL;
            return;
        }
    }
    cur_run->files = xrealloc(cur_run->files, (size_t)(cur_run->file_count + 1) * sizeof *cur_run->files);
    MfOutput *o = &cur_run->files[cur_run->file_count];
    cur_run->file_count++;
    o->name = xmalloc(strlen(f->name) + 1);
    strcpy(o->name, f->name);
    o->data = f->data;
    o->len = f->len;
    f->data = NULL;
}

mffile mfsys_open(const unsigned char *name, int32_t len, int32_t mode) {
    struct MfFile *f = new_file(mode);
    f->name = xmalloc((size_t)len + 1);
    for (int32_t i = 0; i < len; i++) {
        f->name[i] = (char)name[i + 1];
    }
    f->name[len] = '\0';
    if (mode == MODE_TEXT_IN || mode == MODE_WORD_IN) {
        unsigned char *data = NULL;
        size_t n = 0;
        if (!cur_job->read || !cur_job->read(cur_job->read_ctx, f->name, &data, &n)) {
            return f;
        }
        f->data = data;
        f->len = n;
        f->cap = n;
        if (mode == MODE_WORD_IN && n % 8 != 0) {
            return f;
        }
    }
    f->open = true;
    return f;
}

bool mfsys_is_open(mffile f) {
    return f != NULL && f->open;
}

void mfsys_close(mffile f) {
    if (f == NULL || !f->open) {
        return;
    }
    if (f->mode == MODE_TEXT_OUT || f->mode == MODE_BYTE_OUT || f->mode == MODE_WORD_OUT) {
        keep_output(f);
    }
    f->open = false;
}

mffile mfsys_open_terminal(int32_t out) {
    if (out) {
        if (terminal_out == NULL) {
            terminal_out = new_file(MODE_TERM_OUT);
            terminal_out->open = true;
        }
        return terminal_out;
    }
    /* The lines typed, each ended by a newline, after a newline that stands for the end of the line before the first:
     * input_ln's first get passes it, as Pascal-H's `/I' switch arranged for the real terminal. */
    struct MfFile *f = new_file(MODE_TERM_IN);
    unsigned char nl = '\n';
    append_bytes(f, &nl, 1);
    for (int i = 0; i < cur_job->line_count; i++) {
        append_bytes(f, cur_job->lines[i], strlen(cur_job->lines[i]));
        append_bytes(f, &nl, 1);
    }
    f->open = true;
    return f;
}

/* TeX Live ends a line at a carriage return too (texmfmp.c, input_line); the trap test has only newlines. */
static bool at_line_end(const struct MfFile *f) {
    unsigned char c = f->data[f->pos];
    if (c == '\n') {
        return true;
    }
    if (c == '\r' && !mfsys_trap) {
        return true;
    }
    return false;
}

bool mfsys_eof(mffile f) {
    if (f->mode == MODE_WORD_IN) {
        return f->pos >= f->len / 8;
    }
    return f->pos >= f->len;
}

bool mfsys_eoln(mffile f) {
    if (mfsys_eof(f)) {
        return true;
    }
    return at_line_end(f);
}

int32_t mfsys_cur(mffile f) {
    if (mfsys_eoln(f)) {
        return ' ';
    }
    return f->data[f->pos];
}

void mfsys_get(mffile f) {
    if (mfsys_eof(f)) {
        return;
    }
    if (f->mode != MODE_WORD_IN && f->data[f->pos] == '\r' && !mfsys_trap && f->pos + 1 < f->len &&
        f->data[f->pos + 1] == '\n') {
        f->pos++;
    }
    f->pos++;
    if (f->mode == MODE_TERM_IN && cur_job->echo && f->pos < f->len && f->data[f->pos - 1] == '\n') {
        /* a new line is being typed: the terminal shows it */
        size_t end = f->pos;
        while (end < f->len && f->data[end] != '\n') {
            end++;
        }
        mfsys_open_terminal(1);
        append_bytes(terminal_out, f->data + f->pos, end - f->pos);
        unsigned char nl = '\n';
        append_bytes(terminal_out, &nl, 1);
    }
}

int32_t mfsys_read_int(mffile f) {
    /* only the debugging dialogue (debug_help) reads numbers, and nothing here starts it */
    (void)f;
    return -1;
}

static int32_t get32(const unsigned char *p) {
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (int32_t)v;
}

int32_t mfsys_word(mffile f, int32_t k) {
    if (mfsys_eof(f)) {
        return 0;
    }
    const unsigned char *w = f->data + f->pos * 8;
    int32_t a = get32(w);
    int32_t b = get32(w + 4);
    switch (k) {
    case 0:
        return a;
    case 1:
        return b;
    case 2:
        return a / 256;
    case 3:
        return a % 256;
    case 4:
        return b / 256;
    case 5:
        return b % 256;
    default:
        return 0;
    }
}

static void put32(struct MfFile *f, int32_t x) {
    uint32_t v = (uint32_t)x;
    unsigned char b[4] = {(unsigned char)(v & 0xFF), (unsigned char)((v >> 8) & 0xFF), (unsigned char)((v >> 16) & 0xFF),
                          (unsigned char)(v >> 24)};
    append_bytes(f, b, 4);
}

void mfsys_put_word(mffile f, int32_t a, int32_t b) {
    put32(f, a);
    put32(f, b);
}

void mfsys_put_byte(mffile f, int32_t b) {
    unsigned char c = (unsigned char)b;
    append_bytes(f, &c, 1);
}

void mfsys_jump(int32_t where) {
    longjmp(mfsys_jmp, where);
}

int32_t mfsys_date(int32_t which) {
    if (which < 0 || which > 3) {
        return 0;
    }
    return cur_job->date[which];
}

int32_t mfsys_pool_count(int32_t unused) {
    (void)unused;
    return mf_pool_count;
}

int32_t mfsys_pool_length(int32_t k) {
    return (int32_t)strlen(mf_pool_strings[k]);
}

int32_t mfsys_pool_char(int32_t k, int32_t j) {
    return (unsigned char)mf_pool_strings[k][j];
}

void mf_write_char(mffile f, unsigned char c) {
    append_bytes(f, &c, 1);
}

void mf_write_str(mffile f, const char *s) {
    append_bytes(f, s, strlen(s));
}

void mf_write_int(mffile f, int32_t n) {
    char buf[16];
    int k = snprintf(buf, sizeof buf, "%d", (int)n);
    append_bytes(f, buf, (size_t)k);
}

void mf_write_int_w(mffile f, int32_t n, int32_t width) {
    char buf[32];
    int k = snprintf(buf, sizeof buf, "%*d", (int)width, (int)n);
    append_bytes(f, buf, (size_t)k);
}

void mf_write_ln(mffile f) {
    unsigned char nl = '\n';
    append_bytes(f, &nl, 1);
}

int32_t mf_abs(int32_t x) {
    if (x < 0) {
        return -x;
    }
    return x;
}

void mf_run(const MfJob *job, MfRun *run) {
    memset(run, 0, sizeof *run);
    if (pthread_mutex_lock(&mf_lock) != 0) {
        fputs("NuTeX: METAFONT's lock failed\n", stderr);
        exit(2);
    }
    cur_job = job;
    cur_run = run;
    all_files = NULL;
    terminal_out = NULL;
    mf_reset_globals();
    mf_set_mem_top(job->mem_top);
    mf_set_mem_max(job->mem_top);
    mf_alloc_arrays();
    mf_program();
    run->history = mf_get_history();
    mf_free_arrays();
    while (all_files) {
        struct MfFile *f = all_files;
        all_files = f->next;
        if (f->open && (f->mode == MODE_TEXT_OUT || f->mode == MODE_BYTE_OUT || f->mode == MODE_WORD_OUT)) {
            keep_output(f);
        }
        if (f == terminal_out) {
            run->terminal = f->data;
            run->terminal_len = f->len;
            f->data = NULL;
        }
        free(f->data);
        free(f->name);
        free(f);
    }
    terminal_out = NULL;
    cur_job = NULL;
    cur_run = NULL;
    if (pthread_mutex_unlock(&mf_lock) != 0) {
        fputs("NuTeX: METAFONT's lock failed\n", stderr);
        exit(2);
    }
}

void mf_run_free(MfRun *run) {
    for (int i = 0; i < run->file_count; i++) {
        free(run->files[i].name);
        free(run->files[i].data);
    }
    free(run->files);
    free(run->terminal);
    memset(run, 0, sizeof *run);
}

const MfOutput *mf_run_output(const MfRun *run, const char *suffix) {
    size_t n = strlen(suffix);
    for (int i = 0; i < run->file_count; i++) {
        size_t m = strlen(run->files[i].name);
        if (m >= n && !strcmp(run->files[i].name + m - n, suffix)) {
            return &run->files[i];
        }
    }
    return NULL;
}
