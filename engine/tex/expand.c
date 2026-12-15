/* Expansion: macros, conditionals, \expandafter, \csname, \the and the convert primitives. */
#include "tex.h"
#include "font.h"
#include "otfont.h"

#include <stdlib.h>
#include <string.h>


bool is_expandable(int cmd) { return IS_EXPANDABLE(cmd); }

static bool tok_is_left_brace(Token t) { return !TOK_IS_CS(t) && TOK_CAT(t) == CAT_LEFT_BRACE; }
static bool tok_is_right_brace(Token t) { return !TOK_IS_CS(t) && TOK_CAT(t) == CAT_RIGHT_BRACE; }

static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }

/* ---- strings to tokens, \the, convert ---- */

/* str_toks in a Unicode document: the string is UTF-8 (what printing into a string writes there). Out of line, so that str_toks of an 8-bit
 * document saves no registers for it. */
static __attribute__((noinline)) TokList *str_toks_utf8(const StrBuf *text) {
    size_t count = 0;
    size_t i = 0;
    while (i < text->length) {
        int n = 1;
        utf8_decode(text->data + i, text->length - i, &n, NULL);
        i += (size_t)n;
        count += 1;
    }
    TokList *list = toklist_alloc(count);
    list->marks = MARKS_NONE;
    i = 0;
    for (size_t k = 0; k < count; ++k) {
        int n = 1;
        uint32_t c = utf8_decode(text->data + i, text->length - i, &n, NULL);
        i += (size_t)n;
        if (c == ' ') {
            list->tokens[k] = TOK_CHAR(CAT_SPACER, ' ');
        } else {
            list->tokens[k] = TOK_CHAR(CAT_OTHER, c);
        }
    }
    return list;
}

/* The characters of a string, as TeX's str_toks makes them: a space is a space token, any other character of category 12. */
TokList *str_toks(const TexState *s, const StrBuf *text) {
    if (s->unicode) {
        return str_toks_utf8(text);
    }
    TokList *list = toklist_alloc(text->length);
    list->marks = MARKS_NONE;           /* (characters only) */
    for (size_t i = 0; i < text->length; ++i) {
        uint8_t c = text->data[i];
        if (c == ' ') {
            list->tokens[i] = TOK_CHAR(CAT_SPACER, ' ');
        } else {
            list->tokens[i] = TOK_CHAR(CAT_OTHER, c);
        }
    }
    return list;
}

/* ---- line marks (docs/tex-core-roadmap.md 5.27) ----
 *
 * A line mark stands for the decimal digits of a root-file line number. It is turned into them where a list is read
 * (begin_token_list), printed (show_token_list) or compared (\ifx), and each time the cell of its line is read, so that a piece that
 * looked at the digits depends on the line's number. */

/* The decimal digits of a line number (at least 1), into `digits` (at least LINE_DIGITS_MAX bytes); returns how many. */
size_t line_number_digits(long line, char *digits) {
    char reversed[LINE_DIGITS_MAX];
    size_t n = 0;
    do {
        reversed[n] = (char)('0' + line % 10);
        n += 1;
        line /= 10;
    } while (line > 0 && n < LINE_DIGITS_MAX);
    for (size_t i = 0; i < n; ++i) {
        digits[i] = reversed[n - 1 - i];
    }
    return n;
}

/* The digits of the line a mark names, into `digits` (at least LINE_DIGITS_MAX bytes); returns how many. Reads the line's cell. */
size_t line_mark_digits(TexState *s, Token mark, char *digits) {
    uint32_t id = TOK_LINE_MARK_ID(mark);
    Value stored = cell_get(s, CELL(REGION_LINE, id));
    if (stored <= 0) {
        tex_fatal(s, "internal error: a line mark names a line that is not in the source (mark %u)", (unsigned)id);
    }
    return line_number_digits((long)(stored - 1), digits);
}

/* The same without reading the cell: only for a mark printed into the transcript that the recorder keeps as the mark
 * (rec_print_mark), whose digits are made again from the cell wherever the transcript is laid out. */
size_t line_mark_digits_unread(TexState *s, Token mark, char *digits) {
    uint32_t id = TOK_LINE_MARK_ID(mark);
    Value stored = cell_peek(s, CELL(REGION_LINE, id));
    if (stored <= 0) {
        tex_fatal(s, "internal error: a line mark names a line that is not in the source (mark %u)", (unsigned)id);
    }
    return line_number_digits((long)(stored - 1), digits);
}

/* The list with every line mark replaced by its digits (characters of category 12, what \the makes). Takes the caller's reference to
 * `list` and returns one to the new list. */
TokList *line_marks_resolve(TexState *s, TokList *list) {
    size_t length = 0;
    for (uint32_t i = 0; i < list->length; ++i) {
        Token t = list->tokens[i];
        if (TOK_IS_LINE_MARK(t)) {
            char digits[LINE_DIGITS_MAX];
            length += line_mark_digits(s, t, digits);
        } else {
            length += 1;
        }
    }
    TokList *out = toklist_alloc(length);
    out->marks = MARKS_NONE;
    size_t k = 0;
    for (uint32_t i = 0; i < list->length; ++i) {
        Token t = list->tokens[i];
        if (!TOK_IS_LINE_MARK(t)) {
            out->tokens[k] = t;
            k += 1;
            continue;
        }
        char digits[LINE_DIGITS_MAX];
        size_t n = line_mark_digits(s, t, digits);
        for (size_t d = 0; d < n; ++d) {
            out->tokens[k] = TOK_CHAR(CAT_OTHER, (uint8_t)digits[d]);
            k += 1;
        }
    }
    toklist_release(list);
    return out;
}

/* The tokens of a list one by one, with each line mark as its digits. */
typedef struct { const TokList *list; uint32_t index; char digits[LINE_DIGITS_MAX]; size_t ndigits, next_digit; } MarkWalk;

static bool mark_walk_next(TexState *s, MarkWalk *w, Token *out) {
    if (w->next_digit < w->ndigits) {
        *out = TOK_CHAR(CAT_OTHER, (uint8_t)w->digits[w->next_digit]);
        w->next_digit += 1;
        return true;
    }
    if (w->index >= w->list->length) {
        return false;
    }
    Token t = w->list->tokens[w->index];
    w->index += 1;
    if (!TOK_IS_LINE_MARK(t)) {
        *out = t;
        return true;
    }
    w->ndigits = line_mark_digits(s, t, w->digits);
    w->next_digit = 1;
    *out = TOK_CHAR(CAT_OTHER, (uint8_t)w->digits[0]);
    return true;
}

/* Whether two lists that are not the same interned list are equal as TeX sees them: only when a line mark of one stands for
 * digits that the other has (or a mark of its own makes). */
bool line_marks_equal(TexState *s, TokList *a, TokList *b) {
    if (!toklist_has_marks(a) && !toklist_has_marks(b)) {
        return false;
    }
    MarkWalk x = {a, 0, {0}, 0, 0};
    MarkWalk y = {b, 0, {0}, 0, 0};
    for (;;) {
        Token tx = 0;
        Token ty = 0;
        bool more_x = mark_walk_next(s, &x, &tx);
        bool more_y = mark_walk_next(s, &y, &ty);
        if (more_x != more_y) {
            return false;
        }
        if (!more_x) {
            return true;
        }
        if (tx != ty) {
            return false;
        }
    }
}

static TokList *the_toks_of_token(TexState *s);

TokList *the_toks(TexState *s) {
    if (s->cur_chr & 1) {                                   /* \unexpanded or \detokenize */
        long c = s->cur_chr;
        TokBuf *text = tb_new(s);
        scan_general_text(s, text);
        TokList *result;
        if (c == 1) {
            result = toklist_from_buf(text);
            result->marks = MARKS_NONE;         /* (what the mouth gives never holds a line mark) */
        } else {
            StrBuf *out = sb_new(s);
            StrBuf *saved = s->capture;
            s->capture = out;
            show_token_list(s, text->data, text->length, 10000000);
            s->capture = saved;
            result = str_toks(s, out);
            sb_free(s, out);
        }
        tb_free(s, text);
        return result;
    }
    get_x_token(s);
    return the_toks_of_token(s);
}

/* \the in an expanding text (\edef, \xdef, \message, \write, \special, \mark ...), whose tokens scan_toks appends as they are:
 * the number of the line being read, of the root file or of the included file the unit began in, becomes a line mark there
 * (docs/tex-core-roadmap.md 5.27, 5.32), which nothing reads as a number before it is turned into digits (and the line's cell
 * read). Everything else is the_toks. */
TokList *the_toks_in_text(TexState *s) {
    if (s->cur_chr & 1) {
        return the_toks(s);
    }
    get_x_token(s);
    if (s->cur_cmd == CMD_LAST_ITEM && s->cur_chr == LI_INPUTLINENO) {
        Token mark = rec_line_mark(s);
        if (mark != 0) {
            TokList *list = toklist_new(&mark, 1);
            list->marks = MARKS_SOME;
            return list;
        }
    }
    return the_toks_of_token(s);
}

/* The rest of \the, after its first token has been read (cur_cmd): the value as tokens. */
static TokList *the_toks_of_token(TexState *s) {
    scan_something_internal(s, TOK_VAL, false);
    if (s->cur_val_level >= IDENT_VAL) {
        if (s->cur_val_level == IDENT_VAL) {
            Token t = TOK_CS((NameId)s->cur_val);
            return toklist_new(&t, 1);
        }
        TokList *l = toktab_get(s, (uint32_t)s->cur_val);
        return toklist_retain(l);
    }
    StrBuf *out = sb_new(s);
    StrBuf *saved = s->capture;
    s->capture = out;
    switch (s->cur_val_level) {
    case INT_VAL: print_int(s, s->cur_val); break;
    case DIMEN_VAL: print_scaled(s, s->cur_val); print_str(s, "pt"); break;
    case GLUE_VAL: print_spec(s, glue_get(s, s->cur_val), "pt"); break;
    case MU_VAL: print_spec(s, glue_get(s, s->cur_val), "mu"); break;
    }
    s->capture = saved;
    TokList *result = str_toks(s, out);
    sb_free(s, out);
    return result;
}

void ins_the_toks(TexState *s) {
    TokList *l = the_toks(s);
    if (l->length) ins_list(s, l); else toklist_release(l);
}

void conv_toks(TexState *s) {
    int c = (int)s->cur_chr;
    if (c >= CONV_XETEXREVISION && xetex_convert(s, c)) {
        return;
    }
    StrBuf *out = sb_new(s);
    switch (c) {
    case CONV_NUMBER: case CONV_ROMAN: scan_int(s); break;
    case CONV_STRING: case CONV_MEANING: {
        int saved = s->scanner_status;
        s->scanner_status = SCAN_NORMAL;
        get_token(s);
        s->scanner_status = saved;
        break;
    }
    case CONV_FONTNAME: scan_font_ident(s); break;
    default: break;
    }
    StrBuf *saved = s->capture;
    s->capture = out;
    switch (c) {
    case CONV_NUMBER: print_int(s, s->cur_val); break;
    case CONV_ROMAN: print_roman_int(s, s->cur_val); break;
    case CONV_STRING:
        if (s->cur_cs != NAME_NONE) {
            print_cs_plain(s, s->cur_cs);
        } else if (s->unicode) {
            print_code(s, (int)s->cur_chr);     /* (the character in UTF-8: print_char would keep its low byte) */
        } else {
            print_char(s, (int)s->cur_chr);
        }
        break;
    case CONV_MEANING: print_meaning(s); break;
    case CONV_FONTNAME: print_font_name(s, s->cur_val); break;
    case CONV_ETEXREVISION: print_str(s, ".6"); break;
    case CONV_JOBNAME: print_str(s, s->jobname); break;
    default:
        if (c >= CONV_PDFTEXREVISION) {
            s->capture = saved;
            pdf_convert(s, c, out);
            saved = s->capture;
        }
        break;
    }
    s->capture = saved;
    TokList *l = str_toks(s, out);
    sb_free(s, out);
    if (l->length) ins_list(s, l); else toklist_release(l);
}

bool primitive_name_meaning(const TexState *s, NameId id, int *cmd, long *chr) {
    if (id == NAME_NONE || id < NAME_SINGLE_BASE) {
        return false;
    }
    size_t length;
    const uint8_t *text = name_text(&s->names, id, &length);
    char spelling[64];
    /* All supported primitive spellings fit this buffer; arbitrary document
     * control sequences need not. Embedded NULs cannot name a primitive. */
    if (length >= sizeof spelling || memchr(text, 0, length)) {
        return false;
    }
    memcpy(spelling, text, length);
    spelling[length] = 0;
    return prim_original(s, spelling, cmd, chr);
}

static void pdf_primitive(TexState *s) {
    int status = s->scanner_status;
    s->scanner_status = SCAN_NORMAL;
    get_token(s);
    s->scanner_status = status;
    int command;
    long operand;
    if (!primitive_name_meaning(s, s->cur_cs, &command, &operand)) {
        return;
    }
    s->cur_cmd = command;
    s->cur_chr = operand;
    if (is_expandable(command)) {
        expand(s);
        return;
    }
    if (s->cur_cs > LINE_MARK_ID_MAX) {
        overflow(s, "primitive token names", LINE_MARK_ID_MAX);
    }
    s->cur_tok = TOK_ORIGINAL(s->cur_cs);
    back_input(s);
}

/* ---- conditionals ---- */

static void push_cond(TexState *s) {
    s->cond = xgrow(s->cond, &s->cond_capacity, s->cond_length + 1, sizeof *s->cond, 16);
    s->cond[s->cond_length].limit = s->if_limit;
    s->cond[s->cond_length].cur_if = s->cur_if;
    s->cond[s->cond_length].line = s->if_line;
    ++s->cond_length;
    s->cur_if = (int)s->cur_chr;
    s->if_limit = IF_CODE;
    s->if_line = current_line_raw(s);         /* flagged as a use of the line only where it is printed */
}

void pop_cond(TexState *s) {
    CondEntry *e = &s->cond[--s->cond_length];
    if (s->cond_length < s->box_cond_low) {
        s->box_cond_low = s->cond_length;
    }
    if (s->cond_length < s->unit_cond_low) {
        s->unit_cond_low = s->cond_length;
    }
    s->if_line = e->line;
    s->cur_if = e->cur_if;
    s->if_limit = e->limit;
}

/* saved = the stack depth right after this conditional was pushed */
static void change_if_limit(TexState *s, int l, size_t saved) {
    if (saved == s->cond_length) s->if_limit = l;
    else s->cond[saved].limit = l;
}

/* The line number of the innermost file. A unit that looks at it cannot be replayed once the
 * source above it has gained or lost lines (record.c). */
long current_line_raw(TexState *s) {
    if (s->input_file == 0) {
        return 0;
    }
    return s->input[s->input_file - 1].line_number;
}

/* True when the innermost file was open when the running unit began (its line number depends on text above the unit's start, which
 * the unit did not read: lines added there move it). A file the unit opened itself has the numbers of the lines the unit read. Without
 * a recorder, the root file is the one old file. (roadmap 5.31) */
bool current_line_is_old(const TexState *s) {
    return s->input_file != 0 && s->input_file <= s->unit_files;
}

/* The line number of the innermost file, looked at. Only a line of a file the unit began in moves when lines are added above it: the
 * number of a line of a file the unit opened, or of a \scantokens text, depends on that text alone, which the unit read. */
long current_line(TexState *s) {
    if (current_line_is_old(s)) {
        s->unit_uses_line = true;
    }
    return current_line_raw(s);
}

void pass_text(TexState *s) {
    int saved = s->scanner_status;
    s->scanner_status = SCAN_SKIPPING;
    long l = 0;
    s->skip_line = current_line_raw(s);
    for (;;) {
        mouth_skip_plain(s);
        get_next(s);
        if (s->cur_cmd == CMD_FI_OR_ELSE) {
            if (l == 0) break;
            if (s->cur_chr == FI_CODE) --l;
        } else if (s->cur_cmd == CMD_IF_TEST) ++l;
    }
    s->scanner_status = saved;
    if (int_par(s, INT_TRACINGIFS) > 0) show_cur_cmd_chr(s);
}

void insert_relax(TexState *s) {
    s->cur_tok = TOK_CS(s->cur_cs);
    back_input(s);
    s->cur_tok = TOK_CS(s->frozen_relax);
    back_input(s);
    s->input[s->input_length - 1].token_type = TT_INSERTED;
}

static inline void get_x_token_or_active_char(TexState *s) {
    get_x_token(s);
    if (s->cur_cmd == CMD_RELAX && s->cur_chr == NO_EXPAND_FLAG) {
        s->cur_cmd = CAT_ACTIVE;
        s->cur_chr = name_active_char(&s->names, TOK_CS_ID(s->cur_tok));
    }
}

/* Looks up the characters collected after \csname (or \ifcsname) as a control sequence. */
#define CS_CHARS_ON_STACK 256

/* A Unicode document: the name is the UTF-8 encoding of the characters. */
static __attribute__((noinline)) NameId lookup_cs_chars_utf8(TexState *s, const TokBuf *chars, bool create) {
    /* on the stack when it is short (nearly always), else in a buffer of their own (nothing between the allocation and the free can
     * jump out) */
    uint8_t local[4 * CS_CHARS_ON_STACK];
    local[0] = 0;               /* (the compiler cannot see that the bytes of an empty name are not read) */
    uint8_t *text = local;
    if (chars->length > CS_CHARS_ON_STACK) {
        text = xmalloc(4 * chars->length + 1);
    }
    size_t length = 0;
    for (size_t i = 0; i < chars->length; ++i) {
        length += (size_t)utf8_encode(TOK_CODE(chars->data[i]), text + length);
    }
    NameId id;
    if (create) {
        id = name_lookup(&s->names, text, length);
    } else {
        id = name_find(&s->names, text, length);
    }
    if (text != local) {
        free(text);
    }
    return id;
}

static NameId lookup_cs_chars(TexState *s, const TokBuf *chars, bool create) {
    /* the name's bytes: on the stack when it is short (nearly always), else in a buffer of their own (nothing between the
     * allocation and the free can jump out) */
    if (s->unicode) {
        return lookup_cs_chars_utf8(s, chars, create);
    }
    uint8_t local[CS_CHARS_ON_STACK];
    local[0] = 0;               /* (the compiler cannot see that the bytes of an empty name are not read) */
    uint8_t *text = local;
    size_t length = chars->length;
    if (length > CS_CHARS_ON_STACK) {
        text = xmalloc(length);
    }
    for (size_t i = 0; i < length; ++i) {
        text[i] = (uint8_t)TOK_CODE(chars->data[i]);
    }
    NameId id;
    if (create) {
        id = name_lookup(&s->names, text, length);
    } else {
        id = name_find(&s->names, text, length);
    }
    if (text != local) {
        free(text);
    }
    return id;
}

/* mouth_take_plain stops before the right brace that would bring its count of open braces to zero; a name has no such brace,
 * so the count starts where no list of tokens can bring it down to one. */
#define CSNAME_BRACE_DEPTH (1L << 40)

static void collect_csname(TexState *s, TokBuf *chars) {
    bool saved_in = s->is_in_csname;
    s->is_in_csname = true;
    do {
        /* the characters that get_x_token would hand over one by one; a brace is a character like any other here */
        long depth = CSNAME_BRACE_DEPTH;
        mouth_take_plain(s, chars, &depth, TAKE_NO_TOKEN, TAKE_NO_TOKEN, TAKE_NO_CS | TAKE_NO_MEMORY_CHECK);
        get_x_token(s);
        if (s->cur_cs == NAME_NONE) tokbuf_push(chars, s->cur_tok);
    } while (s->cur_cs == NAME_NONE);
    s->is_in_csname = saved_in;
    if (s->cur_cmd != CMD_END_CS_NAME) {
        print_err(s, "Missing ");
        print_esc_lit(s, "endcsname");
        print_str(s, " inserted");
        back_error_end(s);
    }
}


void conditional(TexState *s) {
    bool b = false;
    if (int_par(s, INT_TRACINGIFS) > 0 && int_par(s, INT_TRACINGCOMMANDS) <= 1) show_cur_cmd_chr(s);
    push_cond(s);
    size_t save_cond = s->cond_length;
    bool is_unless = s->cur_chr >= UNLESS_CODE;
    int this_if = (int)(s->cur_chr % UNLESS_CODE);
    bool common_ending = false;

    switch (this_if) {
    case IF_CHAR_CODE: case IF_CAT_CODE: {
        long m, n;
        get_x_token_or_active_char(s);
        long top = max_char_code(s);
        if (s->cur_cmd > CAT_ACTIVE || s->cur_cmd < 1 || s->cur_chr > top || s->cur_chr < 0) { m = CMD_RELAX; n = top + 1; }
        else { m = s->cur_cmd; n = s->cur_chr; }
        get_x_token_or_active_char(s);
        if (s->cur_cmd > CAT_ACTIVE || s->cur_cmd < 1 || s->cur_chr > top || s->cur_chr < 0) { s->cur_cmd = CMD_RELAX; s->cur_chr = top + 1; }
        b = this_if == IF_CHAR_CODE ? n == s->cur_chr : m == s->cur_cmd;
        break;
    }
    case IF_INT_CODE: case IF_DIM_CODE: case IF_PDFABSNUM_CODE: case IF_PDFABSDIM_CODE: {
        bool dim = this_if == IF_DIM_CODE || this_if == IF_PDFABSDIM_CODE;
        bool absolute = this_if >= IF_PDFABSNUM_CODE;
        CmpTrace trace;
        rec_cmp_begin(s, &trace);
        if (dim) scan_normal_dimen(s); else scan_int(s);
        rec_cmp_operand(s, &trace, 0, s->cur_val);
        long n = absolute ? labs(s->cur_val) : s->cur_val;
        do get_x_token(s); while (s->cur_cmd == CAT_SPACER);
        int r;
        if (s->cur_tok >= TOK_CHAR(CAT_OTHER, '<') && s->cur_tok <= TOK_CHAR(CAT_OTHER, '>'))
            r = (int)(s->cur_tok - TOK_CHAR(CAT_OTHER, 0));
        else {
            print_err(s, "Missing = inserted for ");
            print_cmd_chr(s, CMD_IF_TEST, this_if);
            back_error_end(s);
            r = '=';
        }
        if (dim) scan_normal_dimen(s); else scan_int(s);
        rec_cmp_operand(s, &trace, 1, s->cur_val);
        long v = absolute ? labs(s->cur_val) : s->cur_val;
        b = r == '<' ? n < v : r == '=' ? n == v : n > v;
        rec_cmp_end(s, &trace, 2, (char)r, absolute, b);
        break;
    }
    case IF_ODD_CODE: {
        CmpTrace trace;
        rec_cmp_begin(s, &trace);
        scan_int(s);
        rec_cmp_operand(s, &trace, 0, s->cur_val);
        b = (s->cur_val & 1) != 0;
        rec_cmp_end(s, &trace, 1, 'o', false, b);
        break;
    }
    case IF_VMODE_CODE: b = abs(s->mode) == VMODE_ID; break;
    case IF_HMODE_CODE: b = abs(s->mode) == HMODE_ID; break;
    case IF_MMODE_CODE: b = abs(s->mode) == MMODE_ID; break;
    case IF_INNER_CODE: b = s->mode < 0; break;
    case IF_VOID_CODE: case IF_HBOX_CODE: case IF_VBOX_CODE: {
        long n = scan_register_num(s);
        const Node *box = box_fetch(s, n);
        if (this_if == IF_VOID_CODE) b = box == NULL;
        else if (this_if == IF_HBOX_CODE) b = box && box->type == N_HLIST;
        else b = box && box->type == N_VLIST;
        break;
    }
    case IFX_CODE: {
        int saved = s->scanner_status;
        s->scanner_status = SCAN_NORMAL;
        bool watch = s->proj.watch;                 /* (an argument of one token may be the body of a macro read whole: 5.51) */
        int from_first = -1;
        int from_second = -1;
        get_next(s);
        if (watch) {
            from_first = rec_proj_ifx_param(s);
        }
        int p = s->cur_cmd;
        long q = s->cur_chr;
        Token first = s->cur_tok;
        get_next(s);
        if (watch) {
            from_second = rec_proj_ifx_param(s);
        }
        bool decided = true;
        bool by_marks = false;
        b = ifx_same_plain(p, q, s->cur_cmd, s->cur_chr, &decided);
        if (!decided) {
            /* unequal tokens, unless a line mark stands for the digits of the other body (5.27) */
            TokList *second_list = toktab_get(s, (uint32_t)s->cur_chr);
            TokList *first_list = toktab_get(s, (uint32_t)q);
            b = line_marks_equal(s, second_list, first_list);
            if (toklist_has_marks(second_list) || toklist_has_marks(first_list)) {
                by_marks = true;
            }
        }
        if (watch) {
            rec_proj_ifx(s, from_first, from_second, first, p, q, s->cur_tok, s->cur_cmd, s->cur_chr, b, by_marks);
        }
        s->scanner_status = saved;
        break;
    }
    case IF_EOF_CODE: {
        long n = scan_four_bit_int(s);
        b = read_state(s, n) == READ_CLOSED;
        break;
    }
    case IF_TRUE_CODE: b = true; break;
    case IF_FALSE_CODE: b = false; break;
    case IF_DEF_CODE: {
        int saved = s->scanner_status;
        s->scanner_status = SCAN_NORMAL;
        get_next(s);
        b = s->cur_cmd != CMD_UNDEFINED;
        s->scanner_status = saved;
        break;
    }
    case IF_CS_CODE: {
        TokBuf *chars = tb_new(s);
        collect_csname(s, chars);
        /* A name that has never been seen is a name whose meaning is undefined. It is entered in the table
         * all the same: whether the table already knows it must not change which cells the test reads. */
        NameId id = lookup_cs_chars(s, chars, true);
        tb_free(s, chars);
        b = MEANING_CMD(cell_get(s, CELL(REGION_MEANING, id))) != CMD_UNDEFINED;
        break;
    }
    case IF_FONT_CHAR_CODE: {
        scan_font_ident(s);
        long f = s->cur_val;
        long c = scan_char_num(s);
        if (font_of(s, f)->ot != NULL) {
            b = otfont_char_glyph(s, f, (uint32_t)c) > 0;       /* XeTeX: whether the cmap maps it */
            break;
        }
        b = font_has_char(font_of(s, f), (int)c);
        break;
    }
    case IF_IN_CSNAME_CODE: b = s->is_in_csname; break;
    case IF_PDFPRIMITIVE_CODE: {
        int status = s->scanner_status;
        s->scanner_status = SCAN_NORMAL;
        get_token(s);
        s->scanner_status = status;
        int command;
        long operand;
        b = primitive_name_meaning(s, s->cur_cs, &command, &operand) &&
            s->cur_cmd == command && s->cur_chr == operand;
        break;
    }
    case IF_CASE_CODE: {
        long n = scan_int(s);
        if (int_par(s, INT_TRACINGCOMMANDS) > 1) {
            bool old = begin_diagnostic(s);
            print_str(s, "{case ");
            print_int(s, n);
            print_char(s, '}');
            end_diagnostic(s, false, old);
        }
        while (n != 0) {
            pass_text(s);
            if (s->cond_length == save_cond) {
                if (s->cur_chr == OR_CODE) --n;
                else { common_ending = true; break; }
            } else if (s->cur_chr == FI_CODE) pop_cond(s);
        }
        if (!common_ending) {
            change_if_limit(s, OR_CODE, save_cond);
            return;
        }
        break;
    }
    default: break;
    }

    if (!common_ending) {
        if (is_unless) b = !b;
        if (int_par(s, INT_TRACINGCOMMANDS) > 1) {
            bool old = begin_diagnostic(s);
            print_str(s, b ? "{true}" : "{false}");
            end_diagnostic(s, false, old);
        }
        if (b) {
            change_if_limit(s, ELSE_CODE, save_cond);
            return;
        }
        for (;;) {
            pass_text(s);
            if (s->cond_length == save_cond) {
                if (s->cur_chr != OR_CODE) break;
                print_err(s, "Extra ");
                print_esc_lit(s, "or");
                error_end(s);
            } else if (s->cur_chr == FI_CODE) pop_cond(s);
        }
    }
    if (s->cur_chr == FI_CODE) pop_cond(s);
    else s->if_limit = FI_CODE;
}

/* ---- macros ---- */

static bool tok_special(Token t, int kind) { return !TOK_IS_CS(t) && TOK_CAT(t) == 0 && TOK_SPECIAL_KIND(t) == (Token)kind; }
static bool is_match_or_end(Token t) { return tok_special(t, SPEC_MATCH) || tok_special(t, SPEC_END_MATCH); }

/* The token that ends the scan of an argument early: \\par, unless the macro is \\long. */
static Token par_stop(const TexState *s, Token par_token) {
    if (s->long_state == CMD_LONG_CALL) {
        return TAKE_NO_TOKEN;
    }
    return par_token;
}

/* An argument as it lies in the `args` buffer of its call. */
typedef struct { size_t start, length; } ArgSpan;

/* \\tracingmacros: "#n<-" and the argument. */
static void trace_argument(TexState *s, int match_chr, int n, const Token *tokens, size_t length) {
    bool old = begin_diagnostic(s);
    print_nl(s, "");
    print_code(s, match_chr);
    print_int(s, n);
    print_str(s, "<-");
    show_token_list(s, tokens, length, 1000);
    end_diagnostic(s, false, old);
}

/* TeX's "report a runaway argument and abort": a \\par where the macro is not \\long. */
static void runaway_abort(TexState *s, long unbalance) {
    if (s->long_state == CMD_CALL) {
        runaway(s);
        print_err(s, "Paragraph ended before ");
        print_cs_plain(s, s->warning_index);
        print_str(s, " was complete");
        back_error_end(s);
    }
    s->align_state -= unbalance;
}

/* TeX's "report an extra right brace and goto continue": the \\par inserted here ends the argument at the next token. */
static void extra_brace_error(TexState *s, Token par_token) {
    back_input(s);
    print_err(s, "Argument of ");
    print_cs_plain(s, s->warning_index);
    print_str(s, " has an extra }");
    ++s->align_state;
    s->long_state = CMD_CALL;
    s->cur_tok = par_token;
    ins_error_end(s);
}

/* TeX's "contribute an entire group to the current parameter", its left brace in cur_tok: the group is appended to args with
 * both braces. False when a \\par ended it in a macro that is not \\long (reported). */
static bool scan_group_argument(TexState *s, TokBuf *args, Token par_token) {
    const bool logging = s->proj.logging;      /* (read once: only rec_proj_log turns it off, and then ignores the rest) */
    long unbalance = 1;
    tok_push(s, args, s->cur_tok);
    for (;;) {
        size_t before = args->length;
        mouth_take_plain(s, args, &unbalance, par_stop(s, par_token), TAKE_NO_TOKEN, TAKE_THROUGH_CLOSE);
        if (logging) {
            rec_proj_log(s, args->data + before, args->length - before);
            if (unbalance == 0) {
                rec_proj_log(s, &s->cur_tok, 1);        /* (the closing brace, read and not appended) */
            }
        }
        if (unbalance == 0) {
            break;
        }
        get_token(s);
        if (logging) {
            rec_proj_log(s, &s->cur_tok, 1);
        }
        if (s->cur_tok == par_token && s->long_state != CMD_LONG_CALL) {
            runaway_abort(s, unbalance);
            return false;
        }
        if (tok_is_left_brace(s->cur_tok)) {
            unbalance += 1;
        } else if (tok_is_right_brace(s->cur_tok)) {
            unbalance -= 1;
            if (unbalance == 0) {
                break;
            }
        }
        tok_push(s, args, s->cur_tok);
    }
    tok_push(s, args, s->cur_tok);          /* the closing brace (cur_tok in both ways out of the loop) */
    return true;
}

/* Whether every parameter of the parameter text at L is undelimited (#1#2...), as for most macros: each argument is then one
 * token or one group after any spaces, and scan_undelimited reads them without the matching of delimiters. */
static bool parameters_undelimited(const Token *L) {
    size_t r = 0;
    while (tok_special(L[r], SPEC_MATCH)) {
        r += 1;
    }
    return tok_special(L[r], SPEC_END_MATCH);
}

/* The arguments of a macro whose parameters are all undelimited; what scan_delimited does for such a parameter text, step by step:
 * a token equal to the delimiter (a match token) never comes, no part of a delimiter is ever pending, a space before an argument
 * is skipped, a \\par of a macro that is not \\long ends the call, a right brace is the error "extra }", and each argument is one
 * token or one group without its braces. False when the call was ended by a runaway argument (reported). */
static bool scan_undelimited(TexState *s, const Token *L, size_t *r, TokBuf *args, ArgSpan *spans, int *n, Token par_token) {
    const bool logging = s->proj.logging;      /* (read once: only rec_proj_log turns it off, and then ignores the rest) */
    while (tok_special(L[*r], SPEC_MATCH)) {
        int match_chr = TOK_SPEC_CODE(L[*r]);
        *r += 1;
        size_t start = args->length;
        s->runaway_start = start;
        for (;;) {
            get_token(s);
            if (logging) {
                rec_proj_log(s, &s->cur_tok, 1);
            }
            if (s->cur_tok == par_token && s->long_state != CMD_LONG_CALL) {
                runaway_abort(s, 0);
                return false;
            }
            if (tok_is_right_brace(s->cur_tok)) {
                extra_brace_error(s, par_token);
                continue;
            }
            if (s->cur_tok == TOK_CHAR(CAT_SPACER, ' ')) {
                continue;
            }
            break;
        }
        ArgSpan span;
        if (tok_is_left_brace(s->cur_tok)) {
            if (!scan_group_argument(s, args, par_token)) {
                return false;
            }
            span.start = start + 1;
            span.length = args->length - start - 2;
        } else {
            tok_push(s, args, s->cur_tok);
            span.start = start;
            span.length = 1;
        }
        spans[*n] = span;
        *n += 1;
        if (int_par(s, INT_TRACINGMACROS) > 0) {
            trace_argument(s, match_chr, *n, args->data + span.start, span.length);
        }
    }
    return true;
}

/* TeX's "scan a parameter until its delimiter string has been found; or, if s=null, simply scan the delimiter string", for any
 * parameter text. The tokens of each argument are appended to args, one argument after the other. False when the call was
 * ended by an error (reported). */
static bool scan_delimited(TexState *s, const Token *L, size_t *r_io, TokBuf *args, ArgSpan *spans, int *n, Token par_token) {
    const bool logging = s->proj.logging;      /* (read once: only rec_proj_log turns it off, and then ignores the rest) */
    size_t r = *r_io;
    long unbalance = 0;
    long m = 0;
    bool s_null = false;
    size_t sp = 0;                                  /* TeX's s: the delimiter start */
    int match_chr = '#';
    size_t start = args->length;
    bool ok = true;
    do {
        args->length = start;
        s->runaway_start = start;
        if (!tok_special(L[r], SPEC_MATCH)) {
            s_null = true;
        } else {
            match_chr = TOK_SPEC_CODE(L[r]);
            sp = r + 1;
            r = sp;
            s_null = false;
            m = 0;
        }
    continue_:
        get_token(s);
        if (logging) {
            rec_proj_log(s, &s->cur_tok, 1);
        }
        if (s->cur_tok == L[r]) {
            ++r;
            if (is_match_or_end(L[r])) {
                if (tok_is_left_brace(s->cur_tok)) {
                    --s->align_state;
                }
                goto found;
            }
            goto continue_;
        }
        if (s_null || sp != r) {
            if (s_null) {
                print_err(s, "Use of ");
                print_cs_plain(s, s->warning_index);
                print_str(s, " doesn't match its definition");
                error_end(s);
                ok = false;
                goto done;
            }
            size_t t = sp;
            do {
                tok_push(s, args, L[t]);
                ++m;
                size_t u = t + 1;
                size_t v = sp;
                for (;;) {
                    if (u == r) {
                        if (s->cur_tok != L[v]) {
                            break;
                        }
                        r = v + 1;
                        goto continue_;
                    }
                    if (L[u] != L[v]) {
                        break;
                    }
                    ++u;
                    ++v;
                }
                ++t;
            } while (t != r);
            r = sp;
        }
        if (s->cur_tok == par_token && s->long_state != CMD_LONG_CALL) {
            runaway_abort(s, unbalance);
            ok = false;
            goto done;
        }
        if (tok_is_left_brace(s->cur_tok)) {
            if (!scan_group_argument(s, args, par_token)) {
                ok = false;
                goto done;
            }
        } else if (tok_is_right_brace(s->cur_tok)) {
            extra_brace_error(s, par_token);
            goto continue_;
        } else {
            if (s->cur_tok == TOK_CHAR(CAT_SPACER, ' ') && is_match_or_end(L[r])) {
                goto continue_;
            }
            tok_push(s, args, s->cur_tok);
        }
        ++m;
        if (!is_match_or_end(L[r])) {
            if (r == sp && !s_null) {
                /* a delimited parameter with no part of its delimiter matched: the tokens up to the next brace, \\par or
                 * first token of the delimiter belong to the argument one by one */
                long no_depth = 0;
                size_t taken = mouth_take_plain(s, args, &no_depth, par_stop(s, par_token), L[r], TAKE_NO_BRACES);
                if (logging) {
                    rec_proj_log(s, args->data + args->length - taken, taken);
                }
                m += (long)taken;
            }
            goto continue_;
        }
    found:
        if (!s_null) {
            /* the scanned tokens become the argument (without the braces around a single group); the next one is scanned after it */
            ArgSpan span;
            span.start = start;
            span.length = args->length - start;
            if (m == 1 && span.length >= 2 && tok_is_left_brace(args->data[start]) && tok_is_right_brace(args->data[args->length - 1])) {
                span.start = start + 1;
                span.length -= 2;
            }
            spans[*n] = span;
            *n += 1;
            start = args->length;
            if (int_par(s, INT_TRACINGMACROS) > 0) {
                trace_argument(s, match_chr, *n, args->data + span.start, span.length);
            }
        }
    } while (!tok_special(L[r], SPEC_END_MATCH));
done:
    *r_io = r;
    return ok;
}

/* \ifx of two tokens read as (cmd, chr), when the outcome follows from those alone: not the same command, a primitive or character,
 * or the same body (macro bodies are interned: equal text is equal index). `decided` is false otherwise: two macros of the same kind
 * with other bodies are equal only when a line mark stands for the digits of the other body (5.27), which the caller works out. */
bool ifx_same_plain(int first_cmd, long first_chr, int second_cmd, long second_chr, bool *decided) {
    *decided = true;
    if (second_cmd != first_cmd) {
        return false;
    }
    if (second_cmd < CMD_CALL) {
        return second_chr == first_chr;
    }
    if (second_chr == first_chr) {
        return true;
    }
    *decided = false;
    return false;
}

/* ---- the matching on an array of tokens (roadmap 5.51) ----
 *
 * What scan_delimited, scan_undelimited and scan_group_argument do, step by step, with the tokens taken from an array instead of the
 * input: the recorder runs it on the body of a macro and the tokens that followed it, to see whether a call that read a macro's body
 * whole would read another body to the same end with the same arguments. Every way the live matching reports an error (a \par in a
 * call that is not \long, an extra right brace, a use that does not match its definition) is a failure here, and so is running out of
 * tokens. scan_undelimited is scan_delimited's own path for parameters that are all undelimited (a space before an argument is
 * skipped, a group is one argument without its braces), so one routine stands for both. mouth_take_plain only takes in bulk what the
 * token-by-token loop would take. */

typedef struct { const Token *in; size_t n, pos; } MatchInput;

/* The next token, or false when they are used up or it is a special token (category 0), which no input of a live matching holds. */
static bool match_next(MatchInput *m, Token *t) {
    if (m->pos >= m->n) {
        return false;
    }
    *t = m->in[m->pos];
    m->pos += 1;
    if (!TOK_IS_CS(*t) && TOK_CAT(*t) == 0) {
        return false;
    }
    return true;
}

static void match_push(MatchBuf *b, Token t) {
    b->data = xgrow(b->data, &b->capacity, b->length + 1, sizeof *b->data, 64);
    b->data[b->length] = t;
    b->length += 1;
}

/* scan_group_argument: the group that begins with left brace `open`, appended with both braces. */
static bool match_group(MatchInput *in, MatchBuf *args, Token open, bool is_long, Token par_token) {
    long unbalance = 1;
    match_push(args, open);
    for (;;) {
        Token t = 0;
        if (!match_next(in, &t)) {
            return false;
        }
        if (t == par_token && !is_long) {
            return false;
        }
        if (tok_is_left_brace(t)) {
            unbalance += 1;
        } else if (tok_is_right_brace(t)) {
            unbalance -= 1;
            if (unbalance == 0) {
                match_push(args, t);
                return true;
            }
        }
        match_push(args, t);
    }
}

/* TeX's "if the current token is the next of the delimiter that was partly matched, go on; else put back what of the delimiter is
 * not the start of another match of it": the part matched so far (sp to r) is appended to the argument token by token, until a shorter
 * part of it followed by `t` is again a start of the delimiter. True with *r moved when `t` goes on with such a part. */
static bool match_backtrack(const Token *L, size_t sp, size_t *r, Token t, MatchBuf *args, long *m) {
    size_t q = sp;
    do {
        match_push(args, L[q]);
        *m += 1;
        size_t u = q + 1;
        size_t v = sp;
        for (;;) {
            if (u == *r) {
                if (t != L[v]) {
                    break;
                }
                *r = v + 1;
                return true;
            }
            if (L[u] != L[v]) {
                break;
            }
            u += 1;
            v += 1;
        }
        q += 1;
    } while (q != *r);
    *r = sp;
    return false;
}

bool macro_match_tokens(const Token *L, bool is_long, Token par_token, const Token *input, size_t n, MatchBuf *args, MatchSpan *spans,
                        int *count) {
    MatchInput in;
    in.in = input;
    in.n = n;
    in.pos = 0;
    size_t r = 0;
    long m = 0;
    bool s_null = false;
    size_t sp = 0;
    args->length = 0;
    size_t start = 0;
    *count = 0;
    do {
        args->length = start;
        if (!tok_special(L[r], SPEC_MATCH)) {
            s_null = true;
        } else {
            sp = r + 1;
            r = sp;
            s_null = false;
            m = 0;
        }
        for (;;) {
            Token t = 0;
            if (!match_next(&in, &t)) {
                return false;
            }
            if (t == L[r]) {
                r += 1;
                if (is_match_or_end(L[r])) {
                    break;
                }
                continue;
            }
            if (s_null) {
                return false;               /* ("Use of ... doesn't match its definition") */
            }
            if (sp != r) {
                if (match_backtrack(L, sp, &r, t, args, &m)) {
                    continue;
                }
            }
            if (t == par_token && !is_long) {
                return false;               /* (a runaway argument) */
            }
            if (tok_is_left_brace(t)) {
                if (!match_group(&in, args, t, is_long, par_token)) {
                    return false;
                }
            } else if (tok_is_right_brace(t)) {
                return false;               /* ("Argument of ... has an extra }") */
            } else {
                if (t == TOK_CHAR(CAT_SPACER, ' ') && is_match_or_end(L[r])) {
                    continue;
                }
                match_push(args, t);
            }
            m += 1;
            if (is_match_or_end(L[r])) {
                break;
            }
        }
        if (!s_null) {
            if (*count >= PROJ_PARAMS) {
                return false;
            }
            MatchSpan span;
            span.start = start;
            span.length = args->length - start;
            if (m == 1 && span.length >= 2 && tok_is_left_brace(args->data[start]) && tok_is_right_brace(args->data[args->length - 1])) {
                span.start = start + 1;
                span.length -= 2;
            }
            spans[*count] = span;
            *count += 1;
            start = args->length;
        }
    } while (!tok_special(L[r], SPEC_END_MATCH));
    return in.pos == n;
}

void macro_call(TexState *s) {
    if (s->unit_calls < UINT32_MAX) {
        s->unit_calls += 1;                 /* (the work of the running unit, for a loop checkpoint: roadmap 5.94) */
    }
    sync_expansion_begins(s);
    if (s->cur_cmd == CMD_END_TEMPLATE) {       /* "insert a token containing frozen_endv" (M7) */
        s->cur_tok = TOK_CS(s->frozen_endv);
        back_input(s);
        return;
    }
    int saved_status = s->scanner_status;
    NameId saved_warning = s->warning_index;
    const TokBuf *saved_runaway = s->runaway_buffer;
    size_t saved_runaway_start = s->runaway_start;
    s->warning_index = s->cur_cs;
    TokList *macro = toktab_get(s, (uint32_t)s->cur_chr);
    const Token *L = macro->tokens;
    size_t r = 0;
    int n = 0;
    ArgSpan spans[9];
    TokBuf *args = NULL;
    const Token par_token = TOK_CS(s->par_id);
    bool cmp_fresh = false;                     /* (the meaning that made this call is the read get_next made of it: rec_cmp_fresh) */
    if (s->cmp.on) {
        cmp_fresh = rec_cmp_fresh(s);
    }

    if (int_par(s, INT_TRACINGSTACKLEVELS) > 0 && int_par(s, INT_TRACINGMACROS) > 0) tex_unsupported(s, "\\tracingstacklevels above 0 (stack depth marks in the macro trace)");
    if (int_par(s, INT_TRACINGMACROS) > 0) {
        bool old = begin_diagnostic(s);
        print_ln(s);
        print_cs(s, s->warning_index);
        token_show(s, macro);
        end_diagnostic(s, false, old);
    }
    if (macro->length && L[0] == TOK_SPECIAL(SPEC_PROTECTED, 0)) r = 1;

    bool ok = true;
    if (!tok_special(L[r], SPEC_END_MATCH)) {
        if (s->proj.state == PROJ_CANDIDATE) {
            rec_proj_call(s, macro, r);         /* (it may read the body of the macro \expandafter has just expanded: roadmap 5.51) */
        }
        /* the arguments are scanned into one buffer, which the macro's level owns once the call is complete */
        args = tb_new(s);
        s->scanner_status = SCAN_MATCHING;
        s->runaway_buffer = args;
        s->runaway_start = 0;
        if (s->cur_cmd == CMD_CALL || s->cur_cmd == CMD_OUTER_CALL) {
            s->long_state = CMD_CALL;
        } else {
            s->long_state = CMD_LONG_CALL;
        }
        if (parameters_undelimited(L + r)) {
            ok = scan_undelimited(s, L, &r, args, spans, &n, par_token);
        } else {
            ok = scan_delimited(s, L, &r, args, spans, &n, par_token);
        }
    }
    if (ok) {
        pop_finished_levels(s);
        /* The body is read as it is; an argument is a level of its own, entered when the body comes to its #n (TeX's parameter
         * stack). The level is there before the stack is found to be full, as in TeX: the context of that error shows it. */
        begin_token_list(s, toklist_retain(macro), TT_MACRO);
        InputLevel *level = s->input_top;
        level->index = r + 1;
        level->macro_name = s->warning_index;
        if (s->cmp.on && n == 0) {
            rec_cmp_macro(s, macro, level->index, cmp_fresh);   /* (the operand of a comparison may be its digits) */
        }
        if (n > 0) {
            if (s->param_ptr + n > 20000) {
                overflow(s, "parameter stack size", 20000);
            }
            size_t needed = (size_t)(s->param_ptr + n);
            if (needed > s->param_capacity) {
                size_t capacity = s->param_capacity;
                if (capacity == 0) {
                    capacity = 64;
                }
                while (capacity < needed) {
                    capacity *= 2;
                }
                s->param_stack = xrealloc(s->param_stack, capacity * sizeof *s->param_stack);
                s->param_capacity = capacity;
            }
            /* the buffer does not change from here on, so the arguments can point into it */
            for (int i = 0; i < n; ++i) {
                MacroArg *arg = &s->param_stack[s->param_ptr + i];
                arg->tokens = args->data + spans[i].start;
                arg->length = spans[i].length;
            }
            level->param_start = s->param_ptr;
            level->param_count = n;
            level->args = args;             /* the level owns the arguments from here */
            args = NULL;
            s->param_ptr += n;
        }
    }
    if (args != NULL) {
        tb_free(s, args);
    }
    if (s->proj.state == PROJ_MATCHING) {
        rec_proj_matched(s, ok);                /* (C's level, with its arguments, is on top when ok) */
    }
    s->scanner_status = saved_status;
    s->warning_index = saved_warning;
    s->runaway_buffer = saved_runaway;
    s->runaway_start = saved_runaway_start;
}

/* ---- expand ---- */

void expand(TexState *s) {
    sync_expansion_begins(s);
    if (++s->expand_depth >= 10000) overflow(s, "expansion depth", 10000);
    long cv_backup = s->cur_val;
    int cvl_backup = s->cur_val_level, radix_backup = s->radix, co_backup = s->cur_order;
    if (s->cur_cmd < CMD_CALL) {
        if (int_par(s, INT_TRACINGCOMMANDS) > 1) show_cur_cmd_chr(s);
        switch (s->cur_cmd) {
        case CMD_TOP_BOT_MARK:
        {
            int k = (int)(s->cur_chr % 5);
            long cls = s->cur_chr >= 5 ? scan_register_num(s) : 0;
            bool is_null;
            TokList *l = mark_text(s, cls, k, &is_null);
            if (l) begin_token_list(s, toklist_retain(l), TT_MARK);
            break;
        }
        case CMD_EXPAND_AFTER:
            if (s->cur_chr == 0) {
                get_token(s);
                Token t = s->cur_tok;
                /* the read of a macro's meaning, when it is the piece's first: a call that matches its parameters may then read the
                 * macro's body whole (rec_proj_candidate, roadmap 5.51) */
                size_t mark = 0;
                if (s->rec != NULL) {
                    mark = rec_proj_mark(s);
                }
                get_token(s);
                uint32_t read_pos = CMP_NO_READ;
                NameId expanded = s->cur_cs;
                if (s->rec != NULL && s->cur_cmd >= CMD_CALL && s->cur_cmd <= CMD_LONG_OUTER_CALL) {
                    read_pos = rec_proj_read(s, mark);
                }
                if (s->cur_cmd >= CMD_EXPANDABLE_BASE || s->cur_cmd == CMD_UNDEFINED) {
                    expand(s);
                } else {
                    back_input(s);
                }
                s->cur_tok = t;
                back_input(s);
                if (read_pos != CMP_NO_READ) {
                    rec_proj_candidate(s, read_pos, expanded, t);
                }
            } else {
                get_token(s);
                if (s->cur_cmd == CMD_IF_TEST && s->cur_chr != IF_CASE_CODE) {
                    s->cur_chr += UNLESS_CODE;
                    expand(s);
                    s->cur_val = cv_backup; s->cur_val_level = cvl_backup; s->radix = radix_backup; s->cur_order = co_backup;
                    --s->expand_depth;
                    return;
                }
                print_err(s, "You can't use `");
                print_esc_lit(s, "unless");
                print_str(s, "' before `");
                print_cmd_chr(s, s->cur_cmd, s->cur_chr);
                print_char(s, '\'');
                back_error_end(s);
            }
            break;
        case CMD_NO_EXPAND: {
            int saved = s->scanner_status;
            s->scanner_status = SCAN_NORMAL;
            get_token(s);
            s->scanner_status = saved;
            Token t = s->cur_tok;
            back_input(s);
            if (TOK_IS_CS(t)) {
                back_input_unexpanded(s);
            }
            break;
        }
        case CMD_CSNAME: {
            TokBuf *chars = tb_new(s);
            collect_csname(s, chars);
            NameId id = lookup_cs_chars(s, chars, true);
            tb_free(s, chars);
            if (MEANING_CMD(cell_get(s, CELL(REGION_MEANING, id))) == CMD_UNDEFINED)
                cell_assign(s, CELL(REGION_MEANING, id), MEANING_MAKE(CMD_RELAX, 256), false);   /* eq_define: traced */
            s->cur_cs = id;
            s->cur_tok = TOK_CS(id);
            back_input(s);
            break;
        }
        case CMD_CONVERT:
            if (s->cur_chr == CONV_EXPANDED) {
                TokList *l = scan_toks(s, false, true);
                if (l->length) ins_list(s, l); else toklist_release(l);
            } else if (s->cur_chr == CONV_PDFPRIMITIVE) pdf_primitive(s);
            else conv_toks(s);
            break;
        case CMD_THE: ins_the_toks(s); break;
        case CMD_IF_TEST: conditional(s); break;
        case CMD_FI_OR_ELSE:
            if (s->cond_length <= s->unit_cond_base) {
                rec_note_cond_read(s, true);       /* (it ends, or looks at, a conditional open where the unit began: record.c, 5.49) */
            }
            if (int_par(s, INT_TRACINGIFS) > 0 && int_par(s, INT_TRACINGCOMMANDS) <= 1) show_cur_cmd_chr(s);
            if (s->cur_chr > s->if_limit) {
                if (s->if_limit == IF_CODE) insert_relax(s);
                else {
                    print_err(s, "Extra ");
                    print_cmd_chr(s, CMD_FI_OR_ELSE, s->cur_chr);
                    error_end(s);
                }
            } else {
                while (s->cur_chr != FI_CODE) pass_text(s);
                pop_cond(s);
            }
            break;
        case CMD_INPUT:
            if (s->cur_chr == 1) s->force_eof = true;       /* \endinput */
            else if (s->cur_chr == 2) scan_tokens(s);
            else if (s->name_in_progress) {                 /* end the file name being scanned, then redo \input */
                back_input(s);
                s->cur_tok = TOK_CS(s->frozen_relax);
                back_input(s);
                s->input[s->input_length - 1].token_type = TT_INSERTED;
            } else start_input(s);
            break;
        case CMD_UNDEFINED:
            print_err(s, "Undefined control sequence");
            error_end_undefined(s);
            break;
        default:
            tex_unsupported(s, "expansion of command %d", s->cur_cmd);
        }
    } else macro_call(s);
    s->cur_val = cv_backup; s->cur_val_level = cvl_backup; s->radix = radix_backup; s->cur_order = co_backup;
    --s->expand_depth;
}
