/* nuindex, NuTeX's index program (nuindex.h): by default it behaves as TeX Live 2026's makeindex 2.18.
 *
 * makeindex's own source is under a licence that asks a modified version to carry it, which NuTeX's MIT licence cannot, so it was
 * not read: this was made from makeindex's documentation (the manual page makeindex.1; Lamport's "MakeIndex: An Index Processor
 * for LaTeX"; Chen and Harrison's "Index Preparation and Processing") and from the behaviour of the program, compared with it file
 * for file (tools/core_nuindex.py, tests/test_nuindex.py). The sort is 4.3BSD's quicksort (BSD licence), which makeindex uses:
 * the number of comparisons it makes is in the transcript.
 *
 * With a sort locale (-U LANGUAGE, the style's `sort_locale "LANGUAGE"`, or -L with the process's locale), keys are compared by the
 * Unicode collation Biber sorts with for that language (nutex_biber.h), two keys that collate the same as makeindex compares them,
 * and the letter groups (group_skip, the headings) are the collation's. What does not depend on the order of letters is makeindex's:
 * the kinds of key (numbers, symbols, letters) and their order, -g's numbers after letters, the pages, the output. A key is in the
 * letters when its first character is a letter (\p{L}, not only a to z) with a primary weight, in the symbols when it begins with
 * another character (and is not all digits). -l (letter ordering) leaves the blanks of a key out of its collation, as makeindex
 * leaves them out of its comparison; without it a blank sorts before every letter and digit (the collation's variable weighting
 * is non-ignorable), as in makeindex's word ordering.
 *
 * A run reads its files through NiIO and writes nothing: the outputs are in the result. */
#define _POSIX_C_SOURCE 200809L
#include "nuindex.h"
#include "nutex_biber.h"
#include "xalloc.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BANNER "This is makeindex, version 2.18 [TeX Live 2026] (kpathsea + Thai support).\n"
#define USAGE "Usage: makeindex [-ilqrcgLT] [-s sty] [-o ind] [-t log] [-p num] [idx0 idx1 ...]\n"

/* The longest sort locale (-U, sort_locale): a language name or a locale, letters, digits, '-' and '_'. */
enum { SORT_LOCALE_MAX = 64 };

enum {
    LEVELS = 3,             /* item, subitem, subsubitem */
    PAGE_FIELDS = 10,       /* the fields of a composite page number */
    ARG1_MAX = 10240,       /* the size of the buffer of the first argument */
    PAGE_ARG_MAX = 99,      /* the longest second argument */
    STRING_MAX = 1024,      /* the longest string of a style file */
    DOT_INPUT = 1000,       /* a dot for every DOT_INPUT entries read, compared or written */
    ROMAN_OFFSET = 10000,   /* the span of each kind of page number in the order of kinds (page_precedence) */
    ARABIC_OFFSET = 10000,
    ALPHA_OFFSET = 26
};

/* The kinds of page number, in the order of the offsets (page_offset). */
typedef enum { PT_ROML, PT_ROMU, PT_ARAB, PT_ALPL, PT_ALPU, PT_COUNT } PageType;

/* An entry's kind: an ordinary page, the beginning or end of an explicit range. */
typedef enum { E_NORMAL, E_OPEN, E_CLOSE } EntryKind;

/* A key under a sort locale: the text collated (the key without its blanks with -l), its sort key and its letter group. */
typedef struct {
    char *text;
    size_t text_length;
    char *bytes;                /* the sort key (nutex_biber_sort_key) */
    size_t length;
    bool letter;                /* it begins with a letter: `group` is its letter group */
    uint32_t group;
} CollKey;

typedef struct {
    char *sf[LEVELS];           /* the sort keys, "" past the entry's last level */
    char *af[LEVELS];           /* the actual keys, "" when the level has none */
    char *encap;                /* "" when none */
    char *lpg;                  /* the page as written */
    int npg[PAGE_FIELDS];       /* the page's fields as numbers, offset by kind */
    int count;                  /* its number of fields */
    PageType types[PAGE_FIELDS];    /* the kinds of its fields */
    EntryKind kind;
    int lc;                     /* its line in its input file */
    size_t index;               /* its place among the entries read */
    const char *fn;             /* its input file's name */
    CollKey csf[LEVELS];        /* under a sort locale: the collation of sf and af (made before the sort) */
    CollKey caf[LEVELS];
} Entry;

/* The specifiers of a style file. */
typedef enum { V_STRING, V_CHAR, V_NUMBER } ValueKind;

typedef struct {
    /* input */
    char *keyword;
    int arg_open, arg_close, range_open, range_close, level, actual, encap, quote, escape;
    char *page_comp;
    /* output */
    char *preamble, *postamble, *setpage_prefix, *setpage_suffix, *group_skip;
    int headings_flag;
    char *heading_prefix, *heading_suffix;
    char *symhead_pos, *symhead_neg, *numhead_pos, *numhead_neg;
    char *item[LEVELS];             /* item_0, item_1, item_2 */
    char *item_01, *item_x1, *item_12, *item_x2;
    char *delim[LEVELS];            /* delim_0, delim_1, delim_2 */
    char *delim_n, *delim_r, *delim_t;
    char *encap_prefix, *encap_infix, *encap_suffix;
    char *page_prec;
    int line_max;
    char *indent_space;
    int indent_length;
    char *suffix_2p, *suffix_3p, *suffix_mp;
    /* nuindex's own */
    char *sort_locale;              /* "" when none */
} Style;

typedef struct {
    const char *name;
    ValueKind kind;
    size_t offset;              /* in Style */
} Spec;

#define SPEC_S(n, f) {n, V_STRING, offsetof(Style, f)}
#define SPEC_C(n, f) {n, V_CHAR, offsetof(Style, f)}
#define SPEC_N(n, f) {n, V_NUMBER, offsetof(Style, f)}

static const Spec SPECS[] = {
    SPEC_S("keyword", keyword), SPEC_C("arg_open", arg_open), SPEC_C("arg_close", arg_close),
    SPEC_C("range_open", range_open), SPEC_C("range_close", range_close), SPEC_C("level", level), SPEC_C("actual", actual),
    SPEC_C("encap", encap), SPEC_C("quote", quote), SPEC_C("escape", escape), SPEC_S("page_compositor", page_comp),
    SPEC_S("preamble", preamble), SPEC_S("postamble", postamble), SPEC_S("setpage_prefix", setpage_prefix),
    SPEC_S("setpage_suffix", setpage_suffix), SPEC_S("group_skip", group_skip), SPEC_N("headings_flag", headings_flag),
    SPEC_S("heading_prefix", heading_prefix), SPEC_S("heading_suffix", heading_suffix),
    SPEC_S("symhead_positive", symhead_pos), SPEC_S("symhead_negative", symhead_neg),
    SPEC_S("numhead_positive", numhead_pos), SPEC_S("numhead_negative", numhead_neg),
    SPEC_S("item_0", item[0]), SPEC_S("item_1", item[1]), SPEC_S("item_2", item[2]), SPEC_S("item_01", item_01),
    SPEC_S("item_x1", item_x1), SPEC_S("item_12", item_12), SPEC_S("item_x2", item_x2),
    SPEC_S("delim_0", delim[0]), SPEC_S("delim_1", delim[1]), SPEC_S("delim_2", delim[2]), SPEC_S("delim_n", delim_n),
    SPEC_S("delim_r", delim_r), SPEC_S("delim_t", delim_t), SPEC_S("encap_prefix", encap_prefix),
    SPEC_S("encap_infix", encap_infix), SPEC_S("encap_suffix", encap_suffix), SPEC_S("page_precedence", page_prec),
    SPEC_N("line_max", line_max), SPEC_S("indent_space", indent_space), SPEC_N("indent_length", indent_length),
    SPEC_S("suffix_2p", suffix_2p), SPEC_S("suffix_3p", suffix_3p), SPEC_S("suffix_mp", suffix_mp),
    SPEC_S("sort_locale", sort_locale),
};

/* A run. */
typedef struct {
    const NiOptions *opt;
    const NiIO *io;
    NiResult *res;
    Style st;
    int page_offset[PT_COUNT];
    bool ilg_is_terminal;       /* -i with no -t: the transcript is stderr */
    bool ind_is_stdout;         /* -i with no -o: the index is stdout */
    const char *ind_name;       /* as printed */
    const char *ilg_name;
    /* the progress dots: a dot was printed or an entry passed since the last message (a message then begins on a new line) */
    bool dot;
    long dot_count;
    /* entries */
    Entry *entries;
    size_t nentries, capentries;
    Entry **sorted;
    long comparisons;
    bool order_broken;          /* the sort met entries in no consistent order (makeindex fails there) */
    /* scanning an input file */
    const uint8_t *in;
    size_t in_length, in_pos;
    const char *in_name;
    int in_line;
    /* scanning the style file */
    int sty_line;
    /* the output */
    StrBuf *ind;
    int ind_lines;
    int col;
    /* the kind of each field of the page read last (-1: none yet), which decides whether a letter of a roman numeral alone is a
     * roman number or a letter */
    int field_types[PAGE_FIELDS];
    /* the lines makeindex counts for the -p text: 2, or the newlines of the last of setpage_prefix and setpage_suffix that the
     * style gave */
    int setpage_lines;
    /* -p */
    char *start_page;
    bool fatal;
    /* the counts of the style file's attributes */
    int style_redefined;
    int style_ignored;
    /* the collator of the sort locale (NULL: makeindex's order) */
    NbCollator *coll;
} Ni;

/* ---- printing ---- */

static void buf_vprintf(StrBuf *b, const char *format, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (n < 0) {
        return;
    }
    strbuf_reserve(b, (size_t)n + 1);
    vsnprintf((char *)b->data + b->length, (size_t)n + 1, format, ap);
    b->length += (size_t)n;
}

/* What makeindex says on stderr (unless -q) and in the transcript. */
static void say(Ni *m, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void say(Ni *m, const char *format, ...) {
    va_list ap;
    if (m->ilg_is_terminal) {
        va_start(ap, format);
        buf_vprintf(&m->res->terminal, format, ap);
        va_end(ap);
        return;
    }
    if (!m->opt->quiet) {
        va_start(ap, format);
        buf_vprintf(&m->res->terminal, format, ap);
        va_end(ap);
    }
    va_start(ap, format);
    buf_vprintf(&m->res->ilg, format, ap);
    va_end(ap);
}

/* What goes in the transcript alone (errors and warnings). */
static void log_only(Ni *m, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void log_only(Ni *m, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    if (m->ilg_is_terminal) {
        buf_vprintf(&m->res->terminal, format, ap);
    } else {
        buf_vprintf(&m->res->ilg, format, ap);
    }
    va_end(ap);
}

/* A fatal error: stderr alone, with the usage line. */
static void fatal(Ni *m, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void fatal(Ni *m, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    buf_vprintf(&m->res->terminal, format, ap);
    va_end(ap);
    strbuf_append_text(&m->res->terminal, USAGE);
    m->res->status = 1;
    m->fatal = true;
}

static void progress_dot(Ni *m, long max) {
    m->dot = true;
    if (m->dot_count == 0) {
        say(m, ".");
    }
    m->dot_count += 1;
    if (m->dot_count == max) {
        m->dot_count = 0;
    }
}

static void message_break(Ni *m) {
    if (m->dot) {
        log_only(m, "\n");
        m->dot = false;
    }
}

static void input_error(Ni *m, int line, const char *format, ...) __attribute__((format(printf, 3, 4)));
static void input_error(Ni *m, int line, const char *format, ...) {
    message_break(m);
    log_only(m, "!! Input index error (file = %s, line = %d):\n   -- ", m->in_name, line);
    va_list ap;
    va_start(ap, format);
    StrBuf *b = &m->res->ilg;
    if (m->ilg_is_terminal) {
        b = &m->res->terminal;
    }
    buf_vprintf(b, format, ap);
    va_end(ap);
}

static void style_error(Ni *m, const char *name, int line, const char *format, ...) __attribute__((format(printf, 4, 5)));
static void style_error(Ni *m, const char *name, int line, const char *format, ...) {
    message_break(m);
    log_only(m, "** Input style error (file = %s, line = %d):\n   -- ", name, line);
    va_list ap;
    va_start(ap, format);
    StrBuf *b = &m->res->ilg;
    if (m->ilg_is_terminal) {
        b = &m->res->terminal;
    }
    buf_vprintf(b, format, ap);
    va_end(ap);
}

static void output_warning(Ni *m, const Entry *e, const char *format, ...) __attribute__((format(printf, 3, 4)));
static void output_warning(Ni *m, const Entry *e, const char *format, ...) {
    message_break(m);
    log_only(m, "## Warning (input = %s, line = %d; output = %s, line = %d):\n   -- ", e->fn, e->lc, m->ind_name, m->ind_lines + 1);
    va_list ap;
    va_start(ap, format);
    StrBuf *b = &m->res->ilg;
    if (m->ilg_is_terminal) {
        b = &m->res->terminal;
    }
    buf_vprintf(b, format, ap);
    va_end(ap);
    m->res->warnings += 1;
}

/* ---- the style ---- */

static void style_default(Style *st) {
    st->keyword = xstrdup("\\indexentry");
    st->arg_open = '{';
    st->arg_close = '}';
    st->range_open = '(';
    st->range_close = ')';
    st->level = '!';
    st->actual = '@';
    st->encap = '|';
    st->quote = '"';
    st->escape = '\\';
    st->page_comp = xstrdup("-");
    st->preamble = xstrdup("\\begin{theindex}\n");
    st->postamble = xstrdup("\n\n\\end{theindex}\n");
    st->setpage_prefix = xstrdup("\n  \\setcounter{page}{");
    st->setpage_suffix = xstrdup("}\n");
    st->group_skip = xstrdup("\n\n  \\indexspace\n");
    st->headings_flag = 0;
    st->heading_prefix = xstrdup("");
    st->heading_suffix = xstrdup("");
    st->symhead_pos = xstrdup("Symbols");
    st->symhead_neg = xstrdup("symbols");
    st->numhead_pos = xstrdup("Numbers");
    st->numhead_neg = xstrdup("numbers");
    st->item[0] = xstrdup("\n  \\item ");
    st->item[1] = xstrdup("\n    \\subitem ");
    st->item[2] = xstrdup("\n      \\subsubitem ");
    st->item_01 = xstrdup("\n    \\subitem ");
    st->item_x1 = xstrdup("\n    \\subitem ");
    st->item_12 = xstrdup("\n      \\subsubitem ");
    st->item_x2 = xstrdup("\n      \\subsubitem ");
    st->delim[0] = xstrdup(", ");
    st->delim[1] = xstrdup(", ");
    st->delim[2] = xstrdup(", ");
    st->delim_n = xstrdup(", ");
    st->delim_r = xstrdup("--");
    st->delim_t = xstrdup("");
    st->encap_prefix = xstrdup("\\");
    st->encap_infix = xstrdup("{");
    st->encap_suffix = xstrdup("}");
    st->page_prec = xstrdup("rnaRA");
    st->line_max = 72;
    st->indent_space = xstrdup("\t\t");
    st->indent_length = 16;
    st->suffix_2p = xstrdup("");
    st->suffix_3p = xstrdup("");
    st->suffix_mp = xstrdup("");
    st->sort_locale = xstrdup("");
}

static void style_free(Style *st) {
    size_t n = sizeof SPECS / sizeof SPECS[0];
    for (size_t i = 0; i < n; ++i) {
        if (SPECS[i].kind == V_STRING) {
            char **slot = (char **)((char *)st + SPECS[i].offset);
            free(*slot);
            *slot = NULL;
        }
    }
}

/* The offsets of the kinds of page number without a style file: makeindex's own table, which is not the one its default precedence
 * "rnaRA" gives with a style file (roman capitals come before arabic numerals here). */
static void offsets_default(int *page_offset) {
    page_offset[PT_ROML] = 0;
    page_offset[PT_ROMU] = ROMAN_OFFSET;
    page_offset[PT_ARAB] = ROMAN_OFFSET + ROMAN_OFFSET;
    page_offset[PT_ALPL] = ROMAN_OFFSET + ROMAN_OFFSET + ALPHA_OFFSET;
    page_offset[PT_ALPU] = ROMAN_OFFSET + ROMAN_OFFSET + ALPHA_OFFSET + ROMAN_OFFSET;
}

static bool prec_type(int c, PageType *type, int *span) {
    switch (c) {
    case 'r':
        *type = PT_ROML;
        *span = ROMAN_OFFSET;
        return true;
    case 'R':
        *type = PT_ROMU;
        *span = ROMAN_OFFSET;
        return true;
    case 'n':
        *type = PT_ARAB;
        *span = ARABIC_OFFSET;
        return true;
    case 'a':
        *type = PT_ALPL;
        *span = ALPHA_OFFSET;
        return true;
    case 'A':
        *type = PT_ALPU;
        *span = ALPHA_OFFSET;
        return true;
    default:
        return false;
    }
}

/* The offsets after a style file: each kind's offset in page_precedence is the sum of the spans of the kinds before it. */
static void offsets_from_precedence(Ni *m) {
    int order = 0;
    for (int t = 0; t < PT_COUNT; ++t) {
        m->page_offset[t] = 0;
    }
    const char *p = m->st.page_prec;
    for (size_t i = 0; p[i] != 0 && i < PT_COUNT; ++i) {
        PageType type = PT_ROML;
        int span = 0;
        if (!prec_type((unsigned char)p[i], &type, &span)) {
            return;
        }
        if (i == 0) {
            m->page_offset[type] = 0;
            order = span;
        } else {
            m->page_offset[type] = order;
            order += span;
        }
    }
}

/* Whether page type `type` is in the precedence. */
static bool prec_has(const Ni *m, PageType type) {
    const char *p = m->st.page_prec;
    for (size_t i = 0; p[i] != 0; ++i) {
        PageType t = PT_ROML;
        int span = 0;
        if (prec_type((unsigned char)p[i], &t, &span) && t == type) {
            return true;
        }
    }
    return false;
}

/* The style file's text, read as makeindex reads it. */
typedef struct {
    const uint8_t *data;
    size_t length, pos;
} StyleText;

static int sty_get(StyleText *t) {
    if (t->pos >= t->length) {
        t->pos = t->length + 1;
        return EOF;
    }
    int c = t->data[t->pos];
    t->pos += 1;
    return c;
}

static void sty_unget(StyleText *t) {
    if (t->pos > 0 && t->pos <= t->length) {
        t->pos -= 1;
    }
}

static bool is_blank(int c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

/* Skips to the end of the line (its newline read). */
static void sty_skip_line(Ni *m, StyleText *t) {
    for (;;) {
        int c = sty_get(t);
        if (c == EOF) {
            return;
        }
        if (c == '\n') {
            m->sty_line += 1;
            return;
        }
    }
}

/* Skips blanks, counting lines. Returns the next character, not read. */
static int sty_skip_blanks(Ni *m, StyleText *t) {
    for (;;) {
        int c = sty_get(t);
        if (c == EOF) {
            return EOF;
        }
        if (c == '\n') {
            m->sty_line += 1;
            continue;
        }
        if (is_blank(c)) {
            continue;
        }
        sty_unget(t);
        return c;
    }
}

/* An escaped character of a string or a character: \n and \t, else the character itself. */
static int sty_escape(int c) {
    switch (c) {
    case 'n':
        return '\n';
    case 't':
        return '\t';
    default:
        return c;
    }
}

static int count_newlines(const char *s) {
    int n = 0;
    for (size_t i = 0; s[i] != 0; ++i) {
        if (s[i] == '\n') {
            n += 1;
        }
    }
    return n;
}

/* A string attribute: "...". Returns the string (malloc'd), or NULL after an error (said). */
static char *sty_string(Ni *m, StyleText *t, const char *name) {
    int c = sty_skip_blanks(m, t);
    if (c != '"') {
        style_error(m, name, m->sty_line, "No opening delimiter.\n");
        sty_skip_line(m, t);
        return NULL;
    }
    (void)sty_get(t);
    StrBuf s = {0};
    for (;;) {
        c = sty_get(t);
        if (c == EOF) {
            strbuf_append(&s, 0);
            style_error(m, name, m->sty_line - 1, "No closing delimiter in %s.\n", (const char *)s.data);
            strbuf_free(&s);
            return NULL;
        }
        if (c == '"') {
            break;
        }
        /* a newline in the string is a line; one after a backslash is not counted */
        if (c == '\n') {
            m->sty_line += 1;
        }
        if (c == '\\') {
            int d = sty_get(t);
            if (d == EOF) {
                /* makeindex keeps the end of the file as the character 255, then finds the end */
                c = 0xff;
            } else {
                c = sty_escape(d);
            }
        }
        if (s.length >= STRING_MAX) {
            strbuf_append(&s, 0);
            style_error(m, name, m->sty_line, "Attribute string %s too long (max %d).\n", (const char *)s.data, STRING_MAX);
            strbuf_free(&s);
            sty_skip_line(m, t);
            return NULL;
        }
        strbuf_append(&s, (uint8_t)c);
    }
    strbuf_append(&s, 0);
    char *r = xstrdup((const char *)s.data);
    strbuf_free(&s);
    return r;
}

/* A character attribute: 'c'. False after an error (said). Its errors other than the first report the line before the one they
 * are on, as makeindex's do. */
static bool sty_char(Ni *m, StyleText *t, const char *name, int *value) {
    int c = sty_skip_blanks(m, t);
    if (c != '\'') {
        style_error(m, name, m->sty_line, "No opening delimiter.\n");
        sty_skip_line(m, t);
        return false;
    }
    (void)sty_get(t);
    c = sty_get(t);
    if (c == EOF) {
        style_error(m, name, m->sty_line - 1, "No character (premature EOF).\n");
        return false;
    }
    if (c == '\n') {
        m->sty_line += 1;
        style_error(m, name, m->sty_line - 1, "No character (premature EOF).\n");
        return false;
    }
    if (c == '\'') {
        style_error(m, name, m->sty_line, "Premature closing delimiter.\n");
        return false;
    }
    if (c == '\\') {
        int d = sty_get(t);
        c = sty_escape(d);
    }
    int close = sty_get(t);
    if (close != '\'') {
        style_error(m, name, m->sty_line - 1, "No closing delimiter or too many letters.\n");
        return false;
    }
    *value = c;
    return true;
}

/* A number attribute, as fscanf's %d reads it: blanks skipped (their lines not counted), a sign, digits. False when there is none
 * (nothing is read then but the blanks). */
static bool sty_number(StyleText *t, int *value) {
    size_t save = t->pos;
    for (;;) {
        int c = sty_get(t);
        if (c == EOF) {
            t->pos = save;
            return false;
        }
        if (!is_blank(c)) {
            sty_unget(t);
            break;
        }
    }
    size_t start = t->pos;
    bool negative = false;
    int c = sty_get(t);
    if (c == '-' || c == '+') {
        negative = c == '-';
        c = sty_get(t);
    }
    if (c == EOF || c < '0' || c > '9') {
        /* fscanf leaves what it could not use (a sign it read is lost with glibc) */
        if (c != EOF) {
            sty_unget(t);
        }
        if (t->pos == start) {
            t->pos = start;
        }
        return false;
    }
    unsigned long long v = 0;
    bool saturated = false;
    while (c != EOF && c >= '0' && c <= '9') {
        if (!saturated) {
            v = v * 10 + (unsigned long long)(c - '0');
            if (v > (unsigned long long)LONG_MAX) {
                saturated = true;
            }
        }
        c = sty_get(t);
    }
    if (c != EOF) {
        sty_unget(t);
    }
    long lv = 0;
    if (saturated) {
        if (negative) {
            lv = LONG_MIN;
        } else {
            lv = LONG_MAX;
        }
    } else if (negative) {
        lv = -(long)v;
    } else {
        lv = (long)v;
    }
    *value = (int)(uint32_t)(unsigned long)lv;
    return true;
}

static const Spec *spec_find(const char *word) {
    size_t n = sizeof SPECS / sizeof SPECS[0];
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(SPECS[i].name, word) == 0) {
            return &SPECS[i];
        }
    }
    return NULL;
}

/* Reads the style file: the attributes it sets go into m->st. */
static void scan_style(Ni *m, const char *name, const uint8_t *data, size_t length) {
    StyleText t = {data, length, 0};
    m->sty_line = 1;
    int redefined = 0;
    int ignored = 0;
    say(m, "Scanning style file %s", name);
    m->dot_count = 0;
    for (;;) {
        int c = sty_skip_blanks(m, &t);
        if (c == EOF) {
            break;
        }
        if (c == '%') {
            sty_skip_line(m, &t);
            continue;
        }
        StrBuf word = {0};
        int end = EOF;              /* what ended the word */
        for (;;) {
            end = sty_get(&t);
            if (end == EOF) {
                break;
            }
            if (end == '\n') {
                m->sty_line += 1;
                break;
            }
            if (is_blank(end)) {
                break;
            }
            strbuf_append(&word, (uint8_t)end);
        }
        strbuf_append(&word, 0);
        /* a word that ends the file, or a blank after it that does, has no attribute: said, and counted ignored instead of
         * redefined, then the word is taken as usual */
        bool at_end = end == EOF;
        if (end != EOF && end != '\n') {
            int next = sty_get(&t);
            if (next == EOF) {
                at_end = true;
            } else {
                sty_unget(&t);
            }
        }
        if (at_end) {
            style_error(m, name, m->sty_line - 1, "No attribute for specifier %s (premature EOF)\n", (const char *)word.data);
            redefined -= 1;
            ignored += 1;
        }
        const Spec *spec = spec_find((const char *)word.data);
        if (spec == NULL) {
            style_error(m, name, m->sty_line, "Unknown specifier %s.\n", (const char *)word.data);
            strbuf_free(&word);
            ignored += 1;
            sty_skip_line(m, &t);
            continue;
        }
        strbuf_free(&word);
        /* a comment where the attribute should be leaves the attribute as it was, and counts as redefining it; the lines before
         * a number are not counted */
        int line_before = m->sty_line;
        if (sty_skip_blanks(m, &t) == '%') {
            sty_skip_line(m, &t);
            progress_dot(m, 1);
            redefined += 1;
            continue;
        }
        if (spec->kind == V_NUMBER) {
            m->sty_line = line_before;
        }
        switch (spec->kind) {
        case V_STRING: {
            char *s = sty_string(m, &t, name);
            if (s == NULL) {
                ignored += 1;
                break;
            }
            char **slot = (char **)((char *)&m->st + spec->offset);
            free(*slot);
            *slot = s;
            if (strcmp(spec->name, "setpage_prefix") == 0 || strcmp(spec->name, "setpage_suffix") == 0) {
                m->setpage_lines = count_newlines(s);
            }
            progress_dot(m, 1);
            redefined += 1;
            break;
        }
        case V_CHAR: {
            int value = 0;
            if (!sty_char(m, &t, name, &value)) {
                ignored += 1;
                break;
            }
            int *slot = (int *)((char *)&m->st + spec->offset);
            *slot = value;
            progress_dot(m, 1);
            redefined += 1;
            break;
        }
        case V_NUMBER: {
            int *slot = (int *)((char *)&m->st + spec->offset);
            int value = 0;
            if (!sty_number(&t, &value)) {
                /* makeindex then checks a value it did not set (a deviation): the attribute is left as it was */
                progress_dot(m, 1);
                redefined += 1;
                break;
            }
            /* these two messages have no newline in makeindex */
            if (strcmp(spec->name, "line_max") == 0 && value <= 0) {
                style_error(m, name, m->sty_line - 1, "line_max must be positive (got %d)", value);
                ignored += 1;
                break;
            }
            if (strcmp(spec->name, "indent_length") == 0 && value < 0) {
                style_error(m, name, m->sty_line - 1, "indent_length must be nonnegative (got %d)", value);
                ignored += 1;
                break;
            }
            *slot = value;
            progress_dot(m, 1);
            redefined += 1;
            break;
        }
        }
    }
    /* the quote and the escape are compared once the file is read, the line reported one before its end; when they are one
     * character, both are as they were by default, and the last of them redefined counts as ignored */
    if (m->st.quote == m->st.escape) {
        style_error(m, name, m->sty_line - 1, "Quote and escape symbols must be distinct (both `%c' now).\n", m->st.quote);
        m->st.quote = '"';
        m->st.escape = '\\';
        redefined -= 1;
        ignored += 1;
    }
    /* with a style file, the offsets come from page_precedence, given or not */
    offsets_from_precedence(m);
    say(m, "done (%d attributes redefined, %d ignored).\n", redefined, ignored);
    m->style_redefined = redefined;
    m->style_ignored = ignored;
}

void nuindex_style_info(const uint8_t *data, size_t length, NiStyleInfo *info) {
    memset(info, 0, sizeof *info);
    Ni m;
    memset(&m, 0, sizeof m);
    NiOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.quiet = true;
    NiResult res;
    memset(&res, 0, sizeof res);
    m.opt = &opt;
    m.res = &res;
    style_default(&m.st);
    scan_style(&m, "", data, length);
    if (strcmp(m.st.keyword, "\\indexentry") != 0) {
        info->keyword = xstrdup(m.st.keyword);
    }
    if (m.st.sort_locale[0] != 0) {
        info->sort_locale = xstrdup(m.st.sort_locale);
        info->only_sort_locale = m.style_redefined == 1 && m.style_ignored == 0;
    }
    style_free(&m.st);
    nuindex_result_free(&res);
}

void nuindex_style_info_free(NiStyleInfo *info) {
    free(info->keyword);
    free(info->sort_locale);
    memset(info, 0, sizeof *info);
}

/* ---- reading an input file ---- */

static int in_get(Ni *m) {
    if (m->in_pos >= m->in_length) {
        m->in_pos = m->in_length + 1;
        return EOF;
    }
    int c = m->in[m->in_pos];
    m->in_pos += 1;
    return c;
}

static void in_unget(Ni *m) {
    if (m->in_pos > 0 && m->in_pos <= m->in_length) {
        m->in_pos -= 1;
    }
}

/* Skips the rest of the line, its newline left to be read. */
static void in_skip_line(Ni *m) {
    for (;;) {
        int c = in_get(m);
        if (c == EOF) {
            return;
        }
        if (c == '\n') {
            in_unget(m);
            return;
        }
    }
}

static bool is_digit(int c) {
    return c >= '0' && c <= '9';
}

static bool is_lower(int c) {
    return c >= 'a' && c <= 'z';
}

static bool is_upper(int c) {
    return c >= 'A' && c <= 'Z';
}

static int to_lower(int c) {
    if (is_upper(c)) {
        return c - 'A' + 'a';
    }
    return c;
}

/* A printable ASCII character that is neither a letter nor a digit. */
static bool is_symbol(int c) {
    if (c >= '!' && c <= '/') {
        return true;
    }
    if (c >= ':' && c <= '@') {
        return true;
    }
    if (c >= '[' && c <= '`') {
        return true;
    }
    return c >= '{' && c <= '~';
}

static int roman_value(int c) {
    switch (to_lower(c)) {
    case 'i':
        return 1;
    case 'v':
        return 5;
    case 'x':
        return 10;
    case 'l':
        return 50;
    case 'c':
        return 100;
    case 'd':
        return 500;
    case 'm':
        return 1000;
    default:
        return 0;
    }
}

static bool is_roman_lower(int c) {
    return is_lower(c) && roman_value(c) != 0;
}

static bool is_roman_upper(int c) {
    return is_upper(c) && roman_value(c) != 0;
}

/* Whether field text `f` ends at `i`: at its end or at the compositor. */
static bool field_end(const char *f, size_t i, const char *comp, size_t comp_length) {
    if (f[i] == 0) {
        return true;
    }
    return comp_length > 0 && strncmp(f + i, comp, comp_length) == 0;
}

/* The value of a roman numeral field from f[0] up to its end, its letters of one case (`upper`). False with the position of the
 * first character that is not one (said). The value is makeindex's: a letter less than the one after it makes a pair worth their
 * difference, else a letter is worth itself ("ivx" is 4 and 10). */
static bool roman_field(Ni *m, const char *f, bool upper, const char *comp, size_t comp_length, int *value, size_t *length) {
    size_t n = 0;
    while (!field_end(f, n, comp, comp_length)) {
        int d = (unsigned char)f[n];
        bool ok = false;
        if (upper) {
            ok = is_roman_upper(d);
        } else {
            ok = is_roman_lower(d);
        }
        if (!ok) {
            input_error(m, m->in_line, "Illegal Roman number: position %zu in %s.\n", n + 1, f);
            return false;
        }
        n += 1;
    }
    int total = 0;
    size_t i = 0;
    while (i < n) {
        int v = roman_value((unsigned char)f[i]);
        if (i + 1 < n) {
            int next = roman_value((unsigned char)f[i + 1]);
            if (v < next) {
                total += next - v;
                i += 2;
                continue;
            }
        }
        total += v;
        i += 1;
    }
    *value = total;
    *length = n;
    return true;
}

/* The kind of a field that begins with a roman digit not followed by another, which may be a roman number or a letter: as the
 * same field of the page read before was (a roman number, or a letter, of the same case); else i, v and x are numbers and l, c, d
 * and m letters. */
static PageType single_letter_type(const Ni *m, int field, int c) {
    bool upper = is_upper(c);
    PageType roman = PT_ROML;
    PageType alpha = PT_ALPL;
    if (upper) {
        roman = PT_ROMU;
        alpha = PT_ALPU;
    }
    int before = m->field_types[field];
    if (before == (int)roman) {
        return roman;
    }
    if (before == (int)alpha) {
        return alpha;
    }
    switch (to_lower(c)) {
    case 'i':
        return roman;
    case 'v':
        return roman;
    case 'x':
        return roman;
    default:
        return alpha;
    }
}

/* The page number `page` of an entry into its fields. False after an error (said). */
static bool scan_page(Ni *m, Entry *e, const char *page) {
    const char *comp = m->st.page_comp;
    size_t comp_length = strlen(comp);
    const char *p = page;
    int count = 0;
    for (;;) {
        if (count >= PAGE_FIELDS) {
            input_error(m, m->in_line, "Page number %s has too many fields (max. %d).", p, PAGE_FIELDS);
            return false;
        }
        const char *field = p;
        int c = (unsigned char)field[0];
        PageType type = PT_ARAB;
        int value = 0;
        size_t i = 0;
        /* the kind of a field is noted as soon as it is known, for the next page read, before its digits are checked */
        if (is_digit(c)) {
            type = PT_ARAB;
            m->field_types[count] = (int)type;
            while (!field_end(field, i, comp, comp_length)) {
                int d = (unsigned char)field[i];
                if (!is_digit(d)) {
                    input_error(m, m->in_line, "Illegal Arabic digit: position %zu in %s.\n", i + 1, field);
                    return false;
                }
                value = value * 10 + (d - '0');
                i += 1;
            }
        } else if (is_roman_lower(c) || is_roman_upper(c)) {
            bool upper = is_upper(c);
            PageType roman = PT_ROML;
            PageType alpha = PT_ALPL;
            if (upper) {
                roman = PT_ROMU;
                alpha = PT_ALPU;
            }
            bool roman_allowed = prec_has(m, roman);
            bool alpha_allowed = prec_has(m, alpha);
            if (!roman_allowed && !alpha_allowed) {
                m->field_types[count] = -1;
                input_error(m, m->in_line, "Illegal page number %s or page_precedence %s.\n", field, m->st.page_prec);
                return false;
            }
            bool second_roman = false;
            if (!field_end(field, 1, comp, comp_length)) {
                int d = (unsigned char)field[1];
                if (upper) {
                    second_roman = is_roman_upper(d);
                } else {
                    second_roman = is_roman_lower(d);
                }
            }
            /* a roman digit is a letter or a number as page_precedence allows; when it allows both, it is a number when the next
             * character is a roman digit too, else as single_letter_type says (a letter's field is passed over after it) */
            if (!roman_allowed) {
                type = alpha;
            } else if (!alpha_allowed) {
                type = roman;
            } else if (!second_roman) {
                type = single_letter_type(m, count, c);
            } else {
                type = roman;
            }
            m->field_types[count] = (int)type;
            switch (type) {
            case PT_ROML:
            case PT_ROMU:
                if (!roman_field(m, field, upper, comp, comp_length, &value, &i)) {
                    return false;
                }
                break;
            case PT_ALPL:
                value = c - 'a';
                i = 1;
                break;
            case PT_ALPU:
                value = c - 'A';
                i = 1;
                break;
            case PT_ARAB:
            case PT_COUNT:
                break;
            }
        } else if (is_lower(c)) {
            type = PT_ALPL;
            value = c - 'a';
            i = 1;
        } else if (is_upper(c)) {
            type = PT_ALPU;
            value = c - 'A';
            i = 1;
        } else {
            /* the kind of this field is then none, for the next page read */
            m->field_types[count] = -1;
            input_error(m, m->in_line, "Illegal page number %s or page_precedence %s.\n", field, m->st.page_prec);
            return false;
        }
        m->field_types[count] = (int)type;
        if (!prec_has(m, type)) {
            input_error(m, m->in_line, "Illegal page number %s or page_precedence %s.\n", field, m->st.page_prec);
            return false;
        }
        e->npg[count] = value + m->page_offset[type];
        e->types[count] = type;
        count += 1;
        /* the rest of a letter's field is passed over up to the compositor */
        while (!field_end(field, i, comp, comp_length)) {
            i += 1;
        }
        if (field[i] == 0) {
            break;
        }
        p = field + i + comp_length;
    }
    e->count = count;
    return true;
}

/* -c: the spaces at the end of a field go, quoted ones too. */
/* -c: a blank at the end of a field goes. One only: read_arg1 left no two unquoted blanks together, and a quoted blank before it
 * stays, as makeindex keeps it ("a" " " gives "a "). */
static void trim_spaces(StrBuf *b) {
    if (b->length > 0 && b->data[b->length - 1] == ' ') {
        b->length -= 1;
    }
}

static char *buf_string(StrBuf *b) {
    char *s = xmalloc(b->length + 1);
    if (b->length > 0) {
        memcpy(s, b->data, b->length);
    }
    s[b->length] = 0;
    return s;
}

/* -g: "a "o "u "s (and capitals) of a sort key as ae oe ue ss. */
static char *german_key(const char *key, bool *changed) {
    *changed = false;
    StrBuf b = {0};
    for (size_t i = 0; key[i] != 0; ++i) {
        if (key[i] == '"') {
            char n = key[i + 1];
            const char *with = NULL;
            switch (n) {
            case 'a':
                with = "ae";
                break;
            case 'o':
                with = "oe";
                break;
            case 'u':
                with = "ue";
                break;
            case 'A':
                with = "Ae";
                break;
            case 'O':
                with = "Oe";
                break;
            case 'U':
                with = "Ue";
                break;
            case 's':
                with = "ss";
                break;
            default:
                with = NULL;
                break;
            }
            if (with != NULL) {
                strbuf_append_text(&b, with);
                i += 1;
                *changed = true;
                continue;
            }
        }
        strbuf_append(&b, (uint8_t)key[i]);
    }
    char *r = buf_string(&b);
    strbuf_free(&b);
    return r;
}

static void coll_key_free(CollKey *k) {
    free(k->text);
    free(k->bytes);
    memset(k, 0, sizeof *k);
}

static void entry_free(Entry *e) {
    for (int i = 0; i < LEVELS; ++i) {
        free(e->sf[i]);
        free(e->af[i]);
        coll_key_free(&e->csf[i]);
        coll_key_free(&e->caf[i]);
    }
    free(e->encap);
    free(e->lpg);
}

/* The first argument, after its opening delimiter, read whole: up to the closing delimiter that balances it (a delimiter after the
 * quote or the escape does not count). False when the line ends first (said). */
static bool read_arg1(Ni *m, StrBuf *arg) {
    const Style *st = &m->st;
    int nest = 0;
    bool quoted = false;            /* the character before was a quote or an escape: this one is taken as it is */
    for (;;) {
        int c = in_get(m);
        if (c == EOF) {
            /* the buffer runs out before the input does */
            input_error(m, m->in_line, "First argument too long (max %d).\n", ARG1_MAX);
            return false;
        }
        if (quoted) {
            /* a newline too, which is not counted as a line */
            quoted = false;
        } else {
            if (c == '\n') {
                in_unget(m);
                input_error(m, m->in_line, "Incomplete first argument (premature LFD).\n");
                return false;
            }
            if (c == st->arg_close && nest == 0) {
                return true;
            }
            if (c == st->quote || c == st->escape) {
                quoted = true;
            } else if (c == st->arg_open) {
                nest += 1;
            } else if (c == st->arg_close) {
                nest -= 1;
            }
            /* -c: blanks are compressed as they are read, so that the positions of errors count what is left */
            if (m->opt->compress && (c == ' ' || c == '\t')) {
                if (arg->length == 0 || arg->data[arg->length - 1] == ' ') {
                    continue;
                }
                c = ' ';
            }
        }
        if (arg->length >= ARG1_MAX - 1) {
            input_error(m, m->in_line, "First argument too long (max %d).\n", ARG1_MAX);
            in_skip_line(m);
            return false;
        }
        strbuf_append(arg, (uint8_t)c);
    }
}

/* The first argument split into its parts. */
typedef struct {
    StrBuf sf[LEVELS];          /* the keys */
    StrBuf af[LEVELS];          /* the actual keys */
    StrBuf encap;
    bool has_actual[LEVELS];
    int level;                  /* the last level given */
} Arg1;

static void arg1_free(Arg1 *a) {
    for (int k = 0; k < LEVELS; ++k) {
        strbuf_free(&a->sf[k]);
        strbuf_free(&a->af[k]);
    }
    strbuf_free(&a->encap);
}

/* The first argument as read (`raw`) split into the keys of the levels, their actual keys and the encapsulator. False after an
 * error (said). */
static bool split_arg1(Ni *m, const StrBuf *raw, Arg1 *a) {
    const Style *st = &m->st;
    const StrBuf arg = *raw;
    bool in_actual = false;
    bool in_encap = false;
    bool ok = true;
    size_t i = 0;
    while (i < arg.length) {
        int c = arg.data[i];
        int position = (int)i + 1;
        i += 1;
        StrBuf *target = &a->sf[a->level];
        if (in_encap) {
            target = &a->encap;
        } else if (in_actual) {
            target = &a->af[a->level];
        }
        /* the quote makes the next character an ordinary one, and goes; the escape keeps a quote or an escape after it */
        if (c == st->quote) {
            if (i < arg.length) {
                strbuf_append(target, arg.data[i]);
                i += 1;
            }
            continue;
        }
        if (c == st->escape) {
            strbuf_append(target, (uint8_t)c);
            if (i < arg.length && (arg.data[i] == st->quote || arg.data[i] == st->escape)) {
                strbuf_append(target, arg.data[i]);
                i += 1;
            }
            continue;
        }
        if (c == st->level) {
            if (in_encap || a->level == LEVELS - 1) {
                input_error(m, m->in_line, "Extra `%c' at position %d of first argument.\n", c, position);
                ok = false;
                break;
            }
            a->level += 1;
            in_actual = false;
            continue;
        }
        if (c == st->actual) {
            if (in_encap || in_actual) {
                input_error(m, m->in_line, "Extra `%c' at position %d of first argument.\n", c, position);
                ok = false;
                break;
            }
            in_actual = true;
            a->has_actual[a->level] = true;
            continue;
        }
        if (c == st->encap) {
            if (in_encap) {
                input_error(m, m->in_line, "Extra `%c' at position %d of first argument.\n", c, position);
                ok = false;
                break;
            }
            in_encap = true;
            continue;
        }
        /* -c: read_arg1 compressed the blanks; one at the start of a field goes */
        if (m->opt->compress && (c == ' ' || c == '\t') && target->length == 0) {
            continue;
        }
        strbuf_append(target, (uint8_t)c);
    }
    return ok;
}

/* The keys of an entry from its first argument, once both arguments are read: spaces at the ends trimmed (-c), a level without a
 * key is an error unless it and those after it, after the first level, have no actual key either (they are then not there),
 * German umlauts (-g), the encapsulator and its range. False after an error (said). */
static bool finish_arg1(Ni *m, Arg1 *a, Entry *e) {
    const Style *st = &m->st;
    int level = a->level;
    if (m->opt->compress) {
        for (int k = 0; k <= level; ++k) {
            trim_spaces(&a->sf[k]);
            trim_spaces(&a->af[k]);
        }
        trim_spaces(&a->encap);
    }
    /* empty levels at the end, without an actual key either, are not there; then every level needs a key */
    while (level > 0 && a->sf[level].length == 0 && a->af[level].length == 0) {
        a->has_actual[level] = false;
        level -= 1;
    }
    for (int k = 0; k <= level; ++k) {
        if (a->sf[k].length == 0) {
            input_error(m, m->in_line, "Illegal null field.\n");
            return false;
        }
    }
    for (int k = 0; k < LEVELS; ++k) {
        e->sf[k] = buf_string(&a->sf[k]);
        e->af[k] = buf_string(&a->af[k]);
        if (m->opt->german && k <= level) {
            bool changed = false;
            char *g = german_key(e->sf[k], &changed);
            if (changed && !a->has_actual[k]) {
                free(e->af[k]);
                e->af[k] = e->sf[k];
                e->sf[k] = g;
            } else {
                free(e->sf[k]);
                e->sf[k] = g;
            }
        }
    }
    char *text = buf_string(&a->encap);
    const char *enc = text;
    e->kind = E_NORMAL;
    if (text[0] != 0 && (unsigned char)text[0] == st->range_open) {
        e->kind = E_OPEN;
        enc = text + 1;
    } else if (text[0] != 0 && (unsigned char)text[0] == st->range_close) {
        e->kind = E_CLOSE;
        enc = text + 1;
    }
    e->encap = xstrdup(enc);
    free(text);
    return true;
}

/* The second argument, after its opening delimiter, and what may follow it on the line. False after an error (said). */
static bool scan_arg2(Ni *m, Entry *e) {
    StrBuf page = {0};
    bool ok = true;
    bool leading = true;
    bool space_seen = false;
    for (;;) {
        int c = in_get(m);
        if (c == EOF) {
            /* the buffer runs out before the input does */
            input_error(m, m->in_line, "Second argument too long (max %d).\n", PAGE_ARG_MAX);
            ok = false;
            break;
        }
        if (c == '\n') {
            in_unget(m);
            input_error(m, m->in_line, "Incomplete second argument (premature LFD).\n");
            ok = false;
            break;
        }
        if (c == m->st.arg_close) {
            break;
        }
        if (c == ' ' || c == '\t') {
            if (!leading) {
                space_seen = true;
            }
            continue;
        }
        if (space_seen) {
            input_error(m, m->in_line, "Illegal space within numerals in second argument.\n");
            ok = false;
            break;
        }
        leading = false;
        if (page.length >= PAGE_ARG_MAX) {
            input_error(m, m->in_line, "Second argument too long (max %d).\n", PAGE_ARG_MAX);
            ok = false;
            break;
        }
        strbuf_append(&page, (uint8_t)c);
    }
    if (ok) {
        /* only blanks may follow on the line */
        for (;;) {
            int c = in_get(m);
            if (c == EOF) {
                break;
            }
            if (c == '\n') {
                in_unget(m);
                break;
            }
            if (c == ' ' || c == '\t') {
                continue;
            }
            input_error(m, m->in_line, "No closing delimiter for second argument (illegal character `%c').\n", c);
            ok = false;
            break;
        }
    }
    if (ok) {
        e->lpg = buf_string(&page);
    } else {
        in_skip_line(m);
    }
    strbuf_free(&page);
    return ok;
}

static Entry *entry_new(Ni *m) {
    if (m->nentries == m->capentries) {
        m->capentries = m->capentries * 2 + 64;
        m->entries = xrealloc(m->entries, m->capentries * sizeof *m->entries);
    }
    Entry *e = &m->entries[m->nentries];
    memset(e, 0, sizeof *e);
    return e;
}

/* Reads one input file: its entries are added. */
static void scan_input(Ni *m, const char *name, const uint8_t *data, size_t length, size_t *accepted, size_t *rejected) {
    m->in = data;
    m->in_length = length;
    m->in_pos = 0;
    m->in_name = name;
    m->in_line = 1;
    size_t ok_count = 0;
    size_t bad_count = 0;
    say(m, "Scanning input file %s...", name);
    m->dot_count = 0;
    const char *keyword = m->st.keyword;
    for (;;) {
        int c = in_get(m);
        if (c == EOF) {
            break;
        }
        if (c == '\n') {
            m->in_line += 1;
            continue;
        }
        if (c == ' ' || c == '\t') {
            continue;
        }
        /* the keyword: what comes before the first argument, blanks left out */
        StrBuf word = {0};
        strbuf_append(&word, (uint8_t)c);
        bool premature = false;
        bool at_eof = false;
        for (;;) {
            int d = in_get(m);
            if (d == EOF) {
                at_eof = true;
                break;
            }
            if (d == '\n') {
                in_unget(m);
                premature = true;
                break;
            }
            if (d == m->st.arg_open) {
                break;
            }
            if (d == ' ' || d == '\t') {
                continue;
            }
            strbuf_append(&word, (uint8_t)d);
        }
        strbuf_append(&word, 0);
        if (premature) {
            strbuf_free(&word);
            input_error(m, m->in_line, "Missing arguments -- need two (premature LFD).\n");
            bad_count += 1;
            continue;
        }
        if (at_eof) {
            strbuf_free(&word);
            input_error(m, m->in_line, "Missing arguments -- need two (premature EOF).\n");
            bad_count += 1;
            continue;
        }
        if (strcmp((const char *)word.data, keyword) != 0) {
            input_error(m, m->in_line, "Unknown index keyword %s.\n", (const char *)word.data);
            strbuf_free(&word);
            bad_count += 1;
            in_skip_line(m);
            continue;
        }
        strbuf_free(&word);
        Entry *e = entry_new(m);
        Arg1 arg1;
        memset(&arg1, 0, sizeof arg1);
        StrBuf raw = {0};
        if (!read_arg1(m, &raw)) {
            strbuf_free(&raw);
            in_skip_line(m);
            bad_count += 1;
            continue;
        }
        /* the second argument's opening delimiter, after blanks */
        int d = 0;
        for (;;) {
            d = in_get(m);
            if (d != ' ' && d != '\t') {
                break;
            }
        }
        if (d == EOF) {
            input_error(m, m->in_line, "Missing arguments -- need two (premature EOF).\n");
            strbuf_free(&raw);
            bad_count += 1;
            continue;
        }
        if (d == '\n') {
            in_unget(m);
            input_error(m, m->in_line, "Missing arguments -- need two (premature LFD).\n");
            strbuf_free(&raw);
            bad_count += 1;
            continue;
        }
        if (d != m->st.arg_open) {
            input_error(m, m->in_line, "No opening delimiter for second argument (illegal character `%c').\n", d);
            strbuf_free(&raw);
            bad_count += 1;
            in_skip_line(m);
            continue;
        }
        /* both arguments are read before the first is split and checked, then the page number */
        bool ok = scan_arg2(m, e);
        if (ok) {
            ok = split_arg1(m, &raw, &arg1);
        }
        strbuf_free(&raw);
        if (ok) {
            ok = finish_arg1(m, &arg1, e);
        }
        if (ok) {
            ok = scan_page(m, e, e->lpg);
        }
        arg1_free(&arg1);
        if (!ok) {
            entry_free(e);
            bad_count += 1;
            continue;
        }
        e->lc = m->in_line;
        e->fn = name;
        e->index = m->nentries;
        m->nentries += 1;
        ok_count += 1;
        progress_dot(m, DOT_INPUT);
    }
    say(m, "done (%zu entries accepted, %zu rejected).\n", ok_count, bad_count);
    *accepted = ok_count;
    *rejected = bad_count;
}

/* ---- sorting ---- */

enum { GROUP_SYMBOL = -1, GROUP_ALPHA = -2 };

/* A key's group: its number when it is all digits, GROUP_SYMBOL when it begins with a symbol or a digit, else GROUP_ALPHA. */
static long group_type(const char *s) {
    size_t i = 0;
    while (s[i] != 0 && is_digit((unsigned char)s[i])) {
        i += 1;
    }
    if (s[i] == 0) {
        long v = 0;
        for (size_t k = 0; s[k] != 0; ++k) {
            v = (long)(int)(uint32_t)((unsigned long)v * 10u + (unsigned long)(s[k] - '0'));
        }
        return v;
    }
    if (is_symbol((unsigned char)s[0]) || is_digit((unsigned char)s[0])) {
        return GROUP_SYMBOL;
    }
    return GROUP_ALPHA;
}

/* Whether every character of the key is a digit ("" too): makeindex's numbers (group_type). */
static bool all_digits(const char *s) {
    for (size_t i = 0; s[i] != 0; ++i) {
        if (!is_digit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

/* A key's group (group_type's), under a sort locale when `k` is not NULL: a key that is not all digits is in the letters when it
 * begins with a letter of the collation's, else in the symbols. */
static long key_group(const char *s, const CollKey *k) {
    if (k == NULL || all_digits(s)) {
        return group_type(s);
    }
    if (is_digit((unsigned char)s[0]) || !k->letter) {
        return GROUP_SYMBOL;
    }
    return GROUP_ALPHA;
}

/* The collation of two keys (0 when they collate the same). */
static int coll_compare(const CollKey *a, const CollKey *b) {
    return nutex_biber_key_compare(a->bytes, a->length, b->bytes, b->length);
}

static int cmp_bytes(const char *a, const char *b) {
    return strcmp(a, b);
}

/* -g's tie-break of two keys equal but for case: at the first difference, a lowercase letter first. */
static int german_strcmp(const unsigned char *a, const unsigned char *b) {
    size_t i = 0;
    while (a[i] == b[i]) {
        if (a[i] == 0) {
            return 0;
        }
        i += 1;
    }
    if (is_lower(a[i]) && is_upper(b[i])) {
        return -1;
    }
    if (is_upper(a[i]) && is_lower(b[i])) {
        return 1;
    }
    return (int)a[i] - (int)b[i];
}

static int compare_string(const Ni *m, const unsigned char *a, const unsigned char *b) {
    size_t i = 0;
    size_t j = 0;
    while (a[i] != 0 || b[j] != 0) {
        if (a[i] == 0) {
            return -1;
        }
        if (b[j] == 0) {
            return 1;
        }
        if (m->opt->letter) {
            if (a[i] == ' ') {
                i += 1;
            }
            if (b[j] == ' ') {
                j += 1;
            }
        }
        int al = to_lower(a[i]);
        int bl = to_lower(b[j]);
        if (al != bl) {
            return al - bl;
        }
        if (a[i] == 0) {
            break;
        }
        i += 1;
        j += 1;
    }
    if (m->opt->german) {
        return german_strcmp(a, b);
    }
    return cmp_bytes((const char *)a, (const char *)b);
}

/* Two keys of a level, `kx` and `ky` their collations (NULL without a sort locale). */
static int compare_one(const Ni *m, const char *x, const char *y, const CollKey *kx, const CollKey *ky) {
    if (x[0] == 0 && y[0] == 0) {
        return 0;
    }
    if (x[0] == 0) {
        return -1;
    }
    if (y[0] == 0) {
        return 1;
    }
    long gm = key_group(x, kx);
    long gn = key_group(y, ky);
    if (gm >= 0 && gn >= 0) {
        if (gm < gn) {
            return -1;
        }
        if (gm > gn) {
            return 1;
        }
        return 0;
    }
    if (gm >= 0) {
        if (m->opt->german) {
            return 1;
        }
        if (gn == GROUP_SYMBOL) {
            return 1;
        }
        return -1;
    }
    if (gn >= 0) {
        if (m->opt->german) {
            return -1;
        }
        if (gm == GROUP_SYMBOL) {
            return -1;
        }
        return 1;
    }
    if (gm == GROUP_SYMBOL && gn == GROUP_SYMBOL) {
        bool dx = is_digit((unsigned char)x[0]);
        bool dy = is_digit((unsigned char)y[0]);
        if (dx && !dy) {
            return 1;
        }
        if (!dx && dy) {
            return -1;
        }
        if (kx != NULL) {
            int d = coll_compare(kx, ky);
            if (d != 0) {
                return d;
            }
        }
        return cmp_bytes(x, y);
    }
    if (gm == GROUP_SYMBOL) {
        return -1;
    }
    if (gn == GROUP_SYMBOL) {
        return 1;
    }
    if (kx != NULL) {
        int d = coll_compare(kx, ky);
        if (d != 0) {
            return d;
        }
    }
    return compare_string(m, (const unsigned char *)x, (const unsigned char *)y);
}

static int compare_page(const Entry *a, const Entry *b) {
    int i = 0;
    int d = 0;
    while (i < a->count && i < b->count) {
        d = a->npg[i] - b->npg[i];
        if (d != 0) {
            return d;
        }
        i += 1;
    }
    if (a->count != b->count) {
        return a->count - b->count;
    }
    /* the same page: ordinary pages by their encapsulators, an end of an explicit range in the order read */
    if (a->kind == E_NORMAL && b->kind == E_NORMAL) {
        return strcmp(a->encap, b->encap);
    }
    if (a->index < b->index) {
        return -1;
    }
    if (a->index > b->index) {
        return 1;
    }
    return 0;
}

static int compare(Ni *m, const Entry *a, const Entry *b) {
    m->comparisons += 1;
    progress_dot(m, DOT_INPUT);
    for (int i = 0; i < LEVELS; ++i) {
        const CollKey *asf = NULL;
        const CollKey *bsf = NULL;
        const CollKey *aaf = NULL;
        const CollKey *baf = NULL;
        if (m->coll != NULL) {
            asf = &a->csf[i];
            bsf = &b->csf[i];
            aaf = &a->caf[i];
            baf = &b->caf[i];
        }
        int d = compare_one(m, a->sf[i], b->sf[i], asf, bsf);
        if (d != 0) {
            return d;
        }
        d = compare_one(m, a->af[i], b->af[i], aaf, baf);
        if (d != 0) {
            return d;
        }
    }
    return compare_page(a, b);
}

/* 4.3BSD's quicksort: median of three, partitions of fewer than THRESH elements left to a final insertion sort with a sentinel. */
enum { THRESH = 4, MTHRESH = 6 };

static void swap_entries(Entry **a, Entry **b) {
    Entry *t = *a;
    *a = *b;
    *b = t;
}

static void qst(Ni *m, Entry **base, Entry **max) {
    long lo = (long)(max - base);
    do {
        Entry **mid = base + (lo >> 1);
        Entry **i = mid;
        Entry **j = NULL;
        Entry **jj = NULL;
        Entry **tmp = NULL;
        if (lo >= MTHRESH) {
            jj = base;
            if (compare(m, *jj, *i) > 0) {
                j = jj;
            } else {
                j = i;
            }
            tmp = max - 1;
            if (compare(m, *j, *tmp) > 0) {
                if (j == jj) {
                    j = i;
                } else {
                    j = jj;
                }
                if (compare(m, *j, *tmp) < 0) {
                    j = tmp;
                }
            }
            if (j != i) {
                swap_entries(i, j);
            }
        }
        i = base;
        j = max - 1;
        for (;;) {
            while (i < mid && compare(m, *i, *mid) <= 0) {
                i += 1;
            }
            bool swapped = false;
            while (j > mid) {
                if (compare(m, *mid, *j) <= 0) {
                    j -= 1;
                    continue;
                }
                tmp = i + 1;
                if (i == mid) {
                    jj = j;
                    mid = j;
                } else {
                    jj = j;
                    j -= 1;
                }
                swapped = true;
                break;
            }
            if (!swapped) {
                if (i == mid) {
                    break;
                }
                jj = mid;
                tmp = i;
                mid = i;
                j -= 1;
            }
            swap_entries(i, jj);
            i = tmp;
        }
        j = mid;
        i = mid + 1;
        long left = (long)(j - base);
        long right = (long)(max - i);
        if (left <= right) {
            if (left >= THRESH) {
                qst(m, base, j);
            }
            base = i;
            lo = right;
        } else {
            if (right >= THRESH) {
                qst(m, i, max);
            }
            max = j;
            lo = left;
        }
    } while (lo >= THRESH);
}

static int hex_value(int c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

/* The collation of a key under the sort locale. The text collated is the key with TeX's ^^ notation of a byte (^^c3: pdfTeX
 * writes a byte it does not print so in an .idx) read as the byte, and without its blanks with -l. */
static void coll_key(const Ni *m, const char *key, CollKey *k) {
    size_t n = strlen(key);
    k->text = xmalloc(n + 1);
    k->text_length = 0;
    size_t i = 0;
    while (i < n) {
        char c = key[i];
        if (c == '^' && i + 3 < n && key[i + 1] == '^') {
            int high = hex_value((unsigned char)key[i + 2]);
            int low = -1;
            if (high >= 0) {
                low = hex_value((unsigned char)key[i + 3]);
            }
            if (high >= 0 && low >= 0) {
                k->text[k->text_length] = (char)(high * 16 + low);
                k->text_length += 1;
                i += 4;
                continue;
            }
        }
        i += 1;
        if (m->opt->letter && c == ' ') {
            continue;
        }
        k->text[k->text_length] = c;
        k->text_length += 1;
    }
    k->text[k->text_length] = 0;
    k->bytes = nutex_biber_sort_key(m->coll, k->text, k->text_length, &k->length);
    k->letter = nutex_biber_letter_group(m->coll, k->text, k->text_length, true, &k->group, NULL);
}

static void collate_entries(Ni *m) {
    for (size_t i = 0; i < m->nentries; ++i) {
        Entry *e = &m->entries[i];
        for (int lv = 0; lv < LEVELS; ++lv) {
            coll_key(m, e->sf[lv], &e->csf[lv]);
            coll_key(m, e->af[lv], &e->caf[lv]);
        }
    }
}

static void sort_entries(Ni *m, Entry **base, size_t n) {
    if (n <= 1) {
        return;
    }
    Entry **max = base + n;
    Entry **hi = NULL;
    if (n >= THRESH) {
        qst(m, base, max);
        hi = base + THRESH;
    } else {
        hi = max;
    }
    Entry **j = base;
    for (Entry **lo = base + 1; lo < hi; ++lo) {
        if (compare(m, *j, *lo) > 0) {
            j = lo;
        }
    }
    if (j != base) {
        swap_entries(base, j);
    }
    for (Entry **min = base + 1; min < max; ++min) {
        Entry **h = min;
        for (;;) {
            if (h == base) {
                /* passed the least element: the order of the entries is not consistent (an end of an explicit range on a
                 * page with ordinary pages of several encapsulators). makeindex reads before its array here; this stops. */
                h -= 1;
                m->order_broken = true;
                break;
            }
            h -= 1;
            if (compare(m, *h, *min) <= 0) {
                break;
            }
        }
        h += 1;
        if (h != min) {
            Entry *moving = *min;
            for (Entry **k = min; k > h; --k) {
                *k = *(k - 1);
            }
            *h = moving;
        }
    }
}

/* ---- writing the index ---- */

/* Writes text whose newlines makeindex does not count in its lines written (delimiters, encapsulators, page numbers, headings'
 * words). */
static void put_text(Ni *m, const char *s) {
    for (size_t i = 0; s[i] != 0; ++i) {
        strbuf_append(m->ind, (uint8_t)s[i]);
        m->col += 1;
    }
}

/* Writes text whose newlines are lines written (the preamble and postamble, items, group skips, headings' prefix and suffix, the
 * breaks of long lines). */
static void put(Ni *m, const char *s) {
    for (size_t i = 0; s[i] != 0; ++i) {
        if (s[i] == '\n') {
            m->ind_lines += 1;
        }
    }
    put_text(m, s);
}

static void put_char(Ni *m, int c) {
    char s[2] = {(char)c, 0};
    put_text(m, s);
}

/* The group of an entry's level-0 key: a symbol, a number, or a letter (its lowercase) or other character; under a sort locale,
 * a letter group of the collation. */
typedef struct {
    int kind;                   /* 0 symbols, 1 numbers, 2 a character or a letter group */
    int ch;
    uint32_t letters;           /* under a sort locale: the letter group */
    const CollKey *key;         /* under a sort locale: the key's collation (its text names the group), else NULL */
} Group;

static Group group_of(const Ni *m, const Entry *e) {
    Group g = {0, 0, 0, NULL};
    const char *key = e->sf[0];
    const CollKey *k = NULL;
    if (m->coll != NULL) {
        k = &e->csf[0];
    }
    long t = key_group(key, k);
    if (t >= 0) {
        g.kind = 1;
    } else if (t == GROUP_SYMBOL) {
        g.kind = 0;
    } else if (k != NULL) {
        g.kind = 2;
        g.letters = k->group;
        g.key = k;
    } else {
        g.kind = 2;
        g.ch = to_lower((unsigned char)key[0]);
    }
    return g;
}

static bool same_group(Group a, Group b) {
    return a.kind == b.kind && a.ch == b.ch && a.letters == b.letters;
}

static void put_heading(Ni *m, Group g) {
    if (m->st.headings_flag == 0) {
        return;
    }
    put(m, m->st.heading_prefix);
    switch (g.kind) {
    case 0:
        if (m->st.headings_flag > 0) {
            put_text(m, m->st.symhead_pos);
        } else {
            put_text(m, m->st.symhead_neg);
        }
        break;
    case 1:
        if (m->st.headings_flag > 0) {
            put_text(m, m->st.numhead_pos);
        } else {
            put_text(m, m->st.numhead_neg);
        }
        break;
    default:
        if (g.key != NULL) {
            /* the collation's name of the group: titlecased with a positive flag, else in lowercase */
            uint32_t letters = 0;
            char *heading = NULL;
            bool upper = m->st.headings_flag > 0;
            if (nutex_biber_letter_group(m->coll, g.key->text, g.key->text_length, upper, &letters, &heading)) {
                put_text(m, heading);
            }
            free(heading);
        } else if (m->st.headings_flag > 0 && is_lower(g.ch)) {
            put_char(m, g.ch - 'a' + 'A');
        } else {
            put_char(m, g.ch);
        }
        break;
    }
    put(m, m->st.heading_suffix);
}

/* An item of a page list: one page, a range from `first` to `last`, or two pages that follow each other (`pair`), written together
 * with delim_n between them. */
typedef struct {
    const Entry *first;
    const Entry *last;          /* NULL: one page */
    const char *encap;
    int pages;                  /* the pages a range spans (for the suffixes) */
    bool pair;
} PageItem;

/* The page list of a key, written as its items are made (so that a warning names the line of the index where it arose). */
typedef struct {
    Ni *m;
    int level;                  /* the level of the key */
    size_t count;               /* the items written */
} PageList;

static void item_text(const Ni *m, const PageItem *it, StrBuf *out);

/* Writes an item of the page list: after delim_n (delim_0, 1, 2 before the first), on a new line when it would pass line_max. */
static void list_add(PageList *l, const Entry *first, const Entry *last, const char *encap, int pages, bool pair) {
    Ni *m = l->m;
    PageItem it = {first, last, encap, pages, pair};
    StrBuf text = {0};
    item_text(m, &it, &text);
    strbuf_append(&text, 0);
    if (l->count == 0) {
        put_text(m, m->st.delim[l->level]);
    } else {
        put_text(m, m->st.delim_n);
    }
    if (m->col + (int)(text.length - 1) > m->st.line_max) {
        put(m, "\n");
        m->col = m->st.indent_length;
        put_text(m, m->st.indent_space);
    }
    put_text(m, (const char *)text.data);
    strbuf_free(&text);
    l->count += 1;
}

/* Whether page b follows page a: the same fields but the last, which is one more, of the same kind. */
static bool page_follows(const Entry *a, const Entry *b) {
    if (a->count != b->count) {
        return false;
    }
    for (int i = 0; i < a->count - 1; ++i) {
        if (a->npg[i] != b->npg[i]) {
            return false;
        }
    }
    if (a->types[a->count - 1] != b->types[b->count - 1]) {
        return false;
    }
    return b->npg[a->count - 1] == a->npg[a->count - 1] + 1;
}

static bool page_same(const Entry *a, const Entry *b) {
    if (a->count != b->count) {
        return false;
    }
    for (int i = 0; i < a->count; ++i) {
        if (a->npg[i] != b->npg[i]) {
            return false;
        }
    }
    return true;
}

static void page_text(const Ni *m, const char *encap, const char *page, StrBuf *out) {
    bool has_encap = encap[0] != 0;
    if (has_encap) {
        strbuf_append_text(out, m->st.encap_prefix);
        strbuf_append_text(out, encap);
        strbuf_append_text(out, m->st.encap_infix);
    }
    strbuf_append_text(out, page);
    if (has_encap) {
        strbuf_append_text(out, m->st.encap_suffix);
    }
}

/* The text of a page item. */
static void item_text(const Ni *m, const PageItem *it, StrBuf *out) {
    if (it->last == NULL) {
        page_text(m, it->encap, it->first->lpg, out);
        return;
    }
    bool has_encap = it->encap[0] != 0;
    if (has_encap) {
        strbuf_append_text(out, m->st.encap_prefix);
        strbuf_append_text(out, it->encap);
        strbuf_append_text(out, m->st.encap_infix);
    }
    strbuf_append_text(out, it->first->lpg);
    const char *suffix = NULL;
    if (it->pair) {
        strbuf_append_text(out, m->st.delim_n);
        strbuf_append_text(out, it->last->lpg);
    } else if (it->pages == 2 && m->st.suffix_2p[0] != 0) {
        suffix = m->st.suffix_2p;
    } else if (it->pages == 3 && m->st.suffix_3p[0] != 0) {
        suffix = m->st.suffix_3p;
    } else if (it->pages >= 3 && m->st.suffix_mp[0] != 0) {
        suffix = m->st.suffix_mp;
    }
    if (suffix != NULL) {
        strbuf_append_text(out, suffix);
    } else if (!it->pair) {
        strbuf_append_text(out, m->st.delim_r);
        strbuf_append_text(out, it->last->lpg);
    }
    if (has_encap) {
        strbuf_append_text(out, m->st.encap_suffix);
    }
}

/* A run of pages: pages that follow each other with one encapsulator, or an explicit range and the pages that follow it. */
typedef struct {
    const Entry *first;         /* NULL: none */
    const Entry *last;
    const Entry *extra;         /* the page of an extra range opening since last, if any: the kind of the next page is checked
                                 * against it, not against last */
    bool explicit_range;        /* it holds an explicit range: one closed, or one open with a page after its opening */
    bool open;                  /* an explicit range in it is not closed yet */
} Run;

static void run_flush(Ni *m, Run *r, PageList *l) {
    if (r->first == NULL) {
        return;
    }
    const Entry *a = r->first;
    const Entry *b = r->last;
    const char *encap = a->encap;
    r->first = NULL;
    r->last = NULL;
    if (page_same(a, b)) {
        list_add(l, a, NULL, encap, 1, false);
        return;
    }
    int k = a->count - 1;
    int span = b->npg[k] - a->npg[k] + 1;
    if (r->explicit_range) {
        list_add(l, a, b, encap, span, false);
        return;
    }
    if (span == 2 && m->st.suffix_2p[0] == 0) {
        list_add(l, a, b, encap, span, true);
        return;
    }
    list_add(l, a, b, encap, span, false);
}

/* A page e in an open explicit range r: when its first field is of another kind than the page before it (the range's last, or
 * an extra opening after that), or it has other fields before its last than the range's first page, the range so far is
 * written and goes on from e (false). */
/* Whether page e may end the open range r after the page `before`: *other_kind when its first field is of another kind than
 * before's, *cross when it has other fields before its last than the range's first page. */
static bool range_fits(const Run *r, const Entry *before, const Entry *e, bool *other_kind, bool *cross) {
    const Entry *start = r->first;
    *cross = start->count != e->count;
    int k = e->count - 1;
    for (int i = 0; i < k && !*cross; ++i) {
        if (start->npg[i] != e->npg[i]) {
            *cross = true;
        }
    }
    *other_kind = before->types[0] != e->types[0];
    return !*other_kind && !*cross;
}

/* Whether the open range r, with the extra opening `extra` (NULL: none), is written as a range when it ends unclosed or is broken:
 * when the extra opening is on another page than the range's last, with the fields of the range's first page before its last (as
 * makeindex does). */
static bool extra_makes_range(const Run *r, const Entry *extra) {
    if (extra == NULL) {
        return false;
    }
    if (page_same(r->last, extra)) {
        return false;
    }
    bool other_kind = false;
    bool cross = true;
    (void)range_fits(r, r->last, extra, &other_kind, &cross);
    return !cross;
}

static bool range_take(Ni *m, Run *r, const Entry *e, PageList *l) {
    const Entry *before = r->last;
    if (r->extra != NULL) {
        before = r->extra;
    }
    bool other_kind = false;
    bool cross = false;
    (void)range_fits(r, before, e, &other_kind, &cross);
    const Entry *extra = r->extra;
    r->extra = NULL;
    if (!other_kind && !cross) {
        r->last = e;
        r->explicit_range = true;
        return true;
    }
    if (extra_makes_range(r, extra)) {
        r->explicit_range = true;
    }
    run_flush(m, r, l);
    if (other_kind) {
        output_warning(m, e, "Illegal range formation: starting & ending pages are of different types.\n");
    } else {
        output_warning(m, e, "Illegal range formation: starting & ending pages cross chap/sec breaks.\n");
    }
    r->first = e;
    r->last = e;
    r->explicit_range = false;
    r->open = true;
    return false;
}

/* Whether e continues the run r: the same encapsulator, and the same page as its last or (without -r) the one after it. */
static bool run_continues(const Ni *m, const Run *r, const Entry *e) {
    if (r->first == NULL) {
        return false;
    }
    if (strcmp(r->first->encap, e->encap) != 0) {
        return false;
    }
    if (page_same(r->last, e)) {
        return true;
    }
    return !m->opt->no_ranges && page_follows(r->last, e);
}

/* An ordinary page out of an open range, or a range closing with no range open (`unmatched`, said after the run before it is
 * written). */
static void page_normal(Ni *m, Run *r, const Entry *e, PageList *l, bool unmatched) {
    if (r->first != NULL && page_same(r->last, e)) {
        if (strcmp(r->first->encap, e->encap) == 0) {
            if (unmatched) {
                output_warning(m, e, "Unmatched range closing operator %c.\n", m->st.range_close);
            }
            /* the same page (by its numbers) ends the run, as it is written */
            r->last = e;
            return;
        }
        run_flush(m, r, l);
        output_warning(m, e, "Conflicting entries: multiple encaps for the same page under same key.\n");
    } else if (run_continues(m, r, e)) {
        if (unmatched) {
            output_warning(m, e, "Unmatched range closing operator %c.\n", m->st.range_close);
        }
        r->last = e;
        return;
    } else {
        run_flush(m, r, l);
    }
    if (unmatched) {
        output_warning(m, e, "Unmatched range closing operator %c.\n", m->st.range_close);
    }
    r->first = e;
    r->last = e;
    r->explicit_range = false;
    r->open = false;
}

/* The pages of a key being made into its page list. */
typedef struct {
    PageList list;
    Run r;
    const Entry *opening;       /* the opening of the open explicit range */
    const Entry *last_normal;   /* the last ordinary page taken */
    size_t taken;               /* the entries not passed over */
} Pages;

/* Whether a and b are ordinary pages, the same page with the same encapsulator. */
static bool same_normal(const Entry *a, const Entry *b) {
    if (a->kind != E_NORMAL || b->kind != E_NORMAL) {
        return false;
    }
    if (!page_same(a, b)) {
        return false;
    }
    return strcmp(a->encap, b->encap) == 0;
}

/* The next entry of the key's pages. */
static void pages_entry(Ni *m, Pages *pages, const Entry *e) {
    PageList *l = &pages->list;
    /* an ordinary page just as the last ordinary page taken is passed over */
    if (e->kind == E_NORMAL) {
        const Entry *before = pages->last_normal;
        bool same = before != NULL && same_normal(before, e);
        pages->last_normal = e;
        if (same) {
            return;
        }
    }
    pages->taken += 1;
    Run r = pages->r;
    const Entry *opening = pages->opening;
    {
        switch (e->kind) {
        case E_OPEN:
            if (r.open) {
                /* its page is not in the range, but the kind of the next page is checked against it */
                output_warning(m, e, "Extra range opening operator %c.\n", m->st.range_open);
                r.extra = e;
                break;
            }
            if (r.first != NULL && page_same(r.last, e) && strcmp(r.first->encap, e->encap) != 0) {
                run_flush(m, &r, l);
                output_warning(m, e, "Conflicting entries: multiple encaps for the same page under same key.\n");
            } else if (run_continues(m, &r, e)) {
                r.last = e;
                r.open = true;
                opening = e;
                break;
            } else {
                run_flush(m, &r, l);
            }
            r.first = e;
            r.last = e;
            r.explicit_range = false;
            r.open = true;
            opening = e;
            break;
        case E_CLOSE:
            if (!r.open) {
                page_normal(m, &r, e, l, true);
                break;
            }
            const Entry *range_first = r.first;
            bool taken = range_take(m, &r, e, l);
            if (taken && e->encap[0] != 0 && strcmp(e->encap, range_first->encap) != 0) {
                output_warning(m, e, "Range closing operator has an inconsistent encapsulator %s.\n", e->encap);
            }
            /* a range that could not take its closing page goes on from that page, as an ordinary one */
            r.open = false;
            break;
        case E_NORMAL:
            if (r.open) {
                const Entry *range_first = r.first;
                bool taken = range_take(m, &r, e, l);
                if (taken && e->encap[0] != 0 && strcmp(e->encap, range_first->encap) != 0) {
                    list_add(l, e, NULL, e->encap, 1, false);
                    output_warning(m, e, "Inconsistent page encapsulator %s within range.\n", e->encap);
                }
                break;
            }
            page_normal(m, &r, e, l, false);
            break;
        }
    }
    pages->r = r;
    pages->opening = opening;
}

/* The end of the key's pages: the rest of the page list is written. */
static void pages_end(Ni *m, Pages *pages, bool last_key) {
    if (pages->r.open) {
        output_warning(m, pages->opening, "Unmatched range opening operator %c.\n", m->st.range_open);
        /* (unless its key is the last, as makeindex does) */
        if (extra_makes_range(&pages->r, pages->r.extra) && !last_key) {
            pages->r.explicit_range = true;
        }
    }
    run_flush(m, &pages->r, &pages->list);
    m->col = 0;
    if (pages->list.count > 0) {
        put_text(m, m->st.delim_t);
    }
}

/* Whether entries a and b have the same keys at levels below `level`. */
static bool same_keys(const Entry *a, const Entry *b, int levels) {
    for (int i = 0; i < levels; ++i) {
        if (strcmp(a->sf[i], b->sf[i]) != 0 || strcmp(a->af[i], b->af[i]) != 0) {
            return false;
        }
    }
    return true;
}

static int entry_levels(const Entry *e) {
    int n = 1;
    while (n < LEVELS && e->sf[n][0] != 0) {
        n += 1;
    }
    return n;
}

typedef enum { ITEM_NO_PAGES, ITEM_ONE_ENTRY, ITEM_ENTRIES } ItemPages;

/* The item string after an item of the level above: `one` when that had one entry, `none` when it had no pages, else `several`. */
static const char *item_after(const char *one, const char *none, const char *several, ItemPages above) {
    switch (above) {
    case ITEM_ONE_ENTRY:
        return one;
    case ITEM_NO_PAGES:
        return none;
    case ITEM_ENTRIES:
        return several;
    }
    return several;
}

static void gen_index(Ni *m) {
    say(m, "Generating output file %s...", m->ind_name);
    m->dot_count = 0;
    put(m, m->st.preamble);
    if (m->start_page != NULL) {
        put_text(m, m->st.setpage_prefix);
        put_text(m, m->start_page);
        put_text(m, m->st.setpage_suffix);
        m->ind_lines += m->setpage_lines;
    }
    size_t n = m->nentries;
    const Entry *prev = NULL;           /* the first entry of the previous key */
    /* what the last item written at each level had: item_01 and item_12 follow an item of one entry, item_x1 and item_x2 one of
     * no pages, item_1 and item_2 one of several entries */
    ItemPages level_pages[LEVELS] = {ITEM_NO_PAGES, ITEM_NO_PAGES, ITEM_NO_PAGES};
    int prev_level = -1;                /* the level of the last item written */
    /* the end of a key's pages is made when the next key is reached; an entry's progress dot comes after it */
    Pages pages;
    memset(&pages, 0, sizeof pages);
    size_t k = 0;
    while (k < n) {
        const Entry *e = m->sorted[k];
        size_t end = k + 1;
        int levels = entry_levels(e);
        while (end < n && same_keys(e, m->sorted[end], LEVELS)) {
            end += 1;
        }
        if (prev != NULL) {
            pages_end(m, &pages, false);
        }
        /* the first level that differs from the previous key */
        int first = 0;
        bool new_group = true;
        if (prev != NULL) {
            while (first < levels && strcmp(prev->sf[first], e->sf[first]) == 0 && strcmp(prev->af[first], e->af[first]) == 0) {
                first += 1;
            }
            if (first == 0) {
                Group a = group_of(m, prev);
                Group b = group_of(m, e);
                if (!same_group(a, b)) {
                    put(m, m->st.group_skip);
                    put_heading(m, b);
                } else {
                    new_group = false;
                }
            } else {
                new_group = false;
            }
        } else {
            put_heading(m, group_of(m, e));
        }
        for (int lv = first; lv < levels; ++lv) {
            /* the width of a line of pages is counted from the item's text, its newlines included; the first item after a
             * page list in the same group counts from that list's delim_t */
            if (lv > first || new_group) {
                m->col = 0;
            }
            if (lv == 0) {
                put(m, m->st.item[0]);
            } else if (lv == 1) {
                if (prev_level == 0) {
                    put(m, item_after(m->st.item_01, m->st.item_x1, m->st.item[1], level_pages[0]));
                } else {
                    put(m, m->st.item[1]);
                }
            } else {
                if (prev_level == 1) {
                    put(m, item_after(m->st.item_12, m->st.item_x2, m->st.item[2], level_pages[1]));
                } else {
                    put(m, m->st.item[2]);
                }
            }
            if (e->af[lv][0] != 0) {
                put_text(m, e->af[lv]);
            } else {
                put_text(m, e->sf[lv]);
            }
            level_pages[lv] = ITEM_NO_PAGES;
            prev_level = lv;
        }
        memset(&pages, 0, sizeof pages);
        pages.list.m = m;
        pages.list.level = levels - 1;
        for (size_t q = k; q < end; ++q) {
            pages_entry(m, &pages, m->sorted[q]);
            progress_dot(m, DOT_INPUT);
        }
        if (pages.taken == 1) {
            level_pages[levels - 1] = ITEM_ONE_ENTRY;
        } else {
            level_pages[levels - 1] = ITEM_ENTRIES;
        }
        prev = e;
        k = end;
    }
    if (prev != NULL) {
        pages_end(m, &pages, true);
    }
    put(m, m->st.postamble);
    if (m->res->warnings == 1) {
        say(m, "done (%d lines written, %zu warning).\n", m->ind_lines, m->res->warnings);
    } else {
        say(m, "done (%d lines written, %zu warnings).\n", m->ind_lines, m->res->warnings);
    }
}

/* ---- -p ---- */

/* The page after the last one the document's transcript names ("[N" searching back), or false when there is none. */
static bool last_source_page(const uint8_t *log, size_t length, long *page) {
    size_t i = length;
    while (i > 0) {
        i -= 1;
        if (log[i] != '[') {
            continue;
        }
        size_t k = i + 1;
        if (k < length && is_digit(log[k])) {
            long v = 0;
            while (k < length && is_digit(log[k])) {
                v = v * 10 + (log[k] - '0');
                k += 1;
            }
            *page = v;
            return true;
        }
    }
    return false;
}

/* ---- the run ---- */

static char *with_suffix(const char *base, const char *suffix) {
    size_t n = strlen(base) + strlen(suffix) + 1;
    char *r = xmalloc(n);
    snprintf(r, n, "%s%s", base, suffix);
    return r;
}

/* The base name of an input file: its name without the last extension. */
static char *base_name(const char *name) {
    char *b = xstrdup(name);
    char *slash = strrchr(b, '/');
    char *dot = strrchr(b, '.');
    if (dot != NULL && (slash == NULL || dot > slash)) {
        *dot = 0;
    }
    return b;
}

static bool has_extension(const char *name) {
    const char *slash = strrchr(name, '/');
    const char *dot = strrchr(name, '.');
    return dot != NULL && (slash == NULL || dot > slash);
}

bool nuindex_parse_args(int count, char **args, NiOptions *o, StrBuf *message) {
    memset(o, 0, sizeof *o);
    const char **inputs = xcalloc((size_t)count + 1, sizeof *inputs);
    size_t ninputs = 0;
    for (int i = 0; i < count; ++i) {
        const char *a = args[i];
        if (a[0] != '-') {
            inputs[ninputs] = a;
            ninputs += 1;
            continue;
        }
        if (a[1] == 0) {
            /* "-": the input is stdin, and what follows is not read */
            o->from_stdin = true;
            break;
        }
        for (size_t k = 1; a[k] != 0; ++k) {
            char c = a[k];
            switch (c) {
            case 'c':
                o->compress = true;
                break;
            case 'g':
                o->german = true;
                break;
            case 'i':
                o->from_stdin = true;
                break;
            case 'l':
                o->letter = true;
                break;
            case 'q':
                o->quiet = true;
                break;
            case 'r':
                o->no_ranges = true;
                break;
            case 'L':
                o->locale = true;
                break;
            case 'T':
                strbuf_printf(message, "Not implemented: nuindex -T (the ordering of Thai)\n");
                free(inputs);
                o->inputs = NULL;
                return false;
            case 's':
            case 'o':
            case 't':
            case 'p':
            case 'U': {
                if (a[k + 1] != 0 || i + 1 >= count) {
                    switch (c) {
                    case 's':
                        strbuf_printf(message, "Expected -s <stylefile>\n");
                        break;
                    case 'U':
                        strbuf_printf(message, "Expected -U <language>\n");
                        break;
                    case 'o':
                        strbuf_printf(message, "Expected -o <ind>\n");
                        break;
                    case 't':
                        strbuf_printf(message, "Expected -t <logfile>\n");
                        break;
                    default:
                        strbuf_printf(message, "Expected -p <num>\n");
                        break;
                    }
                    strbuf_append_text(message, USAGE);
                    free(inputs);
                    return false;
                }
                i += 1;
                switch (c) {
                case 's':
                    o->style = args[i];
                    break;
                case 'o':
                    o->output = args[i];
                    break;
                case 't':
                    o->transcript = args[i];
                    break;
                case 'U':
                    o->sort_locale = args[i];
                    break;
                default:
                    o->start_page = args[i];
                    break;
                }
                k = strlen(a) - 1;
                break;
            }
            default:
                strbuf_printf(message, "Unknown option -%c.\n", c);
                strbuf_append_text(message, USAGE);
                free(inputs);
                return false;
            }
        }
    }
    o->inputs = inputs;
    o->ninputs = ninputs;
    return true;
}

/* Whether a sort locale is one nuindex takes: letters, digits, '-' and '_', at most SORT_LOCALE_MAX of them. */
static bool sort_locale_valid(const char *language) {
    size_t n = strlen(language);
    if (n == 0 || n > SORT_LOCALE_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)language[i];
        bool ok = is_lower(c) || is_upper(c) || is_digit(c) || c == '-' || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* The collator of the sort locale (m->coll), said in the transcript; a fatal error when it cannot be made. */
static void make_collator(Ni *m, const char *language) {
    if (!sort_locale_valid(language)) {
        fatal(m, "Invalid sort locale `%s' (letters, digits, - and _, at most %d).\n", language, SORT_LOCALE_MAX);
        return;
    }
    char error[512];
    m->coll = nutex_biber_collator_new(language, error, sizeof error);
    if (m->coll == NULL) {
        fatal(m, "Cannot sort by the Unicode collation of %s: %s.\n", language, error);
        return;
    }
    const char *tailoring = nutex_biber_collator_locale(m->coll);
    if (strcmp(tailoring, "default") == 0) {
        say(m, "Sorting by the Unicode collation of %s (no tailoring: the default order).\n", language);
    } else {
        say(m, "Sorting by the Unicode collation of %s (tailoring %s).\n", language, tailoring);
    }
}

void nuindex_result_free(NiResult *r) {
    strbuf_free(&r->terminal);
    strbuf_free(&r->out);
    strbuf_free(&r->ind);
    strbuf_free(&r->ilg);
    free(r->ind_path);
    free(r->ilg_path);
    memset(r, 0, sizeof *r);
}

void nuindex_run(const NiOptions *opt, const uint8_t *stdin_data, size_t stdin_length, const NiIO *io, NiResult *res) {
    memset(res, 0, sizeof *res);
    Ni m;
    memset(&m, 0, sizeof m);
    m.opt = opt;
    m.io = io;
    m.res = res;
    /* a message begins a line of its own after a progress dot, and at the start; no phase sets it */
    m.dot = true;
    style_default(&m.st);
    offsets_default(m.page_offset);
    for (int i = 0; i < PAGE_FIELDS; ++i) {
        m.field_types[i] = -1;
    }
    m.setpage_lines = 2;
    /* the input files, each as named, else with .idx added */
    size_t nfiles = opt->ninputs;
    char **paths = xcalloc(nfiles + 1, sizeof *paths);
    uint8_t **datas = xcalloc(nfiles + 1, sizeof *datas);
    size_t *lengths = xcalloc(nfiles + 1, sizeof *lengths);
    char **names = xcalloc(nfiles + 1, sizeof *names);
    uint8_t *style_data = NULL;
    size_t style_length = 0;
    char *style_path = NULL;
    uint8_t *log_data = NULL;
    size_t log_length = 0;
    char *base = NULL;
    if (!opt->from_stdin) {
        for (size_t i = 0; i < nfiles && !m.fatal; ++i) {
            const char *name = opt->inputs[i];
            char *path = NULL;
            if (io->find(io->context, NI_FIND_INPUT, name, &path, &datas[i], &lengths[i])) {
                names[i] = xstrdup(name);
                paths[i] = path;
                continue;
            }
            if (has_extension(name)) {
                fatal(&m, "Input index file %s not found.\n", name);
                break;
            }
            char *with = with_suffix(name, ".idx");
            if (io->find(io->context, NI_FIND_INPUT, with, &path, &datas[i], &lengths[i])) {
                names[i] = with;
                paths[i] = path;
                continue;
            }
            fatal(&m, "Couldn't find input index file %s nor %s.\n", name, with);
            free(with);
        }
    }
    if (!m.fatal && opt->style != NULL) {
        if (!io->find(io->context, NI_FIND_STYLE, opt->style, &style_path, &style_data, &style_length)) {
            fatal(&m, "Index style file %s not found.\n", opt->style);
        }
    }
    bool use_stdin = opt->from_stdin || nfiles == 0;
    if (!m.fatal) {
        /* the names of the outputs */
        if (!use_stdin) {
            base = base_name(names[0]);
        }
        if (opt->output != NULL) {
            res->ind_path = xstrdup(opt->output);
        } else if (!use_stdin) {
            res->ind_path = with_suffix(base, ".ind");
        }
        if (opt->transcript != NULL) {
            res->ilg_path = xstrdup(opt->transcript);
        } else if (!use_stdin) {
            res->ilg_path = with_suffix(base, ".ilg");
        }
        m.ind_is_stdout = res->ind_path == NULL;
        m.ilg_is_terminal = res->ilg_path == NULL;
        if (m.ind_is_stdout) {
            m.ind_name = "stdout";
        } else {
            m.ind_name = res->ind_path;
        }
        if (m.ilg_is_terminal) {
            m.ilg_name = "stderr";
        } else {
            m.ilg_name = res->ilg_path;
        }
        /* the files are made at once, before anything is read */
        res->ilg_made = !m.ilg_is_terminal;
        res->ind_made = !m.ind_is_stdout;
        if (m.ind_is_stdout) {
            m.ind = &res->out;
        } else {
            m.ind = &res->ind;
        }
        if (opt->start_page != NULL) {
            const char *p = opt->start_page;
            bool relative = strcmp(p, "any") == 0 || strcmp(p, "odd") == 0 || strcmp(p, "even") == 0;
            if (relative) {
                char *log_name = NULL;
                if (base != NULL) {
                    log_name = with_suffix(base, ".log");
                } else {
                    log_name = xstrdup("stdin.log");
                }
                char *log_path = NULL;
                if (!io->find(io->context, NI_FIND_LOG, log_name, &log_path, &log_data, &log_length)) {
                    fatal(&m, "Source log file %s not found.\n", log_name);
                } else {
                    long page = 0;
                    if (last_source_page(log_data, log_length, &page)) {
                        page += 1;
                        if (strcmp(p, "odd") == 0 && page % 2 == 0) {
                            page += 1;
                        } else if (strcmp(p, "even") == 0 && page % 2 != 0) {
                            page += 1;
                        }
                        char text[32];
                        snprintf(text, sizeof text, "%ld", page);
                        m.start_page = xstrdup(text);
                    }
                }
                free(log_path);
                free(log_name);
            } else {
                m.start_page = xstrdup(p);
            }
        }
    }
    if (!m.fatal) {
        say(&m, "%s", BANNER);
        if (opt->style != NULL) {
            scan_style(&m, style_path, style_data, style_length);
        }
        if (opt->german && m.st.quote == '"') {
            fatal(&m, "Option -g invalid, quote character must be different from '%c'.\n", '"');
        }
    }
    if (!m.fatal) {
        const char *language = opt->sort_locale;
        if (language == NULL && m.st.sort_locale[0] != 0) {
            language = m.st.sort_locale;
        }
        if (language != NULL) {
            make_collator(&m, language);
        }
    }
    if (!m.fatal) {
        size_t total_ok = 0;
        size_t total_bad = 0;
        size_t files_read = 0;
        if (use_stdin) {
            size_t ok_count = 0;
            size_t bad_count = 0;
            scan_input(&m, "stdin", stdin_data, stdin_length, &ok_count, &bad_count);
            total_ok += ok_count;
            total_bad += bad_count;
            files_read += 1;
        } else {
            for (size_t i = 0; i < nfiles; ++i) {
                size_t ok_count = 0;
                size_t bad_count = 0;
                scan_input(&m, names[i], datas[i], lengths[i], &ok_count, &bad_count);
                total_ok += ok_count;
                total_bad += bad_count;
                files_read += 1;
            }
        }
        if (files_read > 1) {
            say(&m, "Overall %zu files read (%zu entries accepted, %zu rejected).\n", files_read, total_ok, total_bad);
        }
        res->entries = total_ok;
        res->rejected = total_bad;
        if (m.nentries == 0) {
            say(&m, "Nothing written in %s.\n", m.ind_name);
        } else {
            m.sorted = xmalloc(m.nentries * sizeof *m.sorted);
            for (size_t i = 0; i < m.nentries; ++i) {
                m.sorted[i] = &m.entries[i];
            }
            if (m.coll != NULL) {
                collate_entries(&m);
            }
            say(&m, "Sorting entries...");
            m.dot_count = 0;
            sort_entries(&m, m.sorted, m.nentries);
            say(&m, "done (%ld comparisons).\n", m.comparisons);
            gen_index(&m);
            say(&m, "Output written in %s.\n", m.ind_name);
        }
        say(&m, "Transcript written in %s.\n", m.ilg_name);
    }
    for (size_t i = 0; i < m.nentries; ++i) {
        entry_free(&m.entries[i]);
    }
    free(m.entries);
    free(m.sorted);
    for (size_t i = 0; i < nfiles; ++i) {
        free(paths[i]);
        free(datas[i]);
        free(names[i]);
    }
    free(paths);
    free(datas);
    free(lengths);
    free(names);
    free(style_data);
    free(style_path);
    free(log_data);
    free(base);
    free(m.start_page);
    style_free(&m.st);
    nutex_biber_collator_free(m.coll);
}
