/* Log output with TeX's exact offset, line-wrapping and \newlinechar behaviour. */
#include "tex.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static bool terminal_active(TexState *s) { return INTERACTION(s) != BATCH_MODE && !s->log_only; }

static int newline_char(TexState *s) { return (int)cell_get(s, CELL(REGION_INT, INT_NEWLINECHAR)); }

/* Where a character of the transcript goes: the log and the terminal, the log alone, or the terminal alone. */
static int print_dest(TexState *s) {
    if (s->term_only) {
        return PRINT_TERM;
    }
    if (terminal_active(s)) {
        return PRINT_BOTH;
    }
    return PRINT_LOG;
}

/* The terminal is never written in this build; only its column is tracked, because TeX decides some log line breaks from it.
 * Everything that reaches the transcript or the columns is also told to the recorder (record.c), which keeps it as what was printed
 * rather than as bytes, so that a replayed piece is laid out again from the columns it finds (print_dest_char and the rest there do
 * the same as these). */
static void out_char(TexState *s, int dest, int c) {
    switch (dest) {
    case PRINT_TERM:
        if (++s->term_offset == s->max_print_line) {
            s->term_offset = 0;
        }
        return;
    case PRINT_BOTH:
        if (++s->term_offset == s->max_print_line) {
            s->term_offset = 0;
        }
        break;
    case PRINT_LOG:
        break;
    }
    strbuf_append(&s->logbuf, (uint8_t)c);
    if (++s->file_offset == s->max_print_line) {
        strbuf_append(&s->logbuf, '\n');
        s->file_offset = 0;
    }
}

static void out_ln(TexState *s, int dest) {
    switch (dest) {
    case PRINT_TERM:
        s->term_offset = 0;
        return;
    case PRINT_BOTH:
        s->term_offset = 0;
        break;
    case PRINT_LOG:
        break;
    }
    strbuf_append(&s->logbuf, '\n');
    s->file_offset = 0;
}

/* A byte that is not a column: the leading bytes of a character in a Unicode document, which XeTeX writes without counting them (its
 * print_raw_char with incr_offset false), so that the columns, the tally and the wrapping of lines count characters. */
static void out_uncounted(TexState *s, int dest, int c) {
    if (dest == PRINT_TERM) {
        return;
    }
    strbuf_append(&s->logbuf, (uint8_t)c);
}

static void emit_uncounted(TexState *s, int c) {
    if (s->capture) {
        strbuf_append(s->capture, (uint8_t)c);
        return;
    }
    if (s->write_target) {
        strbuf_append(s->write_target, (uint8_t)c);
        return;
    }
    int dest = print_dest(s);
    rec_print_uncounted(s, dest, c);
    out_uncounted(s, dest, c);
}

static void emit(TexState *s, int c) {
    ++s->tally;
    if (s->capture) { strbuf_append(s->capture, (uint8_t)c); return; }
    if (s->write_target) { strbuf_append(s->write_target, (uint8_t)c); return; }
    int dest = print_dest(s);
    rec_print_char(s, dest, c);
    out_char(s, dest, c);
}

void print_ln(TexState *s) {
    if (s->capture) return;
    if (s->write_target) { strbuf_append(s->write_target, '\n'); return; }
    int dest = print_dest(s);
    rec_print_ln(s, dest);
    out_ln(s, dest);
}

void print_char(TexState *s, int c) {
    if (!s->capture && c == newline_char(s)) { print_ln(s); return; }
    emit(s, c);
}

void print_str(TexState *s, const char *text) {
    for (; *text; ++text) print_char(s, (unsigned char)*text);
}

/* A new line unless both lines are empty. Every cell the test can look at is read whatever the columns are, so that what a piece
 * reads does not depend on them. */
void print_nl(TexState *s, const char *text) {
    if (s->write_target || s->capture) {
        print_str(s, text);
        return;
    }
    int dest = print_dest(s);
    bool term_counts = terminal_active(s);
    bool file_counts = !s->term_only;
    rec_print_nl(s, dest, term_counts, file_counts);
    if ((s->term_offset > 0 && term_counts) || (s->file_offset > 0 && file_counts)) {
        out_ln(s, dest);
    }
    print_str(s, text);
}

/* pdfTeX writes its memory statistics to the log as the job ends when \tracingstats is above zero (LaTeX sets 1), before it finishes
 * the PDF file; NuTeX leaves them out, but not the end of the log's line they leave. The warnings and the error that may follow begin
 * with a new line whatever the column (println), so the log has an empty line before them; without statistics the line of the job's
 * last file is merely ended. Called before such a message. */
void print_end_statistics_line(TexState *s) {
    if (cell_get(s, CELL(REGION_INT, INT_TRACINGSTATS)) <= 0) {
        return;
    }
    bool was_log_only = s->log_only;
    s->log_only = true;
    print_nl(s, "");
    s->log_only = was_log_only;
}

/* print_nl of a message pdfTeX and XeTeX print right after their statistics ("No pages of output."). The statistics begin by ending
 * the log's line (wlog_ln(' '): a line of one space when the column was 0) and are written without moving the column TeX keeps, so
 * that the print_nl after them sees the log's column as it was: the log has one line end more than print_nl alone gives it, after the
 * new line print_nl makes. */
void print_nl_after_statistics(TexState *s, const char *text) {
    if (cell_get(s, CELL(REGION_INT, INT_TRACINGSTATS)) <= 0) {
        print_nl(s, text);
        return;
    }
    print_nl(s, "");
    bool was_log_only = s->log_only;
    s->log_only = true;
    print_ln(s);
    s->log_only = was_log_only;
    print_str(s, text);
}

/* TeX's test before a file name, a page number or a message: a new line when the terminal column is past `limit`, else a space
 * when either line has something on it (the terminal's only when `term_counts`). The space is a print_char, so it is a new line
 * when it is the \newlinechar. Every cell the test can look at is read whatever the columns are, as in print_nl. */
void print_gap(TexState *s, long limit, bool term_counts) {
    if (s->write_target || s->capture) {
        tex_fatal(s, "internal error: a test of the columns while printing into a string");
    }
    int dest = print_dest(s);
    bool space_is_ln = newline_char(s) == ' ';
    rec_print_gap(s, dest, limit, term_counts, space_is_ln);
    if (s->term_offset > limit) {
        out_ln(s, dest);
        return;
    }
    if ((s->term_offset > 0 && term_counts) || s->file_offset > 0) {
        if (space_is_ln) {
            out_ln(s, dest);
            return;
        }
        ++s->tally;
        out_char(s, dest, ' ');
    }
}

void print_int(TexState *s, long value) {
    char text[32];
    snprintf(text, sizeof text, "%ld", value);
    print_str(s, text);
}

/* A Unicode document: the bytes of the UTF-8 encoding of c, each counted as a column (docs/tex-core-deviations.md). */
static void emit_utf8(TexState *s, long c) {
    uint8_t bytes[4];
    int n = utf8_encode((uint32_t)c, bytes);
    for (int k = 0; k + 1 < n; ++k) {
        emit_uncounted(s, bytes[k]);
    }
    emit(s, bytes[n - 1]);
}

/* print(c) in a Unicode document: the characters below 32, 127 and 128..159 in ^^ notation (^^^^ for none: XeTeX shows those it cannot print
 * only that way), every other one as itself in UTF-8. Out of line, so that print_code of an 8-bit document saves no registers. */
static __attribute__((noinline)) void print_code_unicode(TexState *s, long c) {
    if (s->capture && !s->pseudo) {
        emit_utf8(s, c);
        return;
    }
    if (!s->pseudo && c == newline_char(s)) {
        print_ln(s);
        return;
    }
    if ((c >= 32 && c < 127) || c >= 160) {
        emit_utf8(s, c);
        return;
    }
    emit(s, '^');
    emit(s, '^');
    if (c < 32) {
        emit(s, (int)c + 64);
    } else if (c == 127) {
        emit(s, '?');
    } else {
        static const char hex[] = "0123456789abcdef";
        emit(s, hex[c >> 4]);
        emit(s, hex[c & 15]);
    }
}

/* print(c) for 0 <= c < 256 in an 8-bit document: the \newlinechar, then ^^ notation for unprintable codes. Printing into a string (TeX's
 * new_string selector) stores the raw byte. */
static inline void print_code_byte(TexState *s, int c) {
    if (s->capture && !s->pseudo) {
        emit(s, c);
        return;
    }
    if (!s->pseudo && c == newline_char(s)) {
        print_ln(s);
        return;
    }
    if (c >= 32 && c < 127) {
        emit(s, c);
        return;
    }
    emit(s, '^');
    emit(s, '^');
    if (c < 32) {
        emit(s, c + 64);
    } else if (c == 127) {
        emit(s, '?');
    } else {
        static const char hex[] = "0123456789abcdef";
        emit(s, hex[c >> 4]);
        emit(s, hex[c & 15]);
    }
}

void print_code(TexState *s, int c) {
    if (s->unicode) {
        print_code_unicode(s, c);
        return;
    }
    print_code_byte(s, c);
}

/* print_text_codes in a Unicode document. */
static __attribute__((noinline)) void print_text_utf8(TexState *s, const uint8_t *text, size_t length) {
    size_t i = 0;
    while (i < length) {
        int n = 1;
        uint32_t c = utf8_decode(text + i, length - i, &n, NULL);
        print_code_unicode(s, c);
        i += (size_t)n;
    }
}

/* The characters of a text: bytes, or in a Unicode document the characters of UTF-8 (a name, a file name). The document's kind is
 * tested once for the text, not for each character. */
static inline void print_codes(TexState *s, const uint8_t *text, size_t length) {
    if (s->unicode) {
        print_text_utf8(s, text, length);
        return;
    }
    for (size_t i = 0; i < length; ++i) {
        print_code_byte(s, text[i]);
    }
}

void print_text_codes(TexState *s, const uint8_t *text, size_t length) {
    print_codes(s, text, length);
}

void print_esc(TexState *s, const uint8_t *text, size_t length) {
    long escape = (long)cell_get(s, CELL(REGION_INT, INT_ESCAPECHAR));
    if (escape >= 0 && escape <= max_char_code(s)) {
        print_code(s, (int)escape);
    }
    print_codes(s, text, length);
}

void print_esc_lit(TexState *s, const char *text) {
    print_esc(s, (const uint8_t *)text, strlen(text));
}

void print_scaled(TexState *s, long value) {
    if (value < 0) { print_char(s, '-'); value = -value; }
    print_int(s, value / 65536);
    print_char(s, '.');
    value = 10 * (value % 65536) + 5;
    long delta = 10;
    do {
        if (delta > 65536) value = value + 32768 - 50000;     /* round the last digit */
        print_char(s, '0' + (int)(value / 65536));
        value = 10 * (value % 65536);
        delta *= 10;
    } while (value > delta);
}

void print_hex(TexState *s, long n) {
    print_char(s, '"');
    char digits[24];
    int k = 0;
    do { digits[k++] = "0123456789ABCDEF"[n % 16]; n /= 16; } while (n != 0);
    while (k > 0) print_char(s, digits[--k]);
}

void print_roman_int(TexState *s, long n) {
    static const char numerals[] = "m2d5c2l5x2v5i";
    int j = 0, k;
    long v = 1000;
    for (;;) {
        while (n >= v) { print_char(s, numerals[j]); n -= v; }
        if (n <= 0) return;
        k = j + 2;
        long u = v / (numerals[k - 1] - '0');
        if (numerals[k - 1] == '2') { k += 2; u = u / (numerals[k - 1] - '0'); }
        if (n + u >= v) { print_char(s, numerals[k]); n += u; }
        else { j += 2; v = v / (numerals[j - 1] - '0'); }
    }
}

void print_glue(TexState *s, long d, int order, const char *unit) {
    print_scaled(s, d);
    if (order < 0 || order > 3) print_str(s, "foul");
    else if (order > 0) {
        print_str(s, "fil");
        while (order > 1) { print_char(s, 'l'); --order; }
    } else if (unit) print_str(s, unit);
}

void print_spec(TexState *s, GlueSpec g, const char *unit) {
    print_scaled(s, g.width);
    if (unit) print_str(s, unit);
    if (g.stretch != 0) { print_str(s, " plus "); print_glue(s, g.stretch, g.stretch_order, unit); }
    if (g.shrink != 0) { print_str(s, " minus "); print_glue(s, g.shrink, g.shrink_order, unit); }
}

/* web2c's print_file_name: a name containing a space is printed in quotes, and quotes inside it are dropped. */
void print_file_name(TexState *s, const char *text) {
    bool quote = strchr(text, ' ') != NULL;
    if (quote) print_char(s, '"');
    size_t start = 0;
    size_t length = strlen(text);
    for (size_t i = 0; i <= length; ++i) {
        if (i == length || text[i] == '"') {
            print_text_codes(s, (const uint8_t *)text + start, i - start);
            start = i + 1;
        }
    }
    if (quote) print_char(s, '"');
}

void print_cs_plain(TexState *s, NameId id) {
    if (id == NAME_NONE) { print_str(s, "???"); return; }        /* TeX's cur_cs = 0: print(-1) */
    long font = s->nfcs ? font_cs_font(s, id) : -1;
    if (font >= 0) { print_font_id(s, font); return; }
    if (id == NAME_NULL) { print_esc_lit(s, "csname"); print_esc_lit(s, "endcsname"); return; }
    size_t length;
    const uint8_t *text = name_text(&s->names, id, &length);
    long active = name_active_char(&s->names, id);
    if (active >= 0) { print_code(s, (int)active); return; }
    print_esc(s, text, length);
}

void print_cs(TexState *s, NameId id) {
    if (id == NAME_NONE) { print_str(s, "???"); return; }
    long font = s->nfcs ? font_cs_font(s, id) : -1;
    if (font >= 0) { print_font_id(s, font); print_char(s, ' '); return; }
    if (name_active_char(&s->names, id) >= 0) { print_cs_plain(s, id); return; }
    if (id == NAME_NULL) {
        print_esc_lit(s, "csname"); print_esc_lit(s, "endcsname"); print_char(s, ' ');
        return;
    }
    print_cs_plain(s, id);
    long single = name_single_char(&s->names, id);
    if (single >= 0) {
        if (cell_get(s, CELL(REGION_CATCODE, single)) == CAT_LETTER) print_char(s, ' ');
    } else print_char(s, ' ');
}

/* ---- a line mark printed into the transcript (docs/tex-core-roadmap.md 5.48) ----
 *
 * A mark (5.27) printed into the log or onto the terminal is kept in the piece's transcript as the mark (rec_print_mark) and its
 * digits are printed without reading the line's cell: wherever the transcript is laid out again, it gets the digits of the line's
 * number then, and laying out follows the columns whatever the length of the number. That is all there is to it only when nothing
 * else depends on the digits, which holds when:
 * - the characters go to the transcript itself, not into a string (\message, \detokenize, the context of an error, which keep
 *   or measure what they print) or into a file (\write to an open stream, whose bytes are kept as they are);
 * - none of the digits is the \newlinechar (which would print a line end in its place; the cell is read either way);
 * - the limit of the list is reached in no timeline: a longer number could cut the list where a shorter one does not. Each mark
 *   kept counts as LINE_DIGITS_MAX characters, the most it can be; when the list may come near the limit, the cells of the marks
 *   kept are read after all (line_marks_settle), so that the piece depends on their numbers as before.
 * The digits are counted in the tally, as TeX counts them. */

/* Prints a mark into the transcript as a mark, when that is allowed; false when the caller is to print its digits (reading the
 * cell). */
static bool print_line_mark_kept(TexState *s, Token mark, long limit) {
    if (s->capture || s->write_target || s->pseudo) {
        return false;
    }
    if (s->tally + LINE_DIGITS_MAX >= limit) {
        return false;
    }
    int newline = newline_char(s);
    if (newline >= '0' && newline <= '9') {
        return false;
    }
    int dest = print_dest(s);
    if (!rec_print_mark(s, dest, mark)) {
        return false;
    }
    char digits[LINE_DIGITS_MAX];
    size_t ndigits = line_mark_digits_unread(s, mark, digits);
    for (size_t d = 0; d < ndigits; ++d) {
        ++s->tally;
        out_char(s, dest, (uint8_t)digits[d]);
    }
    return true;
}

/* After the first `printed` tokens of a list were printed with `kept` of their marks kept as marks: when the limit could have been
 * reached in a timeline where those marks have more digits, their cells are read now. */
static void line_marks_settle(TexState *s, const Token *tokens, size_t printed, size_t kept, long limit) {
    if (kept == 0) {
        return;
    }
    bool safe = false;
    if (limit > 0 && kept < (size_t)limit / LINE_DIGITS_MAX) {
        long most = s->tally + (long)kept * LINE_DIGITS_MAX;
        safe = most < limit;
    }
    if (safe) {
        return;
    }
    for (size_t i = 0; i < printed; ++i) {
        if (TOK_IS_LINE_MARK(tokens[i])) {
            char digits[LINE_DIGITS_MAX];
            line_mark_digits(s, tokens[i], digits);
        }
    }
}

/* mark: the index of the token that is read next (TeX's loc), where the context lines of an error are split; *first gets the
 * number of characters printed before it. */
static void show_token_list_mark(TexState *s, const Token *tokens, size_t length, long limit, size_t mark, long *first) {
    size_t i = 0;
    size_t kept = 0;                /* marks kept as marks in the transcript */
    int match_chr = '#', n = '0';
    s->tally = 0;
    for (; i < length && s->tally < limit; ++i) {
        Token t = tokens[i];
        if (i == mark && first) *first = s->tally;
        if (TOK_IS_CS(t)) { print_cs(s, TOK_CS_ID(t)); continue; }
        int cat = TOK_CAT(t);
        if (cat == 0) {
            int c = (int)TOK_SPEC_CODE(t);
            switch (TOK_SPECIAL_KIND(t)) {
            case SPEC_OUT_PARAM:
                print_code(s, match_chr);
                if (c <= 9) print_char(s, c + '0');
                else {
                    print_char(s, '!');
                    line_marks_settle(s, tokens, i + 1, kept, limit);
                    return;
                }
                break;
            case SPEC_MATCH:
                match_chr = c; print_code(s, c); ++n; print_char(s, n);
                if (n > '9') {
                    line_marks_settle(s, tokens, i + 1, kept, limit);
                    return;
                }
                break;
            case SPEC_END_MATCH: print_str(s, "->"); break;
            case SPEC_PROTECTED: break;
            case SPEC_DONT_EXPAND: print_esc_lit(s, "notexpanded:"); print_char(s, ' '); break;      /* (the marker \\noexpand leaves before its token) */
            case SPEC_ORIGINAL:
                print_cs(s, s->frozen_primitive);
                print_cs(s, TOK_ORIGINAL_ID(t));
                break;
            case SPEC_LINE: {
                /* a line mark (5.27) is its digits, each a token of its own: the limit is tested between them as between tokens */
                if (print_line_mark_kept(s, t, limit)) {
                    kept += 1;
                    break;
                }
                char digits[LINE_DIGITS_MAX];
                size_t ndigits = line_mark_digits(s, t, digits);
                print_code(s, (uint8_t)digits[0]);
                for (size_t d = 1; d < ndigits; ++d) {
                    if (s->tally >= limit) {
                        print_esc_lit(s, "ETC.");
                        line_marks_settle(s, tokens, i + 1, kept, limit);
                        return;
                    }
                    print_code(s, (uint8_t)digits[d]);
                }
                break;
            }
            default: print_esc_lit(s, "BAD."); break;
            }
            continue;
        }
        int c = (int)TOK_CODE(t);
        if (cat == CAT_MAC_PARAM) {
            print_code(s, c);
        }
        print_code(s, c);
    }
    if (i < length) print_esc_lit(s, "ETC.");
    line_marks_settle(s, tokens, i, kept, limit);
}

void show_token_list(TexState *s, const Token *tokens, size_t length, long limit) {
    show_token_list_mark(s, tokens, length, limit, (size_t)-1, NULL);
}

/* ---- the context of an error (tex.web part 22, show_context) ---- */

/* A character of a context line in a Unicode document, as print_char prints it: the \newlinechar is a line end, any other is written. */
static void print_context_code(TexState *s, uint32_t c) {
    if (!s->capture && (long)c == newline_char(s)) {
        print_ln(s);
        return;
    }
    emit_utf8(s, (long)c);
}

/* One character of the trick buffer: a byte (print_char) or, in a Unicode document, a character (print_context_code). */
static void print_trick_char(TexState *s, uint32_t c) {
    if (s->unicode) {
        print_context_code(s, c);
    } else {
        print_char(s, (int)c);
    }
}

/* The two lines of one level of the input stack: what has been read of it, and under its end what is still to come. `text`
 * holds the pseudoprinted level, `first` characters of it were read; `label_length` characters of a label are already on the
 * line. The arithmetic is TeX's ("print two lines using the tricky pseudoprinted information"), on the trick buffer's characters:
 * bytes, or in a Unicode document the characters of the UTF-8 `text` (XeTeX's trick buffer holds characters, and `first` counts them). */
static void print_two_lines(TexState *s, const StrBuf *text, long first, long label_length) {
    const long error_line = s->error_line;
    const long half_error_line = s->half_error_line;
    uint32_t *codes = xmalloc((text->length + 1) * sizeof *codes);
    long tally = 0;
    if (s->unicode) {
        size_t i = 0;
        while (i < text->length) {
            int n = 1;
            codes[tally] = utf8_decode(text->data + i, text->length - i, &n, NULL);
            tally += 1;
            i += (size_t)n;
        }
    } else {
        for (size_t i = 0; i < text->length; ++i) {
            codes[tally] = text->data[i];
            tally += 1;
        }
    }
    if (first > tally) {
        first = tally;                          /* (pseudoprinting never reads past what it printed; this keeps the reads in codes) */
    }

    /* TeX keeps only this many characters of the level */
    long trick_count = first + 1 + error_line - half_error_line;
    if (trick_count < error_line) {
        trick_count = error_line;
    }
    long kept = tally;
    if (kept > trick_count) {
        kept = trick_count;
    }
    long after = kept - first;                  /* characters of the second line */

    long start;
    long indent;
    if (label_length + first <= half_error_line) {
        start = 0;
        indent = label_length + first;
    } else {
        print_str(s, "...");
        start = label_length + first - half_error_line + 3;
        indent = half_error_line;
    }
    for (long q = start; q < first; ++q) {
        print_trick_char(s, codes[q]);
    }
    print_ln(s);
    for (long q = 0; q < indent; ++q) {
        print_char(s, ' ');
    }
    long end;
    if (after + indent <= error_line) {
        end = first + after;
    } else {
        end = first + (error_line - indent - 3);
    }
    for (long q = first; q < end; ++q) {
        print_trick_char(s, codes[q]);
    }
    if (after + indent > error_line) {
        print_str(s, "...");
    }
    free(codes);
}

/* TeX's level 0, the terminal: the first line named the root file and has been read to its end. It is the bottom line of the
 * context when no file is open any more. */
static void show_terminal_context(TexState *s) {
    StrBuf text = {0};
    print_nl(s, "<*>");
    print_char(s, ' ');
    if (!s->terminal_read && s->terminal_line) {
        /* The line ends with the end-of-line character it was given when it was read, and TeX leaves the last character of a
         * line out of the context exactly when it is the end-of-line character of now: after \\endlinechar has changed, the
         * old one is shown (as ^^M: the characters go through the printer of context lines, like those of any other line). */
        StrBuf line = {0};
        strbuf_append_text(&line, s->terminal_line);
        if (s->terminal_endline >= 0 && s->terminal_endline <= 255) {
            strbuf_append(&line, (uint8_t)s->terminal_endline);
        }
        long end_line_char = (long)cell_get(s, CELL(REGION_INT, INT_ENDLINECHAR));
        if (line.length > 0 && (long)line.data[line.length - 1] == end_line_char) {
            line.length -= 1;
        }
        StrBuf *outer = s->capture;
        s->capture = &text;
        s->pseudo = true;
        for (size_t i = 0; i < line.length; ++i) {
            print_code(s, line.data[i]);
        }
        s->capture = outer;
        s->pseudo = false;
        strbuf_free(&line);
    }
    print_two_lines(s, &text, (long)text.length, 4);
    strbuf_free(&text);
}

/* The label of a file level: "l.N " for a file, "<read N> " for a line of \read. Returns the length of the label. */
static long print_file_label(TexState *s, const InputLevel *v, bool is_base) {
    s->tally = 0;
    if (v->name_code > 17) {
        print_nl(s, "l.");
        s->unit_uses_line = true;           /* a unit whose transcript holds a line number is replayed only where it was */
        print_int(s, v->line_number);
    } else if (v->name_code == 0) {
        if (is_base) {
            print_nl(s, "<*>");
        } else {
            print_nl(s, "<insert> ");
        }
    } else {
        print_nl(s, "<read ");
        if (v->name_code == 17) {
            print_char(s, '*');
        } else {
            print_int(s, v->name_code - 1);
        }
        print_char(s, '>');
    }
    print_char(s, ' ');
    return s->tally;
}

/* The label of a token list level, by its kind. Returns the length of the label. */
static long print_token_list_label(TexState *s, const InputLevel *v) {
    s->tally = 0;
    switch (v->token_type) {
    case TT_PARAMETER_LIST:
        print_nl(s, "<argument> ");
        break;
    case TT_U_TEMPLATE:
    case TT_V_TEMPLATE:
        print_nl(s, "<template> ");
        break;
    case TT_BACKED_UP:
        if (v->index >= level_length(v)) {
            print_nl(s, "<recently read> ");
        } else {
            print_nl(s, "<to be read again> ");
        }
        break;
    case TT_INSERTED:
        print_nl(s, "<inserted text> ");
        break;
    case TT_MACRO:
        print_ln(s);
        print_cs(s, v->macro_name);
        break;
    case TT_OUTPUT_TEXT:
        print_nl(s, "<output> ");
        break;
    case TT_EVERY_PAR:
        print_nl(s, "<everypar> ");
        break;
    case TT_EVERY_MATH:
        print_nl(s, "<everymath> ");
        break;
    case TT_EVERY_DISPLAY:
        print_nl(s, "<everydisplay> ");
        break;
    case TT_EVERY_HBOX:
        print_nl(s, "<everyhbox> ");
        break;
    case TT_EVERY_VBOX:
        print_nl(s, "<everyvbox> ");
        break;
    case TT_EVERY_JOB:
        print_nl(s, "<everyjob> ");
        break;
    case TT_EVERY_CR:
        print_nl(s, "<everycr> ");
        break;
    case TT_MARK:
        print_nl(s, "<mark> ");
        break;
    case TT_EVERY_EOF:
        print_nl(s, "<everyeof> ");
        break;
    case TT_WRITE:
        print_nl(s, "<write> ");
        break;
    case TT_INTER_CHAR:
        print_nl(s, "<XeTeXinterchartoks> ");
        break;
    default:
        /* TT_UNEXPANDED and any kind this list does not know: TeX prints a question mark */
        print_nl(s, "?");
        break;
    }
    return s->tally;
}

/* Pseudoprints the current line of a file level into `text`. Returns how many characters of it were read. */
static long pseudoprint_line(TexState *s, const InputLevel *v, StrBuf *text) {
    long first = -1;
    long end_line_char = (long)cell_get(s, CELL(REGION_INT, INT_ENDLINECHAR));
    long count = v->limit + 1;
    if (v->line && v->limit >= 0 && v->line[v->limit] == end_line_char) {
        count = v->limit;                       /* the end-of-line character is not shown */
    }
    StrBuf *outer = s->capture;
    text->length = 0;
    s->capture = text;
    s->pseudo = true;
    if (s->unicode) {
        /* the line is UTF-8 (mouth.c), the end-of-line character too */
        count = v->limit + 1;
        if (v->line && v->limit >= 0) {
            int n = 1;
            uint32_t c = utf8_decode(v->line + v->limit, 4, &n, NULL);
            if ((long)c == end_line_char) {
                count = v->limit;
            }
        }
        long i = 0;
        long chars = 0;                         /* (characters printed: XeTeX's tally) */
        while (i < count) {
            if (i == v->loc) {
                first = chars;
            }
            int n = 1;
            uint32_t c = utf8_decode(v->line + i, (size_t)(count - i), &n, NULL);
            size_t before = text->length;
            print_code(s, (int)c);
            for (size_t k = before; k < text->length; ++k) {
                if ((text->data[k] & 0xC0) != 0x80) {
                    chars += 1;
                }
            }
            i += n;
        }
        if (first < 0) {
            first = chars;
        }
    }
    for (long i = 0; i < count && !s->unicode; ++i) {
        if (i == v->loc) {
            first = (long)text->length;
        }
        print_code(s, v->line[i]);
    }
    s->capture = outer;
    s->pseudo = false;
    if (first < 0) {
        first = (long)text->length;             /* the whole line was read */
    }
    return first;
}

/* Pseudoprints a token list level into `text`. Returns how many characters of it were read. */
static long pseudoprint_token_list(TexState *s, const InputLevel *v, StrBuf *text) {
    long first = -1;
    StrBuf *outer = s->capture;
    text->length = 0;
    s->capture = text;
    s->pseudo = true;
    show_token_list_mark(s, level_tokens(v), level_length(v), 100000, v->index, &first);
    s->capture = outer;
    s->pseudo = false;
    if (first < 0) {
        first = (long)text->length;             /* the whole list was read */
    }
    return first;
}

/* TeX's show_context: the levels of the input stack from the top down to the first file, two lines each. \errorcontextlines
 * limits how many of the levels between the top one and the file are shown. */
void show_context(TexState *s) {
    if (s->live_page_piece) {
        s->live_page_context = true;        /* record.c executes the unit from source instead */
    }
    if (s->rec != NULL) {
        rec_loop_context(s);                /* (it shows the read parts of the lists a unit began on: roadmap 5.93) */
    }
    if (s->input_length == 0) {
        show_terminal_context(s);
        return;
    }
    long shown = -1;
    long context_lines = (long)cell_get(s, CELL(REGION_INT, INT_ERRORCONTEXTLINES));
    size_t top = s->input_length - 1;
    StrBuf text = {0};
    bool had_bottom = false;
    size_t base = top;
    for (;;) {
        const InputLevel *v = &s->input[base];
        bool is_file = v->kind == LV_FILE;
        bool bottom = is_file && (v->name_code > 19 || base == 0);
        /* (backed-up lists that have been read are left out, except at the top) */
        bool used_up_backup = !is_file && v->token_type == TT_BACKED_UP && v->index >= level_length(v);
        bool wanted = base == top || bottom || shown < context_lines;
        if (wanted && (base == top || !used_up_backup)) {
            long label_length;
            long first;
            if (is_file) {
                rec_line_shown(s, v);           /* (the whole line is shown: a unit that gives it back depends on all of it, 5.74) */
                label_length = print_file_label(s, v, base == 0);
                first = pseudoprint_line(s, v, &text);
            } else {
                label_length = print_token_list_label(s, v);
                first = pseudoprint_token_list(s, v, &text);
            }
            print_two_lines(s, &text, first, label_length);
            ++shown;
        } else if (!wanted && shown == context_lines) {
            print_nl(s, "...");
            ++shown;
        }
        if (bottom) {
            had_bottom = true;
            break;
        }
        if (base == 0) {
            break;
        }
        --base;
    }
    strbuf_free(&text);
    if (!had_bottom) {
        show_terminal_context(s);
    }
}

void token_show(TexState *s, const TokList *list) {
    if (list) show_token_list(s, list->tokens, list->length, 10000000);
}

/* TeX's history only ever rises. A unit records the highest value it asked for (hist_floor),
 * because replaying it must raise the history to at least that, whatever it was before. */
void history_at_least(TexState *s, int value) {
    if (s->history < value) s->history = value;
    if (s->hist_floor < value) s->hist_floor = value;
}

bool job_may_commit(const TexState *s) {
    if (s->draft) {
        return s->history < HISTORY_ERROR;
    }
    return !s->failed;
}

/* TeX keeps the selector to restore in one global, old_setting. A diagnostic that begins inside another one (a
 * missing character found while hyphenating, inside \tracingparagraphs) overwrites it, so the outer end_diagnostic
 * restores the selector the inner one saw: the log-only state sticks. The core reproduces that by using the same
 * single variable; the `old` argument and result are kept for the callers that predate this and are ignored. */
bool begin_diagnostic(TexState *s) {
    s->old_setting = s->log_only;
    if (cell_get(s, CELL(REGION_INT, INT_TRACINGONLINE)) <= 0 && !s->online_override) {
        if (terminal_active(s)) history_at_least(s, HISTORY_WARNING);
        s->log_only = true;
    }
    return s->old_setting;
}

void end_diagnostic(TexState *s, bool blank_line, bool old) {
    (void)old;
    print_nl(s, "");
    if (blank_line) print_ln(s);
    s->log_only = s->old_setting;
}

/* Errors are reported in scroll-mode style: "! message", no context, a blank line. The
 * transcript normaliser compares only the first line of each error block. */
void print_err(TexState *s, const char *text) {
    print_nl(s, "! ");
    print_str(s, text);
}

/* TeX's error() after the message, raising the history to `history` (tex.h: HISTORY_MESSAGE for an undefined control sequence,
 * HISTORY_ERROR for any other error). */
static void error_finish(TexState *s, int history) {
    print_char(s, '.');
    show_context(s);
    s->failed = true;
    history_at_least(s, history);
    if (INTERACTION(s) == ERROR_STOP_MODE) {
        /* No terminal: TeX asks for advice and finds the end of input. */
        print_ln(s);
        print_nl(s, "? ");
        tex_fatal(s, "Emergency stop");
    }
    ++s->error_count;
    s->unit_errors = true;
    if (s->error_count == 100) {
        print_ln(s);
        print_nl(s, "(That makes 100 errors; please try again.)");
        s->exit_status = 1;
        longjmp(s->jump, 1);
    }
    print_ln(s);
    print_ln(s);
}

void error_end(TexState *s) {
    error_finish(s, HISTORY_ERROR);
}

void error_end_undefined(TexState *s) {
    error_finish(s, HISTORY_MESSAGE);
}

/* error() followed by the end of the job (overflow, succumb). The count of errors still counts: when
 * this is the hundredth, TeX says so and leaves without the help text. */
static void fatal_count(TexState *s) {
    ++s->error_count;
    s->unit_errors = true;
    if (s->error_count == 100) {
        print_ln(s);
        print_nl(s, "(That makes 100 errors; please try again.)");
        s->failed = true;
        s->exit_status = 1;
        longjmp(s->jump, 1);
    }
}

void error_end_fatal(TexState *s) {
    print_char(s, '.');
    show_context(s);
    fatal_count(s);
    print_ln(s);
    print_ln(s);
    s->failed = true;
    s->exit_status = 1;
    longjmp(s->jump, 1);
}

/* error() for \errmessage: the help text is the user's \errhelp, if any. */
void error_end_help(TexState *s, const TokList *help) {
    if (!help) { error_end(s); return; }
    print_char(s, '.');
    show_context(s);
    s->failed = true;
    history_at_least(s, HISTORY_ERROR);
    if (INTERACTION(s) == ERROR_STOP_MODE) { print_ln(s); print_nl(s, "? "); tex_fatal(s, "Emergency stop"); }
    ++s->error_count;
    s->unit_errors = true;
    if (s->error_count == 100) {
        print_ln(s);
        print_nl(s, "(That makes 100 errors; please try again.)");
        s->exit_status = 1;
        longjmp(s->jump, 1);
    }
    print_ln(s);
    token_show(s, help);
    print_ln(s);
    print_ln(s);
}

static void vreport(TexState *s, const char *format, va_list args) {
    char text[512];
    vsnprintf(text, sizeof text, format, args);
    print_err(s, text);
}

void tex_error(TexState *s, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vreport(s, format, args);
    va_end(args);
    error_end(s);
}

void tex_fatal(TexState *s, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vreport(s, format, args);
    va_end(args);
    print_char(s, '.');
    show_context(s);
    fatal_count(s);
    print_ln(s);
    print_ln(s);
    s->failed = true;
    s->exit_status = 1;
    longjmp(s->jump, 1);
}

void tex_fetch_failed(TexState *s, const char *why) {
    if (s->census) {
        census_note(s, why);
    }
    print_nl(s, "! TeX Live: ");
    print_str(s, why);
    print_char(s, '.');
    show_context(s);
    print_ln(s);
    print_ln(s);
    s->failed = true;
    s->exit_status = 4;
    longjmp(s->jump, 1);
}

void tex_unsupported(TexState *s, const char *format, ...) {
    char text[480];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (s->census) { census_note(s, text); return; }
    print_nl(s, "! Not implemented: ");
    print_str(s, text);
    print_char(s, '.');
    show_context(s);
    print_ln(s);
    print_ln(s);
    s->failed = true;
    s->exit_status = 3;
    longjmp(s->jump, 1);
}
