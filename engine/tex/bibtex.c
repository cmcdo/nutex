/* BibTeX 0.99d (0.99e: no functional change) as TeX Live's bibtex runs it: bibtex.web with the web2c changes of bibtex.ch that
 * change behaviour (8-bit input with characters 128-255 alphabetic, a carriage return that ends a line as a line feed does and
 * counts as white space, arrays that grow instead of overflowing, the capacities of texmf.cnf, and the verbose messages that go to
 * the .blg only as with -terse). This file holds the input files, the string pool, the hash table, the scanners and the readers of
 * the .aux, .bst and .bib files; bibexec.c executes the style. Comments give the module of bibtex.web each piece ports. The
 * trace code (compiled out of TeX Live's bibtex) is not ported; the statistics at the end of the .blg are, as TeX Live prints them.
 *
 * Every global of bibtex.web is a field of Bib, and every value a Pascal global would keep between calls is kept there too (several
 * procedures read values a previous call left, and their output depends on it). A fatal error (an overflow that web2c does not
 * grow, or a "this can't happen") jumps to close_up_shop, as the Pascal program does with a goto. */
#define _POSIX_C_SOURCE 200809L
#include "bibtex_int.h"
#include "xalloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- byte buffers ---- */

void bibtex_result_free(BibResult *result) {
    strbuf_free(&result->bbl);
    strbuf_free(&result->blg);
    strbuf_free(&result->terminal);
}

/* ---- configuration (bibtex.ch: setup_params) ---- */

/* kpathsea's kpse_var_value for the program bibtex, from the environment: NAME.bibtex, then NAME_bibtex, then NAME (NULL: none set,
 * and the value of TeX Live's texmf.cnf stands). */
static const char *kpse_env(const char *name) {
    static const char *const forms[2] = {".bibtex", "_bibtex"};
    for (int i = 0; i < 2; ++i) {
        char key[64];
        snprintf(key, sizeof key, "%s%s", name, forms[i]);
        const char *value = getenv(key);
        if (value != NULL && *value != 0) {
            return value;
        }
    }
    const char *value = getenv(name);
    if (value != NULL && *value != 0) {
        return value;
    }
    return NULL;
}

/* bibtex.ch's setup_bound_var: texmfmp.c's setupboundvariable takes the value from the environment (as atoi reads it) or else from
 * texmf.cnf (`configured`, TeX Live's value); a negative value, or 0, keeps the program's own default `minimum` (with the message it
 * prints); and a value below that default is raised to it. */
static int bound(const char *name, int configured, int minimum) {
    int value = configured;
    const char *text = kpse_env(name);
    if (text != NULL) {
        long parsed = strtol(text, NULL, 10);
        if (parsed > 2147483647L) {
            parsed = 2147483647L;
        }
        if (parsed <= 0) {
            fprintf(stderr, "bibtex: Bad value (%ld) in environment or texmf.cnf for %s, keeping %d.\n", parsed, name, minimum);
            value = minimum;
        } else {
            value = (int)parsed;
        }
    }
    if (value < minimum) {
        value = minimum;
    }
    return value;
}

void bibtex_config_default(BibConfig *config) {
    /* TeX Live's texmf.cnf (max_print_line, ent_str_size, glob_str_size, max_strings.bibtex) and bibtex.ch's minimums
     * (MAX_PRINT_LINE, ENT_STR_SIZE, GLOB_STR_SIZE, MAX_STRINGS) */
    config->max_print_line = bound("max_print_line", 79, 60);
    config->ent_str_size = bound("ent_str_size", 500, 100);
    config->glob_str_size = bound("glob_str_size", 200000, 1000);
    config->max_strings = bound("max_strings", 200000, 4000);
    config->min_crossrefs = 2;
}

/* ---- printing [3], [50]-[51], [82] ---- */

static void out_bytes(Bib *b, bool terminal, const uint8_t *bytes, size_t length) {
    strbuf_append_bytes(&b->result->blg, bytes, length);
    if (terminal) {
        strbuf_append_bytes(&b->result->terminal, bytes, length);
    }
}

void bib_print(Bib *b, const char *text) {
    out_bytes(b, true, (const uint8_t *)text, strlen(text));
}

void bib_print_newline(Bib *b) {
    out_bytes(b, true, (const uint8_t *)"\n", 1);
}

void bib_print_ln(Bib *b, const char *text) {
    bib_print(b, text);
    bib_print_newline(b);
}

void bib_print_int(Bib *b, long value) {
    char text[32];
    snprintf(text, sizeof text, "%ld", value);
    bib_print(b, text);
}

void bib_print_char(Bib *b, int code) {
    uint8_t byte = (uint8_t)code;
    out_bytes(b, true, &byte, 1);
}

static void out_pool_str(Bib *b, bool terminal, int s) {
    /* [51]: allowing str_ptr <= s < str_ptr + max_pop is a .bst-stack kludge */
    if (s < 0 || s >= b->str_ptr + 3 || s >= b->max_strings) {
        char text[64];
        snprintf(text, sizeof text, "Illegal string number:%d", s);
        bib_confusion(b, text);
    }
    int start = b->str_start[s];
    int end = b->str_start[s + 1];
    if (end > start) {
        out_bytes(b, terminal, b->str_pool + start, (size_t)(end - start));
    }
}

void bib_print_pool_str(Bib *b, int s) {
    out_pool_str(b, true, s);
}

void bib_print_token(Bib *b) {
    if (b->buf_ptr2 > b->buf_ptr1) {
        out_bytes(b, true, b->buffer + b->buf_ptr1, (size_t)(b->buf_ptr2 - b->buf_ptr1));
    }
}

void bib_log(Bib *b, const char *text) {
    out_bytes(b, false, (const uint8_t *)text, strlen(text));
}

void bib_log_int(Bib *b, long value) {
    char text[32];
    snprintf(text, sizeof text, "%ld", value);
    bib_log(b, text);
}

void bib_log_newline(Bib *b) {
    out_bytes(b, false, (const uint8_t *)"\n", 1);
}

static void log_pool_str(Bib *b, int s) {
    out_pool_str(b, false, s);
}

/* ---- history [18] ---- */

void bib_mark_warning(Bib *b) {
    if (b->history == BIB_WARNING) {
        b->err_count += 1;
    } else if (b->history == BIB_SPOTLESS) {
        b->history = BIB_WARNING;
        b->err_count = 1;
    }
}

void bib_mark_error(Bib *b) {
    if (b->history < BIB_ERROR) {
        b->history = BIB_ERROR;
        b->err_count = 1;
    } else {
        b->err_count += 1;
    }
}

static void mark_fatal(Bib *b) {
    b->history = BIB_FATAL;
}

/* [44] */
_Noreturn void bib_overflow(Bib *b, const char *text, long size) {
    bib_print(b, "Sorry---you've exceeded BibTeX's ");
    mark_fatal(b);
    bib_print(b, text);
    bib_print_int(b, size);
    bib_print_newline(b);
    longjmp(b->close_up_shop, 1);
}

/* [45] */
_Noreturn void bib_confusion(Bib *b, const char *text) {
    bib_print(b, text);
    bib_print_ln(b, "---this can't happen");
    bib_print_ln(b, "*Please notify the BibTeX maintainer*");
    mark_fatal(b);
    longjmp(b->close_up_shop, 1);
}

/* ---- buffers [41]-[47] ---- */

static void *grow_array(void *old, size_t element, int old_count, int new_count) {
    uint8_t *bytes = xrealloc(old, element * (size_t)new_count);
    memset(bytes + element * (size_t)old_count, 0, element * (size_t)(new_count - old_count));
    return bytes;
}

/* web2c's BIB_XRETALLOC: every array that grows says so in the .blg */
void bib_realloc_note(Bib *b, const char *name, long elt_size, long new_size, long old_size) {
    char text[160];
    snprintf(text, sizeof text, "Reallocated %s (elt_size=%ld) to %ld items from %ld.\n", name, elt_size, new_size, old_size);
    bib_log(b, text);
}

/* [46] with bibtex.ch: every array of buf_size grows together */
void bib_buffer_overflow(Bib *b) {
    int old_count = b->buf_size + 1;
    int new_count = b->buf_size + BUF_SIZE + 1;
    static const char *const names[6] = {"buffer", "sv_buffer", "ex_buf", "out_buf", "name_tok", "name_sep_char"};
    static const long sizes[6] = {1, 1, 1, 1, 4, 1};
    for (int i = 0; i < 6; ++i) {
        bib_realloc_note(b, names[i], sizes[i], b->buf_size + BUF_SIZE, b->buf_size);
    }
    b->buffer = grow_array(b->buffer, 1, old_count, new_count);
    b->sv_buffer = grow_array(b->sv_buffer, 1, old_count, new_count);
    b->ex_buf = grow_array(b->ex_buf, 1, old_count, new_count);
    b->out_buf = grow_array(b->out_buf, 1, old_count, new_count);
    b->name_tok = grow_array(b->name_tok, sizeof *b->name_tok, old_count, new_count);
    b->name_sep_char = grow_array(b->name_sep_char, 1, old_count, new_count);
    b->buf_size += BUF_SIZE;
}

static bool in_eof(const BibIn *f) {
    return f->position >= f->length;
}

/* [47] with bibtex.ch: a line ends at a line feed, a carriage return or the end of the file (web2c's eoln), and the one character
 * that ends it is skipped; trailing white space is removed */
static bool input_ln(Bib *b, BibIn *f) {
    b->last = 0;
    if (in_eof(f)) {
        return false;
    }
    while (f->position < f->length) {
        uint8_t c = f->data[f->position];
        if (c == '\n' || c == '\r') {
            break;
        }
        if (b->last >= b->buf_size) {
            bib_buffer_overflow(b);
        }
        b->buffer[b->last] = c;
        b->last += 1;
        f->position += 1;
    }
    if (f->position < f->length) {
        f->position += 1;
    }
    while (b->last > 0) {
        if (b->lex_class[b->buffer[b->last - 1]] != WHITE_SPACE) {
            break;
        }
        b->last -= 1;
    }
    return true;
}

/* ---- the string pool [52]-[57] ---- */

int bib_length(const Bib *b, int s) {
    return b->str_start[s + 1] - b->str_start[s];
}

/* [53] with bibtex.ch: the pool grows */
void bib_str_room(Bib *b, int size) {
    while (b->pool_ptr + size > b->pool_size) {
        bib_realloc_note(b, "str_pool", 1, b->pool_size + POOL_SIZE, b->pool_size);
        b->str_pool = grow_array(b->str_pool, 1, b->pool_size + 1, b->pool_size + POOL_SIZE + 1);
        b->pool_size += POOL_SIZE;
    }
}

void bib_append_char(Bib *b, int code) {
    b->str_pool[b->pool_ptr] = (uint8_t)code;
    b->pool_ptr += 1;
}

/* [54] */
int bib_make_string(Bib *b) {
    if (b->str_ptr == b->max_strings) {
        bib_overflow(b, "number of strings ", b->max_strings);
    }
    b->str_ptr += 1;
    b->str_start[b->str_ptr] = b->pool_ptr;
    return b->str_ptr - 1;
}

/* [55] */
void bib_flush_string(Bib *b) {
    b->str_ptr -= 1;
    b->pool_ptr = b->str_start[b->str_ptr];
}

void bib_unflush_string(Bib *b) {
    b->str_ptr += 1;
    b->pool_ptr = b->str_start[b->str_ptr];
}

/* [56] */
static bool str_eq_buf(const Bib *b, int s, const uint8_t *buf, int bf_ptr, int len) {
    if (bib_length(b, s) != len) {
        return false;
    }
    int i = bf_ptr;
    int j = b->str_start[s];
    while (j < b->str_start[s + 1]) {
        if (b->str_pool[j] != buf[i]) {
            return false;
        }
        i += 1;
        j += 1;
    }
    return true;
}

/* [57] */
bool bib_str_eq_str(Bib *b, int s1, int s2) {
    if (bib_length(b, s1) != bib_length(b, s2)) {
        return false;
    }
    b->p_ptr1 = b->str_start[s1];
    b->p_ptr2 = b->str_start[s2];
    while (b->p_ptr1 < b->str_start[s1 + 1]) {
        if (b->str_pool[b->p_ptr1] != b->str_pool[b->p_ptr2]) {
            return false;
        }
        b->p_ptr1 += 1;
        b->p_ptr2 += 1;
    }
    return true;
}

/* [62], [63] */
void bib_lower_case(uint8_t *buf, int bf_ptr, int len) {
    for (int i = bf_ptr; i < bf_ptr + len; ++i) {
        if (buf[i] >= 'A' && buf[i] <= 'Z') {
            buf[i] = (uint8_t)(buf[i] + ('a' - 'A'));
        }
    }
}

void bib_upper_case(uint8_t *buf, int bf_ptr, int len) {
    for (int i = bf_ptr; i < bf_ptr + len; ++i) {
        if (buf[i] >= 'a' && buf[i] <= 'z') {
            buf[i] = (uint8_t)(buf[i] - ('a' - 'A'));
        }
    }
}

/* ---- the hash table [64]-[71] ---- */

int bib_str_lookup(Bib *b, const uint8_t *buf, int j, int l, int ilk, bool insert_it) {
    int h = 0;
    for (int k = j; k < j + l; ++k) {
        h = h + h + buf[k];
        while (h >= b->hash_prime) {
            h -= b->hash_prime;
        }
    }
    int p = h + HASH_BASE;
    b->hash_found = false;
    int str_num = 0;
    for (;;) {
        /* [70] */
        if (b->hash_text[p] > 0) {
            if (str_eq_buf(b, b->hash_text[p], buf, j, l)) {
                if (b->hash_ilk[p] == ilk) {
                    b->hash_found = true;
                    return p;
                }
                str_num = b->hash_text[p];
            }
        }
        if (b->hash_next[p] == BIB_EMPTY) {
            if (!insert_it) {
                return p;
            }
            /* [71] */
            if (b->hash_text[p] > 0) {
                do {
                    if (b->hash_used == HASH_BASE) {
                        bib_overflow(b, "hash size ", b->hash_size);
                    }
                    b->hash_used -= 1;
                } while (b->hash_text[b->hash_used] != 0);
                b->hash_next[p] = b->hash_used;
                p = b->hash_used;
            }
            if (str_num > 0) {
                b->hash_text[p] = str_num;
            } else {
                bib_str_room(b, l);
                for (int k = j; k < j + l; ++k) {
                    bib_append_char(b, buf[k]);
                }
                b->hash_text[p] = bib_make_string(b);
            }
            b->hash_ilk[p] = (uint8_t)ilk;
            return p;
        }
        p = b->hash_next[p];
    }
}

/* [77] */
static void pre_define(Bib *b, const char *text, int ilk) {
    int len = (int)strlen(text);
    for (int i = 1; i <= len; ++i) {
        b->buffer[i] = (uint8_t)text[i - 1];
    }
    b->pre_def_loc = bib_str_lookup(b, b->buffer, 1, len, ilk, true);
}

/* [335] */
static void build_in(Bib *b, const char *text, int *fn_hash_loc, int blt_in_num) {
    pre_define(b, text, BST_FN_ILK);
    *fn_hash_loc = b->pre_def_loc;
    b->fn_type[*fn_hash_loc] = BUILT_IN;
    b->ilk_info[*fn_hash_loc] = blt_in_num;
    b->blt_in_loc[blt_in_num] = *fn_hash_loc;
    b->execution_count[blt_in_num] = 0;
}

static void pre_define_info(Bib *b, const char *text, int ilk, int info) {
    pre_define(b, text, ilk);
    b->ilk_info[b->pre_def_loc] = info;
}

/* [75], [79], [334], [339], [340] */
static void pre_def_certain_strings(Bib *b) {
    pre_define(b, ".aux", FILE_EXT_ILK);
    b->s_aux_extension = b->hash_text[b->pre_def_loc];
    pre_define(b, ".bbl", FILE_EXT_ILK);
    b->s_bbl_extension = b->hash_text[b->pre_def_loc];
    pre_define(b, ".blg", FILE_EXT_ILK);
    b->s_log_extension = b->hash_text[b->pre_def_loc];
    pre_define(b, ".bst", FILE_EXT_ILK);
    b->s_bst_extension = b->hash_text[b->pre_def_loc];
    pre_define(b, ".bib", FILE_EXT_ILK);
    b->s_bib_extension = b->hash_text[b->pre_def_loc];
    pre_define(b, "texinputs:", FILE_AREA_ILK);
    b->s_bst_area = b->hash_text[b->pre_def_loc];
    pre_define(b, "texbib:", FILE_AREA_ILK);
    b->s_bib_area = b->hash_text[b->pre_def_loc];

    pre_define_info(b, "\\citation", AUX_COMMAND_ILK, N_AUX_CITATION);
    pre_define_info(b, "\\bibdata", AUX_COMMAND_ILK, N_AUX_BIBDATA);
    pre_define_info(b, "\\bibstyle", AUX_COMMAND_ILK, N_AUX_BIBSTYLE);
    pre_define_info(b, "\\@input", AUX_COMMAND_ILK, N_AUX_INPUT);

    pre_define_info(b, "entry", BST_COMMAND_ILK, N_BST_ENTRY);
    pre_define_info(b, "execute", BST_COMMAND_ILK, N_BST_EXECUTE);
    pre_define_info(b, "function", BST_COMMAND_ILK, N_BST_FUNCTION);
    pre_define_info(b, "integers", BST_COMMAND_ILK, N_BST_INTEGERS);
    pre_define_info(b, "iterate", BST_COMMAND_ILK, N_BST_ITERATE);
    pre_define_info(b, "macro", BST_COMMAND_ILK, N_BST_MACRO);
    pre_define_info(b, "read", BST_COMMAND_ILK, N_BST_READ);
    pre_define_info(b, "reverse", BST_COMMAND_ILK, N_BST_REVERSE);
    pre_define_info(b, "sort", BST_COMMAND_ILK, N_BST_SORT);
    pre_define_info(b, "strings", BST_COMMAND_ILK, N_BST_STRINGS);

    pre_define_info(b, "comment", BIB_COMMAND_ILK, N_BIB_COMMENT);
    pre_define_info(b, "preamble", BIB_COMMAND_ILK, N_BIB_PREAMBLE);
    pre_define_info(b, "string", BIB_COMMAND_ILK, N_BIB_STRING);

    /* [334], without the duplicate width$ that bibtex.ch removes */
    build_in(b, "=", &b->b_equals, N_EQUALS);
    build_in(b, ">", &b->b_greater_than, N_GREATER_THAN);
    build_in(b, "<", &b->b_less_than, N_LESS_THAN);
    build_in(b, "+", &b->b_plus, N_PLUS);
    build_in(b, "-", &b->b_minus, N_MINUS);
    build_in(b, "*", &b->b_concatenate, N_CONCATENATE);
    build_in(b, ":=", &b->b_gets, N_GETS);
    build_in(b, "add.period$", &b->b_add_period, N_ADD_PERIOD);
    build_in(b, "call.type$", &b->b_call_type, N_CALL_TYPE);
    build_in(b, "change.case$", &b->b_change_case, N_CHANGE_CASE);
    build_in(b, "chr.to.int$", &b->b_chr_to_int, N_CHR_TO_INT);
    build_in(b, "cite$", &b->b_cite, N_CITE);
    build_in(b, "duplicate$", &b->b_duplicate, N_DUPLICATE);
    build_in(b, "empty$", &b->b_empty, N_EMPTY);
    build_in(b, "format.name$", &b->b_format_name, N_FORMAT_NAME);
    build_in(b, "if$", &b->b_if, N_IF);
    build_in(b, "int.to.chr$", &b->b_int_to_chr, N_INT_TO_CHR);
    build_in(b, "int.to.str$", &b->b_int_to_str, N_INT_TO_STR);
    build_in(b, "missing$", &b->b_missing, N_MISSING);
    build_in(b, "newline$", &b->b_newline, N_NEWLINE);
    build_in(b, "num.names$", &b->b_num_names, N_NUM_NAMES);
    build_in(b, "pop$", &b->b_pop, N_POP);
    build_in(b, "preamble$", &b->b_preamble, N_PREAMBLE);
    build_in(b, "purify$", &b->b_purify, N_PURIFY);
    build_in(b, "quote$", &b->b_quote, N_QUOTE);
    build_in(b, "skip$", &b->b_skip, N_SKIP);
    build_in(b, "stack$", &b->b_stack, N_STACK);
    build_in(b, "substring$", &b->b_substring, N_SUBSTRING);
    build_in(b, "swap$", &b->b_swap, N_SWAP);
    build_in(b, "text.length$", &b->b_text_length, N_TEXT_LENGTH);
    build_in(b, "text.prefix$", &b->b_text_prefix, N_TEXT_PREFIX);
    build_in(b, "top$", &b->b_top_stack, N_TOP_STACK);
    build_in(b, "type$", &b->b_type, N_TYPE);
    build_in(b, "warning$", &b->b_warning, N_WARNING);
    build_in(b, "while$", &b->b_while, N_WHILE);
    build_in(b, "width$", &b->b_width, N_WIDTH);
    build_in(b, "write$", &b->b_write, N_WRITE);

    /* [339] */
    pre_define(b, "", TEXT_ILK);
    b->s_null = b->hash_text[b->pre_def_loc];
    b->fn_type[b->pre_def_loc] = STR_LITERAL;
    pre_define(b, "default.type", TEXT_ILK);
    b->s_default = b->hash_text[b->pre_def_loc];
    b->fn_type[b->pre_def_loc] = STR_LITERAL;
    b->b_default = b->b_skip;
    b->preamble_ptr = 0;
    pre_define_info(b, "i", CONTROL_SEQ_ILK, N_I);
    pre_define_info(b, "j", CONTROL_SEQ_ILK, N_J);
    pre_define_info(b, "oe", CONTROL_SEQ_ILK, N_OE);
    pre_define_info(b, "OE", CONTROL_SEQ_ILK, N_OE_UPPER);
    pre_define_info(b, "ae", CONTROL_SEQ_ILK, N_AE);
    pre_define_info(b, "AE", CONTROL_SEQ_ILK, N_AE_UPPER);
    pre_define_info(b, "aa", CONTROL_SEQ_ILK, N_AA);
    pre_define_info(b, "AA", CONTROL_SEQ_ILK, N_AA_UPPER);
    pre_define_info(b, "o", CONTROL_SEQ_ILK, N_O);
    pre_define_info(b, "O", CONTROL_SEQ_ILK, N_O_UPPER);
    pre_define_info(b, "l", CONTROL_SEQ_ILK, N_L);
    pre_define_info(b, "L", CONTROL_SEQ_ILK, N_L_UPPER);
    pre_define_info(b, "ss", CONTROL_SEQ_ILK, N_SS);

    /* [340] */
    pre_define(b, "crossref", BST_FN_ILK);
    b->fn_type[b->pre_def_loc] = FIELD;
    b->ilk_info[b->pre_def_loc] = b->num_fields;
    b->crossref_num = b->num_fields;
    b->num_fields += 1;
    b->num_pre_defined_fields = b->num_fields;
    pre_define(b, "sort.key$", BST_FN_ILK);
    b->fn_type[b->pre_def_loc] = STR_ENTRY_VAR;
    b->ilk_info[b->pre_def_loc] = b->num_ent_strs;
    b->sort_key_num = b->num_ent_strs;
    b->num_ent_strs += 1;
    pre_define(b, "entry.max$", BST_FN_ILK);
    b->fn_type[b->pre_def_loc] = INT_GLOBAL_VAR;
    b->ilk_info[b->pre_def_loc] = b->ent_str_size;
    pre_define(b, "global.max$", BST_FN_ILK);
    b->fn_type[b->pre_def_loc] = INT_GLOBAL_VAR;
    b->ilk_info[b->pre_def_loc] = b->glob_str_size;
}

/* [198]: the decimal digits of `value` into ex_buf from int_begin; *int_end is where they end */
void bib_int_to_ascii(Bib *b, long value, int int_begin, int *int_end) {
    char digits[32];
    snprintf(digits, sizeof digits, "%ld", value);
    int n = (int)strlen(digits);
    while (int_begin + n > b->buf_size) {
        bib_buffer_overflow(b);
    }
    memcpy(b->ex_buf + int_begin, digits, (size_t)n);
    *int_end = int_begin + n;
}

/* ---- scanning [83]-[94] ---- */

static int scan_char(const Bib *b) {
    return b->buffer[b->buf_ptr2];
}

static bool scan1(Bib *b, int char1) {
    b->buf_ptr1 = b->buf_ptr2;
    while (b->buf_ptr2 < b->last && scan_char(b) != char1) {
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 < b->last;
}

static bool scan1_white(Bib *b, int char1) {
    b->buf_ptr1 = b->buf_ptr2;
    while (b->buf_ptr2 < b->last && b->lex_class[scan_char(b)] != WHITE_SPACE && scan_char(b) != char1) {
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 < b->last;
}

static bool scan2(Bib *b, int char1, int char2) {
    b->buf_ptr1 = b->buf_ptr2;
    while (b->buf_ptr2 < b->last && scan_char(b) != char1 && scan_char(b) != char2) {
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 < b->last;
}

static bool scan2_white(Bib *b, int char1, int char2) {
    b->buf_ptr1 = b->buf_ptr2;
    while (b->buf_ptr2 < b->last && scan_char(b) != char1 && scan_char(b) != char2 && b->lex_class[scan_char(b)] != WHITE_SPACE) {
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 < b->last;
}

static bool scan3(Bib *b, int char1, int char2, int char3) {
    b->buf_ptr1 = b->buf_ptr2;
    while (b->buf_ptr2 < b->last && scan_char(b) != char1 && scan_char(b) != char2 && scan_char(b) != char3) {
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 < b->last;
}

static bool scan_alpha(Bib *b) {
    b->buf_ptr1 = b->buf_ptr2;
    while (b->buf_ptr2 < b->last && b->lex_class[scan_char(b)] == ALPHA) {
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 - b->buf_ptr1 != 0;
}

/* [90] */
static void scan_identifier(Bib *b, int char1, int char2, int char3) {
    b->buf_ptr1 = b->buf_ptr2;
    if (b->lex_class[scan_char(b)] != NUMERIC) {
        while (b->buf_ptr2 < b->last && b->id_class[scan_char(b)] == LEGAL_ID_CHAR) {
            b->buf_ptr2 += 1;
        }
    }
    if (b->buf_ptr2 - b->buf_ptr1 == 0) {
        b->scan_result = ID_NULL;
    } else if (b->buf_ptr2 == b->last || b->lex_class[scan_char(b)] == WHITE_SPACE) {
        b->scan_result = WHITE_ADJACENT;
    } else if (scan_char(b) == char1 || scan_char(b) == char2 || scan_char(b) == char3) {
        b->scan_result = SPECIFIED_CHAR_ADJACENT;
    } else {
        b->scan_result = OTHER_CHAR_ADJACENT;
    }
}

/* [92]: Pascal integers are 32 bits in web2c; the arithmetic wraps as it does there */
static int wrap_int(long long value) {
    return (int)(int32_t)(uint32_t)(unsigned long long)value;
}

static bool scan_nonneg_integer(Bib *b) {
    b->buf_ptr1 = b->buf_ptr2;
    b->token_value = 0;
    while (b->buf_ptr2 < b->last && b->lex_class[scan_char(b)] == NUMERIC) {
        b->token_value = wrap_int((long long)b->token_value * 10 + (scan_char(b) - '0'));
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 - b->buf_ptr1 != 0;
}

/* [93] */
static bool scan_integer(Bib *b) {
    int sign_length = 0;
    b->buf_ptr1 = b->buf_ptr2;
    if (scan_char(b) == '-') {
        sign_length = 1;
        b->buf_ptr2 += 1;
    }
    b->token_value = 0;
    while (b->buf_ptr2 < b->last && b->lex_class[scan_char(b)] == NUMERIC) {
        b->token_value = wrap_int((long long)b->token_value * 10 + (scan_char(b) - '0'));
        b->buf_ptr2 += 1;
    }
    if (sign_length == 1) {
        b->token_value = wrap_int(-(long long)b->token_value);
    }
    return b->buf_ptr2 - b->buf_ptr1 != sign_length;
}

/* [94] */
static bool scan_white_space(Bib *b) {
    while (b->buf_ptr2 < b->last && b->lex_class[scan_char(b)] == WHITE_SPACE) {
        b->buf_ptr2 += 1;
    }
    return b->buf_ptr2 < b->last;
}

/* [95] */
static void print_bad_input_line(Bib *b) {
    bib_print(b, " : ");
    for (int bf_ptr = 0; bf_ptr < b->buf_ptr2; ++bf_ptr) {
        if (b->lex_class[b->buffer[bf_ptr]] == WHITE_SPACE) {
            bib_print_char(b, ' ');
        } else {
            bib_print_char(b, b->buffer[bf_ptr]);
        }
    }
    bib_print_newline(b);
    bib_print(b, " : ");
    for (int bf_ptr = 0; bf_ptr < b->buf_ptr2; ++bf_ptr) {
        bib_print_char(b, ' ');
    }
    for (int bf_ptr = b->buf_ptr2; bf_ptr < b->last; ++bf_ptr) {
        if (b->lex_class[b->buffer[bf_ptr]] == WHITE_SPACE) {
            bib_print_char(b, ' ');
        } else {
            bib_print_char(b, b->buffer[bf_ptr]);
        }
    }
    bib_print_newline(b);
    int bf_ptr = 0;
    while (bf_ptr < b->buf_ptr2 && b->lex_class[b->buffer[bf_ptr]] == WHITE_SPACE) {
        bf_ptr += 1;
    }
    if (bf_ptr == b->buf_ptr2) {
        bib_print_ln(b, "(Error may have been on previous line)");
    }
    bib_mark_error(b);
}

/* [96] */
static void print_skipping_whatever_remains(Bib *b) {
    bib_print(b, "I'm skipping whatever remains of this ");
}

/* ---- file names [108], [121], [128] ---- */

static void print_aux_name(Bib *b) {
    bib_print_pool_str(b, b->aux_list[b->aux_ptr]);
    bib_print_newline(b);
}

static void log_pr_aux_name(Bib *b) {
    log_pool_str(b, b->aux_list[b->aux_ptr]);
    bib_log_newline(b);
}

/* bibtex.ch [121]: whether string s ends with string ext */
static bool str_ends_with(const Bib *b, int s, int ext) {
    int ls = bib_length(b, s);
    int le = bib_length(b, ext);
    if (le > ls) {
        return false;
    }
    return memcmp(b->str_pool + b->str_start[s] + ls - le, b->str_pool + b->str_start[ext], (size_t)le) == 0;
}

static void print_bib_name(Bib *b) {
    int s = b->bib_list[b->bib_ptr];
    bib_print_pool_str(b, s);
    if (!str_ends_with(b, s, b->s_bib_extension)) {
        bib_print_pool_str(b, b->s_bib_extension);
    }
    bib_print_newline(b);
}

static void log_pr_bib_name(Bib *b) {
    int s = b->bib_list[b->bib_ptr];
    log_pool_str(b, s);
    if (!str_ends_with(b, s, b->s_bib_extension)) {
        log_pool_str(b, b->s_bib_extension);
    }
    bib_log_newline(b);
}

void bib_print_bst_name(Bib *b) {
    bib_print_pool_str(b, b->bst_str);
    bib_print_pool_str(b, b->s_bst_extension);
    bib_print_newline(b);
}

static void log_pr_bst_name(Bib *b) {
    log_pool_str(b, b->bst_str);
    log_pool_str(b, b->s_bst_extension);
    bib_log_newline(b);
}

/* A string of the pool as a C string (bibtex.ch: bib_makecstring); free it. */
static char *pool_cstring(const Bib *b, int s) {
    int n = bib_length(b, s);
    char *text = xmalloc((size_t)n + 1);
    if (n > 0) {
        memcpy(text, b->str_pool + b->str_start[s], (size_t)n);
    }
    text[n] = 0;
    return text;
}

static bool open_file(Bib *b, BibOpenKind kind, int name_str, BibIn *f) {
    char *name = pool_cstring(b, name_str);
    const uint8_t *data = NULL;
    size_t length = 0;
    bool found = b->io->open(b->io->context, kind, name, b->top_aux_given, &data, &length);
    free(name);
    if (!found) {
        return false;
    }
    f->data = data;
    f->length = length;
    f->position = 0;
    return true;
}

/* ---- the .aux file [110]-[145] ---- */

/* [111] */
static void aux_err_print(Bib *b) {
    bib_print(b, "---line ");
    bib_print_int(b, b->aux_ln_stack[b->aux_ptr]);
    bib_print(b, " of file ");
    print_aux_name(b);
    print_bad_input_line(b);
    print_skipping_whatever_remains(b);
    bib_print_ln(b, "command");
}

/* [112] */
static void aux_err_illegal_another_print(Bib *b, int cmd_num) {
    bib_print(b, "Illegal, another \\bib");
    switch (cmd_num) {
    case N_AUX_BIBDATA:
        bib_print(b, "data");
        break;
    case N_AUX_BIBSTYLE:
        bib_print(b, "style");
        break;
    default:
        bib_confusion(b, "Illegal auxiliary-file command");
    }
    bib_print(b, " command");
}

/* [113]-[115], each followed by aux_err_print */
static void aux_err_no_right_brace(Bib *b) {
    bib_print(b, "No \"}\"");
    aux_err_print(b);
}

static void aux_err_stuff_after_right_brace(Bib *b) {
    bib_print(b, "Stuff after \"}\"");
    aux_err_print(b);
}

static void aux_err_white_space_in_argument(Bib *b) {
    bib_print(b, "White space in argument");
    aux_err_print(b);
}

/* [120], [123] */
static void aux_bib_data_command(Bib *b) {
    if (b->bib_seen) {
        aux_err_illegal_another_print(b, N_AUX_BIBDATA);
        aux_err_print(b);
        return;
    }
    b->bib_seen = true;
    while (scan_char(b) != '}') {
        b->buf_ptr2 += 1;
        if (!scan2_white(b, '}', ',')) {
            aux_err_no_right_brace(b);
            return;
        }
        if (b->lex_class[scan_char(b)] == WHITE_SPACE) {
            aux_err_white_space_in_argument(b);
            return;
        }
        if (b->last > b->buf_ptr2 + 1 && scan_char(b) == '}') {
            aux_err_stuff_after_right_brace(b);
            return;
        }
        /* [123] */
        if (b->bib_ptr == b->max_bib_files) {
            int old_count = b->max_bib_files + 1;
            int new_count = b->max_bib_files + MAX_BIB_FILES + 1;
            bib_realloc_note(b, "bib_list", 4, b->max_bib_files + MAX_BIB_FILES, b->max_bib_files);
            bib_realloc_note(b, "bib_file", 8, b->max_bib_files + MAX_BIB_FILES, b->max_bib_files);
            bib_realloc_note(b, "s_preamble", 4, b->max_bib_files + MAX_BIB_FILES, b->max_bib_files);
            b->bib_list = grow_array(b->bib_list, sizeof *b->bib_list, old_count, new_count);
            b->bib_file = grow_array(b->bib_file, sizeof *b->bib_file, old_count, new_count);
            b->s_preamble = grow_array(b->s_preamble, sizeof *b->s_preamble, old_count, new_count);
            b->max_bib_files += MAX_BIB_FILES;
        }
        int loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, b->buf_ptr2 - b->buf_ptr1, BIB_FILE_ILK, true);
        b->bib_list[b->bib_ptr] = b->hash_text[loc];
        if (b->hash_found) {
            bib_print(b, "This database file appears more than once: ");
            print_bib_name(b);
            aux_err_print(b);
            return;
        }
        if (!open_file(b, BIB_OPEN_BIB, b->bib_list[b->bib_ptr], &b->bib_file[b->bib_ptr])) {
            bib_print(b, "I couldn't open database file ");
            print_bib_name(b);
            aux_err_print(b);
            return;
        }
        b->bib_ptr += 1;
    }
}

/* [126], [127] */
static void aux_bib_style_command(Bib *b) {
    if (b->bst_seen) {
        aux_err_illegal_another_print(b, N_AUX_BIBSTYLE);
        aux_err_print(b);
        return;
    }
    b->bst_seen = true;
    b->buf_ptr2 += 1;
    if (!scan1_white(b, '}')) {
        aux_err_no_right_brace(b);
        return;
    }
    if (b->lex_class[scan_char(b)] == WHITE_SPACE) {
        aux_err_white_space_in_argument(b);
        return;
    }
    if (b->last > b->buf_ptr2 + 1) {
        aux_err_stuff_after_right_brace(b);
        return;
    }
    int loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, b->buf_ptr2 - b->buf_ptr1, BST_FILE_ILK, true);
    b->bst_str = b->hash_text[loc];
    if (b->hash_found) {
        bib_confusion(b, "Already encountered style file");
    }
    if (!open_file(b, BIB_OPEN_BST, b->bst_str, &b->bst_file)) {
        bib_print(b, "I couldn't open style file ");
        bib_print_bst_name(b);
        b->bst_str = 0;
        aux_err_print(b);
        return;
    }
    bib_log(b, "The style file: ");
    log_pr_bst_name(b);
}

/* [138] with bibtex.ch: the cite arrays grow */
static void check_cite_overflow(Bib *b, int last_cite) {
    if (last_cite != b->max_cites) {
        return;
    }
    int old_count = b->max_cites + 1;
    int new_count = b->max_cites + MAX_CITES + 1;
    bib_realloc_note(b, "cite_list", 4, b->max_cites + MAX_CITES, b->max_cites);
    bib_realloc_note(b, "type_list", 4, b->max_cites + MAX_CITES, b->max_cites);
    bib_realloc_note(b, "entry_exists", 4, b->max_cites + MAX_CITES, b->max_cites);
    bib_realloc_note(b, "cite_info", 4, b->max_cites + MAX_CITES, b->max_cites);
    b->cite_list = grow_array(b->cite_list, sizeof *b->cite_list, old_count, new_count);
    b->type_list = grow_array(b->type_list, sizeof *b->type_list, old_count, new_count);
    b->entry_exists = grow_array(b->entry_exists, sizeof *b->entry_exists, old_count, new_count);
    b->cite_info = grow_array(b->cite_info, sizeof *b->cite_info, old_count, new_count);
    b->max_cites += MAX_CITES;
    while (last_cite < b->max_cites) {
        b->type_list[last_cite] = BIB_EMPTY;
        b->cite_info[last_cite] = ANY_VALUE;
        last_cite += 1;
    }
}

static void hash_cite_confusion(Bib *b) {
    bib_confusion(b, "Cite hash error");
}

/* [132]-[136] */
static void aux_citation_command(Bib *b) {
    b->citation_seen = true;
    while (scan_char(b) != '}') {
        b->buf_ptr2 += 1;
        if (!scan2_white(b, '}', ',')) {
            aux_err_no_right_brace(b);
            return;
        }
        if (b->lex_class[scan_char(b)] == WHITE_SPACE) {
            aux_err_white_space_in_argument(b);
            return;
        }
        if (b->last > b->buf_ptr2 + 1 && scan_char(b) == '}') {
            aux_err_stuff_after_right_brace(b);
            return;
        }
        int token_len = b->buf_ptr2 - b->buf_ptr1;
        /* [134] */
        if (token_len == 1 && b->buffer[b->buf_ptr1] == '*') {
            if (b->all_entries) {
                bib_print_ln(b, "Multiple inclusions of entire database");
                aux_err_print(b);
                return;
            }
            b->all_entries = true;
            b->all_marker = b->cite_ptr;
            continue;
        }
        for (int i = b->buf_ptr1; i < b->buf_ptr2; ++i) {
            b->ex_buf[i] = b->buffer[i];
        }
        bib_lower_case(b->ex_buf, b->buf_ptr1, token_len);
        b->lc_cite_loc = bib_str_lookup(b, b->ex_buf, b->buf_ptr1, token_len, LC_CITE_ILK, true);
        if (b->hash_found) {
            /* [135] */
            (void)bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, CITE_ILK, false);
            if (!b->hash_found) {
                bib_print(b, "Case mismatch error between cite keys ");
                bib_print_token(b);
                bib_print(b, " and ");
                bib_print_pool_str(b, b->cite_list[b->ilk_info[b->ilk_info[b->lc_cite_loc]]]);
                bib_print_newline(b);
                aux_err_print(b);
                return;
            }
        } else {
            /* [136] */
            b->cite_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, CITE_ILK, true);
            if (b->hash_found) {
                hash_cite_confusion(b);
            }
            check_cite_overflow(b, b->cite_ptr);
            b->cite_list[b->cite_ptr] = b->hash_text[b->cite_loc];
            b->ilk_info[b->cite_loc] = b->cite_ptr;
            b->ilk_info[b->lc_cite_loc] = b->cite_loc;
            b->cite_ptr += 1;
        }
    }
}

/* [139]-[141] */
static void aux_input_command(Bib *b) {
    b->buf_ptr2 += 1;
    if (!scan1_white(b, '}')) {
        aux_err_no_right_brace(b);
        return;
    }
    if (b->lex_class[scan_char(b)] == WHITE_SPACE) {
        aux_err_white_space_in_argument(b);
        return;
    }
    if (b->last > b->buf_ptr2 + 1) {
        aux_err_stuff_after_right_brace(b);
        return;
    }
    int token_len = b->buf_ptr2 - b->buf_ptr1;
    b->aux_ptr += 1;
    if (b->aux_ptr == AUX_STACK_SIZE) {
        bib_print_token(b);
        bib_print(b, ": ");
        bib_overflow(b, "auxiliary file depth ", AUX_STACK_SIZE);
    }
    bool aux_extension_ok = true;
    int ext_len = bib_length(b, b->s_aux_extension);
    if (token_len < ext_len) {
        aux_extension_ok = false;
    } else if (!str_eq_buf(b, b->s_aux_extension, b->buffer, b->buf_ptr2 - ext_len, ext_len)) {
        aux_extension_ok = false;
    }
    if (!aux_extension_ok) {
        bib_print_token(b);
        bib_print(b, " has a wrong extension");
        b->aux_ptr -= 1;
        aux_err_print(b);
        return;
    }
    int loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, AUX_FILE_ILK, true);
    b->aux_list[b->aux_ptr] = b->hash_text[loc];
    if (b->hash_found) {
        bib_print(b, "Already encountered file ");
        print_aux_name(b);
        b->aux_ptr -= 1;
        aux_err_print(b);
        return;
    }
    if (!open_file(b, BIB_OPEN_AUX, b->aux_list[b->aux_ptr], &b->aux_file[b->aux_ptr])) {
        bib_print(b, "I couldn't open auxiliary file ");
        print_aux_name(b);
        b->aux_ptr -= 1;
        aux_err_print(b);
        return;
    }
    bib_log(b, "A level-");
    bib_log_int(b, b->aux_ptr);
    bib_log(b, " auxiliary file: ");
    log_pr_aux_name(b);
    b->aux_ln_stack[b->aux_ptr] = 0;
}

/* [116] */
static void get_aux_command_and_process(Bib *b) {
    b->buf_ptr2 = 0;
    if (!scan1(b, '{')) {
        return;
    }
    int loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, b->buf_ptr2 - b->buf_ptr1, AUX_COMMAND_ILK, false);
    if (!b->hash_found) {
        return;
    }
    b->command_num = b->ilk_info[loc];
    switch (b->command_num) {
    case N_AUX_BIBDATA:
        aux_bib_data_command(b);
        break;
    case N_AUX_BIBSTYLE:
        aux_bib_style_command(b);
        break;
    case N_AUX_CITATION:
        aux_citation_command(b);
        break;
    case N_AUX_INPUT:
        aux_input_command(b);
        break;
    default:
        bib_confusion(b, "Unknown auxiliary-file command");
    }
}

/* [144], [145] */
static void aux_end_err(Bib *b, const char *what) {
    bib_print(b, "I found no ");
    bib_print(b, what);
    bib_print(b, "---while reading file ");
    print_aux_name(b);
    bib_mark_error(b);
}

static void last_check_for_aux_errors(Bib *b) {
    b->num_cites = b->cite_ptr;
    b->num_bib_files = b->bib_ptr;
    if (!b->citation_seen) {
        aux_end_err(b, "\\citation commands");
    } else if (b->num_cites == 0 && !b->all_entries) {
        aux_end_err(b, "cite keys");
    }
    if (!b->bib_seen) {
        aux_end_err(b, "\\bibdata command");
    } else if (b->num_bib_files == 0) {
        aux_end_err(b, "database files");
    }
    if (!b->bst_seen) {
        aux_end_err(b, "\\bibstyle command");
    } else if (b->bst_str == 0) {
        aux_end_err(b, "style file");
    }
}

/* [110] */
static void read_the_aux_file(Bib *b) {
    bib_log(b, "The top-level auxiliary file: ");
    log_pr_aux_name(b);
    for (;;) {
        b->aux_ln_stack[b->aux_ptr] += 1;
        if (!input_ln(b, &b->aux_file[b->aux_ptr])) {
            /* [142] */
            if (b->aux_ptr == 0) {
                break;
            }
            b->aux_ptr -= 1;
        } else {
            get_aux_command_and_process(b);
        }
    }
    last_check_for_aux_errors(b);
}

/* ---- the .bst file [148]-[217] ---- */

void bib_bst_ln_num_print(Bib *b) {
    bib_print(b, "--line ");
    bib_print_int(b, b->bst_line_num);
    bib_print(b, " of file ");
    bib_print_bst_name(b);
}

/* [149]: after a serious error, the rest of the command up to a blank line (or the end of the file) is skipped */
static void bst_err_print_and_look_for_blank_line(Bib *b) {
    bib_print(b, "-");
    bib_bst_ln_num_print(b);
    print_bad_input_line(b);
    while (b->last != 0) {
        if (!input_ln(b, &b->bst_file)) {
            longjmp(b->bst_done, 1);
        }
        b->bst_line_num += 1;
    }
    b->buf_ptr2 = b->last;
}

static void bst_err(Bib *b, const char *text) {
    bib_print(b, text);
    bst_err_print_and_look_for_blank_line(b);
}

/* [150] */
void bib_bst_warn_print(Bib *b) {
    bib_bst_ln_num_print(b);
    bib_mark_warning(b);
}

/* [152] */
static bool eat_bst_white_space(Bib *b) {
    for (;;) {
        if (scan_white_space(b)) {
            if (scan_char(b) != '%') {
                return true;
            }
        }
        if (!input_ln(b, &b->bst_file)) {
            return false;
        }
        b->bst_line_num += 1;
        b->buf_ptr2 = 0;
    }
}

/* [153]: false after the error for an end of the file inside a command (the caller returns) */
static bool eat_bst_white_and_eof_check(Bib *b, const char *command) {
    if (eat_bst_white_space(b)) {
        return true;
    }
    bib_print(b, "Illegal end of style file in command: ");
    bst_err(b, command);
    return false;
}

/* [158] */
void bib_print_fn_class(Bib *b, int fn_loc) {
    switch (b->fn_type[fn_loc]) {
    case BUILT_IN:
        bib_print(b, "built-in");
        break;
    case WIZ_DEFINED:
        bib_print(b, "wizard-defined");
        break;
    case INT_LITERAL:
        bib_print(b, "integer-literal");
        break;
    case STR_LITERAL:
        bib_print(b, "string-literal");
        break;
    case FIELD:
        bib_print(b, "field");
        break;
    case INT_ENTRY_VAR:
        bib_print(b, "integer-entry-variable");
        break;
    case STR_ENTRY_VAR:
        bib_print(b, "string-entry-variable");
        break;
    case INT_GLOBAL_VAR:
        bib_print(b, "integer-global-variable");
        break;
    case STR_GLOBAL_VAR:
        bib_print(b, "string-global-variable");
        break;
    default:
        bib_confusion(b, "Unknown function class");
    }
}

/* [166]: false after an error (the caller returns) */
static bool bst_identifier_scan(Bib *b, const char *command) {
    scan_identifier(b, '}', '%', '%');
    if (b->scan_result == WHITE_ADJACENT || b->scan_result == SPECIFIED_CHAR_ADJACENT) {
        return true;
    }
    if (b->scan_result == ID_NULL) {
        bib_print(b, "\"");
        bib_print_char(b, scan_char(b));
        bib_print(b, "\" begins identifier, command: ");
    } else if (b->scan_result == OTHER_CHAR_ADJACENT) {
        bib_print(b, "\"");
        bib_print_char(b, scan_char(b));
        bib_print(b, "\" immediately follows identifier, command: ");
    } else {
        bib_confusion(b, "Identifier scanning error");
    }
    bst_err(b, command);
    return false;
}

/* [167] */
static bool bst_get_and_check_left_brace(Bib *b, const char *command) {
    if (scan_char(b) != '{') {
        bib_print(b, "\"{\" is missing in command: ");
        bst_err(b, command);
        return false;
    }
    b->buf_ptr2 += 1;
    return true;
}

/* [168] */
static bool bst_get_and_check_right_brace(Bib *b, const char *command) {
    if (scan_char(b) != '}') {
        bib_print(b, "\"}\" is missing in command: ");
        bst_err(b, command);
        return false;
    }
    b->buf_ptr2 += 1;
    return true;
}

/* [169]: false when the name is already a function (after the error) */
static bool check_for_already_seen_function(Bib *b, int seen_fn_loc) {
    if (!b->hash_found) {
        return true;
    }
    bib_print_pool_str(b, b->hash_text[seen_fn_loc]);
    bib_print(b, " is already a type \"");
    bib_print_fn_class(b, seen_fn_loc);
    bib_print_ln(b, "\" function name");
    bst_err_print_and_look_for_blank_line(b);
    return false;
}

/* The lookup of the token in BST_FN_ILK after lower-casing it, inserted. */
static int insert_bst_fn_token(Bib *b) {
    int token_len = b->buf_ptr2 - b->buf_ptr1;
    bib_lower_case(b->buffer, b->buf_ptr1, token_len);
    return bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, BST_FN_ILK, true);
}

/* [171]-[176]: one braced list of names of the entry command; false after an error */
static bool scan_entry_list(Bib *b, int fn_class) {
    if (!bst_get_and_check_left_brace(b, "entry")) {
        return false;
    }
    if (!eat_bst_white_and_eof_check(b, "entry")) {
        return false;
    }
    while (scan_char(b) != '}') {
        if (!bst_identifier_scan(b, "entry")) {
            return false;
        }
        b->fn_loc = insert_bst_fn_token(b);
        if (!check_for_already_seen_function(b, b->fn_loc)) {
            return false;
        }
        b->fn_type[b->fn_loc] = (uint8_t)fn_class;
        switch (fn_class) {
        case FIELD:
            b->ilk_info[b->fn_loc] = b->num_fields;
            b->num_fields += 1;
            break;
        case INT_ENTRY_VAR:
            b->ilk_info[b->fn_loc] = b->num_ent_ints;
            b->num_ent_ints += 1;
            break;
        case STR_ENTRY_VAR:
            b->ilk_info[b->fn_loc] = b->num_ent_strs;
            b->num_ent_strs += 1;
            break;
        default:
            bib_confusion(b, "Unknown function class");
        }
        if (!eat_bst_white_and_eof_check(b, "entry")) {
            return false;
        }
    }
    b->buf_ptr2 += 1;
    return true;
}

/* [170] */
static void bst_entry_command(Bib *b) {
    if (b->entry_seen) {
        bst_err(b, "Illegal, another entry command");
        return;
    }
    b->entry_seen = true;
    if (!eat_bst_white_and_eof_check(b, "entry")) {
        return;
    }
    if (!scan_entry_list(b, FIELD)) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "entry")) {
        return;
    }
    if (b->num_fields == b->num_pre_defined_fields) {
        bib_print(b, "Warning--I didn't find any fields");
        bib_bst_warn_print(b);
    }
    if (!scan_entry_list(b, INT_ENTRY_VAR)) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "entry")) {
        return;
    }
    (void)scan_entry_list(b, STR_ENTRY_VAR);
}

/* [177]: true after an error (the argument is not a function to execute) */
static bool bad_argument_token(Bib *b) {
    int token_len = b->buf_ptr2 - b->buf_ptr1;
    bib_lower_case(b->buffer, b->buf_ptr1, token_len);
    b->fn_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, BST_FN_ILK, false);
    if (!b->hash_found) {
        bib_print_token(b);
        bst_err(b, " is an unknown function");
        return true;
    }
    if (b->fn_type[b->fn_loc] != BUILT_IN && b->fn_type[b->fn_loc] != WIZ_DEFINED) {
        bib_print_token(b);
        bib_print(b, " has bad function type ");
        bib_print_fn_class(b, b->fn_loc);
        bst_err_print_and_look_for_blank_line(b);
        return true;
    }
    return false;
}

/* The common shape of execute, iterate and reverse [178], [203], [212]: the function to run, in braces; false after an error. */
static bool scan_command_function(Bib *b, const char *command) {
    if (!eat_bst_white_and_eof_check(b, command)) {
        return false;
    }
    if (!bst_get_and_check_left_brace(b, command)) {
        return false;
    }
    if (!eat_bst_white_and_eof_check(b, command)) {
        return false;
    }
    if (!bst_identifier_scan(b, command)) {
        return false;
    }
    if (bad_argument_token(b)) {
        return false;
    }
    if (!eat_bst_white_and_eof_check(b, command)) {
        return false;
    }
    if (!bst_get_and_check_right_brace(b, command)) {
        return false;
    }
    return true;
}

/* [178], [296] */
static void bst_execute_command(Bib *b) {
    if (!b->read_seen) {
        bst_err(b, "Illegal, execute command before read command");
        return;
    }
    if (!scan_command_function(b, "execute")) {
        return;
    }
    bib_init_command_execution(b);
    b->mess_with_entries = false;
    bib_execute_fn(b, b->fn_loc);
    bib_check_command_execution(b);
}

/* [183]: the not so serious errors inside a function definition skip to the end of the token */
static void skip_token_print(Bib *b) {
    bib_print(b, "-");
    bib_bst_ln_num_print(b);
    bib_mark_error(b);
    (void)scan2_white(b, '}', '%');
}

/* [184] */
static void print_recursion_illegal(Bib *b) {
    bib_print_ln(b, "Curse you, wizard, before you recurse me:");
    bib_print(b, "function ");
    bib_print_token(b);
    bib_print_ln(b, " is illegal in its own definition");
    skip_token_print(b);
}

/* [185] */
static void skp_token_unknown_function_print(Bib *b) {
    bib_print_token(b);
    bib_print(b, " is an unknown function");
    skip_token_print(b);
}

/* [186] */
static void skip_illegal_stuff_after_token_print(Bib *b) {
    bib_print(b, "\"");
    bib_print_char(b, scan_char(b));
    bib_print(b, "\" can't follow a literal");
    skip_token_print(b);
}

/* The definition being scanned by one level of scan_fn_def: web2c's singl_function, grown as needed. */
typedef struct {
    int *items;
    int count;
    int capacity;
} FnDef;

/* [188] */
static void insert_fn_loc(Bib *b, FnDef *d, int loc) {
    if (d->count == d->capacity) {
        int capacity = d->capacity + SINGLE_FN_SPACE;
        bib_realloc_note(b, "singl_function", 4, capacity, d->capacity);
        d->items = xrealloc(d->items, (size_t)(capacity + 1) * sizeof *d->items);
        d->capacity = capacity;
    }
    d->items[d->count] = loc;
    d->count += 1;
}

static bool literal_followed_by_stuff(Bib *b) {
    return b->buf_ptr2 < b->last && b->lex_class[scan_char(b)] != WHITE_SPACE && scan_char(b) != '}' && scan_char(b) != '%';
}

/* [187]-[200] */
static void scan_fn_def(Bib *b, int fn_hash_loc) {
    FnDef d = {0};
    d.capacity = SINGLE_FN_SPACE;
    d.items = xmalloc((size_t)(d.capacity + 1) * sizeof *d.items);
    if (!eat_bst_white_and_eof_check(b, "function")) {
        free(d.items);
        return;
    }
    while (scan_char(b) != '}') {
        /* [189] */
        switch (scan_char(b)) {
        case '#': {
            /* [190] */
            b->buf_ptr2 += 1;
            if (!scan_integer(b)) {
                bib_print(b, "Illegal integer in integer literal");
                skip_token_print(b);
                break;
            }
            b->literal_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, b->buf_ptr2 - b->buf_ptr1, INTEGER_ILK, true);
            if (!b->hash_found) {
                b->fn_type[b->literal_loc] = INT_LITERAL;
                b->ilk_info[b->literal_loc] = b->token_value;
            }
            if (literal_followed_by_stuff(b)) {
                skip_illegal_stuff_after_token_print(b);
                break;
            }
            insert_fn_loc(b, &d, b->literal_loc);
            break;
        }
        case '"': {
            /* [191] */
            b->buf_ptr2 += 1;
            if (!scan1(b, '"')) {
                bib_print(b, "No `\"' to end string literal");
                skip_token_print(b);
                break;
            }
            b->literal_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, b->buf_ptr2 - b->buf_ptr1, TEXT_ILK, true);
            b->fn_type[b->literal_loc] = STR_LITERAL;
            b->buf_ptr2 += 1;
            if (literal_followed_by_stuff(b)) {
                skip_illegal_stuff_after_token_print(b);
                break;
            }
            insert_fn_loc(b, &d, b->literal_loc);
            break;
        }
        case '\'': {
            /* [192], [193] */
            b->buf_ptr2 += 1;
            (void)scan2_white(b, '}', '%');
            int token_len = b->buf_ptr2 - b->buf_ptr1;
            bib_lower_case(b->buffer, b->buf_ptr1, token_len);
            b->fn_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, BST_FN_ILK, false);
            if (!b->hash_found) {
                skp_token_unknown_function_print(b);
                break;
            }
            if (b->fn_loc == b->wiz_loc) {
                print_recursion_illegal(b);
                break;
            }
            insert_fn_loc(b, &d, QUOTE_NEXT_FN);
            insert_fn_loc(b, &d, b->fn_loc);
            break;
        }
        case '{': {
            /* [194] */
            b->ex_buf[0] = '\'';
            int end_of_num = 0;
            bib_int_to_ascii(b, b->impl_fn_num, 1, &end_of_num);
            int impl_fn_loc = bib_str_lookup(b, b->ex_buf, 0, end_of_num, BST_FN_ILK, true);
            if (b->hash_found) {
                bib_confusion(b, "Already encountered implicit function");
            }
            b->impl_fn_num += 1;
            b->fn_type[impl_fn_loc] = WIZ_DEFINED;
            insert_fn_loc(b, &d, QUOTE_NEXT_FN);
            insert_fn_loc(b, &d, impl_fn_loc);
            b->buf_ptr2 += 1;
            scan_fn_def(b, impl_fn_loc);
            break;
        }
        default: {
            /* [199] */
            (void)scan2_white(b, '}', '%');
            int token_len = b->buf_ptr2 - b->buf_ptr1;
            bib_lower_case(b->buffer, b->buf_ptr1, token_len);
            b->fn_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, BST_FN_ILK, false);
            if (!b->hash_found) {
                skp_token_unknown_function_print(b);
            } else if (b->fn_loc == b->wiz_loc) {
                print_recursion_illegal(b);
            } else {
                insert_fn_loc(b, &d, b->fn_loc);
            }
            break;
        }
        }
        /* next_token: */
        if (!eat_bst_white_and_eof_check(b, "function")) {
            free(d.items);
            return;
        }
    }
    /* [200] */
    insert_fn_loc(b, &d, b->end_of_def);
    while (d.count + b->wiz_def_ptr > b->wiz_fn_space) {
        bib_realloc_note(b, "wiz_functions", 4, b->wiz_fn_space + WIZ_FN_SPACE, b->wiz_fn_space);
        b->wiz_functions = grow_array(b->wiz_functions, sizeof *b->wiz_functions, b->wiz_fn_space + 1, b->wiz_fn_space + WIZ_FN_SPACE + 1);
        b->wiz_fn_space += WIZ_FN_SPACE;
    }
    b->ilk_info[fn_hash_loc] = b->wiz_def_ptr;
    for (int copy_ptr = 0; copy_ptr < d.count; ++copy_ptr) {
        b->wiz_functions[b->wiz_def_ptr] = d.items[copy_ptr];
        b->wiz_def_ptr += 1;
    }
    b->buf_ptr2 += 1;
    free(d.items);
}

/* [180]-[182] */
static void bst_function_command(Bib *b) {
    if (!eat_bst_white_and_eof_check(b, "function")) {
        return;
    }
    if (!bst_get_and_check_left_brace(b, "function")) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "function")) {
        return;
    }
    if (!bst_identifier_scan(b, "function")) {
        return;
    }
    b->wiz_loc = insert_bst_fn_token(b);
    if (!check_for_already_seen_function(b, b->wiz_loc)) {
        return;
    }
    b->fn_type[b->wiz_loc] = WIZ_DEFINED;
    if (b->hash_text[b->wiz_loc] == b->s_default) {
        b->b_default = b->wiz_loc;
    }
    if (!eat_bst_white_and_eof_check(b, "function")) {
        return;
    }
    if (!bst_get_and_check_right_brace(b, "function")) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "function")) {
        return;
    }
    if (!bst_get_and_check_left_brace(b, "function")) {
        return;
    }
    scan_fn_def(b, b->wiz_loc);
}

/* [201], [202] */
static void bst_integers_command(Bib *b) {
    if (!eat_bst_white_and_eof_check(b, "integers")) {
        return;
    }
    if (!bst_get_and_check_left_brace(b, "integers")) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "integers")) {
        return;
    }
    while (scan_char(b) != '}') {
        if (!bst_identifier_scan(b, "integers")) {
            return;
        }
        b->fn_loc = insert_bst_fn_token(b);
        if (!check_for_already_seen_function(b, b->fn_loc)) {
            return;
        }
        b->fn_type[b->fn_loc] = INT_GLOBAL_VAR;
        b->ilk_info[b->fn_loc] = 0;
        if (!eat_bst_white_and_eof_check(b, "integers")) {
            return;
        }
    }
    b->buf_ptr2 += 1;
}

/* [203], [297] */
static void bst_iterate_command(Bib *b) {
    if (!b->read_seen) {
        bst_err(b, "Illegal, iterate command before read command");
        return;
    }
    if (!scan_command_function(b, "iterate")) {
        return;
    }
    bib_init_command_execution(b);
    b->mess_with_entries = true;
    b->sort_cite_ptr = 0;
    while (b->sort_cite_ptr < b->num_cites) {
        b->cite_ptr = b->cite_info[b->sort_cite_ptr];
        bib_execute_fn(b, b->fn_loc);
        bib_check_command_execution(b);
        b->sort_cite_ptr += 1;
    }
}

/* [205]-[209] */
static void bst_macro_command(Bib *b) {
    if (b->read_seen) {
        bst_err(b, "Illegal, macro command after read command");
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "macro")) {
        return;
    }
    if (!bst_get_and_check_left_brace(b, "macro")) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "macro")) {
        return;
    }
    if (!bst_identifier_scan(b, "macro")) {
        return;
    }
    int token_len = b->buf_ptr2 - b->buf_ptr1;
    bib_lower_case(b->buffer, b->buf_ptr1, token_len);
    b->macro_name_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, MACRO_ILK, true);
    if (b->hash_found) {
        bib_print_token(b);
        bst_err(b, " is already defined as a macro");
        return;
    }
    b->ilk_info[b->macro_name_loc] = b->hash_text[b->macro_name_loc];
    if (!eat_bst_white_and_eof_check(b, "macro")) {
        return;
    }
    if (!bst_get_and_check_right_brace(b, "macro")) {
        return;
    }
    /* [208] */
    if (!eat_bst_white_and_eof_check(b, "macro")) {
        return;
    }
    if (!bst_get_and_check_left_brace(b, "macro")) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "macro")) {
        return;
    }
    if (scan_char(b) != '"') {
        bst_err(b, "A macro definition must be \"-delimited");
        return;
    }
    /* [209] */
    b->buf_ptr2 += 1;
    if (!scan1(b, '"')) {
        bst_err(b, "There's no `\"' to end macro definition");
        return;
    }
    b->macro_def_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, b->buf_ptr2 - b->buf_ptr1, TEXT_ILK, true);
    b->fn_type[b->macro_def_loc] = STR_LITERAL;
    b->ilk_info[b->macro_name_loc] = b->hash_text[b->macro_def_loc];
    b->buf_ptr2 += 1;
    if (!eat_bst_white_and_eof_check(b, "macro")) {
        return;
    }
    (void)bst_get_and_check_right_brace(b, "macro");
}

/* ---- the .bib files [219]-[289] ---- */

static void bib_ln_num_print(Bib *b) {
    bib_print(b, "--line ");
    bib_print_int(b, b->bib_line_num);
    bib_print(b, " of file ");
    print_bib_name(b);
}

/* [221]: after it the caller returns false (or returns), as the Pascal macro does */
static void bib_err_print(Bib *b) {
    bib_print(b, "-");
    bib_ln_num_print(b);
    print_bad_input_line(b);
    print_skipping_whatever_remains(b);
    if (b->at_bib_command) {
        bib_print_ln(b, "command");
    } else {
        bib_print_ln(b, "entry");
    }
}

static void bib_err(Bib *b, const char *text) {
    bib_print(b, text);
    bib_err_print(b);
}

/* [222] */
static void bib_warn_print(Bib *b) {
    bib_ln_num_print(b);
    bib_mark_warning(b);
}

static void bib_warn_newline(Bib *b, const char *text) {
    bib_print_ln(b, text);
    bib_warn_print(b);
}

/* [226] with bibtex.ch: field_info grows, new places missing */
static void check_field_overflow(Bib *b, int total_fields) {
    if (total_fields <= b->max_fields) {
        return;
    }
    int start_fields = b->max_fields;
    int new_max = total_fields + MAX_FIELDS;
    bib_realloc_note(b, "field_info", 4, new_max, b->max_fields);
    b->field_info = grow_array(b->field_info, sizeof *b->field_info, start_fields + 1, new_max + 1);
    b->max_fields = new_max;
    for (int f_ptr = start_fields; f_ptr < b->max_fields; ++f_ptr) {
        b->field_info[f_ptr] = BIB_MISSING;
    }
}

/* [228] */
static bool eat_bib_white_space(Bib *b) {
    while (!scan_white_space(b)) {
        if (!input_ln(b, &b->bib_file[b->bib_ptr])) {
            return false;
        }
        b->bib_line_num += 1;
        b->buf_ptr2 = 0;
    }
    return true;
}

/* [229]: false after the error (the caller returns) */
static bool eat_bib_white_and_eof_check(Bib *b) {
    if (eat_bib_white_space(b)) {
        return true;
    }
    bib_err(b, "Illegal end of database file");
    return false;
}

/* [230] */
static void bib_one_of_two_print(Bib *b, int char1, int char2) {
    bib_print(b, "I was expecting a `");
    bib_print_char(b, char1);
    bib_print(b, "' or a `");
    bib_print_char(b, char2);
    bib_print(b, "'");
    bib_err_print(b);
}

/* [231] */
static void bib_equals_sign_print(Bib *b) {
    bib_err(b, "I was expecting an \"=\"");
}

/* [234] */
static void macro_name_warning(Bib *b, const char *text) {
    bib_print(b, "Warning--string name \"");
    bib_print_token(b);
    bib_print(b, "\" is ");
    bib_warn_newline(b, text);
}

/* [235]: false after the error */
static bool bib_identifier_scan_check(Bib *b, const char *what) {
    if (b->scan_result == WHITE_ADJACENT || b->scan_result == SPECIFIED_CHAR_ADJACENT) {
        return true;
    }
    if (b->scan_result == ID_NULL) {
        bib_print(b, "You're missing ");
    } else if (b->scan_result == OTHER_CHAR_ADJACENT) {
        bib_print(b, "\"");
        bib_print_char(b, scan_char(b));
        bib_print(b, "\" immediately follows ");
    } else {
        bib_confusion(b, "Identifier scanning error");
    }
    bib_err(b, what);
    return false;
}

/* [251] with bibtex.ch: the field buffer grows (with a line in the .blg) */
static void copy_char(Bib *b, int code) {
    if (b->ex_buf_ptr >= b->buf_size) {
        bib_log(b, "Field filled up at ");
        bib_log_int(b, code);
        bib_log(b, ", reallocating.");
        bib_log_newline(b);
        bib_buffer_overflow(b);
    }
    b->ex_buf[b->ex_buf_ptr] = (uint8_t)code;
    b->ex_buf_ptr += 1;
}

/* [252] */
static bool compress_bib_white(Bib *b) {
    copy_char(b, ' ');
    while (!scan_white_space(b)) {
        if (!input_ln(b, &b->bib_file[b->bib_ptr])) {
            bib_err(b, "Illegal end of database file");
            return false;
        }
        b->bib_line_num += 1;
        b->buf_ptr2 = 0;
    }
    return true;
}

static bool check_for_and_compress_bib_white_space(Bib *b) {
    if (b->buf_ptr2 == b->last || b->lex_class[scan_char(b)] == WHITE_SPACE) {
        if (!compress_bib_white(b)) {
            return false;
        }
    }
    return true;
}

static bool bib_unbalanced_braces(Bib *b) {
    bib_err(b, "Unbalanced braces");
    return false;
}

/* [253]-[257] */
static bool scan_balanced_braces(Bib *b) {
    b->buf_ptr2 += 1;
    if (!check_for_and_compress_bib_white_space(b)) {
        return false;
    }
    if (b->ex_buf_ptr > 1) {
        if (b->ex_buf[b->ex_buf_ptr - 1] == ' ' && b->ex_buf[b->ex_buf_ptr - 2] == ' ') {
            b->ex_buf_ptr -= 1;
        }
    }
    b->bib_brace_level = 0;
    if (b->store_field) {
        /* [256] */
        while (scan_char(b) != b->right_str_delim) {
            if (scan_char(b) == '{') {
                b->bib_brace_level += 1;
                copy_char(b, '{');
                b->buf_ptr2 += 1;
                if (!check_for_and_compress_bib_white_space(b)) {
                    return false;
                }
                /* [257] */
                for (;;) {
                    if (scan_char(b) == '}') {
                        b->bib_brace_level -= 1;
                        copy_char(b, '}');
                        b->buf_ptr2 += 1;
                        if (!check_for_and_compress_bib_white_space(b)) {
                            return false;
                        }
                        if (b->bib_brace_level == 0) {
                            break;
                        }
                    } else if (scan_char(b) == '{') {
                        b->bib_brace_level += 1;
                        copy_char(b, '{');
                        b->buf_ptr2 += 1;
                        if (!check_for_and_compress_bib_white_space(b)) {
                            return false;
                        }
                    } else {
                        copy_char(b, scan_char(b));
                        b->buf_ptr2 += 1;
                        if (!check_for_and_compress_bib_white_space(b)) {
                            return false;
                        }
                    }
                }
            } else if (scan_char(b) == '}') {
                return bib_unbalanced_braces(b);
            } else {
                copy_char(b, scan_char(b));
                b->buf_ptr2 += 1;
                if (!check_for_and_compress_bib_white_space(b)) {
                    return false;
                }
            }
        }
    } else {
        /* [254] */
        while (scan_char(b) != b->right_str_delim) {
            if (scan_char(b) == '{') {
                b->bib_brace_level += 1;
                b->buf_ptr2 += 1;
                if (!eat_bib_white_and_eof_check(b)) {
                    return false;
                }
                while (b->bib_brace_level > 0) {
                    /* [255] */
                    if (scan_char(b) == '}') {
                        b->bib_brace_level -= 1;
                        b->buf_ptr2 += 1;
                        if (!eat_bib_white_and_eof_check(b)) {
                            return false;
                        }
                    } else if (scan_char(b) == '{') {
                        b->bib_brace_level += 1;
                        b->buf_ptr2 += 1;
                        if (!eat_bib_white_and_eof_check(b)) {
                            return false;
                        }
                    } else {
                        b->buf_ptr2 += 1;
                        if (!scan2(b, '}', '{')) {
                            if (!eat_bib_white_and_eof_check(b)) {
                                return false;
                            }
                        }
                    }
                }
            } else if (scan_char(b) == '}') {
                return bib_unbalanced_braces(b);
            } else {
                b->buf_ptr2 += 1;
                if (!scan3(b, b->right_str_delim, '{', '}')) {
                    if (!eat_bib_white_and_eof_check(b)) {
                        return false;
                    }
                }
            }
        }
    }
    b->buf_ptr2 += 1;
    return true;
}

/* [260] */
static void copy_macro_string(Bib *b) {
    int s = b->ilk_info[b->macro_name_loc];
    b->tmp_ptr = b->str_start[s];
    b->tmp_end_ptr = b->str_start[s + 1];
    if (b->ex_buf_ptr == 0) {
        if (b->tmp_ptr < b->tmp_end_ptr && b->lex_class[b->str_pool[b->tmp_ptr]] == WHITE_SPACE) {
            copy_char(b, ' ');
            b->tmp_ptr += 1;
            while (b->tmp_ptr < b->tmp_end_ptr && b->lex_class[b->str_pool[b->tmp_ptr]] == WHITE_SPACE) {
                b->tmp_ptr += 1;
            }
        }
    }
    while (b->tmp_ptr < b->tmp_end_ptr) {
        int c = b->str_pool[b->tmp_ptr];
        if (b->lex_class[c] != WHITE_SPACE) {
            copy_char(b, c);
        } else if (b->ex_buf_ptr == 0 || b->ex_buf[b->ex_buf_ptr - 1] != ' ') {
            copy_char(b, ' ');
        }
        b->tmp_ptr += 1;
    }
}

/* [250], [258], [259] */
static bool scan_a_field_token_and_eat_white(Bib *b) {
    switch (scan_char(b)) {
    case '{':
        b->right_str_delim = '}';
        if (!scan_balanced_braces(b)) {
            return false;
        }
        break;
    case '"':
        b->right_str_delim = '"';
        if (!scan_balanced_braces(b)) {
            return false;
        }
        break;
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
        if (!scan_nonneg_integer(b)) {
            bib_confusion(b, "A digit disappeared");
        }
        if (b->store_field) {
            for (b->tmp_ptr = b->buf_ptr1; b->tmp_ptr < b->buf_ptr2; ++b->tmp_ptr) {
                copy_char(b, b->buffer[b->tmp_ptr]);
            }
        }
        break;
    default:
        scan_identifier(b, ',', b->right_outer_delim, '#');
        if (!bib_identifier_scan_check(b, "a field part")) {
            return false;
        }
        if (b->store_field) {
            int token_len = b->buf_ptr2 - b->buf_ptr1;
            bib_lower_case(b->buffer, b->buf_ptr1, token_len);
            b->macro_name_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, MACRO_ILK, false);
            bool found = b->hash_found;
            b->store_token = true;
            if (b->at_bib_command && b->command_num == N_BIB_STRING && b->macro_name_loc == b->cur_macro_loc) {
                b->store_token = false;
                macro_name_warning(b, "used in its own definition");
            }
            if (!found) {
                b->store_token = false;
                macro_name_warning(b, "undefined");
            }
            if (b->store_token) {
                copy_macro_string(b);
            }
        }
        break;
    }
    return eat_bib_white_and_eof_check(b);
}

/* [263]-[265] */
static void add_database_cite(Bib *b, int *new_cite) {
    check_cite_overflow(b, *new_cite);
    check_field_overflow(b, b->num_fields * (*new_cite + 1));
    b->cite_list[*new_cite] = b->hash_text[b->cite_loc];
    b->ilk_info[b->cite_loc] = *new_cite;
    b->ilk_info[b->lc_cite_loc] = b->cite_loc;
    *new_cite += 1;
}

static void store_field_for_entry(Bib *b, int field_start, int field_end) {
    b->field_ptr = b->entry_cite_ptr * b->num_fields + b->ilk_info[b->field_name_loc];
    if (b->field_ptr >= b->max_fields) {
        bib_confusion(b, "field_info index is out of range");
    }
    if (b->field_info[b->field_ptr] != BIB_MISSING) {
        bib_print(b, "Warning--I'm ignoring ");
        bib_print_pool_str(b, b->cite_list[b->entry_cite_ptr]);
        bib_print(b, "'s extra \"");
        bib_print_pool_str(b, b->hash_text[b->field_name_loc]);
        bib_warn_newline(b, "\" field");
        return;
    }
    b->field_info[b->field_ptr] = b->hash_text[b->field_val_loc];
    if (b->ilk_info[b->field_name_loc] != b->crossref_num || b->all_entries) {
        return;
    }
    /* [264] */
    for (b->tmp_ptr = field_start; b->tmp_ptr < field_end; ++b->tmp_ptr) {
        b->out_buf[b->tmp_ptr] = b->ex_buf[b->tmp_ptr];
    }
    bib_lower_case(b->out_buf, field_start, field_end - field_start);
    b->lc_cite_loc = bib_str_lookup(b, b->out_buf, field_start, field_end - field_start, LC_CITE_ILK, true);
    if (b->hash_found) {
        b->cite_loc = b->ilk_info[b->lc_cite_loc];
        if (b->ilk_info[b->cite_loc] >= b->old_num_cites) {
            b->cite_info[b->ilk_info[b->cite_loc]] += 1;
        }
    } else {
        b->cite_loc = bib_str_lookup(b, b->ex_buf, field_start, field_end - field_start, CITE_ILK, true);
        if (b->hash_found) {
            hash_cite_confusion(b);
        }
        add_database_cite(b, &b->cite_ptr);
        b->cite_info[b->ilk_info[b->cite_loc]] = 1;
    }
}

/* [249], [261], [262] */
static bool scan_and_store_the_field_value_and_eat_white(Bib *b) {
    b->ex_buf_ptr = 0;
    if (!scan_a_field_token_and_eat_white(b)) {
        return false;
    }
    while (scan_char(b) == '#') {
        b->buf_ptr2 += 1;
        if (!eat_bib_white_and_eof_check(b)) {
            return false;
        }
        if (!scan_a_field_token_and_eat_white(b)) {
            return false;
        }
    }
    if (!b->store_field) {
        return true;
    }
    /* [261] */
    if (!b->at_bib_command && b->ex_buf_ptr > 0) {
        if (b->ex_buf[b->ex_buf_ptr - 1] == ' ') {
            b->ex_buf_ptr -= 1;
        }
    }
    int field_start = 0;
    if (!b->at_bib_command && b->ex_buf_ptr > 0 && b->ex_buf[0] == ' ') {
        field_start = 1;
    }
    b->ex_buf_xptr = field_start;
    int field_end = b->ex_buf_ptr;
    b->field_val_loc = bib_str_lookup(b, b->ex_buf, field_start, field_end - field_start, TEXT_ILK, true);
    b->fn_type[b->field_val_loc] = STR_LITERAL;
    if (b->at_bib_command) {
        /* [262] */
        switch (b->command_num) {
        case N_BIB_PREAMBLE:
            b->s_preamble[b->preamble_ptr] = b->hash_text[b->field_val_loc];
            b->preamble_ptr += 1;
            break;
        case N_BIB_STRING:
            b->ilk_info[b->cur_macro_loc] = b->hash_text[b->field_val_loc];
            break;
        default:
            bib_confusion(b, "Unknown database-file command");
        }
    } else {
        store_field_for_entry(b, field_start, field_end);
    }
    return true;
}

/* [244]: the left delimiter of a command or an entry; false after the error */
static bool scan_left_outer_delim(Bib *b) {
    if (scan_char(b) == '{') {
        b->right_outer_delim = '}';
    } else if (scan_char(b) == '(') {
        b->right_outer_delim = ')';
    } else {
        bib_one_of_two_print(b, '{', '(');
        return false;
    }
    b->buf_ptr2 += 1;
    return true;
}

/* [239]-[246] */
static void process_bib_command(Bib *b) {
    b->at_bib_command = true;
    switch (b->command_num) {
    case N_BIB_COMMENT:
        return;
    case N_BIB_PREAMBLE:
        /* [242] with bibtex.ch: the arrays grow */
        if (b->preamble_ptr == b->max_bib_files) {
            int old_count = b->max_bib_files + 1;
            int new_count = b->max_bib_files + MAX_BIB_FILES + 1;
            bib_realloc_note(b, "bib_list", 4, b->max_bib_files + MAX_BIB_FILES, b->max_bib_files);
            bib_realloc_note(b, "bib_file", 8, b->max_bib_files + MAX_BIB_FILES, b->max_bib_files);
            bib_realloc_note(b, "s_preamble", 4, b->max_bib_files + MAX_BIB_FILES, b->max_bib_files);
            b->bib_list = grow_array(b->bib_list, sizeof *b->bib_list, old_count, new_count);
            b->bib_file = grow_array(b->bib_file, sizeof *b->bib_file, old_count, new_count);
            b->s_preamble = grow_array(b->s_preamble, sizeof *b->s_preamble, old_count, new_count);
            b->max_bib_files += MAX_BIB_FILES;
        }
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        if (!scan_left_outer_delim(b)) {
            return;
        }
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        b->store_field = true;
        if (!scan_and_store_the_field_value_and_eat_white(b)) {
            return;
        }
        if (scan_char(b) != b->right_outer_delim) {
            bib_print(b, "Missing \"");
            bib_print_char(b, b->right_outer_delim);
            bib_err(b, "\" in preamble command");
            return;
        }
        b->buf_ptr2 += 1;
        return;
    case N_BIB_STRING: {
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        if (!scan_left_outer_delim(b)) {
            return;
        }
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        scan_identifier(b, '=', '=', '=');
        if (!bib_identifier_scan_check(b, "a string name")) {
            return;
        }
        int token_len = b->buf_ptr2 - b->buf_ptr1;
        bib_lower_case(b->buffer, b->buf_ptr1, token_len);
        b->cur_macro_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, MACRO_ILK, true);
        b->ilk_info[b->cur_macro_loc] = b->hash_text[b->cur_macro_loc];
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        if (scan_char(b) != '=') {
            bib_equals_sign_print(b);
            return;
        }
        b->buf_ptr2 += 1;
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        b->store_field = true;
        if (!scan_and_store_the_field_value_and_eat_white(b)) {
            return;
        }
        if (scan_char(b) != b->right_outer_delim) {
            bib_print(b, "Missing \"");
            bib_print_char(b, b->right_outer_delim);
            bib_err(b, "\" in string command");
            return;
        }
        b->buf_ptr2 += 1;
        return;
    }
    default:
        bib_confusion(b, "Unknown database-file command");
    }
}

/* [270] */
static void find_lc_equivalent_of_cite_info_key(Bib *b) {
    int s = b->cite_info[b->entry_cite_ptr];
    int n = bib_length(b, s);
    while (n > b->buf_size) {
        bib_buffer_overflow(b);
    }
    for (int i = 0; i < n; ++i) {
        b->ex_buf[i] = b->str_pool[b->str_start[s] + i];
    }
    b->ex_buf_ptr = n;
    bib_lower_case(b->ex_buf, 0, n);
    b->lc_xcite_loc = bib_str_lookup(b, b->ex_buf, 0, n, LC_CITE_ILK, false);
    if (!b->hash_found) {
        bib_confusion(b, "A cite key disappeared");
    }
}

/* [267]-[273]: false when the entry is a repeated one (after the error) */
static bool check_for_a_database_key_of_interest(Bib *b) {
    int token_len = b->buf_ptr2 - b->buf_ptr1;
    for (int i = b->buf_ptr1; i < b->buf_ptr2; ++i) {
        b->ex_buf[i] = b->buffer[i];
    }
    bib_lower_case(b->ex_buf, b->buf_ptr1, token_len);
    b->lc_cite_loc = bib_str_lookup(b, b->ex_buf, b->buf_ptr1, token_len, LC_CITE_ILK, b->all_entries);
    if (b->hash_found) {
        b->entry_cite_ptr = b->ilk_info[b->ilk_info[b->lc_cite_loc]];
        /* [268] */
        bool first_time = false;
        if (!b->all_entries || b->entry_cite_ptr < b->all_marker || b->entry_cite_ptr >= b->old_num_cites) {
            if (b->type_list[b->entry_cite_ptr] == BIB_EMPTY) {
                /* [269] */
                if (!b->all_entries && b->entry_cite_ptr >= b->old_num_cites) {
                    b->cite_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, CITE_ILK, true);
                    if (!b->hash_found) {
                        b->ilk_info[b->lc_cite_loc] = b->cite_loc;
                        b->ilk_info[b->cite_loc] = b->entry_cite_ptr;
                        b->cite_list[b->entry_cite_ptr] = b->hash_text[b->cite_loc];
                        b->hash_found = true;
                    }
                }
                first_time = true;
            }
        } else if (!b->entry_exists[b->entry_cite_ptr]) {
            find_lc_equivalent_of_cite_info_key(b);
            if (b->lc_xcite_loc == b->lc_cite_loc) {
                first_time = true;
            }
        }
        if (!first_time) {
            if (b->type_list[b->entry_cite_ptr] == BIB_EMPTY) {
                bib_confusion(b, "The cite list is messed up");
            }
            bib_err(b, "Repeated entry");
            return false;
        }
    }
    b->store_entry = true;
    if (b->all_entries) {
        /* [272] */
        bool already_set = false;
        if (b->hash_found) {
            if (b->entry_cite_ptr < b->all_marker) {
                already_set = true;
            } else {
                b->entry_exists[b->entry_cite_ptr] = true;
                b->cite_loc = b->ilk_info[b->lc_cite_loc];
            }
        } else {
            b->cite_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, CITE_ILK, true);
            if (b->hash_found) {
                hash_cite_confusion(b);
            }
        }
        if (!already_set) {
            b->entry_cite_ptr = b->cite_ptr;
            add_database_cite(b, &b->cite_ptr);
        }
    } else if (!b->hash_found) {
        b->store_entry = false;
    }
    if (b->store_entry) {
        /* [273] */
        if (b->type_exists) {
            b->type_list[b->entry_cite_ptr] = b->entry_type_loc;
        } else {
            b->type_list[b->entry_cite_ptr] = b->undefined;
            bib_print(b, "Warning--entry type for \"");
            bib_print_token(b);
            bib_warn_newline(b, "\" isn't style-file defined");
        }
    }
    return true;
}

/* [236]-[275] */
static void get_bib_command_or_entry_and_process(Bib *b) {
    BibIn *f = &b->bib_file[b->bib_ptr];
    b->at_bib_command = false;
    /* [237] */
    while (!scan1(b, '@')) {
        if (!input_ln(b, f)) {
            return;
        }
        b->bib_line_num += 1;
        b->buf_ptr2 = 0;
    }
    /* [238] */
    if (scan_char(b) != '@') {
        bib_confusion(b, "An \"@\" disappeared");
    }
    b->buf_ptr2 += 1;
    if (!eat_bib_white_and_eof_check(b)) {
        return;
    }
    scan_identifier(b, '{', '(', '(');
    if (!bib_identifier_scan_check(b, "an entry type")) {
        return;
    }
    int token_len = b->buf_ptr2 - b->buf_ptr1;
    bib_lower_case(b->buffer, b->buf_ptr1, token_len);
    int command_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, BIB_COMMAND_ILK, false);
    if (b->hash_found) {
        b->command_num = b->ilk_info[command_loc];
        process_bib_command(b);
        return;
    }
    b->entry_type_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, BST_FN_ILK, false);
    if (!b->hash_found || b->fn_type[b->entry_type_loc] != WIZ_DEFINED) {
        b->type_exists = false;
    } else {
        b->type_exists = true;
    }
    if (!eat_bib_white_and_eof_check(b)) {
        return;
    }
    /* [266] */
    if (!scan_left_outer_delim(b)) {
        return;
    }
    if (!eat_bib_white_and_eof_check(b)) {
        return;
    }
    if (b->right_outer_delim == ')') {
        (void)scan1_white(b, ',');
    } else {
        (void)scan2_white(b, ',', '}');
    }
    if (!check_for_a_database_key_of_interest(b)) {
        return;
    }
    if (!eat_bib_white_and_eof_check(b)) {
        return;
    }
    /* [274] */
    while (scan_char(b) != b->right_outer_delim) {
        if (scan_char(b) != ',') {
            bib_one_of_two_print(b, ',', b->right_outer_delim);
            return;
        }
        b->buf_ptr2 += 1;
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        if (scan_char(b) == b->right_outer_delim) {
            break;
        }
        /* [275] */
        scan_identifier(b, '=', '=', '=');
        if (!bib_identifier_scan_check(b, "a field name")) {
            return;
        }
        b->store_field = false;
        if (b->store_entry) {
            int name_len = b->buf_ptr2 - b->buf_ptr1;
            bib_lower_case(b->buffer, b->buf_ptr1, name_len);
            b->field_name_loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, name_len, BST_FN_ILK, false);
            if (b->hash_found && b->fn_type[b->field_name_loc] == FIELD) {
                b->store_field = true;
            }
        }
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        if (scan_char(b) != '=') {
            bib_equals_sign_print(b);
            return;
        }
        b->buf_ptr2 += 1;
        if (!eat_bib_white_and_eof_check(b)) {
            return;
        }
        if (!scan_and_store_the_field_value_and_eat_white(b)) {
            return;
        }
    }
    b->buf_ptr2 += 1;
}

/* [278] */
static bool find_cite_locs_for_this_cite_key(Bib *b, int cite_str) {
    int n = bib_length(b, cite_str);
    while (n > b->buf_size) {
        bib_buffer_overflow(b);
    }
    for (int i = 0; i < n; ++i) {
        b->ex_buf[i] = b->str_pool[b->str_start[cite_str] + i];
    }
    b->ex_buf_ptr = n;
    b->cite_loc = bib_str_lookup(b, b->ex_buf, 0, n, CITE_ILK, false);
    b->cite_hash_found = b->hash_found;
    bib_lower_case(b->ex_buf, 0, n);
    b->lc_cite_loc = bib_str_lookup(b, b->ex_buf, 0, n, LC_CITE_ILK, false);
    return b->hash_found;
}

/* [280], [281] */
static void bad_cross_reference_print(Bib *b, int s) {
    bib_print(b, "--entry \"");
    bib_print_pool_str(b, b->cite_list[b->cite_ptr]);
    bib_print_ln(b, "\"");
    bib_print(b, "refers to entry \"");
    bib_print_pool_str(b, s);
}

static void nonexistent_cross_reference_error(Bib *b) {
    bib_print(b, "A bad cross reference-");
    bad_cross_reference_print(b, b->field_info[b->field_ptr]);
    bib_print_ln(b, "\", which doesn't exist");
    bib_mark_error(b);
}

/* [284] */
static void print_missing_entry(Bib *b, int s) {
    bib_print(b, "Warning--I didn't find a database entry for \"");
    bib_print_pool_str(b, s);
    bib_print_ln(b, "\"");
    bib_mark_warning(b);
}

/* [276]-[289] */
static void final_initialization_for_processing_the_entries(Bib *b) {
    b->num_cites = b->cite_ptr;
    b->num_preamble_strings = b->preamble_ptr;
    /* [277] */
    if ((b->num_cites - 1) * b->num_fields + b->crossref_num >= b->max_fields) {
        bib_confusion(b, "field_info index is out of range");
    }
    for (b->cite_ptr = 0; b->cite_ptr < b->num_cites; ++b->cite_ptr) {
        b->field_ptr = b->cite_ptr * b->num_fields + b->crossref_num;
        if (b->field_info[b->field_ptr] == BIB_MISSING) {
            continue;
        }
        if (!find_cite_locs_for_this_cite_key(b, b->field_info[b->field_ptr])) {
            continue;
        }
        b->cite_loc = b->ilk_info[b->lc_cite_loc];
        b->field_info[b->field_ptr] = b->hash_text[b->cite_loc];
        b->cite_parent_ptr = b->ilk_info[b->cite_loc];
        b->field_ptr = b->cite_ptr * b->num_fields + b->num_pre_defined_fields;
        b->field_end_ptr = b->field_ptr - b->num_pre_defined_fields + b->num_fields;
        b->field_parent_ptr = b->cite_parent_ptr * b->num_fields + b->num_pre_defined_fields;
        while (b->field_ptr < b->field_end_ptr) {
            if (b->field_info[b->field_ptr] == BIB_MISSING) {
                b->field_info[b->field_ptr] = b->field_info[b->field_parent_ptr];
            }
            b->field_ptr += 1;
            b->field_parent_ptr += 1;
        }
    }
    /* [279] */
    if ((b->num_cites - 1) * b->num_fields + b->crossref_num >= b->max_fields) {
        bib_confusion(b, "field_info index is out of range");
    }
    for (b->cite_ptr = 0; b->cite_ptr < b->num_cites; ++b->cite_ptr) {
        b->field_ptr = b->cite_ptr * b->num_fields + b->crossref_num;
        if (b->field_info[b->field_ptr] == BIB_MISSING) {
            continue;
        }
        if (!find_cite_locs_for_this_cite_key(b, b->field_info[b->field_ptr])) {
            if (b->cite_hash_found) {
                hash_cite_confusion(b);
            }
            nonexistent_cross_reference_error(b);
            b->field_info[b->field_ptr] = BIB_MISSING;
            continue;
        }
        if (b->cite_loc != b->ilk_info[b->lc_cite_loc]) {
            hash_cite_confusion(b);
        }
        b->cite_parent_ptr = b->ilk_info[b->cite_loc];
        if (b->type_list[b->cite_parent_ptr] == BIB_EMPTY) {
            nonexistent_cross_reference_error(b);
            b->field_info[b->field_ptr] = BIB_MISSING;
            continue;
        }
        b->field_parent_ptr = b->cite_parent_ptr * b->num_fields + b->crossref_num;
        if (b->field_info[b->field_parent_ptr] != BIB_MISSING) {
            /* [282] */
            bib_print(b, "Warning--you've nested cross references");
            bad_cross_reference_print(b, b->cite_list[b->cite_parent_ptr]);
            bib_print_ln(b, "\", which also refers to something");
            bib_mark_warning(b);
        }
        if (!b->all_entries && b->cite_parent_ptr >= b->old_num_cites && b->cite_info[b->cite_parent_ptr] < b->config->min_crossrefs) {
            b->field_info[b->field_ptr] = BIB_MISSING;
        }
    }
    /* [283] */
    for (b->cite_ptr = 0; b->cite_ptr < b->num_cites; ++b->cite_ptr) {
        if (b->type_list[b->cite_ptr] == BIB_EMPTY) {
            print_missing_entry(b, b->cite_list[b->cite_ptr]);
        } else if (b->all_entries || b->cite_ptr < b->old_num_cites || b->cite_info[b->cite_ptr] >= b->config->min_crossrefs) {
            if (b->cite_ptr > b->cite_xptr) {
                /* [285] */
                if ((b->cite_xptr + 1) * b->num_fields > b->max_fields) {
                    bib_confusion(b, "field_info index is out of range");
                }
                b->cite_list[b->cite_xptr] = b->cite_list[b->cite_ptr];
                b->type_list[b->cite_xptr] = b->type_list[b->cite_ptr];
                if (!find_cite_locs_for_this_cite_key(b, b->cite_list[b->cite_ptr])) {
                    bib_confusion(b, "A cite key disappeared");
                }
                if (!b->cite_hash_found || b->cite_loc != b->ilk_info[b->lc_cite_loc]) {
                    hash_cite_confusion(b);
                }
                b->ilk_info[b->cite_loc] = b->cite_xptr;
                b->field_ptr = b->cite_xptr * b->num_fields;
                b->field_end_ptr = b->field_ptr + b->num_fields;
                b->tmp_ptr = b->cite_ptr * b->num_fields;
                while (b->field_ptr < b->field_end_ptr) {
                    b->field_info[b->field_ptr] = b->field_info[b->tmp_ptr];
                    b->field_ptr += 1;
                    b->tmp_ptr += 1;
                }
            }
            b->cite_xptr += 1;
        }
    }
    b->num_cites = b->cite_xptr;
    if (b->all_entries) {
        /* [286] */
        for (b->cite_ptr = b->all_marker; b->cite_ptr < b->old_num_cites; ++b->cite_ptr) {
            if (!b->entry_exists[b->cite_ptr]) {
                print_missing_entry(b, b->cite_info[b->cite_ptr]);
            }
        }
    }
    /* [287], [288] with bibtex.ch: allocated as needed */
    size_t ints = (size_t)(b->num_ent_ints + 1) * (size_t)(b->num_cites + 1);
    b->entry_ints = xcalloc(ints, sizeof *b->entry_ints);
    size_t strs = (size_t)(b->num_ent_strs + 1) * (size_t)(b->num_cites + 1);
    b->entry_strs = xmalloc(strs * (size_t)(b->ent_str_size + 1));
    for (size_t i = 0; i < (size_t)b->num_ent_strs * (size_t)b->num_cites; ++i) {
        b->entry_strs[i * (size_t)(b->ent_str_size + 1)] = END_OF_STRING;
    }
    /* [289] */
    for (b->cite_ptr = 0; b->cite_ptr < b->num_cites; ++b->cite_ptr) {
        b->cite_info[b->cite_ptr] = b->cite_ptr;
    }
}

/* [211], [223]-[227] */
static void bst_read_command(Bib *b) {
    if (b->read_seen) {
        bst_err(b, "Illegal, another read command");
        return;
    }
    b->read_seen = true;
    if (!b->entry_seen) {
        bst_err(b, "Illegal, read command before entry command");
        return;
    }
    b->sv_ptr1 = b->buf_ptr2;
    b->sv_ptr2 = b->last;
    for (b->tmp_ptr = b->sv_ptr1; b->tmp_ptr < b->sv_ptr2; ++b->tmp_ptr) {
        b->sv_buffer[b->tmp_ptr] = b->buffer[b->tmp_ptr];
    }
    /* [225] */
    check_field_overflow(b, b->num_fields * b->num_cites);
    for (int i = 0; i < b->max_fields; ++i) {
        b->field_info[i] = BIB_MISSING;
    }
    /* [227] */
    for (int i = 0; i < b->max_cites; ++i) {
        b->type_list[i] = BIB_EMPTY;
        b->cite_info[i] = ANY_VALUE;
    }
    b->old_num_cites = b->num_cites;
    if (b->all_entries) {
        for (b->cite_ptr = b->all_marker; b->cite_ptr < b->old_num_cites; ++b->cite_ptr) {
            b->cite_info[b->cite_ptr] = b->cite_list[b->cite_ptr];
            b->entry_exists[b->cite_ptr] = false;
        }
        b->cite_ptr = b->all_marker;
    } else {
        b->cite_ptr = b->num_cites;
        b->all_marker = ANY_VALUE;
    }
    b->read_performed = true;
    for (b->bib_ptr = 0; b->bib_ptr < b->num_bib_files; ++b->bib_ptr) {
        bib_log(b, "Database file #");
        bib_log_int(b, b->bib_ptr + 1);
        bib_log(b, ": ");
        log_pr_bib_name(b);
        b->bib_line_num = 0;
        b->buf_ptr2 = b->last;
        while (!in_eof(&b->bib_file[b->bib_ptr])) {
            get_bib_command_or_entry_and_process(b);
        }
    }
    b->reading_completed = true;
    final_initialization_for_processing_the_entries(b);
    b->read_completed = true;
    b->buf_ptr2 = b->sv_ptr1;
    b->last = b->sv_ptr2;
    for (b->tmp_ptr = b->buf_ptr2; b->tmp_ptr < b->last; ++b->tmp_ptr) {
        b->buffer[b->tmp_ptr] = b->sv_buffer[b->tmp_ptr];
    }
}

/* [212], [298] */
static void bst_reverse_command(Bib *b) {
    if (!b->read_seen) {
        bst_err(b, "Illegal, reverse command before read command");
        return;
    }
    if (!scan_command_function(b, "reverse")) {
        return;
    }
    bib_init_command_execution(b);
    b->mess_with_entries = true;
    if (b->num_cites > 0) {
        b->sort_cite_ptr = b->num_cites;
        do {
            b->sort_cite_ptr -= 1;
            b->cite_ptr = b->cite_info[b->sort_cite_ptr];
            bib_execute_fn(b, b->fn_loc);
            bib_check_command_execution(b);
        } while (b->sort_cite_ptr != 0);
    }
}

/* [214], [299] */
static void bst_sort_command(Bib *b) {
    if (!b->read_seen) {
        bst_err(b, "Illegal, sort command before read command");
        return;
    }
    if (b->num_cites > 1) {
        bib_quick_sort(b, 0, b->num_cites - 1);
    }
}

/* [215], [216] */
static void bst_strings_command(Bib *b) {
    if (!eat_bst_white_and_eof_check(b, "strings")) {
        return;
    }
    if (!bst_get_and_check_left_brace(b, "strings")) {
        return;
    }
    if (!eat_bst_white_and_eof_check(b, "strings")) {
        return;
    }
    while (scan_char(b) != '}') {
        if (!bst_identifier_scan(b, "strings")) {
            return;
        }
        b->fn_loc = insert_bst_fn_token(b);
        if (!check_for_already_seen_function(b, b->fn_loc)) {
            return;
        }
        b->fn_type[b->fn_loc] = STR_GLOBAL_VAR;
        b->ilk_info[b->fn_loc] = b->num_glb_strs;
        if (b->num_glb_strs == b->max_glob_strs) {
            int old_count = b->max_glob_strs;
            int new_count = b->max_glob_strs + MAX_GLOB_STRS;
            bib_realloc_note(b, "glb_str_ptr", 4, new_count, old_count);
            bib_realloc_note(b, "global_strs", (long)b->glob_str_size + 1, new_count, old_count);
            bib_realloc_note(b, "glb_str_end", 4, new_count, old_count);
            b->glb_str_ptr = grow_array(b->glb_str_ptr, sizeof *b->glb_str_ptr, old_count, new_count);
            b->global_strs = grow_array(b->global_strs, sizeof *b->global_strs, old_count, new_count);
            b->glb_str_end = grow_array(b->glb_str_end, sizeof *b->glb_str_end, old_count, new_count);
            b->max_glob_strs = new_count;
        }
        b->num_glb_strs += 1;
        if (!eat_bst_white_and_eof_check(b, "strings")) {
            return;
        }
    }
    b->buf_ptr2 += 1;
}

/* [154], [155] */
static void get_bst_command_and_process(Bib *b) {
    if (!scan_alpha(b)) {
        bib_print(b, "\"");
        bib_print_char(b, scan_char(b));
        bst_err(b, "\" can't start a style-file command");
        return;
    }
    int token_len = b->buf_ptr2 - b->buf_ptr1;
    bib_lower_case(b->buffer, b->buf_ptr1, token_len);
    int loc = bib_str_lookup(b, b->buffer, b->buf_ptr1, token_len, BST_COMMAND_ILK, false);
    if (!b->hash_found) {
        bib_print_token(b);
        bst_err(b, " is an illegal style-file command");
        return;
    }
    b->command_num = b->ilk_info[loc];
    switch (b->command_num) {
    case N_BST_ENTRY:
        bst_entry_command(b);
        break;
    case N_BST_EXECUTE:
        bst_execute_command(b);
        break;
    case N_BST_FUNCTION:
        bst_function_command(b);
        break;
    case N_BST_INTEGERS:
        bst_integers_command(b);
        break;
    case N_BST_ITERATE:
        bst_iterate_command(b);
        break;
    case N_BST_MACRO:
        bst_macro_command(b);
        break;
    case N_BST_READ:
        bst_read_command(b);
        break;
    case N_BST_REVERSE:
        bst_reverse_command(b);
        break;
    case N_BST_SORT:
        bst_sort_command(b);
        break;
    case N_BST_STRINGS:
        bst_strings_command(b);
        break;
    default:
        bib_confusion(b, "Unknown style-file command");
    }
}

/* [151] */
static void read_and_execute_the_bst_file(Bib *b) {
    if (b->bst_str == 0) {
        return;
    }
    b->bst_line_num = 0;
    b->bbl_line_num = 1;
    b->buf_ptr2 = b->last;
    if (setjmp(b->bst_done) != 0) {
        return;
    }
    for (;;) {
        if (!eat_bst_white_space(b)) {
            return;
        }
        get_bst_command_and_process(b);
    }
}

/* ---- the run [10], [13], [455]-[466] ---- */

/* bibtex.ch: compute_hash_prime, the smallest prime not below 85% of hash_size */
static int compute_hash_prime(int hash_size) {
    int hash_want = (hash_size / 20) * 17;
    int candidate = 2;
    for (;;) {
        if (candidate >= hash_want) {
            bool prime = true;
            for (int d = 2; (long)d * d <= candidate; ++d) {
                if (candidate % d == 0) {
                    prime = false;
                    break;
                }
            }
            if (prime) {
                return candidate;
            }
        }
        candidate += 1;
    }
}

/* [23]-[35] */
static void set_character_classes(Bib *b) {
    for (int i = 0; i < 128; ++i) {
        b->lex_class[i] = OTHER_LEX;
    }
    for (int i = 128; i < 256; ++i) {
        b->lex_class[i] = ALPHA;
    }
    for (int i = 0; i < 32; ++i) {
        b->lex_class[i] = LEX_ILLEGAL;
    }
    b->lex_class[INVALID_CODE] = LEX_ILLEGAL;
    b->lex_class['\t'] = WHITE_SPACE;
    b->lex_class[13] = WHITE_SPACE;
    b->lex_class[' '] = WHITE_SPACE;
    b->lex_class['~'] = SEP_CHAR;
    b->lex_class['-'] = SEP_CHAR;
    for (int i = '0'; i <= '9'; ++i) {
        b->lex_class[i] = NUMERIC;
    }
    for (int i = 'A'; i <= 'Z'; ++i) {
        b->lex_class[i] = ALPHA;
    }
    for (int i = 'a'; i <= 'z'; ++i) {
        b->lex_class[i] = ALPHA;
    }
    for (int i = 0; i < 256; ++i) {
        b->id_class[i] = LEGAL_ID_CHAR;
    }
    for (int i = 0; i < 32; ++i) {
        b->id_class[i] = ILLEGAL_ID_CHAR;
    }
    const char *illegal = " \t\"#%'(),={}";
    for (const char *p = illegal; *p != 0; ++p) {
        b->id_class[(uint8_t)*p] = ILLEGAL_ID_CHAR;
    }
    /* [35]: the widths of cmr10, in units of 1/1000 em */
    static const int widths[95] = {
        278, 278, 500, 833, 500, 833, 778, 278, 389, 389, 500, 778, 278, 333, 278, 500,     /* space ! " # $ % & ' ( ) * + , - . / */
        500, 500, 500, 500, 500, 500, 500, 500, 500, 500, 278, 278, 278, 778, 472, 472,     /* 0-9 : ; < = > ? */
        778, 750, 708, 722, 764, 681, 653, 785, 750, 361, 514, 778, 625, 917, 750, 778,     /* @ A-O */
        681, 778, 736, 556, 722, 750, 750, 1028, 750, 750, 611, 278, 500, 278, 500, 278,    /* P-Z [ \ ] ^ _ */
        278, 500, 556, 444, 556, 444, 306, 500, 556, 278, 306, 528, 278, 833, 556, 500,     /* ` a-o */
        556, 528, 392, 394, 389, 556, 528, 722, 528, 528, 444, 500, 1000, 500, 500          /* p-z { | } ~ */
    };
    for (int i = 0; i < 256; ++i) {
        b->char_width[i] = 0;
    }
    for (int i = 0; i < 95; ++i) {
        b->char_width[32 + i] = widths[i];
    }
}

static void initialize(Bib *b, const BibConfig *config) {
    b->buf_size = BUF_SIZE;
    b->buffer = xcalloc((size_t)b->buf_size + 1, 1);
    b->sv_buffer = xcalloc((size_t)b->buf_size + 1, 1);
    b->ex_buf = xcalloc((size_t)b->buf_size + 1, 1);
    b->out_buf = xcalloc((size_t)b->buf_size + 1, 1);
    b->name_tok = xcalloc((size_t)b->buf_size + 1, sizeof *b->name_tok);
    b->name_sep_char = xcalloc((size_t)b->buf_size + 1, 1);
    b->pool_size = POOL_SIZE;
    b->str_pool = xcalloc((size_t)b->pool_size + 1, 1);
    b->max_strings = config->max_strings;
    b->str_start = xcalloc((size_t)b->max_strings + 1, sizeof *b->str_start);
    b->hash_size = config->max_strings;
    if (b->hash_size < HASH_SIZE_MIN) {
        b->hash_size = HASH_SIZE_MIN;
    }
    b->hash_max = b->hash_size + HASH_BASE - 1;
    b->end_of_def = b->hash_max + 1;
    b->undefined = b->hash_max + 1;
    b->hash_prime = compute_hash_prime(b->hash_size);
    b->hash_next = xcalloc((size_t)b->hash_max + 1, sizeof *b->hash_next);
    b->hash_text = xcalloc((size_t)b->hash_max + 1, sizeof *b->hash_text);
    b->hash_ilk = xcalloc((size_t)b->hash_max + 1, 1);
    b->ilk_info = xcalloc((size_t)b->hash_max + 1, sizeof *b->ilk_info);
    b->fn_type = xcalloc((size_t)b->hash_max + 1, 1);
    b->hash_used = b->hash_max + 1;
    b->max_bib_files = MAX_BIB_FILES;
    b->bib_list = xcalloc((size_t)b->max_bib_files + 1, sizeof *b->bib_list);
    b->bib_file = xcalloc((size_t)b->max_bib_files + 1, sizeof *b->bib_file);
    b->s_preamble = xcalloc((size_t)b->max_bib_files + 1, sizeof *b->s_preamble);
    b->wiz_fn_space = WIZ_FN_SPACE;
    b->wiz_functions = xcalloc((size_t)b->wiz_fn_space + 1, sizeof *b->wiz_functions);
    b->max_fields = MAX_FIELDS;
    b->field_info = xcalloc((size_t)b->max_fields + 1, sizeof *b->field_info);
    b->max_cites = MAX_CITES;
    b->cite_list = xcalloc((size_t)b->max_cites + 1, sizeof *b->cite_list);
    b->type_list = xcalloc((size_t)b->max_cites + 1, sizeof *b->type_list);
    b->entry_exists = xcalloc((size_t)b->max_cites + 1, sizeof *b->entry_exists);
    b->cite_info = xcalloc((size_t)b->max_cites + 1, sizeof *b->cite_info);
    b->max_glob_strs = MAX_GLOB_STRS;
    b->glb_str_ptr = xcalloc((size_t)b->max_glob_strs, sizeof *b->glb_str_ptr);
    b->global_strs = xcalloc((size_t)b->max_glob_strs, sizeof *b->global_strs);
    b->glb_str_end = xcalloc((size_t)b->max_glob_strs, sizeof *b->glb_str_end);
    b->lit_stk_size = LIT_STK_SIZE;
    b->lit_stack = xcalloc((size_t)b->lit_stk_size + 1, sizeof *b->lit_stack);
    b->lit_stk_type = xcalloc((size_t)b->lit_stk_size + 1, 1);
    b->ent_str_size = config->ent_str_size;
    b->glob_str_size = config->glob_str_size;

    set_character_classes(b);
    b->history = BIB_SPOTLESS;
    b->pool_ptr = 0;
    b->str_ptr = 1;
    b->str_start[b->str_ptr] = b->pool_ptr;
    b->bib_ptr = 0;
    b->bib_seen = false;
    b->bst_str = 0;
    b->bst_seen = false;
    b->cite_ptr = 0;
    b->citation_seen = false;
    b->all_entries = false;
    b->wiz_def_ptr = 0;
    b->num_ent_ints = 0;
    b->num_ent_strs = 0;
    b->num_fields = 0;
    b->num_glb_strs = 0;
    b->entry_seen = false;
    b->read_seen = false;
    b->read_performed = false;
    b->reading_completed = false;
    b->read_completed = false;
    b->impl_fn_num = 0;
    b->out_buf_length = 0;
    pre_def_certain_strings(b);
}

static void free_bib(Bib *b) {
    free(b->buffer);
    free(b->sv_buffer);
    free(b->ex_buf);
    free(b->out_buf);
    free(b->name_tok);
    free(b->name_sep_char);
    free(b->str_pool);
    free(b->str_start);
    free(b->hash_next);
    free(b->hash_text);
    free(b->hash_ilk);
    free(b->ilk_info);
    free(b->fn_type);
    free(b->bib_list);
    free(b->bib_file);
    free(b->s_preamble);
    free(b->wiz_functions);
    free(b->field_info);
    free(b->cite_list);
    free(b->type_list);
    free(b->entry_exists);
    free(b->cite_info);
    free(b->glb_str_ptr);
    if (b->global_strs != NULL) {
        for (int i = 0; i < b->max_glob_strs; ++i) {
            strbuf_free(&b->global_strs[i]);
        }
    }
    free(b->global_strs);
    free(b->glb_str_end);
    free(b->lit_stack);
    free(b->lit_stk_type);
    free(b->entry_ints);
    free(b->entry_strs);
}

/* [100], [103], [106], [107] with bibtex.ch: false when the .aux file cannot be opened */
static bool get_the_top_level_aux_file_name(Bib *b, const char *aux_name) {
    size_t given = strlen(aux_name);
    if (given > 100000000) {
        return false;
    }
    char *name = xmalloc(given + 5);
    memcpy(name, aux_name, given + 1);
    b->aux_name_length = (int)given;
    if (given < 4 || strcmp(name + given - 4, ".aux") != 0) {
        memcpy(name + given, ".aux", 5);
    } else {
        b->aux_name_length -= 4;
    }
    BibIn *top = &b->aux_file[0];
    const uint8_t *data = NULL;
    size_t length = 0;
    if (!b->io->open(b->io->context, BIB_OPEN_TOP_AUX, name, b->top_aux_given, &data, &length)) {
        static const char text1[] = "I couldn't open file name `";
        strbuf_append_bytes(&b->result->terminal, (const uint8_t *)text1, sizeof text1 - 1);
        strbuf_append_bytes(&b->result->terminal, (const uint8_t *)name, strlen(name));
        strbuf_append_bytes(&b->result->terminal, (const uint8_t *)"'\n", 2);
        free(name);
        return false;
    }
    top->data = data;
    top->length = length;
    top->position = 0;
    b->aux_ptr = 0;
    /* [107] */
    int name_length = b->aux_name_length + 4;
    while (name_length + 1 > b->buf_size) {
        bib_buffer_overflow(b);
    }
    for (int i = 0; i < name_length; ++i) {
        b->buffer[i + 1] = (uint8_t)name[i];
    }
    free(name);
    b->top_lev_str = b->hash_text[bib_str_lookup(b, b->buffer, 1, b->aux_name_length, TEXT_ILK, true)];
    b->aux_list[b->aux_ptr] = b->hash_text[bib_str_lookup(b, b->buffer, 1, name_length, AUX_FILE_ILK, true)];
    if (b->hash_found) {
        bib_confusion(b, "Already encountered auxiliary file");
    }
    b->aux_ln_stack[b->aux_ptr] = 0;
    return true;
}

/* [465] */
static void print_usage_statistics(Bib *b) {
    bib_log(b, "You've used ");
    bib_log_int(b, b->num_cites);
    if (b->num_cites == 1) {
        bib_log(b, " entry,");
    } else {
        bib_log(b, " entries,");
    }
    bib_log_newline(b);
    bib_log(b, "            ");
    bib_log_int(b, b->wiz_def_ptr);
    bib_log(b, " wiz_defined-function locations,");
    bib_log_newline(b);
    bib_log(b, "            ");
    bib_log_int(b, b->str_ptr);
    bib_log(b, " strings with ");
    bib_log_int(b, b->str_start[b->str_ptr]);
    bib_log(b, " characters,");
    bib_log_newline(b);
    long total_ex_count = 0;
    for (int i = 0; i < NUM_BLT_IN_FNS; ++i) {
        total_ex_count += b->execution_count[i];
    }
    bib_log(b, "and the built_in function-call counts, ");
    bib_log_int(b, total_ex_count);
    bib_log(b, " in all, are:");
    bib_log_newline(b);
    for (int i = 0; i < NUM_BLT_IN_FNS; ++i) {
        log_pool_str(b, b->hash_text[b->blt_in_loc[i]]);
        bib_log(b, " -- ");
        bib_log_int(b, b->execution_count[i]);
        bib_log_newline(b);
    }
}

/* [455], [466] */
static void clean_up_and_leave(Bib *b) {
    if (b->read_performed && !b->reading_completed) {
        bib_print(b, "Aborted at line ");
        bib_print_int(b, b->bib_line_num);
        bib_print(b, " of file ");
        print_bib_name(b);
    }
    print_usage_statistics(b);
    switch (b->history) {
    case BIB_SPOTLESS:
        break;
    case BIB_WARNING:
        if (b->err_count == 1) {
            bib_print_ln(b, "(There was 1 warning)");
        } else {
            bib_print(b, "(There were ");
            bib_print_int(b, b->err_count);
            bib_print_ln(b, " warnings)");
        }
        break;
    case BIB_ERROR:
        if (b->err_count == 1) {
            bib_print_ln(b, "(There was 1 error message)");
        } else {
            bib_print(b, "(There were ");
            bib_print_int(b, b->err_count);
            bib_print_ln(b, " error messages)");
        }
        break;
    case BIB_FATAL:
        bib_print_ln(b, "(That was a fatal error)");
        break;
    default:
        bib_print(b, "History is bunk");
        bib_print_ln(b, "---this can't happen");
        bib_print_ln(b, "*Please notify the BibTeX maintainer*");
        mark_fatal(b);
        break;
    }
}

int bibtex_run(const char *aux_name, const BibConfig *config, const BibIO *io, BibResult *result) {
    memset(result, 0, sizeof *result);
    Bib *b = xcalloc(1, sizeof *b);
    b->config = config;
    b->io = io;
    b->result = result;
    b->top_aux_given = aux_name;
    /* [17] with bibtex.ch: the capacities are checked before anything is opened */
    int bad = 0;
    if (config->max_print_line <= MIN_PRINT_LINE) {
        bad = 10 * bad + 2;
    }
    if (config->max_print_line >= BUF_SIZE) {
        bad = 10 * bad + 3;
    }
    if (MAX_CITES > config->max_strings) {
        bad = 10 * bad + 8;
    }
    if (bad > 0) {
        char text[64];
        snprintf(text, sizeof text, "%d is a bad bad\n", bad);
        strbuf_append_bytes(&result->terminal, (const uint8_t *)text, strlen(text));
        result->bad_capacities = true;
        free(b);
        return 1;
    }
    if (setjmp(b->close_up_shop) != 0) {
        /* a fatal error during the initialization: nothing was made */
        result->history = b->history;
        free_bib(b);
        free(b);
        return 3;
    }
    initialize(b, config);
    if (!get_the_top_level_aux_file_name(b, aux_name)) {
        free_bib(b);
        free(b);
        result->aux_found = false;
        result->history = BIB_SPOTLESS;
        return 1;
    }
    result->aux_found = true;
    bib_log(b, "This is BibTeX, Version 0.99e (NuTeX)");
    bib_log_newline(b);
    bib_log(b, "Capacity: max_strings=");
    bib_log_int(b, b->max_strings);
    bib_log(b, ", hash_size=");
    bib_log_int(b, b->hash_size);
    bib_log(b, ", hash_prime=");
    bib_log_int(b, b->hash_prime);
    bib_log_newline(b);
    if (setjmp(b->close_up_shop) == 0) {
        read_the_aux_file(b);
        read_and_execute_the_bst_file(b);
    }
    clean_up_and_leave(b);
    result->history = b->history;
    result->err_count = b->err_count;
    result->wanted = b->bib_seen;
    int status = 0;
    if (b->history > 1) {
        status = b->history;
    }
    free_bib(b);
    free(b);
    return status;
}
