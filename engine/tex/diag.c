/* The diagnostics of a build for a `nutex serve` client (docs/nutex.md "Diagnostics"; docs/tex-core-roadmap.md 5.81).
 *
 * They are read from the transcript the build wrote, after the build: what the engine printed there is what it reports, so a
 * warm build, whose transcript is byte for byte a cold build's (a replayed piece lays out again what it printed, record.c), reports
 * exactly what a cold build reports, in the same order, and a build of several passes reports its last pass, as its log does.
 * Nothing in the engine knows about them.
 *
 * The engine breaks a line of the log after max_print_line characters (print.c, out_char). A line of exactly that length is
 * therefore joined to the next one, unless the next begins a diagnostic: that one began on a line of its own (print_nl after a full
 * line prints no line end). The lines of an error are not joined: its context lines are at most error_line long and one of exactly
 * that length is followed by the next context line. Then, line by line:
 *
 *   "! ", "!pdfTeX error"
 *                       an error (print_err, or pdfTeX's own fatal error): its line is that of the "l.N" context line that follows (searched up to the next
 *                       "!" line, at most DIAG_CONTEXT_LINES lines on), its message the lines from the "!" line through the line
 *                       after "l.N" (the second half of the context). The block runs to the empty line that ends the error's
 *                       help (TeX's error() ends with two print_ln). "! OK.", which ends what \show and its kin print, is not
 *                       one.
 *   "Overfull \", "Underfull \"
 *                       a bad box: "at lines A--B" or "at line N" in the line give its lines; the box display after it runs to
 *                       the empty line end_diagnostic(true) prints.
 *   "LaTeX Warning: ", "LaTeX NAME Warning: ", "Package NAME Warning: ", "Class NAME Warning: "
 *                       a warning of LaTeX's \GenericWarning, with its continuation lines (those that begin with a space or with
 *                       "(NAME)"); its line is the last "on input line N" in it.
 *   "Missing character: ", "pdfTeX warning"
 *                       a warning of the engine's, on one line, with no line number.
 *
 * Every other line is scanned for the parentheses of the files the engine reads: start_input prints "(" and the name it found, and
 * the end of the file prints ")". A "(" followed by the name of a regular file is a file; any other "(" is text, which is taken to
 * be closed on its own line and is forgotten at the line's end. A diagnostic names the innermost file open where it begins. The
 * lines of errors, bad boxes and warnings are not scanned: they show source text and boxes, whose parentheses need not balance. */
#define _POSIX_C_SOURCE 200809L
#include "diag.h"
#include "xalloc.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>

enum {
    DIAG_TRANSCRIPT_MAX = 64 * 1024 * 1024,     /* a longer transcript is not read (said on stderr; "diags none") */
    DIAG_SEND_MAX = 1000,                       /* diagnostics sent for one build; the rest are counted in "more=" */
    DIAG_TEXT_MAX = 1024,                       /* bytes of a message, or of a file's name, before encoding */
    DIAG_STACK_MAX = 256,                       /* parentheses kept open (the engine opens at most a few dozen files) */
    DIAG_CONTEXT_LINES = 64,                    /* lines after an error's "!" line searched for its "l.N" */
    DIAG_WARNING_LINES = 32,                    /* lines of one warning, its first included */
    DIAG_NAME_MAX = 64                          /* bytes of the NAME of "Package NAME Warning: " */
};

typedef struct {
    const char *p;
    size_t n;
} Span;

typedef struct {
    char *name;                     /* a file's name (allocated); NULL: text in parentheses */
} Paren;

typedef struct {
    FILE *out;
    Span *lines;
    size_t count;
    Paren stack[DIAG_STACK_MAX];
    size_t depth;
    size_t overflow;                /* parentheses opened on this line beyond the stack (text: forgotten at the line's end) */
    long sent;
    long more;
    int width;                      /* max_print_line */
    char *join;                     /* a line joined from several (logical) */
    size_t join_cap;
    char text[DIAG_TEXT_MAX];       /* the message being made */
    size_t text_n;
    bool text_full;
} Diag;

static bool starts(Span s, const char *prefix) {
    size_t n = strlen(prefix);
    if (s.n < n) {
        return false;
    }
    return memcmp(s.p, prefix, n) == 0;
}

/* The first position of `needle` in s at or after `from`; false when there is none. */
static bool find(Span s, size_t from, const char *needle, size_t *at) {
    size_t n = strlen(needle);
    if (n > s.n) {
        return false;
    }
    for (size_t k = from; k + n <= s.n; ++k) {
        if (memcmp(s.p + k, needle, n) == 0) {
            *at = k;
            return true;
        }
    }
    return false;
}

/* The decimal number at s.p[k] (at most 9 digits); false when there is no digit there. */
static bool number_at(Span s, size_t k, long *value, size_t *end) {
    long v = 0;
    size_t j = k;
    while (j < s.n && s.p[j] >= '0' && s.p[j] <= '9') {
        if (j - k == 9) {
            return false;
        }
        v = v * 10 + (s.p[j] - '0');
        ++j;
    }
    if (j == k) {
        return false;
    }
    *value = v;
    *end = j;
    return true;
}

/* ---- the message ---- */

static void text_reset(Diag *d) {
    d->text_n = 0;
    d->text_full = false;
}

/* Adds a line to the message (after a line end when it is not the first). A message that would grow beyond DIAG_TEXT_MAX is cut
 * there, before a UTF-8 sequence the cut would split, and takes nothing more. */
static void text_line(Diag *d, Span s) {
    if (d->text_full) {
        return;
    }
    if (d->text_n > 0) {
        if (d->text_n == DIAG_TEXT_MAX) {
            d->text_full = true;
            return;
        }
        d->text[d->text_n] = '\n';
        d->text_n += 1;
    }
    size_t room = DIAG_TEXT_MAX - d->text_n;
    size_t take = s.n;
    if (take > room) {
        take = room;
        d->text_full = true;
    }
    memcpy(d->text + d->text_n, s.p, take);
    d->text_n += take;
    if (!d->text_full || d->text_n == 0) {
        return;
    }
    size_t lead = d->text_n - 1;
    while (lead > 0 && ((uint8_t)d->text[lead] & 0xC0) == 0x80) {
        lead -= 1;
    }
    uint8_t b = (uint8_t)d->text[lead];
    size_t length = 1;
    if ((b & 0xE0) == 0xC0) {
        length = 2;
    } else if ((b & 0xF0) == 0xE0) {
        length = 3;
    } else if ((b & 0xF8) == 0xF0) {
        length = 4;
    }
    if (lead + length > d->text_n) {
        d->text_n = lead;
    }
}

/* Writes bytes as a field: '%', the bytes up to the space and DEL as %XX (two upper-case hexadecimal digits), every other byte
 * as it is. */
static void put_field(FILE *out, const char *p, size_t n) {
    static const char hex[] = "0123456789ABCDEF";
    for (size_t k = 0; k < n; ++k) {
        uint8_t b = (uint8_t)p[k];
        if (b == '%' || b <= 0x20 || b == 0x7F) {
            fputc('%', out);
            fputc(hex[b >> 4], out);
            fputc(hex[b & 15], out);
        } else {
            fputc(b, out);
        }
    }
}

/* Sends the message made as a diagnostic of the innermost file open, or counts it when DIAG_SEND_MAX were sent. */
static void emit(Diag *d, const char *kind, long line, long last) {
    if (d->sent == DIAG_SEND_MAX) {
        d->more += 1;
        return;
    }
    d->sent += 1;
    fprintf(d->out, "diag kind=%s file=", kind);
    if (d->depth > 0 && d->stack[d->depth - 1].name != NULL) {
        const char *name = d->stack[d->depth - 1].name;
        put_field(d->out, name, strlen(name));
    }
    fprintf(d->out, " line=%ld last=%ld msg=", line, last);
    put_field(d->out, d->text, d->text_n);
    fputc('\n', d->out);
}

/* ---- the files open ---- */

/* A copy of `name` when it names a regular file, else NULL. */
static char *file_named(Span name) {
    if (name.n == 0 || name.n > DIAG_TEXT_MAX) {
        return NULL;
    }
    if (memchr(name.p, 0, name.n) != NULL) {
        return NULL;
    }
    char *path = xmalloc(name.n + 1);
    memcpy(path, name.p, name.n);
    path[name.n] = 0;
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        /* (not a file: most often text in parentheses, "(Font)"; a name that cannot be looked at is not a file either) */
        free(path);
        return NULL;
    }
    return path;
}

static void open_paren(Diag *d, Span name) {
    if (d->depth == DIAG_STACK_MAX) {
        d->overflow += 1;
        return;
    }
    d->stack[d->depth].name = file_named(name);
    d->depth += 1;
}

static void close_paren(Diag *d) {
    if (d->overflow > 0) {
        d->overflow -= 1;
        return;
    }
    if (d->depth > 0) {
        d->depth -= 1;
        free(d->stack[d->depth].name);
        d->stack[d->depth].name = NULL;
    }
}

static void scan_parens(Diag *d, Span s) {
    for (size_t k = 0; k < s.n; ++k) {
        if (s.p[k] == '(') {
            size_t e = k + 1;
            while (e < s.n && s.p[e] != ' ' && s.p[e] != '(' && s.p[e] != ')') {
                e += 1;
            }
            Span name = {s.p + k + 1, e - k - 1};
            open_paren(d, name);
        } else if (s.p[k] == ')') {
            close_paren(d);
        }
    }
    /* text in parentheses closes on its line: what is still open of it is forgotten (files stay) */
    d->overflow = 0;
    size_t kept = 0;
    for (size_t k = 0; k < d->depth; ++k) {
        if (d->stack[k].name != NULL) {
            d->stack[kept] = d->stack[k];
            kept += 1;
        }
    }
    d->depth = kept;
}

/* ---- the blocks ---- */

static size_t skip_to_blank(const Diag *d, size_t i) {
    while (i < d->count && d->lines[i].n != 0) {
        i += 1;
    }
    return i;
}

/* Whether the line begins an error: print_err's "! ", or pdfTeX's "!pdfTeX error" (a \message that begins with "!" is not one). */
static bool is_error(Span s) {
    return starts(s, "! ") || starts(s, "!pdfTeX error");
}

/* "l.N" or "l.N text": the context line of the file being read. */
static bool context_line(Span s, long *line) {
    if (!starts(s, "l.")) {
        return false;
    }
    size_t end = 0;
    if (!number_at(s, 2, line, &end)) {
        return false;
    }
    if (end < s.n && s.p[end] != ' ') {
        return false;
    }
    return true;
}

static size_t error_block(Diag *d, size_t i) {
    size_t limit = i + 1 + DIAG_CONTEXT_LINES;
    if (limit > d->count) {
        limit = d->count;
    }
    long line = 0;
    bool found = false;
    size_t at = 0;
    for (size_t j = i + 1; j < limit; ++j) {
        Span t = d->lines[j];
        if (is_error(t)) {
            break;
        }
        if (context_line(t, &line)) {
            found = true;
            at = j;
            break;
        }
    }
    Span first = d->lines[i];
    size_t cut = 1;
    if (starts(first, "! ")) {
        cut = 2;
    }
    first.p += cut;
    first.n -= cut;
    text_reset(d);
    text_line(d, first);
    size_t end = i + 1;
    if (found) {
        for (size_t k = i + 1; k <= at; ++k) {
            text_line(d, d->lines[k]);
        }
        end = at + 1;
        if (end < d->count) {
            text_line(d, d->lines[end]);
            end += 1;
        }
    } else {
        line = 0;
    }
    /* "! OK." ends what \show, \showbox, \showthe and \showlists print: an answer, not an error (the exit status stays 0) */
    bool shown = (first.n == 3 && memcmp(first.p, "OK.", 3) == 0) || starts(first, "OK (");
    if (!shown) {
        emit(d, "error", line, line);
    }
    return skip_to_blank(d, end);
}

static size_t box_block(Diag *d, Span s, size_t next) {
    long line = 0;
    long last = 0;
    size_t at = 0;
    size_t end = 0;
    if (find(s, 0, " at lines ", &at)) {
        long a = 0;
        long b = 0;
        if (number_at(s, at + 10, &a, &end) && end + 2 <= s.n && memcmp(s.p + end, "--", 2) == 0 && number_at(s, end + 2, &b, &end)) {
            line = a;
            last = b;
        }
    } else if (find(s, 0, " at line ", &at)) {
        long a = 0;
        if (number_at(s, at + 9, &a, &end)) {
            line = a;
            last = a;
        }
    }
    text_reset(d);
    text_line(d, s);
    emit(d, "badbox", line, last);
    return skip_to_blank(d, next);
}

/* Whether s begins a warning of \GenericWarning ("LaTeX Warning: ", "LaTeX NAME Warning: ", "Package NAME Warning: ",
 * "Class NAME Warning: "); *name is what its continuation lines show in parentheses (NAME, or "LaTeX"). */
static bool warning_start(Span s, Span *name) {
    size_t at = 0;
    if (!find(s, 0, " Warning: ", &at)) {
        return false;
    }
    Span head = {s.p, at};
    if (head.n == 5 && memcmp(head.p, "LaTeX", 5) == 0) {
        *name = head;
        return true;
    }
    size_t word = 0;
    if (starts(head, "LaTeX ")) {
        word = 6;
    } else if (starts(head, "Package ")) {
        word = 8;
    } else if (starts(head, "Class ")) {
        word = 6;
    } else {
        return false;
    }
    /* (a NAME longer than DIAG_NAME_MAX is no package's: the line is not taken for a warning) */
    if (word == head.n || head.n - word > DIAG_NAME_MAX || memchr(head.p + word, ' ', head.n - word) != NULL) {
        return false;
    }
    name->p = head.p + word;
    name->n = head.n - word;
    return true;
}

static bool continues(Span s, Span name) {
    if (s.n == 0) {
        return false;
    }
    if (s.p[0] == ' ') {
        return true;
    }
    if (s.n < name.n + 2 || s.p[0] != '(' || s.p[name.n + 1] != ')') {
        return false;
    }
    return memcmp(s.p + 1, name.p, name.n) == 0;
}

/* The number of the last "on input line N" in s, or *line unchanged. */
static void input_line(Span s, long *line) {
    size_t from = 0;
    size_t at = 0;
    while (find(s, from, "on input line ", &at)) {
        long v = 0;
        size_t end = 0;
        if (number_at(s, at + 14, &v, &end)) {
            *line = v;
        }
        from = at + 1;
    }
}

static bool engine_warning(Span s) {
    return starts(s, "Missing character: ") || starts(s, "pdfTeX warning");
}

static bool bad_box(Span s) {
    return starts(s, "Overfull \\") || starts(s, "Underfull \\");
}

/* Whether the line begins a diagnostic. */
static bool begins(Span s) {
    Span name = {NULL, 0};
    if (is_error(s)) {
        return true;
    }
    return bad_box(s) || engine_warning(s) || warning_start(s, &name);
}

/* The line from line i on, joined with the lines after it where the engine broke it (see the top); *next is the line after it. A
 * joined line is in d->join, which the next call reuses. */
static Span logical(Diag *d, size_t i, size_t *next) {
    Span s = d->lines[i];
    size_t k = i;
    while (d->lines[k].n == (size_t)d->width && k + 1 < d->count && !begins(d->lines[k + 1])) {
        k += 1;
    }
    *next = k + 1;
    if (k == i) {
        return s;
    }
    size_t n = 0;
    for (size_t j = i; j <= k; ++j) {
        n += d->lines[j].n;
    }
    if (n > d->join_cap) {
        d->join = xrealloc(d->join, n);
        d->join_cap = n;
    }
    size_t at = 0;
    for (size_t j = i; j <= k; ++j) {
        memcpy(d->join + at, d->lines[j].p, d->lines[j].n);
        at += d->lines[j].n;
    }
    Span joined = {d->join, n};
    return joined;
}

static size_t warning_block(Diag *d, Span first, size_t next, Span name_span) {
    char name_bytes[DIAG_NAME_MAX];
    memcpy(name_bytes, name_span.p, name_span.n);
    Span name = {name_bytes, name_span.n};
    long line = 0;
    text_reset(d);
    text_line(d, first);
    input_line(first, &line);
    size_t j = next;
    for (int lines = 1; lines < DIAG_WARNING_LINES && j < d->count; ++lines) {
        size_t after = 0;
        Span t = logical(d, j, &after);
        if (!continues(t, name)) {
            break;
        }
        text_line(d, t);
        input_line(t, &line);
        j = after;
    }
    emit(d, "warning", line, line);
    return j;
}

static void walk(Diag *d) {
    size_t i = 0;
    while (i < d->count) {
        if (is_error(d->lines[i])) {
            i = error_block(d, i);
            continue;
        }
        size_t next = 0;
        Span s = logical(d, i, &next);
        Span name = {NULL, 0};
        if (bad_box(s)) {
            i = box_block(d, s, next);
        } else if (warning_start(s, &name)) {
            i = warning_block(d, s, next, name);
        } else if (engine_warning(s)) {
            text_reset(d);
            text_line(d, s);
            emit(d, "warning", 0, 0);
            i = next;
        } else {
            scan_parens(d, s);
            i = next;
        }
    }
}

/* ---- the transcript ---- */

static bool read_transcript(const char *path, char **data, size_t *length) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        fprintf(stderr, "NuTeX: diagnostics: cannot open %s: %s\n", path, strerror(errno));
        return false;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0) {
        fprintf(stderr, "NuTeX: diagnostics: cannot look at %s: %s\n", path, strerror(errno));
        fclose(f);
        return false;
    }
    if (st.st_size < 0 || st.st_size > DIAG_TRANSCRIPT_MAX) {
        fprintf(stderr, "NuTeX: diagnostics: %s is longer than %d bytes; not read\n", path, DIAG_TRANSCRIPT_MAX);
        fclose(f);
        return false;
    }
    size_t size = (size_t)st.st_size;
    char *buffer = xmalloc(size + 1);
    size_t got = fread(buffer, 1, size, f);
    if (got != size) {
        fprintf(stderr, "NuTeX: diagnostics: reading %s failed\n", path);
        free(buffer);
        fclose(f);
        return false;
    }
    if (fclose(f) != 0) {
        fprintf(stderr, "NuTeX: diagnostics: closing %s: %s\n", path, strerror(errno));
        free(buffer);
        return false;
    }
    *data = buffer;
    *length = size;
    return true;
}

/* The diagnostics block of the transcript data[0, length): the "diag" lines, then the closing line ("partial=1 file=F line=L" added
 * for the transcript of a build that has paused, which has read the document to line L of F). */
static void send_text(FILE *out, const char *data, size_t length, int max_print_line, bool partial, const char *file, long line) {
    size_t count = 0;
    for (size_t k = 0; k < length; ++k) {
        if (data[k] == '\n') {
            count += 1;
        }
    }
    if (length > 0 && data[length - 1] != '\n') {
        count += 1;
    }
    Diag *d = xcalloc(1, sizeof *d);
    d->out = out;
    d->width = max_print_line;
    d->lines = xmalloc((count + 1) * sizeof *d->lines);
    size_t start = 0;
    for (size_t k = 0; k < length; ++k) {
        if (data[k] == '\n') {
            d->lines[d->count].p = data + start;
            d->lines[d->count].n = k - start;
            d->count += 1;
            start = k + 1;
        }
    }
    if (start < length) {
        d->lines[d->count].p = data + start;
        d->lines[d->count].n = length - start;
        d->count += 1;
    }
    walk(d);
    if (partial) {
        fprintf(out, "diags count=%ld more=%ld partial=1 file=", d->sent, d->more);
        if (file != NULL) {
            put_field(out, file, strlen(file));
        }
        fprintf(out, " line=%ld\n", line);
    } else {
        fprintf(out, "diags count=%ld more=%ld\n", d->sent, d->more);
    }
    for (size_t k = 0; k < d->depth; ++k) {
        free(d->stack[k].name);
    }
    free(d->join);
    free(d->lines);
    free(d);
}

void diag_send(FILE *out, const char *path, int max_print_line) {
    if (path == NULL) {
        fputs("diags none\n", out);
        return;
    }
    char *data = NULL;
    size_t length = 0;
    if (!read_transcript(path, &data, &length)) {
        fputs("diags none\n", out);
        return;
    }
    send_text(out, data, length, max_print_line, false, NULL, 0);
    free(data);
}

void diag_send_partial(FILE *out, const uint8_t *data, size_t length, int max_print_line, const char *file, long line) {
    if (length > DIAG_TRANSCRIPT_MAX) {
        fprintf(stderr, "NuTeX: diagnostics: the transcript so far is longer than %d bytes; not read\n", DIAG_TRANSCRIPT_MAX);
        fputs("diags none\n", out);
        return;
    }
    send_text(out, (const char *)data, length, max_print_line, true, file, line);
}
