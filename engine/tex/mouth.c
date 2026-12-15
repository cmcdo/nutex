/* The mouth: line reader, tokenizer and input stack (TeX82's get_next and friends). */
#include "tex.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

enum { ST_MID = 1, ST_SKIP = 2, ST_NEW = 3 };
enum { CAT_ESCAPE = 0 };              /* (catcode 0 shares its number with CMD_UNDEFINED) */


/* A Unicode document: the character that begins at byte k of a file level's line, and the length of its encoding. The line holds UTF-8
 * (docs/tex-core-roadmap.md 5.92); a byte that begins no well-formed sequence is U+FFFD, as XeTeX reads it. */
static inline uint32_t line_char(const InputLevel *l, long k, int *length) {
    size_t avail = (size_t)(l->limit + 4 - k);
    return utf8_decode(l->line + k, avail, length, NULL);
}

static inline long char_length_at(const InputLevel *l, long k) {
    int n = 1;
    line_char(l, k, &n);
    return n;
}

/* True when the innermost level is a file in which a checkpoint may be taken (the root file, or a file read from disk through its
 * FILE cell, roadmap 5.31) and its current line has nothing left that would become a token: its end has been passed, or what
 * remains is only what the tokenizer drops without a token (spaces while it is skipping blanks, ignored characters, a comment, the
 * end-of-line character after a control word). The main loop may take a checkpoint there (roadmap 5.1): without this, a line ending
 * in a control word such as \par never had one, because the tokenizer skips its end and goes straight on into the next line.
 *
 * What remains is then dropped here, as the tokenizer would drop it on the next call with nothing in between that could look at
 * it: the caller is about to fetch a token. So the catcodes of the rest of a line are read by the unit that ends with the line,
 * whose source it is, and never by the unit after it. (A unit recorded after a line that ended cleanly was otherwise replayed
 * after a line whose rest had become a comment, while a unit executed there read the catcode of the comment character: the
 * same result, but two read sets for one unit, which the paranoid mode reports; core_fuzz.py seed 709.) */
static bool mouth_line_finish(TexState *s) {
    if (s->input_length == 0) {
        return false;
    }
    InputLevel *l = s->input_top;
    if (l->kind != LV_FILE || l->name_code != 20) {
        return false;
    }
    if (s->input_length > 1 && !l->on_disk) {
        return false;
    }
    if (l->loc > l->limit) {
        return true;
    }
    long step = 1;
    for (long k = l->loc; k <= l->limit; k += step) {
        long c = l->line[k];
        if (s->unicode) {
            int n = 1;
            c = (long)line_char(l, k, &n);
            step = n;
        }
        int cat = (int)cell_get(s, CELL(REGION_CATCODE, c));
        if (cat == CAT_IGNORE) {
            continue;
        }
        if (cat == CAT_SPACER) {
            if (l->state == ST_MID) {
                return false;        /* after a character a space gives a space token (a comment right after it gives none) */
            }
            continue;
        }
        if (cat == CAT_COMMENT) {
            break;
        }
        if (cat == CAT_CAR_RET && l->state == ST_SKIP) {
            break;                   /* (at the start of a line it would be \par, after a character a space) */
        }
        return false;
    }
    l->loc = l->limit + 1;
    return true;
}

void overflow(TexState *s, const char *what, long n) {
    char text[80];
    snprintf(text, sizeof text, "TeX capacity exceeded, sorry [%s=%ld]", what, n);
    print_err(s, text);
    error_end_fatal(s);
}

static __attribute__((noinline)) void input_stack_overflow(TexState *s) {
    overflow(s, "input stack size", INPUT_STACK_MAX);
}

/* The slot of a new level, or the overflow error. The stack was allocated whole (state.h: a level may point into itself, so the
 * stack never moves; the pages of levels that are never reached are never touched). */
static inline InputLevel *push_slot(TexState *s) {
    if (s->input_length >= INPUT_STACK_MAX) {
        input_stack_overflow(s);
    }
    InputLevel *level = s->input_top + 1;
    s->input_top = level;
    s->input_length += 1;
    return level;
}

/* A file level, cleared whole. It is now the innermost file (TeX's `line` is that file's line number); the level remembers which
 * one was before it. */
static InputLevel *push_level(TexState *s) {
    InputLevel *level = push_slot(s);
    memset(level, 0, sizeof *level);
    level->outer_file = s->input_file;
    s->input_file = s->input_length;
    s->file_serial += 1;
    level->serial = s->file_serial;
    s->level_births += 1;
    level->birth = s->level_births;
    return level;
}

/* A token level over `count` tokens at `tokens`: every field of the token block is set, the file block is left alone (state.h).
 * The caller sets `one`, `macro_name` and the parameters when the level has them. */
static inline InputLevel *push_tokens(TexState *s, int token_type, const Token *tokens, size_t count) {
    InputLevel *level = push_slot(s);
    level->kind = LV_TOKENS;
    level->token_type = token_type;
    level->index = 0;
    level->count = count;
    level->tokens = tokens;
    level->list = NULL;
    level->args = NULL;
    level->macro_name = 0;
    level->param_count = 0;
    level->param_start = 0;
    level->sync_col = SYNC_COL_NONE;
    level->interchar_char = false;
    s->level_births += 1;
    level->birth = s->level_births;
    return level;
}

/* The end of a file level, which owns its buffers (a token level owns none of these). */
static __attribute__((noinline)) void pop_file_level(TexState *s, InputLevel *level) {
    s->input_file = level->outer_file;
    s->sync_cs_at = SYNC_COL_NONE;              /* (the line of the file below goes on: its control sequences are not known, 5.91) */
    s->sync_file_at = SYNC_COL_NONE;            /* (and the column of the last token read from a file was one of this file's: 5.94) */
    if (s->input_length < s->unit_files) {
        s->unit_files = s->input_file;          /* a file the running unit began in has ended: those below it are the old ones now */
    }
    free(level->line);
    free(level->name);
    free(level->file_storage);
    free(level->line_lens);
}

/* inline: millions of token levels end in a document */
static inline void pop_level(TexState *s) {
    InputLevel *level = s->input_top;
    if (s->input_length == s->box_watch) {
        rec_box_level_popped(s);            /* (a level a box being recorded found there: rec_box.c, 5.41) */
    }
    s->input_length -= 1;
    s->input_top = level - 1;
    if (level->kind == LV_FILE) {
        pop_file_level(s, level);
        return;
    }
    if (level->args != NULL) {
        s->param_ptr -= level->param_count;
        tb_free(s, level->args);        /* the arguments of a macro call end with its level */
    }
    if (level->list != NULL) {
        toklist_release(level->list);
    }
}

void mouth_pop_file(TexState *s) { pop_level(s); }
void mouth_pop_level(TexState *s) { pop_level(s); }

/* A token level put back as a box record found it at the end of the box (rec_box.c, 5.41): `list` (a reference that the level takes,
 * or NULL with `one` holding `count` tokens, at most two), the place in it, and for a macro call its name and arguments (copied into a
 * buffer of the pool, as macro_call makes them). */
void mouth_push_copy(TexState *s, int token_type, TokList *list, const Token *one, size_t count, size_t index, NameId macro_name,
                     int param_count, const size_t *arg_lengths, const Token *args) {
    if (s->input_length >= INPUT_STACK_MAX) {
        if (list != NULL) {
            toklist_release(list);
        }
        input_stack_overflow(s);        /* (does not return) */
    }
    InputLevel *level;
    if (list != NULL) {
        level = push_tokens(s, token_type, list->tokens, list->length);
        level->list = list;
    } else {
        level = push_tokens(s, token_type, NULL, count);
        for (size_t i = 0; i < count; ++i) {
            level->one[i] = one[i];
        }
        level->tokens = level->one;
    }
    level->index = index;
    level->macro_name = macro_name;
    if (param_count <= 0) {
        return;
    }
    size_t needed = (size_t)s->param_ptr + (size_t)param_count;
    if (needed > 20000) {
        overflow(s, "parameter stack size", 20000);
    }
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
    TokBuf *buffer = tb_new(s);
    size_t total = 0;
    for (int i = 0; i < param_count; ++i) {
        total += arg_lengths[i];
    }
    for (size_t i = 0; i < total; ++i) {
        tokbuf_push(buffer, args[i]);
    }
    size_t start = 0;
    for (int i = 0; i < param_count; ++i) {
        MacroArg *arg = &s->param_stack[s->param_ptr + i];
        arg->tokens = buffer->data + start;
        arg->length = arg_lengths[i];
        start += arg_lengths[i];
    }
    level->param_start = s->param_ptr;
    level->param_count = param_count;
    level->args = buffer;
    s->param_ptr += param_count;
}

/* TeX's end_token_list: the end of a token list. The end of a <u_j> template starts the cell proper (M7); when it ends inside
 * another alignment's preamble the run stops, and the template is still on the input stack then, as in tex.web (the test
 * comes before pop_input): the context of the error shows it. */
void end_token_list(TexState *s) {
    const InputLevel *level = s->input_top;
    if (level->kind == LV_TOKENS && level->token_type == TT_U_TEMPLATE) {
        if (s->align_state > 500000) {
            s->align_state = 0;
        } else {
            tex_fatal(s, "Emergency stop");        /* (interwoven alignment preambles are not allowed) */
        }
    }
    pop_level(s);
}

static bool end_line_char_inactive(TexState *s) {
    Value c = cell_get(s, CELL(REGION_INT, INT_ENDLINECHAR));
    return c < 0 || c > max_char_code(s);
}

/* Puts the end-of-line character at index n of a line buffer (which has room for four bytes there): the byte, or in a Unicode document its
 * UTF-8 encoding (the line's limit is where it begins). */
static void put_end_line_char(TexState *s, InputLevel *level, size_t n) {
    Value c = cell_get(s, CELL(REGION_INT, INT_ENDLINECHAR));
    if (s->unicode) {
        utf8_encode((uint32_t)c, level->line + n);
        return;
    }
    level->line[n] = (uint8_t)c;
}


/* Splits off the next line of a byte buffer: LF, CR or CRLF end a line (web2c's input_line) and
 * trailing spaces are dropped. False at the end of the data. */
bool split_line(const uint8_t *data, size_t length, size_t *position, size_t *line_start, size_t *line_length) {
    if (*position >= length) return false;
    const uint8_t *start = data + *position;
    size_t remaining = length - *position;
    size_t n = 0;
    while (n < remaining && start[n] != '\n' && start[n] != '\r') ++n;
    size_t consumed = n;
    if (n < remaining) {
        consumed = n + 1;
        if (start[n] == '\r' && consumed < remaining && start[consumed] == '\n') ++consumed;
    }
    *line_start = *position;
    *position += consumed;
    while (n > 0 && start[n - 1] == ' ') --n;
    *line_length = n;
    return true;
}

/* A line of a file of a Unicode document as XeTeX reads it (get_uni_c in XeTeX_ext.c), written again as well-formed UTF-8 into
 * *out (n * 3 bytes at most; the caller frees it). XeTeX takes the number of continuation bytes from the first byte alone: a byte
 * 0x80-0xBF alone is the character of that number, 0xC0-0xF7 begin sequences of 2 to 4 bytes, overlong forms included; 0xF8-0xFF,
 * a sequence that a byte other than a continuation byte cuts short (that byte begins the next character) and a value beyond
 * U+10FFFF are U+FFFD, each with a warning. Returns the number of warnings. */
static unsigned xetex_line_bytes(const uint8_t *text, size_t n, uint8_t **out, size_t *out_n) {
    static const uint32_t offsets[4] = {0x00000000u, 0x00003080u, 0x000E2080u, 0x03C82080u};
    uint8_t *buffer = xmalloc(n * 3 + 1);
    size_t used = 0;
    unsigned warnings = 0;
    size_t k = 0;
    while (k < n) {
        uint32_t b0 = text[k];
        k += 1;
        int extra = 0;
        if (b0 >= 0xF8u) {
            extra = -1;
        } else if (b0 >= 0xF0u) {
            extra = 3;
        } else if (b0 >= 0xE0u) {
            extra = 2;
        } else if (b0 >= 0xC0u) {
            extra = 1;
        }
        uint32_t c = 0xFFFDu;
        if (extra >= 0) {
            uint32_t value = b0;
            bool ok = true;
            for (int j = 0; j < extra; ++j) {
                if (k >= n) {
                    ok = false;
                    break;
                }
                uint32_t b = text[k];
                if (b < 0x80u || b >= 0xC0u) {
                    ok = false;
                    break;
                }
                k += 1;
                value = (value << 6) + b;
            }
            if (ok) {
                value -= offsets[extra];
                if (value <= UNICODE_MAX) {
                    c = value;
                } else {
                    warnings += 1;
                }
            } else {
                warnings += 1;
            }
        } else {
            warnings += 1;
        }
        uint8_t bytes[4];
        int length = utf8_encode(c, bytes);
        memcpy(buffer + used, bytes, (size_t)length);
        used += (size_t)length;
    }
    *out = buffer;
    *out_n = used;
    return warnings;
}

/* XeTeX's bad_utf8_warning, `line` being the line number of the innermost file */
static void bad_utf8_warnings(TexState *s, unsigned count, long line) {
    for (unsigned k = 0; k < count; ++k) {
        begin_diagnostic(s);
        print_nl(s, "Invalid UTF-8 byte or sequence at line ");
        print_int(s, line);
        print_str(s, " replaced by U+FFFD.");
        end_diagnostic(s, false, false);
    }
}

/* True when a line of a Unicode document has a byte beyond ASCII, which xetex_line_bytes must read */
static bool needs_xetex_reading(const TexState *s, const uint8_t *text, size_t n) {
    if (!s->unicode) {
        return false;
    }
    for (size_t k = 0; k < n; ++k) {
        if (text[k] >= 0x80u) {
            return true;
        }
    }
    return false;
}

static void install_line(TexState *s, InputLevel *level, const uint8_t *text, size_t n) {
    level->line = xrealloc(level->line, n + 4);
    memcpy(level->line, text, n);
    memset(level->line + n, 0, 4);
    level->limit = (long)n;
    if (end_line_char_inactive(s)) --level->limit;
    else put_end_line_char(s, level, n);
    level->loc = 0;
    level->state = ST_NEW;
    ++level->line_number;
}

/* \\pausing: with a positive value, in a mode that may ask the terminal, TeX shows each line it has read from a file and waits for
 * the terminal to confirm or replace it. There is no terminal here, so the question is the end of the job, as an end of file on
 * the terminal is; the line that was shown is gone from the context of that error. Does not return when it asks. */
static void pause_after_line(TexState *s, InputLevel *level) {
    if ((long)cell_get(s, CELL(REGION_INT, INT_PAUSING)) <= 0) {
        return;
    }
    if (INTERACTION(s) <= NONSTOP_MODE) {
        return;
    }
    long shown = level->limit;
    if (end_line_char_inactive(s)) {
        shown = level->limit + 1;
    }
    print_ln(s);
    print_text_codes(s, level->line, (size_t)shown);
    print_str(s, "=>");
    level->limit = -1;
    level->loc = 0;
    tex_fatal(s, "Emergency stop");
}

/* Reads the next line of a file into its buffer; false at end of file. */
static bool read_line(TexState *s, InputLevel *level) {
    if (level->line_lens) {             /* a pseudo file made by \scantokens */
        if (level->next_line >= level->line_count) return false;
        size_t n = level->line_lens[level->next_line++];
        const uint8_t *text = level->data + level->position;
        level->position += n;
        while (n > 0 && text[n - 1] == ' ') --n;
        install_line(s, level, text, n);
        pause_after_line(s, level);
        return true;
    }
    size_t start, n;
    if (!split_line(level->data, level->length, &level->position, &start, &n)) return false;
    if (needs_xetex_reading(s, level->data + start, n)) {
        uint8_t *read = NULL;
        size_t read_n = 0;
        unsigned warnings = xetex_line_bytes(level->data + start, n, &read, &read_n);
        install_line(s, level, read, read_n);
        free(read);
        if (warnings > 0) {
            bad_utf8_warnings(s, warnings, current_line(s));
        }
    } else {
        install_line(s, level, level->data + start, n);
    }
    pause_after_line(s, level);
    return true;
}

/* A one-line level for \read: when the line is used up, get_next reports token 0. */
void mouth_push_line(TexState *s, const uint8_t *bytes, size_t n, int name_code) {
    uint8_t *read = NULL;
    size_t read_n = 0;
    unsigned warnings = 0;
    if (needs_xetex_reading(s, bytes, n)) {
        warnings = xetex_line_bytes(bytes, n, &read, &read_n);
        bytes = read;
        n = read_n;
    }
    if (warnings > 0) {
        /* (XeTeX's line is still that of the file that reads) */
        bad_utf8_warnings(s, warnings, current_line(s));
    }
    InputLevel *level = push_level(s);
    level->kind = LV_FILE;
    level->name_code = name_code;
    level->line = xcalloc(1, 4);
    install_line(s, level, bytes, n);
    level->line_number = 0;
    free(read);
}

/* A pseudo file for \scantokens: `data` holds the lines back to back, `lens` their lengths. */
void mouth_push_pseudo(TexState *s, uint8_t *data, size_t *lens, size_t count, int name_code) {
    InputLevel *level = push_level(s);
    level->kind = LV_FILE;
    level->name_code = name_code;
    level->data = data;
    level->file_storage = data;
    level->line_lens = lens;
    level->line_count = count;
    level->line = xcalloc(1, 4);
    level->limit = -1;
    level->loc = 0;
}

/* The root file: TeX read its name from the first line of the terminal, which the context of an error at the end shows. */
static void note_root_file(TexState *s, const char *name) {
    size_t size = strlen(name) + 1;
    free(s->terminal_line);
    s->terminal_line = xmalloc(size);
    memcpy(s->terminal_line, name, size);
    s->terminal_read = false;
    if (!s->terminal_endline_known) {
        /* The first time a state opens its root file it is in the state the job starts in: TeX put the end-of-line character
         * of that moment at the end of the terminal line (not a tracked read: no unit can have changed it yet). */
        s->terminal_endline = (long)cell_peek(s, CELL(REGION_INT, INT_ENDLINECHAR));
        s->terminal_endline_known = true;
    }
}

void mouth_open_file(TexState *s, const char *name, const uint8_t *data, size_t length, uint8_t *storage) {
    InputLevel *level = push_level(s);
    if (s->input_length == 1) {
        note_root_file(s, name);
    }
    level->kind = LV_FILE;
    level->name_code = 20;
    level->data = data;
    level->length = length;
    level->file_storage = storage;
    level->name = xstrdup(name);
    level->line = xcalloc(1, 4);
    /* TeX reads the first line when the file is opened, even if \endinput is pending. An
     * empty file still yields one empty line that carries the end-of-line character. */
    if (!read_line(s, level)) {
        level->limit = 0;
        if (end_line_char_inactive(s)) level->limit = -1;
        else put_end_line_char(s, level, 0);
        level->loc = 0;
        level->state = ST_NEW;
        level->line_number = 1;
    }
}

/* Every token list that is read goes through here: a list that holds line marks is read as the list with their digits (5.27). */
void begin_token_list(TexState *s, TokList *list, int token_type) {
    if (list->marks != MARKS_NONE && toklist_has_marks(list)) {
        list = line_marks_resolve(s, list);
    }
    if (s->input_length >= INPUT_STACK_MAX) {
        toklist_release(list);
        input_stack_overflow(s);        /* (does not return) */
    }
    InputLevel *level = push_tokens(s, token_type, list->tokens, list->length);
    level->list = list;         /* takes the caller's reference */
}

void back_list(TexState *s, TokList *list) { begin_token_list(s, list, TT_BACKED_UP); }
void ins_list(TexState *s, TokList *list) { begin_token_list(s, list, TT_INSERTED); }

/* TeX pops token-list levels that are used up before pushing, to conserve stack space. */
void pop_finished_levels(TexState *s) {
    for (;;) {
        const InputLevel *level = s->input_top;     /* (the cleared level below an empty stack is LV_FILE) */
        if (level->kind != LV_TOKENS) {
            return;
        }
        if (level->token_type == TT_V_TEMPLATE) {
            return;                                 /* do_endv looks for it (M7) */
        }
        if (level->index < level->count) {
            return;
        }
        if (level->token_type == TT_U_TEMPLATE) {
            end_token_list(s);                      /* (its end is checked there) */
        } else {
            pop_level(s);
        }
    }
}

void back_input(TexState *s) {
    long digit = -1;
    if (s->cmp.on) {
        digit = rec_cmp_digit_at_top(s);        /* (a digit of a macro put back is still that digit: rec_cmp_backed_up) */
    }
    uint32_t col = sync_token_col(s);           /* (before the level it came from ends: cursor sync, 5.91) */
    pop_finished_levels(s);
    Token t = s->cur_tok;
    if (!TOK_IS_CS(t)) {
        if (TOK_CAT(t) == CAT_LEFT_BRACE) --s->align_state;
        else if (TOK_CAT(t) == CAT_RIGHT_BRACE) ++s->align_state;
    }
    InputLevel *level = push_tokens(s, TT_BACKED_UP, NULL, 1);
    level->one[0] = t;
    level->tokens = level->one;
    level->sync_col = col;
    if (s->cmp.on) {
        rec_cmp_backed_up(s, digit);
    }
}

/* The token just backed up is to be read without being expanded (\\noexpand): the level becomes the marker and the token. */
void back_input_unexpanded(TexState *s) {
    InputLevel *level = &s->input[s->input_length - 1];
    level->one[1] = level->one[0];
    level->one[0] = TOK_SPECIAL(SPEC_DONT_EXPAND, 0);
    level->count = 2;
}

void back_error(TexState *s, const char *format, ...) {
    char text[480];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    back_input(s);
    tex_error(s, "%s", text);
}

void back_error_end(TexState *s) {
    back_input(s);
    error_end(s);
}

void ins_error_end(TexState *s) {
    back_input(s);
    s->input[s->input_length - 1].token_type = TT_INSERTED;
    error_end(s);
}

static bool is_hex(int c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }
static int hex_value(int c) { return c <= '9' ? c - '0' : c - 'a' + 10; }


static void set_from_cs(TexState *s, NameId id) {
    s->cur_cs = id;
    /* The name a definition is about to give a meaning to (get_r_token) is not read when rec_name_fetch_free says so.
     * A token of a macro's argument (macro_call: the scanner is matching), or one that scan_toks only appends (append_fetch):
     * nothing looks at its meaning but this function, for whether it is \outer (an error here) or a & or \cr (which could end an
     * alignment entry), and a definition after a # for whether it is a parameter character. While it is none of them
     * (cmd_kind_plain), that is all the piece depends on: a read of its kind (rec_note_kind_read), which a meaning of another
     * kind in its place fails. */
    Cell cell = CELL(REGION_MEANING, id);
    Value meaning = 0;
    bool operand_macro = false;                 /* a comparison's operand may be the digits of this macro (rec_cmp_macro) */
    if (s->cmp.on) {
        s->cmp.meaning_pos = CMP_NO_READ;
        int peeked = MEANING_CMD(cell_peek(s, cell));
        operand_macro = peeked >= CMD_CALL && peeked <= CMD_LONG_OUTER_CALL;
    }
    if (rec_name_fetch_free(s)) {
        meaning = cell_peek(s, cell);
    } else if (s->scanner_status == SCAN_MATCHING || s->append_fetch) {
        /* a token of a macro's argument, or of a token list scanned without expansion (roadmap 5.45) */
        meaning = cell_peek(s, cell);
        int cmd = MEANING_CMD(meaning);
        if (cmd_kind_plain(cmd)) {
            rec_note_kind_read(s, cell);
        } else {
            meaning = cell_get(s, cell);
        }
    } else if (operand_macro) {
        uint32_t pos = CMP_NO_READ;
        meaning = rec_cmp_read(s, cell, &pos, false);   /* (any other meaning is read as a value) */
        rec_cmp_meaning(s, cell, pos);
    } else if (s->scanner_status == SCAN_SKIPPING) {
        /* skipped conditional text (pass_text): the meaning matters only if it is \outer, a & or \cr, a conditional, or \fi, \else
         * or \or (roadmap 5.45) */
        meaning = cell_peek(s, cell);
        int cmd = MEANING_CMD(meaning);
        if (cmd_kind_plain(cmd) && cmd != CMD_IF_TEST && cmd != CMD_FI_OR_ELSE) {
            rec_note_skip_read(s, cell);
        } else {
            meaning = cell_get(s, cell);
        }
    } else {
        meaning = cell_get(s, cell);
    }
    s->cur_cmd = MEANING_CMD(meaning);
    s->cur_chr = (long)MEANING_OPERAND(meaning);
    s->cur_tok = TOK_CS(id);
    if (cmd_is_outer(s->cur_cmd)) {
        check_outer_validity(s);
        s->cur_tok = s->cur_cs == NAME_NONE ? TOK_CHAR(s->cur_cmd, s->cur_chr) : TOK_CS(s->cur_cs);
    }
}

static void set_char(TexState *s, int cat, int chr) {
    s->cur_cmd = cat;
    s->cur_chr = chr;
    s->cur_tok = TOK_CHAR(cat, chr);
}


/* ---- Unicode documents: the tokenizer over a line of UTF-8 (docs/tex-core-roadmap.md 5.92) ----
 *
 * The line buffer holds bytes, as in an 8-bit document, so that every position (loc, limit, the columns of cursor sync) is a byte index;
 * the characters are decoded where they are read. XeTeX's ^^ notation is ^^X, ^^xx, and up to six ^ followed by as many lowercase hex
 * digits (^^^^xxxx, ^^^^^^xxxxxx); the bytes of such a sequence are all ASCII, so they are looked at as bytes. */

/* How many ^ (the character `sup`) begin a ^^ sequence of hex digits at byte k (the first ^ is at k - 1), or 0 for none: XeTeX's
 * count, at most six, checked against the hex digits after it. *single: no hex form, but ^^X with X below 128. */
static int sup_count_at(const InputLevel *l, long k, int sup, bool *single) {
    *single = false;
    if (k > l->limit || l->line[k] != sup || k >= l->limit) {
        return 0;
    }
    int count = 2;
    while (count < 6 && k + 2 * count - 2 <= l->limit && l->line[k + count - 1] == sup) {
        count += 1;
    }
    for (int d = 1; d <= count; ++d) {
        if (!is_hex(l->line[k + count - 2 + d])) {
            *single = l->line[k + 1] < 128;
            return 0;
        }
    }
    return count;
}

/* The value of the `count` hex digits of a ^^ sequence whose second ^ is at byte k. */
static long sup_value(const InputLevel *l, long k, int count) {
    long v = 0;
    for (int d = 1; d <= count; ++d) {
        v = 16 * v + hex_value(l->line[k + count - 2 + d]);
    }
    return v;
}

/* Replaces the bytes [at, at + consumed) of a line by the encoding of c (never longer) and shifts the rest left. */
static void line_reduce(InputLevel *l, long at, long consumed, uint32_t c) {
    uint8_t bytes[4];
    int n = utf8_encode(c, bytes);
    memcpy(l->line + at, bytes, (size_t)n);
    long shift = consumed - n;
    if (shift <= 0) {
        return;
    }
    long end = l->limit + 4;                    /* (the buffer's room: the end-of-line character may take four bytes) */
    for (long k = at + n; k + shift < end; ++k) {
        l->line[k] = l->line[k + shift];
    }
    l->limit -= shift;
}

/* One step of get_next on a file level in a Unicode document: true when it made a token, false when it passed over a character (the caller
 * goes round again and ends the line when it is used up). Out of line, so that the registers it needs are not saved on every token of an
 * 8-bit document. */
static __attribute__((noinline)) bool next_file_token_utf8(TexState *s, InputLevel *level) {
    s->sync_file_at = (uint32_t)level->loc;
    int n = 1;
    long c = (long)line_char(level, level->loc, &n);
    level->loc += n;
reswitch:;
    int cat = (int)cell_get(s, CELL(REGION_CATCODE, c));
    s->cur_chr = c;
    s->cur_cmd = cat;
    switch (cat) {
    case 0: {                                       /* escape */
        if (level->loc > level->limit) {
            set_from_cs(s, NAME_NULL);
            return true;
        }
    start_cs:;
        long k = level->loc;
        int len = 1;
        long first = (long)line_char(level, k, &len);
        int first_cat = (int)cell_get(s, CELL(REGION_CATCODE, first));
        k += len;
        if (first_cat == CAT_LETTER || first_cat == CAT_SPACER) {
            level->state = ST_SKIP;
        } else {
            level->state = ST_MID;
        }
        long last = first;
        int last_cat = first_cat;
        long last_at = level->loc;              /* where `last` begins */
        long chars = 1;
        bool letters = first_cat == CAT_LETTER && k <= level->limit;
        if (letters) {
            do {
                last_at = k;
                last = (long)line_char(level, k, &len);
                last_cat = (int)cell_get(s, CELL(REGION_CATCODE, last));
                k += len;
                chars += 1;
            } while (last_cat == CAT_LETTER && k <= level->limit);
        }
        /* an expanded code (^^A, ^^df, ^^^^2013) right after the last character read is reduced in the buffer, and the name scanned
         * again */
        if (last_cat == CAT_SUP_MARK && last < 128) {
            bool single = false;
            int count = sup_count_at(level, k, (int)last, &single);
            if (count > 0) {
                long v = sup_value(level, k, count);
                if (v <= 0x10FFFF) {
                    line_reduce(level, last_at, 2 * count, (uint32_t)v);
                    goto start_cs;
                }
            } else if (single) {
                long x = level->line[k + 1];
                if (x < 64) {
                    x += 64;
                } else {
                    x -= 64;
                }
                line_reduce(level, last_at, 3, (uint32_t)x);
                goto start_cs;
            }
        }
        if (letters) {
            if (last_cat != CAT_LETTER) {
                k = last_at;
                chars -= 1;
            }
            if (chars > 1) {
                NameId id = name_lookup(&s->names, level->line + level->loc, (size_t)(k - level->loc));
                level->loc = k;
                set_from_cs(s, id);
                return true;
            }
        }
        NameId single_id = name_single(&s->names, (uint32_t)first);
        level->loc += char_length_at(level, level->loc);
        set_from_cs(s, single_id);
        return true;
    }
    case CAT_ACTIVE:
        level->state = ST_MID;
        set_from_cs(s, name_active(&s->names, (uint32_t)c));
        return true;
    case CAT_SUP_MARK:
        if (c < 128) {
            bool single = false;
            int count = sup_count_at(level, level->loc, (int)c, &single);
            if (count > 0) {
                long v = sup_value(level, level->loc, count);
                if (v <= 0x10FFFF) {
                    level->loc += 2 * count - 1;
                    c = v;
                    goto reswitch;
                }
            } else if (single) {
                long x = level->line[level->loc + 1];
                level->loc += 2;
                if (x < 64) {
                    c = x + 64;
                } else {
                    c = x - 64;
                }
                goto reswitch;
            }
        }
        level->state = ST_MID;
        set_char(s, cat, (int)c);
        return true;
    case CAT_INVALID:
        tex_error(s, "Text line contains an invalid character");
        return false;
    case CAT_IGNORE:
        return false;
    case CAT_COMMENT:
        level->loc = level->limit + 1;
        return false;
    case CAT_CAR_RET:
        level->loc = level->limit + 1;
        if (level->state == ST_MID) {
            set_char(s, CAT_SPACER, ' ');
            return true;
        }
        if (level->state == ST_SKIP) {
            return false;
        }
        set_from_cs(s, s->par_id);                   /* a blank line */
        return true;
    case CAT_SPACER:
        if (level->state == ST_MID) {
            level->state = ST_SKIP;
            set_char(s, CAT_SPACER, ' ');
            return true;
        }
        return false;
    case CAT_LEFT_BRACE:
        level->state = ST_MID;
        ++s->align_state;
        set_char(s, cat, (int)c);
        return true;
    case CAT_RIGHT_BRACE:
        level->state = ST_MID;
        --s->align_state;
        set_char(s, cat, (int)c);
        return true;
    default:                                         /* $ & # _ letters and others */
        level->state = ST_MID;
        set_char(s, cat, (int)c);
        return true;
    }
}

/* TeX's runaway: shows what a definition, argument, preamble or text collected so far. */
void runaway(TexState *s) {
    if (s->scanner_status <= SCAN_SKIPPING) return;
    print_nl(s, "Runaway ");
    switch (s->scanner_status) {
    case SCAN_DEFINING: print_str(s, "definition"); break;
    case SCAN_MATCHING: print_str(s, "argument"); break;
    case SCAN_ALIGNING: print_str(s, "preamble"); break;
    default: print_str(s, "text"); break;
    }
    print_char(s, '?');
    print_ln(s);
    if (s->runaway_buffer) {
        /* macro_call collects all the arguments of a call in one buffer: the one being scanned is shown */
        size_t start = 0;
        if (s->scanner_status == SCAN_MATCHING) {
            start = s->runaway_start;
        }
        const TokBuf *b = s->runaway_buffer;
        show_token_list(s, b->data + start, b->length - start, s->error_line - 10);
    }
}

/* TeX's check_outer_validity: an \outer macro, or the end of a file, where it is not allowed. */
void check_outer_validity(TexState *s) {
    if (s->scanner_status == SCAN_NORMAL) return;
    s->deletions_allowed = false;
    if (s->cur_cs != NAME_NONE) {
        InputLevel *top = s->input_length ? &s->input[s->input_length - 1] : NULL;
        if (!top || top->kind == LV_TOKENS || top->name_code < 1 || top->name_code > 17) {
            Token t = TOK_CS(s->cur_cs);
            back_list(s, toklist_new(&t, 1));
        }
        s->cur_cmd = CAT_SPACER;
        s->cur_chr = ' ';
    }
    if (s->scanner_status > SCAN_SKIPPING) {
        runaway(s);
        if (s->cur_cs == NAME_NONE) print_err(s, "File ended");
        else { s->cur_cs = NAME_NONE; print_err(s, "Forbidden control sequence found"); }
        print_str(s, " while scanning ");
        Token list[2];
        size_t n = 0;
        switch (s->scanner_status) {
        case SCAN_DEFINING:
            print_str(s, "definition");
            list[n++] = TOK_CHAR(CAT_RIGHT_BRACE, '}');
            break;
        case SCAN_MATCHING:
            print_str(s, "use");
            list[n++] = TOK_CS(s->par_id);
            s->long_state = CMD_OUTER_CALL;
            break;
        case SCAN_ALIGNING:
            print_str(s, "preamble");
            list[n++] = TOK_CS(s->frozen_cr);
            list[n++] = TOK_CHAR(CAT_RIGHT_BRACE, '}');
            s->align_state = -1000000;
            break;
        default:
            print_str(s, "text");
            list[n++] = TOK_CHAR(CAT_RIGHT_BRACE, '}');
            break;
        }
        print_str(s, " of ");
        print_cs_plain(s, s->warning_index);
        ins_list(s, toklist_new(list, n));
        error_end(s);
    } else {
        print_err(s, "Incomplete ");
        print_cmd_chr(s, CMD_IF_TEST, s->cur_if);
        print_str(s, "; all text was ignored after line ");
        s->unit_uses_line = true;
        print_int(s, s->skip_line);
        if (s->cur_cs != NAME_NONE) s->cur_cs = NAME_NONE;
        Token fi = TOK_CS(s->frozen_fi);
        s->cur_tok = fi;
        back_input(s);
        s->input[s->input_length - 1].token_type = TT_INSERTED;
        error_end(s);
    }
    s->deletions_allowed = true;
}

static void terminal_eof(TexState *s) {
    if (INTERACTION(s) > NONSTOP_MODE) {
        print_ln(s);
        print_str(s, "*");
        s->terminal_read = true;                 /* the line of the terminal that named the file has been replaced by an empty one */
        tex_fatal(s, "Emergency stop");
    }
    tex_fatal(s, "Emergency stop");
}

static void get_next_raw(TexState *s) {
    for (;;) {
        s->cur_cs = NAME_NONE;
        if (s->input_length == 0) terminal_eof(s);
        InputLevel *level = &s->input[s->input_length - 1];
        if (level->kind == LV_TOKENS) {
            if (level->index < level_length(level)) {
                const Token *tokens = level_tokens(level);
                Token t = tokens[level->index++];
                if (TOK_IS_CS(t)) { set_from_cs(s, TOK_CS_ID(t)); return; }
                int cat = TOK_CAT(t);
                if (cat == 0 && TOK_SPECIAL_KIND(t) == SPEC_OUT_PARAM) {
                    /* #n in the body of a macro: its argument is read next, as a level of its own */
                    const MacroArg *arg = &s->param_stack[level->param_start + TOK_SPEC_CODE(t) - 1];
                    push_tokens(s, TT_PARAMETER_LIST, arg->tokens, arg->length);
                    continue;
                }
                if (TOK_IS_ORIGINAL(t)) {
                    NameId name = TOK_ORIGINAL_ID(t);
                    if (!primitive_name_meaning(s, name, &s->cur_cmd, &s->cur_chr)) {
                        tex_fatal(s, "internal error: invalid original-meaning token");
                    }
                    s->cur_cs = name;
                    s->cur_tok = t;
                    return;
                }
                if (cat == 0 && TOK_SPECIAL_KIND(t) == SPEC_LINE) {
                    /* begin_token_list turns every line mark into digits before a list is read (5.27) */
                    tex_fatal(s, "internal error: a line mark on the input stack");
                }
                if (cat == 0) {
                    /* \noexpand: the control sequence that follows is not expanded this once */
                    NameId id = TOK_CS_ID(tokens[level->index++]);
                    Value meaning = cell_get(s, CELL(REGION_MEANING, id));
                    s->cur_cs = id;
                    s->cur_cmd = MEANING_CMD(meaning);
                    s->cur_chr = (long)MEANING_OPERAND(meaning);
                    s->cur_tok = TOK_CS(id);
                    if (is_expandable(s->cur_cmd)) { s->cur_cmd = CMD_RELAX; s->cur_chr = NO_EXPAND_FLAG; }
                    return;
                }
                set_char(s, cat, TOK_CODE(t));
                if (cat == CAT_LEFT_BRACE) ++s->align_state;
                else if (cat == CAT_RIGHT_BRACE) --s->align_state;
                return;
            }
            /* An output routine whose text runs out while it is still being read is unbalanced (its closing brace was never seen as
             * the end of the output group): the page builder cannot go on (pdfTeX makes this a fatal error). */
            if (level->token_type == TT_OUTPUT_TEXT) tex_fatal(s, "Emergency stop");
            end_token_list(s);
            continue;
        }
        if (level->loc <= level->limit) {
            if (s->unicode) {
                if (next_file_token_utf8(s, level)) {
                    return;
                }
                continue;
            }
            s->sync_file_at = (uint32_t)level->loc;     /* (where the token begins: cursor sync, 5.91) */
            int c = level->line[level->loc++];
        reswitch:;
            int cat = (int)cell_get(s, CELL(REGION_CATCODE, c));
            s->cur_chr = c;
            s->cur_cmd = cat;
            switch (cat) {
            case 0: {                                       /* escape */
                if (level->loc > level->limit) { set_from_cs(s, NAME_NULL); return; }
            start_cs:;
                long k = level->loc;
                int first = level->line[k], first_cat = (int)cell_get(s, CELL(REGION_CATCODE, first));
                ++k;
                level->state = (first_cat == CAT_LETTER || first_cat == CAT_SPACER) ? ST_SKIP : ST_MID;
                int last = first, last_cat = first_cat;
                bool letters = first_cat == CAT_LETTER && k <= level->limit;
                if (letters) {
                    do {
                        last = level->line[k];
                        last_cat = (int)cell_get(s, CELL(REGION_CATCODE, last));
                        ++k;
                    } while (last_cat == CAT_LETTER && k <= level->limit);
                }
                /* If an expanded code such as ^^A or ^^df is present, reduce it and rescan. */
                if (level->line[k] == last && last_cat == CAT_SUP_MARK && k < level->limit) {
                    int c1 = level->line[k + 1];
                    if (c1 < 128) {
                        int d = 2;
                        if (is_hex(c1) && k + 2 <= level->limit) {
                            int c2 = level->line[k + 2];
                            if (is_hex(c2)) ++d;
                        }
                        if (d > 2) level->line[k - 1] = (uint8_t)(16 * hex_value(c1) + hex_value(level->line[k + 2]));
                        else level->line[k - 1] = (uint8_t)(c1 < 64 ? c1 + 64 : c1 - 64);
                        level->limit -= d;
                        for (; k <= level->limit; ++k) level->line[k] = level->line[k + d];
                        goto start_cs;
                    }
                }
                if (letters) {
                    if (last_cat != CAT_LETTER) --k;
                    if (k > level->loc + 1) {
                        /* A name met in skipped text (pass_text) is entered like any other. TeX gives one it has never seen the
                         * meaning of undefined_control_sequence, which is what a new entry has, so nothing printed changes; but which
                         * names the table holds is identity data that outlives a build, and the meaning cell read must be the name's
                         * own: a skipped \co read as undefined_control_sequence would not see a later \let\co=\iftrue placed
                         * above it, and the recorded unit would be replayed with the wrong nesting of conditionals. */
                        NameId id = name_lookup(&s->names, level->line + level->loc, (size_t)(k - level->loc));
                        level->loc = k;
                        set_from_cs(s, id);
                        return;
                    }
                }
                {
                    NameId single = NAME_SINGLE_BASE + level->line[level->loc];
                    ++level->loc;                       /* before an \\outer macro is found out (the context of that error shows the name as read) */
                    set_from_cs(s, single);
                }
                return;
            }
            case CAT_ACTIVE:
                level->state = ST_MID;
                set_from_cs(s, (NameId)c);
                return;
            case CAT_SUP_MARK:
                if (level->loc < level->limit && c == level->line[level->loc]) {
                    int c1 = level->line[level->loc + 1];
                    if (c1 < 128) {
                        level->loc += 2;
                        if (is_hex(c1) && level->loc <= level->limit) {
                            int c2 = level->line[level->loc];
                            if (is_hex(c2)) { ++level->loc; c = 16 * hex_value(c1) + hex_value(c2); goto reswitch; }
                        }
                        c = c1 < 64 ? c1 + 64 : c1 - 64;
                        goto reswitch;
                    }
                }
                level->state = ST_MID;
                set_char(s, cat, c);
                return;
            case CAT_INVALID:
                tex_error(s, "Text line contains an invalid character");
                continue;
            case CAT_IGNORE:
                continue;
            case CAT_COMMENT:
                level->loc = level->limit + 1;
                continue;
            case CAT_CAR_RET:
                level->loc = level->limit + 1;
                if (level->state == ST_MID) { set_char(s, CAT_SPACER, ' '); return; }
                if (level->state == ST_SKIP) continue;
                set_from_cs(s, s->par_id);                   /* a blank line */
                return;
            case CAT_SPACER:
                if (level->state == ST_MID) { level->state = ST_SKIP; set_char(s, CAT_SPACER, ' '); return; }
                continue;
            case CAT_LEFT_BRACE:
                level->state = ST_MID;
                ++s->align_state;
                set_char(s, cat, c);
                return;
            case CAT_RIGHT_BRACE:
                level->state = ST_MID;
                --s->align_state;
                set_char(s, cat, c);
                return;
            default:                                         /* $ & # _ letters and others */
                level->state = ST_MID;
                set_char(s, cat, c);
                return;
            }
        }
        /* End of the line: fetch the next one, or close the file. */
        if (level->name_code >= 1 && level->name_code <= 17) {     /* a \read line has ended */
            s->cur_cmd = 0; s->cur_chr = 0; s->cur_tok = 0;
            return;
        }
        if (!s->force_eof) {
            if (read_line(s, level)) {
                sync_line_read(s);              /* (what comes next is this line's material: cursor sync, roadmap 5.90) */
                continue;
            }
            ++level->line_number;               /* tex.web increments `line` before it looks for the next one, so the end of a file is on line n+1 */
            TokList *every_eof = s->etex_mode ? toktab_get(s, (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYEOF))) : NULL;
            if (every_eof && every_eof->length && !level->eof_seen) {
                level->eof_seen = true;
                begin_token_list(s, toklist_retain(every_eof), TT_EVERY_EOF);
                continue;
            }
        }
        s->force_eof = false;
        if (level->name_code >= 19) { print_char(s, ')'); --s->open_parens; }
        pop_level(s);
        check_outer_validity(s);
    }
}

/* TeX's get_next, with its last step: "if an alignment entry has just ended, take appropriate action". An & or \cr
 * (or \span) met at brace depth 0 of a cell ends the entry: the <v_j> template, or \endtemplate alone after \omit,
 * is inserted in its place (the command that ended the entry is kept in the column record). */
/* The token a line given back starts with has been read again from its file (s->ahead_back, 5.57; a character too, 5.74): pdfTeX read
 * it from the list it was put back in, which stays on the stack, used up, until the next token is read. That level is made here, so
 * that a context shows it as pdfTeX does ("<recently read>"). */
static __attribute__((noinline)) void recently_read_again(TexState *s) {
    s->ahead_back = false;
    const InputLevel *top = s->input_top;
    if (s->input_length == 0 || top->kind != LV_FILE || top->birth != s->ahead_back_birth) {
        tex_fatal(s, "internal error: a line given back was not read again");
    }
    Token t = 0;
    if (s->cur_cs == NAME_NONE) {
        t = TOK_CHAR(s->cur_cmd, s->cur_chr);
    } else {
        t = TOK_CS(s->cur_cs);
    }
    if (t != s->ahead_back_tok) {
        tex_fatal(s, "internal error: a line given back was read again as another token");
    }
    uint32_t col = sync_token_col(s);
    InputLevel *level = push_tokens(s, TT_BACKED_UP, NULL, 1);
    level->one[0] = t;
    level->tokens = level->one;
    level->index = 1;
    level->sync_col = col;
}

static __attribute__((noinline)) void get_next_slow(TexState *s) {
    if (s->file_length_pending) {
        rec_file_consumed(s);       /* (the first token after \input opened a disk file: its bytes are read, 5.60) */
    }
    for (;;) {
        get_next_raw(s);
        if (s->ahead_back) {
            recently_read_again(s);
        }
        if (s->cur_cmd <= CAT_CAR_RET && s->cur_cmd >= CAT_TAB_MARK && s->align_state == 0) {
            if (!align_insert_template(s)) return;
            continue;
        }
        return;
    }
}

/* The clock and stdin are looked at every few thousand tokens (rec_poll), then the token is read the long way. */
static __attribute__((noinline)) void get_next_poll(TexState *s) {
    rec_poll(s);
    get_next_slow(s);
}

void get_next(TexState *s);

/* Where the fast path of get_next found no token to take, the two things that happen most are done here and the fast path is
 * tried again: a token list that is used up ends (get_next_raw does the same; the end of an output routine or of a <u_j> template
 * is an event and is left to it), and a parameter #n of a macro body opens the argument as a level of its own. When neither
 * applies (a file, an empty input stack, any other token) the token is read the long way. */
static __attribute__((noinline)) void get_next_edge(TexState *s) {
    bool moved = false;
    for (;;) {
        InputLevel *level = s->input_top;
        if (level->kind != LV_TOKENS) {
            break;                  /* a file, or the cleared level below an empty stack (its kind is LV_FILE) */
        }
        if (level->index >= level->count) {
            if (level->token_type == TT_OUTPUT_TEXT || level->token_type == TT_U_TEMPLATE) {
                break;
            }
            pop_level(s);
            moved = true;
            continue;
        }
        Token t = level->tokens[level->index];
        if (TOK_IS_CS(t) || TOK_CAT(t) != 0 || TOK_SPECIAL_KIND(t) != SPEC_OUT_PARAM) {
            break;
        }
        level->index += 1;
        const MacroArg *arg = &s->param_stack[level->param_start + TOK_SPEC_CODE(t) - 1];
        push_tokens(s, TT_PARAMETER_LIST, arg->tokens, arg->length);
        moved = true;
    }
    if (moved) {
        s->poll_count += 1;         /* one token, counted once */
        get_next(s);
        return;
    }
    get_next_slow(s);
}

/* The meaning of `id` when set_from_cs would only note a read of its kind that this segment has noted already (record.c,
 * note_meaning_kind: the stamps Region.kstamp and sstamp), and the meaning is still of that kind: in skipped text (a skip read), or
 * in a macro's argument or a token list scanned without expansion (a kind read, or a skip read, which is stricter). False otherwise,
 * with nothing done; the caller then goes the ordinary way through set_from_cs. Not while a comparison's operands are scanned or a
 * definition fetches its name, where set_from_cs does more. */
static inline bool meaning_kind_noted(const TexState *s, NameId id, Value *value) {
#ifdef NUTEX_NO_TRACKING
    (void)s;
    (void)id;
    (void)value;
    return false;
#else
    if (s->cmp.on || s->name_fetch) {
        return false;
    }
    const Region *region = &s->regions[REGION_MEANING];
    size_t index = CELL_INDEX(CELL(REGION_MEANING, id));
    if (index >= region->size) {
        return false;
    }
    Value meaning = region->data[index];
    int cmd = MEANING_CMD(meaning);
    if (!cmd_kind_plain(cmd)) {
        return false;
    }
    if (s->scanner_status == SCAN_SKIPPING) {
        if (cmd == CMD_IF_TEST || cmd == CMD_FI_OR_ELSE) {
            return false;
        }
        if (region->sstamp[index] != s->rec_serial) {
            return false;
        }
        *value = meaning;
        return true;
    }
    if (s->scanner_status != SCAN_MATCHING && !s->append_fetch) {
        return false;
    }
    if (region->kstamp[index] != s->rec_serial && region->sstamp[index] != s->rec_serial) {
        return false;
    }
    *value = meaning;
    return true;
#endif
}

/* The next token of a token list is most of what get_next does: a control sequence that is not \outer, or a character, neither of
 * which can end an alignment entry (command codes 4 and 5), is taken here with nothing else to look at. Anything else goes through
 * get_next_edge (the end of a list, a file or an empty stack: index = count = 0 there, a parameter, \noexpand) or through
 * get_next_slow (a control sequence whose meaning cell this piece has not read yet: the read is noted there), which read the
 * same token again. Every way out of the fast path is a tail call, so the path itself saves no registers. */
void get_next(TexState *s) {
    s->poll_count -= 1;
    if (s->poll_count < 0) {
        get_next_poll(s);
        return;
    }
    InputLevel *level = s->input_top;       /* (the cleared level below the stack when it is empty: no token there) */
    size_t index = level->index;
    if (index >= level->count) {
        get_next_edge(s);
        return;
    }
    Token t = level->tokens[index];
    if (TOK_IS_CS(t)) {
        NameId id = TOK_CS_ID(t);
        Value meaning;
        if (!cell_get_noted(s, CELL(REGION_MEANING, id), &meaning) && !meaning_kind_noted(s, id, &meaning)) {
            get_next_slow(s);
            return;
        }
        int cmd = MEANING_CMD(meaning);
        if (cmd_is_outer(cmd) || (cmd >= CAT_TAB_MARK && cmd <= CAT_CAR_RET)) {
            get_next_slow(s);
            return;
        }
        level->index = index + 1;
        s->cur_cs = id;
        s->cur_cmd = cmd;
        s->cur_chr = (long)MEANING_OPERAND(meaning);
        s->cur_tok = t;
        return;
    }
    if (t >= TOK_NARROW_LIMIT) {
        /* a special token (category 0), or a character beyond 255 (Unicode documents), which get_next_edge passes to get_next_slow */
        get_next_edge(s);
        return;
    }
    int cat = (int)(t >> 8);
    if (cat >= CAT_TAB_MARK && cat <= CAT_CAR_RET) {
        get_next_slow(s);
        return;
    }
    level->index = index + 1;
    s->cur_cs = NAME_NONE;
    s->cur_cmd = cat;
    s->cur_chr = (long)TOK_NARROW_CODE(t);
    s->cur_tok = t;
    if (cat == CAT_LEFT_BRACE) {
        s->align_state += 1;
    } else if (cat == CAT_RIGHT_BRACE) {
        s->align_state -= 1;
    }
}

/* The same for skipped text (pass_text): tokens of the current token list are passed over while they are plain and are not a
 * conditional or \fi, \else, \or, which the caller counts. */
void mouth_skip_plain(TexState *s) {
    InputLevel *level = s->input_top;       /* (no tokens when the stack is empty or a file is being read) */
    const Token *tokens = level->tokens;
    size_t first = level->index;
    size_t index = first;
    size_t count = level->count;
    long braces = 0;
    while (index < count) {
        int cmd = 0;
        int class = plain_class(s, tokens[index], &cmd);
        if (class == PLAIN_NOT) {
            break;
        }
        if (class == PLAIN_CS) {
            if (cmd == CMD_FI_OR_ELSE || cmd == CMD_IF_TEST) {
                break;
            }
        } else if (class == PLAIN_LEFT_BRACE) {
            braces += 1;
        } else if (class == PLAIN_RIGHT_BRACE) {
            braces -= 1;
        }
        index += 1;
    }
    level->index = index;
    s->align_state += braces;
    s->poll_count -= (int)(index - first);
}

void get_token(TexState *s) { get_next(s); }

/* True when the innermost level is a file read from disk that was just opened inside another (roadmap 5.31): its first line, which TeX
 * read when it opened the file, is in the buffer and no token has come from it. The main loop is then in the state it is in at
 * the end of a line, with that line read in advance, and a checkpoint may be taken: the unit that opened the file (LaTeX's \input
 * with its hooks) ends there, and what the first line does (a \chapter that ends a page) is a unit of the file. */
static bool mouth_file_fresh(const TexState *s) {
    if (s->input_length < 2) {
        return false;
    }
    const InputLevel *l = s->input_top;
    if (l->kind != LV_FILE || l->name_code != 20 || !l->on_disk) {
        return false;
    }
    if (l->line_number != 1 || l->loc != 0 || l->state != ST_NEW) {
        return false;
    }
    return l->loc <= l->limit;
}

/* Before the next command, or after an expansion: macro calls read to their end are popped (TeX does so at the next get_next or
 * back_input, unobservably; a used-up output routine is not touched, its end is an event) and the question is whether the innermost
 * file is at a line end. A line whose last command came from a macro (LaTeX's \contentsline{...}{...}% in a .toc) ends there. */
static void mouth_read_ahead_back(TexState *s);

bool mouth_boundary(TexState *s) {
    for (;;) {
        if (s->input_length <= 1) {
            break;
        }
        const InputLevel *top = s->input_top;
        if (top->kind != LV_TOKENS || top->index < level_length(top)) {
            break;
        }
        /* A used-up macro call, a used-up list of tokens put back (\futurelet, \@ifnextchar) or inserted, or a used-up argument of a
         * macro (#2 of LaTeX's \par hook, \use_ii:nn): their end does nothing but pop the level (tex.web's end_token_list for token
         * types up to `macro`), which the next get_next would do before reading anything. */
        bool plain_end = top->token_type == TT_MACRO || top->token_type == TT_BACKED_UP || top->token_type == TT_INSERTED ||
                         top->token_type == TT_PARAMETER_LIST;
        if (!plain_end) {
            break;
        }
        end_token_list(s);
    }
    mouth_read_ahead_back(s);
    return mouth_line_finish(s);
}

/* The line a file level holds in its buffer is the line of its file that ends just before `position`, as read_line put it there
 * now: the same bytes (no ^^ reduced in it), the end-of-line character \endlinechar gives now, and nothing \pausing would show.
 * *start: where that line begins in the file; *length: its bytes in the buffer (without the trailing spaces read_line drops). */
static bool line_as_read(TexState *s, const InputLevel *l, size_t *start, size_t *length) {
    if (l->data == NULL || l->line_lens != NULL || l->position == 0 || l->position > l->length) {
        return false;
    }
    if ((long)cell_get(s, CELL(REGION_INT, INT_PAUSING)) > 0 && INTERACTION(s) > NONSTOP_MODE) {
        return false;                       /* (reading it again would show it and wait) */
    }
    size_t end = l->position;
    if (l->data[end - 1] == '\n') {
        end -= 1;
        if (end > 0 && l->data[end - 1] == '\r') {
            end -= 1;
        }
    } else if (l->data[end - 1] == '\r') {
        end -= 1;
    }
    size_t from = end;
    while (from > 0 && l->data[from - 1] != '\n' && l->data[from - 1] != '\r') {
        from -= 1;
    }
    size_t at = from;
    size_t line_start = 0;
    size_t n = 0;
    if (!split_line(l->data, l->length, &at, &line_start, &n)) {
        return false;
    }
    if (at != l->position) {
        return false;
    }
    long limit = (long)n;
    if (end_line_char_inactive(s)) {
        limit -= 1;
    }
    if (l->limit != limit) {
        return false;
    }
    if (n > 0 && memcmp(l->line, l->data + line_start, n) != 0) {
        return false;
    }
    if (!end_line_char_inactive(s)) {
        Value c = cell_get(s, CELL(REGION_INT, INT_ENDLINECHAR));
        if (l->line[n] != (uint8_t)c) {
            return false;
        }
    }
    *start = line_start;
    *length = n;
    return true;
}

/* The catcode of byte k of a file level's line. */
static int line_cat(TexState *s, const InputLevel *f, long k) {
    return (int)cell_get(s, CELL(REGION_CATCODE, f->line[k]));
}

/* The bytes of line f before index `first` are all ones the tokenizer passes over at the start of a line (spaces and ignored
 * characters): a token that begins at `first` is the line's first. */
static bool line_blank_before(TexState *s, const InputLevel *f, long first) {
    for (long k = 0; k < first; ++k) {
        int cat = line_cat(s, f, k);
        if (cat != CAT_SPACER && cat != CAT_IGNORE) {
            return false;
        }
    }
    return true;
}

/* A control sequence read ahead from the start of line f, which stands just after it (f->loc): the tokenizer would make the same token
 * of the same bytes now and leave the same state. *examined: the index after the last byte it looked at (a name of letters, or of
 * one letter, ends at the byte after it, which was looked at; one of another character ends at itself). */
static bool ahead_cs_at_start(TexState *s, const InputLevel *f, NameId id, long *examined) {
    if (id < NAME_SINGLE_BASE) {
        /* an active character */
        long first = f->loc - 1;
        if (first < 0 || f->line[first] != id || line_cat(s, f, first) != CAT_ACTIVE) {
            return false;
        }
        if (!line_blank_before(s, f, first) || f->state != ST_MID) {
            return false;
        }
        *examined = f->loc;
        return true;
    }
    if (id == NAME_NULL) {
        return false;                       /* (the empty name) */
    }
    size_t name_length = 0;
    (void)name_text(&s->names, id, &name_length);
    long loc = f->loc;
    long first = loc - (long)name_length;
    long escape = first - 1;
    if (escape < 0 || name_length == 0) {
        return false;
    }
    if (line_cat(s, f, escape) != CAT_ESCAPE) {
        return false;
    }
    if (!line_blank_before(s, f, escape)) {
        return false;                       /* (the token was not the first of its line) */
    }
    for (long k = escape; k <= loc && k <= f->limit; ++k) {
        if (line_cat(s, f, k) == CAT_SUP_MARK) {
            return false;                   /* (a ^^ sequence would be reduced) */
        }
    }
    int first_cat = line_cat(s, f, first);
    int next_cat = -1;
    if (loc <= f->limit) {
        next_cat = line_cat(s, f, loc);
    }
    int state = ST_MID;
    if (name_length == 1) {
        if (first_cat == CAT_LETTER && next_cat == CAT_LETTER) {
            return false;                   /* (the name would go on) */
        }
        if (first_cat == CAT_LETTER || first_cat == CAT_SPACER) {
            state = ST_SKIP;
        }
        if (id != (NameId)(NAME_SINGLE_BASE + f->line[first])) {
            return false;
        }
    } else {
        for (long k = first; k < loc; ++k) {
            if (line_cat(s, f, k) != CAT_LETTER) {
                return false;
            }
        }
        if (next_cat == CAT_LETTER) {
            return false;
        }
        state = ST_SKIP;
        if (name_find(&s->names, f->line + first, name_length) != id) {
            return false;
        }
    }
    if (f->state != state) {
        return false;
    }
    if (first_cat == CAT_LETTER) {
        *examined = loc + 1;                /* (the byte that ended the name, or the end of the line) */
    } else {
        *examined = loc;
    }
    return true;
}

/* A character read ahead from the start of line f, which stands just after it: a letter, an other character or a math shift (a brace
 * would move align_state, an alignment tab may end an entry, and a superscript character may begin a ^^ sequence). The tokenizer
 * looked at that byte alone. */
static bool ahead_char_at_start(TexState *s, const InputLevel *f, Token t, long *examined) {
    int cat = TOK_CAT(t);
    if (cat != CAT_LETTER && cat != CAT_OTHER && cat != CAT_MATH_SHIFT) {
        return false;
    }
    long first = f->loc - 1;
    if (first < 0 || f->line[first] != TOK_CODE(t) || line_cat(s, f, first) != cat) {
        return false;
    }
    if (!line_blank_before(s, f, first) || f->state != ST_MID) {
        return false;
    }
    *examined = f->loc;
    return true;
}

/* A token read ahead from the start of a line and put back (LaTeX's \@ifnextchar after \usepackage reads the first command of the
 * next line; \ignorespaces at the end of \document, \section or \item reads the first letter of the paragraph), the only token left
 * of its list, with the file it came from under it: the tokenizer would make the same token of the same bytes now, so the line can be
 * read again instead and the list dropped, which leaves the file at a line end where a checkpoint may be taken (roadmaps 5.57, 5.74).
 * Without this, a read-ahead kept every package of a preamble in one unit with the \begin{document} that follows it, and the first
 * paragraph in one unit with \begin{document}. The test reads the catcodes and \endlinechar as the tokenizer would, in the unit that
 * read the line. The unit depends on the bytes the tokenizer looked at (the blanks before the token, the token, and the byte that
 * ended a name), or on the whole line when the line's end decided the token (rec_read_ahead). */
static void mouth_read_ahead_back(TexState *s) {
    if (s->input_length < 2) {
        return;
    }
    const InputLevel *top = s->input_top;
    if (top->kind != LV_TOKENS || top->token_type != TT_BACKED_UP || top->index != 0 || level_length(top) != 1) {
        return;
    }
    InputLevel *f = s->input_top - 1;
    if (f->kind != LV_FILE || f->name_code != 20 || f->eof_seen || s->force_eof) {
        return;
    }
    if (s->input_length > 2 && !f->on_disk) {
        return;
    }
    if (f->line_number <= 1 || f->loc > f->limit + 1) {
        return;                             /* (the first line of a file is read when it is opened) */
    }
    if (s->unicode) {
        /* the tests below look at the line byte by byte: in a Unicode document only a line of ASCII is one character per byte */
        Value end_line = cell_get(s, CELL(REGION_INT, INT_ENDLINECHAR));
        if (end_line >= 128) {
            return;
        }
        for (long k = 0; k <= f->limit; ++k) {
            if (f->line[k] >= 128) {
                return;
            }
        }
    }
    if (s->mode != VMODE_ID || s->nest_len != 1 || s->scanner_status != SCAN_NORMAL || s->have_after_token || align_in_progress(s)) {
        return;                             /* (no checkpoint could be taken there) */
    }
    Token t = level_tokens(top)[0];
    long examined = 0;
    bool same = false;
    if (TOK_IS_CS(t)) {
        same = ahead_cs_at_start(s, f, TOK_CS_ID(t), &examined);
    } else {
        same = ahead_char_at_start(s, f, t, &examined);
    }
    if (!same) {
        return;
    }
    if (!rec_read_ahead_allowed(s)) {
        return;
    }
    size_t line_start = 0;
    size_t line_length = 0;
    if (!line_as_read(s, f, &line_start, &line_length)) {
        return;
    }
    size_t ahead_end = f->position;         /* (the line's end decided the token: the end-of-line character, or the bytes after it) */
    if (examined <= (long)line_length) {
        ahead_end = line_start + (size_t)examined;
    }
    rec_read_ahead(s, f, ahead_end, line_start, t);
    mouth_pop_level(s);
    s->ahead_back = true;
    s->ahead_back_birth = f->birth;
    s->ahead_back_tok = t;
    f->position = line_start;
    f->line_number -= 1;
    f->loc = 0;
    f->limit = -1;
    f->state = ST_NEW;
}

/* Draft mode (draft.c): expands the undefined control sequence in cur_cmd, which reports its error as always. When the caller took the
 * fetch as one for a draft mark, cur_cmd/cur_chr then say so (a \relax with DRAFT_MARK_FLAG) and the control sequence is in
 * draft_name; the caller is main_control, which draws it. Returns whether the fetch ended in a mark. */
static inline __attribute__((always_inline)) bool expand_for_draft(TexState *s, bool draft_ok) {
    bool is_mark = draft_ok && s->cur_cmd == CMD_UNDEFINED;
    NameId name = s->cur_cs;
    expand(s);
    if (!is_mark) {
        return false;
    }
    s->draft_name = name;
    s->cur_cs = s->frozen_relax;
    s->cur_cmd = CMD_RELAX;
    s->cur_chr = DRAFT_MARK_FLAG;
    s->cur_tok = TOK_CS(s->frozen_relax);
    return true;
}

void get_x_token(TexState *s) {
    /* main_control asks for its next command with boundary_ok set. When the expansion of macros (LaTeX's \par: the primitive,
     * then hooks that expand to nothing) finishes with the innermost file at the end of a line, that is the same state as the top
     * of main_control's loop, and a checkpoint may be taken here (roadmap 5.1); nested calls never are boundaries. */
    bool outer = s->boundary_ok;
    s->boundary_ok = false;
    bool draft_ok = s->draft_fetch;
    s->draft_fetch = false;
    for (;;) {
        get_next(s);
        if (!IS_EXPANDABLE(s->cur_cmd)) return;
        if (s->cur_cmd >= CMD_CALL) {
            if (s->cur_cmd < CMD_END_TEMPLATE) {
                macro_call(s);
                if (outer && s->rec && mouth_boundary_possible(s) && mouth_boundary(s) && rec_checkpoint(s)) goto finished;
                continue;
            }
            else {                                  /* the end of a template reads as endv */
                s->cur_cs = s->frozen_endv;
                s->cur_cmd = CMD_ENDV;
                s->cur_chr = 0;
                s->cur_tok = TOK_CS(s->frozen_endv);
                return;
            }
        } else {
            if (expand_for_draft(s, draft_ok)) {
                return;
            }
            /* an expansion that leaves nothing (a \fi ending the last command of a line, LaTeX's \l@section in a .toc) may end the line
             * as a macro call does; a file just opened is at the start of its first line */
            if (outer && s->rec && mouth_boundary_possible(s) && (mouth_file_fresh(s) || mouth_boundary(s)) && rec_checkpoint(s)) {
                goto finished;
            }
        }
    }
finished:
    /* the build was completed by replaying the rest of the document: main_control stops without looking at the command (a \relax
     * here, which must not be traced: the transcript already ends with the replayed units) */
    s->ended = true;
    s->cur_cs = s->frozen_relax;
    s->cur_cmd = CMD_RELAX;
    s->cur_chr = 256;
    s->cur_tok = TOK_CS(s->frozen_relax);
}

/* Like get_x_token, but starts from the token already in cur_cmd/cur_chr. */
void x_token(TexState *s) {
    bool draft_ok = s->draft_fetch;
    s->draft_fetch = false;
    while (is_expandable(s->cur_cmd)) {
        if (s->cur_cmd >= CMD_CALL) {
            macro_call(s);
        } else if (expand_for_draft(s, draft_ok)) {
            return;
        }
        get_next(s);
    }
}

/* Reopens a file in the state of a checkpoint (roadmap 5.1): `position` is the start of the
 * next line to read and `line_number` the number of the line before it. Nothing has been read,
 * so the next token comes from reading that line. */
void mouth_open_file_at(TexState *s, const char *name, const uint8_t *data, size_t length, uint8_t *storage,
                        size_t position, long line_number) {
    InputLevel *level = push_level(s);
    if (s->input_length == 1) {
        note_root_file(s, name);
    }
    level->kind = LV_FILE;
    level->name_code = 20;
    level->data = data;
    level->length = length;
    level->file_storage = storage;
    level->name = xstrdup(name);
    level->line = xcalloc(1, 4);
    level->position = position;
    level->limit = -1;
    level->loc = 0;
    level->state = ST_NEW;
    level->line_number = line_number;
}
