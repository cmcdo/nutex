/* Scanning: integers, dimensions, glue, keywords, internal quantities and token lists. */
#include "tex.h"
#include "font.h"
#include "otfont.h"

#include <stdlib.h>
#include <string.h>

#define OTHER_TOKEN(c) TOK_CHAR(CAT_OTHER, (c))
#define LETTER_TOKEN(c) TOK_CHAR(CAT_LETTER, (c))
#define ZERO_TOKEN OTHER_TOKEN('0')
#define POINT_TOKEN OTHER_TOKEN('.')
#define CONTINENTAL_POINT_TOKEN OTHER_TOKEN(',')
#define TWO 131072L

#define SCANNED(v, l) do { s->cur_val = (v); s->cur_val_level = (l); } while (0)

/* ---- TeX's integer arithmetic (rule 8) ---- */

long mult_and_add(TexState *s, long n, long x, long y, long max_answer) {
    if (n < 0) { x = -x; n = -n; }
    if (n == 0) return y;
    if (x <= (max_answer - y) / n && -x <= (max_answer + y) / n) return n * x + y;
    s->arith_error = true;
    return 0;
}

long nx_plus_y(TexState *s, long n, long x, long y) { return mult_and_add(s, n, x, y, 07777777777L); }

long x_over_n(TexState *s, long x, long n, long *remainder) {
    bool negative = false;
    long result;
    if (n == 0) { s->arith_error = true; *remainder = x; return 0; }
    if (n < 0) { x = -x; n = -n; negative = true; }
    if (x >= 0) { result = x / n; *remainder = x % n; }
    else { result = -((-x) / n); *remainder = -((-x) % n); }
    if (negative) *remainder = -*remainder;
    return result;
}

long xn_over_d(long x, long n, long d, long *remainder) {
    bool positive = x >= 0;
    if (!positive) x = -x;
    long t = (x % 0100000) * n;
    long u = (x / 0100000) * n + (t / 0100000);
    long v = (u % d) * 0100000 + (t % 0100000);
    if (u / d >= 0100000) { *remainder = -1; return -1; }       /* caller checks via arith_error wrapper */
    u = 0100000 * (u / d) + (v / d);
    if (positive) { *remainder = v % d; return u; }
    *remainder = -(v % d);
    return -u;
}

long tex_xn_over_d(TexState *s, long x, long n, long d);
static long xn_over_d_s(TexState *s, long x, long n, long d) {
    bool positive = x >= 0;
    long ax = positive ? x : -x;
    long t = (ax % 0100000) * n;
    long u = (ax / 0100000) * n + (t / 0100000);
    long v = (u % d) * 0100000 + (t % 0100000);
    if (u / d >= 0100000) s->arith_error = true;
    else u = 0100000 * (u / d) + (v / d);
    if (positive) { s->remainder = v % d; return u; }
    s->remainder = -(v % d);
    return -u;
}

long tex_xn_over_d(TexState *s, long x, long n, long d) { return xn_over_d_s(s, x, n, d); }

static long round_decimals(const int *digits, int k) {
    long a = 0;
    while (k > 0) { --k; a = (a + digits[k] * TWO) / 10; }
    return (a + 1) / 2;
}

/* ---- glue and font tables ---- */

GlueSpec glue_zero(void) { GlueSpec g = {0, 0, 0, 0, 0, 0}; return g; }
GlueSpec glue_get(TexState *s, long index) { return gluetab_get(s, (uint32_t)index); }
long glue_new(TexState *s, GlueSpec g) { return (long)gluetab_intern(s, g); }

/* TeX's main memory is 5,000,000 words. A token costs one; this approximates running out. */
void tok_memory_check(TexState *s, size_t buffered) {
    size_t total = buffered + s->toktab.tokens - s->toktab.rec_only;
    for (size_t i = 0; i < s->input_length; ++i)
        if (s->input[i].kind == LV_TOKENS) total += level_length(&s->input[i]) - s->input[i].index;
    if (total > 5000000) {
        runaway(s);
        overflow(s, "main memory size", 5000000);
    }
}


/* ---- keywords and small numbers ---- */

/* Does a number, dimension or glue begin with this command? The two commands that make a font from another font have the command
 * code of \\font here but are not among these in pdfTeX: after one of them a number is missing and the command is read again. */
static bool is_internal_cmd(int cmd, long chr) {
    if (cmd == CMD_DEF_FONT && chr != 0) {
        return false;
    }
    switch (cmd) {
    case CMD_CHAR_GIVEN: case CMD_MATH_GIVEN: case CMD_LAST_ITEM: case CMD_TOKS_REGISTER:
    case CMD_ASSIGN_TOKS: case CMD_ASSIGN_INT: case CMD_ASSIGN_DIMEN: case CMD_ASSIGN_GLUE:
    case CMD_ASSIGN_MU_GLUE: case CMD_ASSIGN_FONT_DIMEN: case CMD_ASSIGN_FONT_INT: case CMD_SET_AUX:
    case CMD_SET_PREV_GRAF: case CMD_SET_PAGE_DIMEN: case CMD_SET_PAGE_INT: case CMD_SET_BOX_DIMEN:
    case CMD_SET_SHAPE: case CMD_DEF_CODE: case CMD_DEF_FAMILY: case CMD_SET_FONT: case CMD_DEF_FONT:
    case CMD_REGISTER: case CMD_XETEX_CODE: case CMD_XETEX_MATH_GIVEN:
        return true;
    default:
        return false;
    }
}

static void get_x_nonblank(TexState *s) {
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER);
}

bool scan_keyword(TexState *s, const char *keyword) {
    TokBuf *saved = tb_new(s);
    bool matched = true;
    size_t k = 0, length = strlen(keyword);
    while (k < length) {
        get_x_token(s);
        if (s->cur_cs == NAME_NONE && (s->cur_chr == (unsigned char)keyword[k] ||
                                       s->cur_chr == (unsigned char)keyword[k] - 'a' + 'A')) {
            tokbuf_push(saved, s->cur_tok);
            ++k;
        } else if (s->cur_cmd != CAT_SPACER || saved->length != 0) {
            back_input(s);
            if (saved->length) back_list(s, toklist_from_buf(saved));
            matched = false;
            break;
        }
    }
    tb_free(s, saved);
    return matched;
}

void int_error(TexState *s, long n) {
    print_str(s, " (");
    print_int(s, n);
    print_char(s, ')');
    error_end(s);
}

void scan_optional_equals(TexState *s) {
    get_x_nonblank(s);
    if (s->cur_tok != OTHER_TOKEN('=')) back_input(s);
}

void scan_left_brace(TexState *s) {
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
    if (s->cur_cmd != CAT_LEFT_BRACE) {
        print_err(s, "Missing { inserted");
        back_error_end(s);
        s->cur_tok = TOK_CHAR(CAT_LEFT_BRACE, '{');
        s->cur_cmd = CAT_LEFT_BRACE;
        s->cur_chr = '{';
        ++s->align_state;
    }
}

long scan_char_num(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > max_char_code(s)) {
        print_err(s, "Bad character code");
        int_error(s, v);
        v = 0;
    }
    s->cur_val = v;
    return v;
}

long scan_eight_bit_int(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > 255) { print_err(s, "Bad register code"); int_error(s, v); v = 0; }
    s->cur_val = v;
    return v;
}

long scan_register_num(TexState *s) {
    long max = s->etex_mode ? 32767 : 255;
    long v = scan_int(s);
    if (v < 0 || v > max) { print_err(s, "Bad register code"); int_error(s, v); v = 0; }
    s->cur_val = v;
    return v;
}

long scan_four_bit_int(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > 15) { print_err(s, "Bad number"); int_error(s, v); v = 0; }
    s->cur_val = v;
    return v;
}

long scan_fifteen_bit_int(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > 077777) { print_err(s, "Bad mathchar"); int_error(s, v); v = 0; }
    s->cur_val = v;
    return v;
}

long scan_twenty_seven_bit_int(TexState *s) {
    long v = scan_int(s);
    if (v < 0 || v > 0777777777) { print_err(s, "Bad delimiter code"); int_error(s, v); v = 0; }
    s->cur_val = v;
    return v;
}

void mu_error(TexState *s) {
    tex_error(s, "Incompatible glue units");
}

/* ---- fonts: only \nullfont until M4 ---- */

void scan_font_ident(TexState *s) {
    long f = 0;
    get_x_nonblank(s);
    if (s->cur_cmd == CMD_SET_FONT) f = s->cur_chr;
    else if (s->cur_cmd == CMD_DEF_FONT) f = cur_font(s);          /* \\font, and the two commands that make a font from a font */
    else if (s->cur_cmd == CMD_DEF_FAMILY) {
        long m = s->cur_chr;
        long n = 0;
        if (s->unicode) {
            n = scan_math_fam(s);
        } else {
            n = scan_four_bit_int(s);
        }
        f = (long)cell_get(s, CELL(REGION_FONTSEL, fontsel_family(n, m)));
    } else {
        back_error(s, "Missing font identifier");
        f = 0;
    }
    s->cur_val = f;
}

/* TeX's find_font_dimen: the cell of \\fontdimen n of the next font identifier. Only the font loaded
 * last may grow new parameters. Returns false after reporting that the parameter does not exist. */
bool find_font_dimen(TexState *s, bool writing, Cell *out) {
    (void)writing;
    long n = scan_int(s);
    scan_font_ident(s);
    long f = s->cur_val;
    long count = (long)cell_get(s, FONTPAR_CELL(f, FP_COUNT));
    bool fail = n <= 0;
    if (!fail && n > count) {
        long ptr = (long)cell_get(s, CELL(REGION_PSEUDO, PS_FONT_PTR));
        long last = ptr == 0 ? 0 : (long)cell_get(s, CELL(REGION_FONTSEL, FONTSEL_ORDER + ptr));
        if (f != last) fail = true;
        else if (n > FP_MAXPARAM) {
            /* Parameters past FP_MAXPARAM live in the FONTBIG arena. Only the font loaded last grows, so its
             * span is the top of the arena and extends in place. */
            Cell top_cell = CELL(REGION_PSEUDO, PS_FONTBIG_TOP);
            long top = (long)cell_get(s, top_cell);
            long base = (long)cell_get(s, FONTPAR_CELL(f, FP_BIGBASE));
            if (base == 0) { base = top + 1; cell_set(s, FONTPAR_CELL(f, FP_BIGBASE), base, true); }
            long end = (base - 1) + (n - FP_MAXPARAM);
            if (end >= (long)FONTBIG_MAX) overflow(s, "font memory", 8000000);
            cell_set(s, top_cell, end, true);
            cell_set(s, FONTPAR_CELL(f, FP_COUNT), n, true);
        } else cell_set(s, FONTPAR_CELL(f, FP_COUNT), n, true);
    }
    if (fail) {
        print_err(s, "Font ");
        print_font_id(s, f);
        print_str(s, " has only ");
        print_int(s, count);
        print_str(s, " fontdimen parameters");
        error_end(s);
        return false;
    }
    if (n > FP_MAXPARAM) *out = CELL(REGION_FONTBIG, (uint32_t)((long)cell_get(s, FONTPAR_CELL(f, FP_BIGBASE)) - 1 + (n - FP_MAXPARAM - 1)));
    else *out = FONTPAR_CELL(f, n);
    return true;
}

/* ---- scan_something_internal ---- */

static long last_item_level(int code) {
    switch (code) {
    case LI_LASTKERN: case LI_FONTCHARWD: case LI_FONTCHARHT: case LI_FONTCHARDP: case LI_FONTCHARIC:
    case LI_PARSHAPELENGTH: case LI_PARSHAPEINDENT: case LI_PARSHAPEDIMEN: case LI_DIMEXPR: case LI_GLUESTRETCH: case LI_GLUESHRINK:
    case LI_XETEXGLYPHBOUNDS:
        return DIMEN_VAL;
    case LI_LASTSKIP: case LI_GLUEEXPR: case LI_MUTOGLUE:
        return GLUE_VAL;
    case LI_MUEXPR: case LI_GLUETOMU:
        return MU_VAL;
    default:
        return INT_VAL;
    }
}

/* A cell read as the value of an internal quantity. While the operands of a comparison are scanned, the cell is where the value came
 * from when the read was the piece's first (rec_cmp_read). */
static long internal_cell(TexState *s, Cell cell, CmpSrc *src) {
    if (!s->cmp.on) {
        return (long)cell_get(s, cell);
    }
    uint32_t pos = CMP_NO_READ;
    long value = (long)rec_cmp_read(s, cell, &pos, true);
    if (pos != CMP_NO_READ) {
        src->kind = CMP_SRC_CELL;
        src->cell = cell;
        src->read_pos = pos;
        src->cmd = 0;
    }
    return value;
}

void scan_something_internal(TexState *s, int level, bool negative) {
    long m = s->cur_chr;
    s->internal_glue_fresh = false;
    CmpSrc src;
    memset(&src, 0, sizeof src);
    src.kind = CMP_SRC_NONE;
    switch (s->cur_cmd) {
    case CMD_DEF_CODE: {
        long c = scan_char_num(s);
        long value = (long)cell_get(s, CELL((CellRegion)m, c));
        if (s->unicode && m == REGION_MATHCODE) {
            long code = math_code_load(c, value);
            value = math_code_to_tex(code);
            if (value < 0) {
                print_err(s, "Extended mathchar used as mathchar");
                int_error(s, code);
                value = 0;
            }
        } else if (s->unicode && m == REGION_DELCODE && value >= 0 && (value & XDEL_FLAG) != 0) {
            print_err(s, "Extended delcode used as delcode");
            error_end(s);
            value = 0;
        }
        SCANNED(value, INT_VAL);
        break;
    }
    case CMD_TOKS_REGISTER: case CMD_ASSIGN_TOKS: case CMD_DEF_FAMILY: case CMD_SET_FONT: case CMD_DEF_FONT:
        if (level != TOK_VAL) {
            print_err(s, "Missing number, treated as zero");
            back_error_end(s);
            SCANNED(0, DIMEN_VAL);
        } else if (s->cur_cmd == CMD_TOKS_REGISTER) {
            long n = scan_register_num(s);
            SCANNED((long)cell_get(s, CELL(REGION_TOKSREG, n)), TOK_VAL);
        } else if (s->cur_cmd == CMD_ASSIGN_TOKS) {
            SCANNED((long)cell_get(s, (Cell)m), TOK_VAL);
        } else {
            back_input(s);
            scan_font_ident(s);
            SCANNED(s->cur_val == 0 ? (long)s->frozen_nullfont : (long)font_cs(s, s->cur_val), IDENT_VAL);
        }
        break;
    case CMD_ASSIGN_INT: SCANNED(internal_cell(s, (Cell)m, &src), INT_VAL); break;
    case CMD_ASSIGN_DIMEN: SCANNED(internal_cell(s, (Cell)m, &src), DIMEN_VAL); break;
    case CMD_ASSIGN_GLUE: SCANNED((long)cell_get(s, (Cell)m), GLUE_VAL); break;
    case CMD_ASSIGN_MU_GLUE: SCANNED((long)cell_get(s, (Cell)m), MU_VAL); break;
    case CMD_ASSIGN_FONT_DIMEN: {
        Cell cell;
        if (find_font_dimen(s, false, &cell)) SCANNED((long)cell_get(s, cell), DIMEN_VAL);
        else SCANNED(0, DIMEN_VAL);
        break;
    }
    case CMD_ASSIGN_FONT_INT: {
        scan_font_ident(s);
        long f = s->cur_val;
        if (m >= FIC_FIRST) SCANNED(font_code_get(s, f, (int)m), INT_VAL);       /* \\lpcode and the other per-character tables */
        else SCANNED((long)cell_get(s, FONTPAR_CELL(f, m == 0 ? FP_HYPHEN : FP_SKEW)), INT_VAL);
        break;
    }
    case CMD_SET_AUX:
        if (abs(s->mode) != m) {
            print_err(s, "Improper ");
            print_cmd_chr(s, CMD_SET_AUX, m);
            error_end(s);
            if (level != TOK_VAL) SCANNED(0, DIMEN_VAL); else SCANNED(0, INT_VAL);
        } else if (m == VMODE_ID) SCANNED(get_prev_depth(s), DIMEN_VAL);
        else SCANNED(CURF(s)->space_factor, INT_VAL);
        break;
    case CMD_SET_PREV_GRAF:
        SCANNED(s->mode == 0 ? 0 : get_prev_graf(s), INT_VAL);
        break;
    case CMD_SET_PAGE_INT:
        if (m == 0) SCANNED((long)cell_get(s, CELL(REGION_PSEUDO, PS_DEADCYCLES)), INT_VAL);
        else if (m == 2) SCANNED(INTERACTION(s), INT_VAL);
        else SCANNED((long)cell_get(s, CELL(REGION_PSEUDO, PS_INSERTPENALTIES)), INT_VAL);
        break;
    case CMD_SET_PAGE_DIMEN:
        SCANNED(page_dimen_value(s, m), DIMEN_VAL);
        break;
    case CMD_SET_SHAPE:
        if (m > 0) {
            long i = scan_int(s);
            const TokList *l = toktab_get(s, (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_INTERLINEPENALTIES + (m - 1))));
            if (l->length == 0 || i < 0) SCANNED(0, INT_VAL);
            else {
                if (i > (long)l->tokens[0]) i = (long)l->tokens[0];
                SCANNED(i == 0 ? (long)l->tokens[0] : (long)(int32_t)l->tokens[i], INT_VAL);
            }
        } else {
            const TokList *l = toktab_get(s, (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_PARSHAPE)));
            SCANNED(l->length ? (long)l->tokens[0] : 0, INT_VAL);
        }
        break;
    case CMD_SET_BOX_DIMEN: {
        long n = scan_register_num(s);
        const Node *b = box_fetch(s, n);
        SCANNED(!b ? 0 : m == 0 ? b->width : m == 1 ? b->height : b->depth, DIMEN_VAL);
        break;
    }
    case CMD_CHAR_GIVEN: case CMD_MATH_GIVEN: SCANNED(m, INT_VAL); break;
    case CMD_XETEX_MATH_GIVEN: SCANNED((long)(int32_t)(uint32_t)m, INT_VAL); break;
    case CMD_XETEX_CODE: xetex_scan_code(s, m, level); break;
    case CMD_IGNORE_SPACES: SCANNED(-1, INT_VAL); break;      /* pdfTeX quirk: \the\ignorespaces is -1 */
    case CMD_REGISTER: {
        long n = scan_register_num(s);
        static const CellRegion regions[4] = {REGION_COUNT, REGION_DIMENREG, REGION_SKIP, REGION_MUSKIP};
        if (m == INT_VAL || m == DIMEN_VAL) {
            SCANNED(internal_cell(s, CELL(regions[m], n), &src), (int)m);
        } else {
            SCANNED((long)cell_get(s, CELL(regions[m], n)), (int)m);
        }
        break;
    }
    case CMD_LAST_ITEM:
        s->cur_val_level = (int)last_item_level((int)m);
        scan_last_item(s, (int)m, level);
        if (s->cmp.on && (m == LI_NUMEXPR || m == LI_DIMEXPR)) {
            src = s->cmp.src;                   /* (scan_expr: the source of an expression of one term) */
        }
        break;
    default:
        print_err(s, "You can't use `");
        print_cmd_chr(s, s->cur_cmd, s->cur_chr);
        print_str(s, "' after ");
        print_esc_lit(s, "the");
        error_end(s);
        if (level != TOK_VAL) SCANNED(0, DIMEN_VAL); else SCANNED(0, INT_VAL);
        break;
    }
    bool coerced = false;
    while (s->cur_val_level > level) {
        if (s->cur_val_level == GLUE_VAL) s->cur_val = glue_get(s, s->cur_val).width;
        else if (s->cur_val_level == MU_VAL) mu_error(s);
        --s->cur_val_level;
        coerced = true;
    }
    if (s->cmp.on) {
        if (coerced || negative) {
            src.kind = CMP_SRC_NONE;
        }
        s->cmp.src = src;
    }
    if (negative) {
        if (s->cur_val_level >= GLUE_VAL) {
            GlueSpec g = glue_get(s, s->cur_val);
            g.width = -g.width; g.stretch = -g.stretch; g.shrink = -g.shrink;
            s->cur_val = glue_new(s, g);
        } else s->cur_val = -s->cur_val;
    }
}

/* Everything that \lastpenalty .. \pdfretval can return. */
void scan_last_item(TexState *s, int code, int level) {
    (void)level;
    switch (code) {
    case LI_LASTPENALTY: case LI_LASTKERN: case LI_LASTSKIP: case LI_LASTNODETYPE: {
        const Node *tx = tail_node(s);
        s->cur_val = code == LI_LASTNODETYPE && (!tx || s->mode == 0) ? -1 : 0;
        if (tx && s->mode != 0) {
            if (tx->type != N_CHAR) {
                if (code == LI_LASTPENALTY) { if (tx->type == N_PENALTY) s->cur_val = tx->a; }
                else if (code == LI_LASTKERN) { if (tx->type == N_KERN) s->cur_val = tx->width; }
                else if (code == LI_LASTSKIP) {
                    if (tx->type == N_GLUE) {
                        s->cur_val = tx->b;
                        if (tx->subtype == SUB_MU_GLUE) s->cur_val_level = MU_VAL;
                        if (tx->b == 0 && tx->a == 1) {
                            s->internal_glue_fresh = true;  /* (the node's own zero spec, not zero_glue) */
                        }
                    }
                } else s->cur_val = tx->type <= N_UNSET ? tx->type + 1 : N_UNSET + 2;
            }
        } else if (s->mode == VMODE_ID && !tx) {
            if (code == LI_LASTPENALTY) s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LAST_PENALTY));
            else if (code == LI_LASTKERN) s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LAST_KERN));
            else if (code == LI_LASTSKIP) {
                long g = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LAST_GLUE));
                if (g != 0) s->cur_val = g - 1;
            } else s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LAST_NODE_TYPE));
        }
        break;
    }
    case LI_INPUTLINENO: {
        s->cur_val = current_line(s);
        break;
    }
    case LI_BADNESS: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_BADNESS)); break;
    case LI_ETEXVERSION: s->cur_val = 2; break;
    case LI_XETEXVERSION: s->cur_val = 0; break;
    case LI_XETEXCOUNTGLYPHS: case LI_XETEXFONTTYPE: case LI_XETEXFIRSTFONTCHAR: case LI_XETEXLASTFONTCHAR:
    case LI_XETEXOTCOUNTSCRIPTS: case LI_XETEXOTCOUNTLANGUAGES: case LI_XETEXOTSCRIPTTAG: case LI_XETEXOTCOUNTFEATURES:
    case LI_XETEXOTLANGUAGETAG: case LI_XETEXOTFEATURETAG: case LI_XETEXCHARGLYPH: case LI_XETEXGLYPHINDEX:
    case LI_XETEXGLYPHBOUNDS:
        xetex_last_item(s, code);
        break;
    case LI_CURRENTGROUPLEVEL: s->cur_val = s->group_depth; break;
    case LI_CURRENTGROUPTYPE: s->cur_val = s->cur_group; break;
    case LI_CURRENTIFLEVEL:
        rec_note_cond_read(s, true);     /* (the depth counts the conditionals open where the unit began: record.c, 5.49) */
        s->cur_val = (long)s->cond_length;
        break;
    case LI_CURRENTIFTYPE:
        rec_note_cond_read(s, s->cond_length <= s->unit_cond_base);
        if (s->cond_length == 0) s->cur_val = 0;
        else if (s->cur_if < 32) s->cur_val = s->cur_if + 1;
        else s->cur_val = -(s->cur_if - 31);
        break;
    case LI_CURRENTIFBRANCH:
        rec_note_cond_read(s, s->cond_length <= s->unit_cond_base);
        if (s->cond_length == 0) s->cur_val = 0;
        else if (s->if_limit == OR_CODE || s->if_limit == ELSE_CODE) s->cur_val = 1;
        else if (s->if_limit == FI_CODE) s->cur_val = -1;
        else s->cur_val = 0;
        break;
    case LI_FONTCHARWD: case LI_FONTCHARHT: case LI_FONTCHARDP: case LI_FONTCHARIC: {
        scan_font_ident(s);
        long q = s->cur_val;
        long c = scan_char_num(s);
        const Font *font = font_of(s, q);
        if (font->ot != NULL) {
            /* XeTeX's getnativecharwd and friends: the metrics of the glyph the cmap gives (.notdef for none), the height and depth
             * from its box */
            uint32_t gid = otfont_char_glyph(s, q, (uint32_t)c);
            int32_t wd = 0;
            int32_t ht = 0;
            int32_t dp = 0;
            otfont_glyph_metrics(s, q, gid, true, &wd, &ht, &dp);
            if (code == LI_FONTCHARWD) {
                s->cur_val = wd;
            } else if (code == LI_FONTCHARHT) {
                s->cur_val = ht;
            } else if (code == LI_FONTCHARDP) {
                s->cur_val = dp;
            } else {
                s->cur_val = otfont_char_italic(s, q, gid);
            }
            break;
        }
        const CharInfo *ci = font_info_of(font, (int)c);
        /* e-TeX looks a character between the font's first and last up whether it exists or not: a missing one has the first entry
         * of each table, which is zero, except that pdfTeX's \letterspacefont adds the letterspacing to every entry of the width
         * table, the first one included (microtype tells missing characters by this width) */
        s->cur_val = 0;
        if (ci == NULL) {
            break;
        }
        if (code == LI_FONTCHARWD) {
            if (ci->exists) {
                s->cur_val = ci->wd;
            } else {
                s->cur_val = font->ls_extra;
            }
        } else if (code == LI_FONTCHARHT) {
            s->cur_val = ci->ht;
        } else if (code == LI_FONTCHARDP) {
            s->cur_val = ci->dp;
        } else {
            s->cur_val = ci->ic;
        }
        break;
    }
    case LI_PARSHAPELENGTH: case LI_PARSHAPEINDENT: case LI_PARSHAPEDIMEN: {
        long q = code - LI_PARSHAPELENGTH;
        long i = scan_int(s);
        const TokList *l = toktab_get(s, (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_PARSHAPE)));
        if (l->length == 0 || i <= 0) s->cur_val = 0;
        else {
            if (q == 2) { q = i % 2; i = (i + q) / 2; }
            if (i > (long)l->tokens[0]) i = (long)l->tokens[0];
            s->cur_val = (int32_t)l->tokens[2 * i - q];
        }
        break;
    }
    case LI_NUMEXPR: case LI_DIMEXPR: case LI_GLUEEXPR: case LI_MUEXPR:
        scan_expr(s, code);
        break;
    case LI_GLUESTRETCHORDER: case LI_GLUESHRINKORDER: {
        scan_normal_glue(s);
        GlueSpec g = glue_get(s, s->cur_val);
        s->cur_val = code == LI_GLUESTRETCHORDER ? g.stretch_order : g.shrink_order;
        break;
    }
    case LI_GLUESTRETCH: case LI_GLUESHRINK: {
        scan_normal_glue(s);
        GlueSpec g = glue_get(s, s->cur_val);
        s->cur_val = code == LI_GLUESTRETCH ? g.stretch : g.shrink;
        break;
    }
    case LI_MUTOGLUE:
        scan_mu_glue(s);
        s->internal_glue_fresh = s->glue_fresh;     /* (e-TeX hands on the spec it scanned) */
        break;
    case LI_GLUETOMU:
        scan_normal_glue(s);
        s->internal_glue_fresh = s->glue_fresh;
        break;
    case LI_PDFTEXVERSION: s->cur_val = 140; break;
    case LI_PDFSHELLESCAPE:
        /* pdfTeX's shellenabledp: 1 with --shell-escape (unrestricted), 0 without (shell.c) */
        if (s->shell_escape) {
            s->cur_val = 1;
        } else {
            s->cur_val = 0;
        }
        break;
    case LI_PDFLASTOBJ: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LASTOBJ)); break;
    case LI_PDFLASTXFORM: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LASTXFORM)); break;
    case LI_PDFLASTXIMAGE: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LASTXIMAGE)); break;
    case LI_PDFLASTXIMAGEPAGES: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LASTXIMAGEPAGES)); break;
    case LI_PDFLASTANNOT: s->cur_val = pdf_last_annot(s); break;
    case LI_PDFLASTXPOS: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LASTXPOS)); break;
    case LI_PDFLASTYPOS: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LASTYPOS)); break;
    case LI_PDFLASTLINK: s->cur_val = pdf_last_link(s); break;
    case LI_PDFLASTXIMAGECOLORDEPTH: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_LASTXIMAGECOLORDEPTH)); break;
    case LI_PDFRETVAL: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_RETVAL)); break;
    case LI_PDFRANDOMSEED: s->cur_val = (long)cell_get(s, CELL(REGION_PSEUDO, PS_RANDOM_SEED)); break;
    case LI_PDFELAPSEDTIME: {
        /* deterministic (roadmap 4.6): the clock advances by one scaled second's 65536th per reading, from the last \pdfresettimer */
        long ticks = (long)cell_get(s, CELL(REGION_PSEUDO, PS_CLOCK_TICKS));
        cell_set(s, CELL(REGION_PSEUDO, PS_CLOCK_TICKS), ticks + 1, true);
        s->cur_val = ticks - (long)cell_get(s, CELL(REGION_PSEUDO, PS_CLOCK_BASE));
        break;
    }
    default: s->cur_val = 0; break;
    }
    if (!(code == LI_LASTSKIP && s->cur_val_level == MU_VAL)) s->cur_val_level = (int)last_item_level(code);   /* \lastskip after \mskip is mu glue */
}

void scan_normal_glue(TexState *s) { scan_glue(s, GLUE_VAL); }
void scan_mu_glue(TexState *s) { scan_glue(s, MU_VAL); }

/* ---- integers ---- */

long scan_int(TexState *s) {
    s->radix = 0;
    bool negative = false, ok_so_far = true;
    long value = 0;
    CmpSrc src;                                 /* while a comparison's operands are scanned: where the number came from */
    memset(&src, 0, sizeof src);
    src.kind = CMP_SRC_NONE;
    do {
        get_x_nonblank(s);
        if (s->cur_tok == OTHER_TOKEN('-')) { negative = !negative; s->cur_tok = OTHER_TOKEN('+'); }
    } while (s->cur_tok == OTHER_TOKEN('+'));

    if (s->cur_tok == OTHER_TOKEN('`')) {
        get_token(s);
        if (!TOK_IS_CS(s->cur_tok)) {
            value = s->cur_chr;
            if (s->cur_cmd == CAT_RIGHT_BRACE) ++s->align_state;
            else if (s->cur_cmd == CAT_LEFT_BRACE) --s->align_state;
        } else {
            NameId id = TOK_CS_ID(s->cur_tok);
            value = name_active_char(&s->names, id);
            if (value < 0) {
                value = name_single_char(&s->names, id);
            }
            if (value < 0) {
                value = max_char_code(s) + 1;
            }
        }
        if (value > max_char_code(s)) {
            print_err(s, "Improper alphabetic constant");
            value = '0';
            back_error_end(s);
        } else {
            get_x_token(s);                         /* one optional space */
            if (s->cur_cmd != CAT_SPACER) back_input(s);
        }
    } else if (is_internal_cmd(s->cur_cmd, s->cur_chr)) {
        scan_something_internal(s, INT_VAL, false);
        value = s->cur_val;
        if (s->cmp.on) {
            src = s->cmp.src;
        }
    } else {
        CmpDigits digits;
        memset(&digits, 0, sizeof digits);
        int radix = 10;
        long m = 214748364;
        if (s->cur_tok == OTHER_TOKEN('\'')) { radix = 8; m = 0x10000000; get_x_token(s); }
        else if (s->cur_tok == OTHER_TOKEN('"')) { radix = 16; m = 0x8000000; get_x_token(s); }
        s->radix = radix;
        bool vacuous = true;
        value = 0;
        for (;;) {
            int d;
            Token t = s->cur_tok;
            if (t >= ZERO_TOKEN && t <= ZERO_TOKEN + 9 && t < ZERO_TOKEN + (Token)radix) d = (int)(t - ZERO_TOKEN);
            else if (radix == 16 && t >= LETTER_TOKEN('A') && t <= LETTER_TOKEN('A') + 5) d = (int)(t - LETTER_TOKEN('A')) + 10;
            else if (radix == 16 && t >= OTHER_TOKEN('A') && t <= OTHER_TOKEN('A') + 5) d = (int)(t - OTHER_TOKEN('A')) + 10;
            else break;
            vacuous = false;
            if (s->cmp.on && radix == 10) {
                rec_cmp_digit(s, &digits);
            }
            if (value >= m && (value > m || d > 7 || radix != 10)) {
                if (ok_so_far) {
                    tex_error(s, "Number too big");
                    value = INFINITY_INT;
                    ok_so_far = false;
                }
            } else value = value * radix + d;
            get_x_token(s);
        }
        if (vacuous) {
            if (s->cur_cmd == CMD_UNIMPLEMENTED) tex_unsupported(s, "primitive \\%s (met where a number was expected)", prim_name(CMD_UNIMPLEMENTED, s->cur_chr));
            print_err(s, "Missing number, treated as zero");
            back_error_end(s);
        } else if (s->cur_cmd != CAT_SPACER) back_input(s);
        if (s->cmp.on && radix == 10 && ok_so_far && !vacuous) {
            src = rec_cmp_digits_src(s, &digits);
        }
    }
    if (s->cmp.on) {
        if (negative) {
            src.kind = CMP_SRC_NONE;
        }
        s->cmp.src = src;
    }
    s->cur_val = negative ? -value : value;
    return s->cur_val;
}

/* ---- dimensions ---- */

void prepare_mag(TexState *s) {
    long mag_set = (long)cell_get(s, CELL(REGION_PSEUDO, PS_MAG_SET));
    long mag = (long)cell_get(s, CELL(REGION_INT, INT_MAG));
    if (mag_set > 0 && mag != mag_set) {
        print_err(s, "Incompatible magnification (");
        print_int(s, mag);
        print_str(s, ");");
        print_nl(s, " the previous value will be retained");
        print_str(s, " (");
        print_int(s, mag_set);
        print_char(s, ')');
        error_end(s);      /* int_error in TeX */
        cell_set(s, CELL(REGION_INT, INT_MAG), mag_set, true);
        mag = mag_set;
    }
    if (mag <= 0 || mag > 32768) {
        print_err(s, "Illegal magnification has been changed to 1000");
        int_error(s, mag);
        cell_set(s, CELL(REGION_INT, INT_MAG), 1000, true);
        mag = 1000;
    }
    cell_set(s, CELL(REGION_PSEUDO, PS_MAG_SET), mag, true);
}

void scan_normal_dimen(TexState *s) { scan_dimen(s, false, false, false); }

void scan_dimen(TexState *s, bool mu, bool inf, bool shortcut) {
    long f = 0;
    s->arith_error = false;
    s->cur_order = 0;
    bool negative = false;
    bool goto_attach_sign = false;
    CmpSrc src;                                 /* while a comparison's operands are scanned: a dimension read as it is */
    memset(&src, 0, sizeof src);
    src.kind = CMP_SRC_NONE;
    if (!shortcut) {
        do {
            get_x_nonblank(s);
            if (s->cur_tok == OTHER_TOKEN('-')) { negative = !negative; s->cur_tok = OTHER_TOKEN('+'); }
        } while (s->cur_tok == OTHER_TOKEN('+'));
        if (is_internal_cmd(s->cur_cmd, s->cur_chr)) {
            if (mu) {
                scan_something_internal(s, MU_VAL, false);
                if (s->cur_val_level >= GLUE_VAL) s->cur_val = glue_get(s, s->cur_val).width;
                if (s->cur_val_level == MU_VAL) goto_attach_sign = true;
                else if (s->cur_val_level != INT_VAL) { mu_error(s); goto_attach_sign = true; }   /* pdfTeX: no unit follows */
            } else {
                scan_something_internal(s, DIMEN_VAL, false);
                if (s->cur_val_level == DIMEN_VAL) {
                    goto_attach_sign = true;
                    if (s->cmp.on) {
                        src = s->cmp.src;
                    }
                }
            }
        } else {
            back_input(s);
            if (s->cur_tok == CONTINENTAL_POINT_TOKEN) s->cur_tok = POINT_TOKEN;
            if (s->cur_tok != POINT_TOKEN) scan_int(s);
            else { s->radix = 10; s->cur_val = 0; }
            if (s->cur_tok == CONTINENTAL_POINT_TOKEN) s->cur_tok = POINT_TOKEN;
            if (s->radix == 10 && s->cur_tok == POINT_TOKEN) {
                int digits[17], k = 0;
                get_token(s);                       /* the point token is being re-scanned */
                for (;;) {
                    get_x_token(s);
                    if (s->cur_tok > ZERO_TOKEN + 9 || s->cur_tok < ZERO_TOKEN) break;
                    if (k < 17) digits[k++] = (int)(s->cur_tok - ZERO_TOKEN);
                }
                f = round_decimals(digits, k);
                if (s->cur_cmd != CAT_SPACER) back_input(s);
            }
        }
    }
    if (!goto_attach_sign) {
        if (s->cur_val < 0) { negative = !negative; s->cur_val = -s->cur_val; }
        /* Scan units and set cur_val to x*(cur_val+f/2^16). */
        bool attach_fraction = false, done = false;
        if (inf && scan_keyword(s, "fil")) {
            s->cur_order = 1;
            while (scan_keyword(s, "l")) {
                if (s->cur_order == 3) {
                    print_err(s, "Illegal unit of measure (");
                    print_str(s, "replaced by filll)");
                    error_end(s);
                } else ++s->cur_order;
            }
            attach_fraction = true;
        }
        if (!attach_fraction) {
            long save_cur_val = s->cur_val;
            get_x_nonblank(s);
            long v = 0;
            bool found = false;
            if (!is_internal_cmd(s->cur_cmd, s->cur_chr)) back_input(s);
            else {
                if (mu) {
                    scan_something_internal(s, MU_VAL, false);
                    if (s->cur_val_level >= GLUE_VAL) s->cur_val = glue_get(s, s->cur_val).width;
                    if (s->cur_val_level != MU_VAL) mu_error(s);
                } else scan_something_internal(s, DIMEN_VAL, false);
                v = s->cur_val;
                found = true;
            }
            if (!found && !mu) {
                long font = (long)cell_get(s, CELL(REGION_FONTSEL, FONTSEL_CURRENT));
                if (scan_keyword(s, "em")) { v = (long)cell_get(s, FONTPAR_CELL(font, 6)); found = true; }
                else if (scan_keyword(s, "ex")) { v = (long)cell_get(s, FONTPAR_CELL(font, 5)); found = true; }
                else if (scan_keyword(s, "px")) { v = (long)cell_get(s, CELL(REGION_DIMEN, DIMEN_PDFPXDIMEN)); found = true; }
                if (found) {
                    get_x_token(s);
                    if (s->cur_cmd != CAT_SPACER) back_input(s);
                }
            }
            if (found) {
                s->cur_val = nx_plus_y(s, save_cur_val, v, xn_over_d_s(s, v, f, 0200000));
                goto_attach_sign = true;
            } else {
                s->cur_val = save_cur_val;
            }
        }
        if (!goto_attach_sign && !attach_fraction) {
            if (mu) {
                if (!scan_keyword(s, "mu")) {
                    print_err(s, "Illegal unit of measure (");
                    print_str(s, "mu inserted)");
                    error_end(s);
                }
                attach_fraction = true;
            }
        }
        if (!goto_attach_sign && !attach_fraction) {
            if (scan_keyword(s, "true")) {
                prepare_mag(s);
                long mag = (long)cell_get(s, CELL(REGION_INT, INT_MAG));
                if (mag != 1000) {
                    s->cur_val = xn_over_d_s(s, s->cur_val, 1000, mag);
                    f = (1000 * f + 0200000 * s->remainder) / mag;
                    s->cur_val += f / 0200000;
                    f = f % 0200000;
                }
            }
            if (scan_keyword(s, "pt")) attach_fraction = true;
            else {
                long num = 0, denom = 0;
                if (scan_keyword(s, "in")) { num = 7227; denom = 100; }
                else if (scan_keyword(s, "pc")) { num = 12; denom = 1; }
                else if (scan_keyword(s, "cm")) { num = 7227; denom = 254; }
                else if (scan_keyword(s, "mm")) { num = 7227; denom = 2540; }
                else if (scan_keyword(s, "bp")) { num = 7227; denom = 7200; }
                else if (scan_keyword(s, "dd")) { num = 1238; denom = 1157; }
                else if (scan_keyword(s, "cc")) { num = 14856; denom = 1157; }
                else if (scan_keyword(s, "nd")) { num = 685; denom = 642; }
                else if (scan_keyword(s, "nc")) { num = 1370; denom = 107; }
                else if (scan_keyword(s, "sp")) done = true;
                else {
                    print_err(s, "Illegal unit of measure (");
                    print_str(s, "pt inserted)");
                    error_end(s);
                }
                if (num) {
                    s->cur_val = xn_over_d_s(s, s->cur_val, num, denom);
                    f = (num * f + 0200000 * s->remainder) / denom;
                    s->cur_val += f / 0200000;
                    f = f % 0200000;
                }
                if (!done) attach_fraction = true;
            }
        }
        if (!goto_attach_sign) {
            if (attach_fraction) {
                if (s->cur_val >= 040000) s->arith_error = true;
                else s->cur_val = s->cur_val * UNITY + f;
            }
            get_x_token(s);                          /* an optional space */
            if (s->cur_cmd != CAT_SPACER) back_input(s);
        }
    }
    if (s->arith_error || labs(s->cur_val) >= 010000000000L) {
        print_err(s, "Dimension too large");
        error_end(s);
        s->cur_val = MAX_DIMEN;
        s->arith_error = false;
        src.kind = CMP_SRC_NONE;
    }
    if (s->cmp.on) {
        if (negative) {
            src.kind = CMP_SRC_NONE;
        }
        s->cmp.src = src;
    }
    if (negative) s->cur_val = -s->cur_val;
}

/* ---- glue ---- */

void scan_glue(TexState *s, int level) {
    bool mu = level == MU_VAL, negative = false;
    do {
        get_x_nonblank(s);
        if (s->cur_tok == OTHER_TOKEN('-')) { negative = !negative; s->cur_tok = OTHER_TOKEN('+'); }
    } while (s->cur_tok == OTHER_TOKEN('+'));
    if (is_internal_cmd(s->cur_cmd, s->cur_chr)) {
        scan_something_internal(s, level, negative);
        if (s->cur_val_level >= GLUE_VAL) {
            if (s->cur_val_level != level) mu_error(s);
            s->glue_fresh = negative || s->internal_glue_fresh;    /* a negated copy is a new spec; a plain copy shares the old one */
            return;
        }
        if (s->cur_val_level == INT_VAL) scan_dimen(s, mu, false, true);
        else if (level == MU_VAL) mu_error(s);
    } else {
        back_input(s);
        scan_dimen(s, mu, false, false);
        if (negative) s->cur_val = -s->cur_val;
    }
    GlueSpec g = glue_zero();
    g.width = (int32_t)s->cur_val;
    if (scan_keyword(s, "plus")) {
        scan_dimen(s, mu, true, false);
        g.stretch = (int32_t)s->cur_val;
        g.stretch_order = (uint8_t)s->cur_order;
    }
    if (scan_keyword(s, "minus")) {
        scan_dimen(s, mu, true, false);
        g.shrink = (int32_t)s->cur_val;
        g.shrink_order = (uint8_t)s->cur_order;
    }
    s->cur_val = glue_new(s, g);
    s->glue_fresh = true;
}

/* ---- token lists ---- */

static bool tok_is_left_brace(Token t) { return !TOK_IS_CS(t) && TOK_CAT(t) == CAT_LEFT_BRACE; }
static bool tok_is_brace(Token t) { return !TOK_IS_CS(t) && (TOK_CAT(t) == CAT_LEFT_BRACE || TOK_CAT(t) == CAT_RIGHT_BRACE); }

/* Scans a balanced text. For a macro definition, first the parameter part. The result is the
 * token list (reference held by the caller). */
TokList *scan_toks(TexState *s, bool macro_def, bool xpand) {
    int saved_status = s->scanner_status;
    NameId saved_warning = s->warning_index;
    const TokBuf *saved_runaway = s->runaway_buffer;
    TokBuf *buf = tb_new(s);
    s->scanner_status = macro_def ? SCAN_DEFINING : SCAN_ABSORBING;
    s->warning_index = s->cur_cs;
    s->runaway_buffer = buf;
    Token hash_brace = 0, t = ZERO_TOKEN;
    bool found = false;
    /* whether the list holds a line mark (5.27): only \the's tokens can bring one, what the mouth gives never does */
    uint8_t marks = MARKS_NONE;
    if (macro_def) {
        bool done = false;
        for (;;) {
            s->append_fetch = true;
            get_token(s);
            s->append_fetch = false;
            if (tok_is_brace(s->cur_tok)) break;
            /* (a control sequence \let to a parameter character is one here and in the body: TeX tests cur_cmd, 474 and 479) */
            if (s->cur_cmd == CAT_MAC_PARAM) {
                Token m = TOK_SPECIAL(SPEC_MATCH, s->cur_chr);
                s->append_fetch = true;
                get_token(s);
                s->append_fetch = false;
                if (tok_is_left_brace(s->cur_tok)) {
                    hash_brace = s->cur_tok;
                    tok_push(s, buf, s->cur_tok);
                    tok_push(s, buf, TOK_SPECIAL(SPEC_END_MATCH, 0));
                    done = true;
                    break;
                }
                if (t == ZERO_TOKEN + 9) {
                    print_err(s, "You already have nine parameters");
                    error_end(s);
                    continue;
                }
                ++t;
                if (s->cur_tok != t) {
                    print_err(s, "Parameters must be numbered consecutively");
                    back_error_end(s);
                }
                s->cur_tok = m;
            }
            tok_push(s, buf, s->cur_tok);
        }
        if (!done) {
            tok_push(s, buf, TOK_SPECIAL(SPEC_END_MATCH, 0));
            if (s->cur_cmd == CAT_RIGHT_BRACE) {
                print_err(s, "Missing { inserted");
                ++s->align_state;
                error_end(s);
                found = true;
            }
        }
    } else scan_left_brace(s);

    if (!found) {
        long unbalance = 1;
        int take_flags = 0;
        if (macro_def) {
            take_flags |= TAKE_NO_MAC_PARAM;
        }
        if (xpand) {
            take_flags |= TAKE_NO_EXPANDABLE;
        }
        for (;;) {
            /* the tokens that the rest of this loop would only append */
            mouth_take_plain(s, buf, &unbalance, TAKE_NO_TOKEN, TAKE_NO_TOKEN, take_flags);
            if (xpand) {
                for (;;) {
                    get_next(s);
                    if (s->cur_cmd >= CMD_CALL) {
                        const TokList *body = toktab_get(s, (uint32_t)s->cur_chr);
                        if (body->length && body->tokens[0] == TOK_SPECIAL(SPEC_PROTECTED, 0)) {
                            s->cur_cmd = CMD_RELAX;
                            s->cur_chr = NO_EXPAND_FLAG;
                        }
                    }
                    if (!is_expandable(s->cur_cmd)) break;
                    if (s->cur_cmd != CMD_THE) {
                        if (s->cur_cmd >= CMD_CALL) macro_call(s); else expand(s);
                    } else {
                        TokList *q = the_toks_in_text(s);
                        if (q->marks != MARKS_NONE && toklist_has_marks(q)) {
                            marks = MARKS_SOME;
                        }
                        for (uint32_t i = 0; i < q->length; ++i) tok_push(s, buf, q->tokens[i]);
                        toklist_release(q);
                    }
                }
                x_token(s);
            } else {
                s->append_fetch = true;
                get_token(s);
                s->append_fetch = false;
            }
            if (TOK_IS_ORIGINAL(s->cur_tok)) {
                tok_push(s, buf, TOK_CS(s->frozen_primitive));
                s->cur_tok = TOK_CS(TOK_ORIGINAL_ID(s->cur_tok));
                back_input(s);
                continue;
            }
            if (tok_is_brace(s->cur_tok)) {
                if (s->cur_cmd < CAT_RIGHT_BRACE) ++unbalance;
                else if (--unbalance == 0) break;
            } else if (s->cur_cmd == CAT_MAC_PARAM && macro_def) {
                Token saved = s->cur_tok;
                if (xpand) get_x_token(s); else get_token(s);
                if (s->cur_cmd != CAT_MAC_PARAM) {
                    if (s->cur_tok <= ZERO_TOKEN || s->cur_tok > t) {
                        print_err(s, "Illegal parameter number in definition of ");
                        print_cs_plain(s, s->warning_index);
                        back_error_end(s);
                        s->cur_tok = saved;
                    } else s->cur_tok = TOK_SPECIAL(SPEC_OUT_PARAM, s->cur_chr - '0');
                }
            }
            tok_push(s, buf, s->cur_tok);
        }
    }
    s->scanner_status = saved_status;
    s->warning_index = saved_warning;
    s->runaway_buffer = saved_runaway;
    if (hash_brace) tok_push(s, buf, hash_brace);
    TokList *list = toklist_from_buf(buf);
    list->marks = marks;
    tb_free(s, buf);
    return list;
}

/* e-TeX's scan_general_text: {balanced text} with no expansion. */
void scan_general_text(TexState *s, TokBuf *out) {
    int saved_status = s->scanner_status;
    NameId saved_warning = s->warning_index;
    const TokBuf *saved_runaway = s->runaway_buffer;
    s->scanner_status = SCAN_ABSORBING;
    s->warning_index = s->cur_cs;
    s->runaway_buffer = out;
    scan_left_brace(s);
    long unbalance = 1;
    for (;;) {
        mouth_take_plain(s, out, &unbalance, TAKE_NO_TOKEN, TAKE_NO_TOKEN, TAKE_NO_MEMORY_CHECK);
        get_token(s);
        if (tok_is_brace(s->cur_tok)) {
            if (s->cur_cmd < CAT_RIGHT_BRACE) ++unbalance;
            else if (--unbalance == 0) break;
        }
        tokbuf_push(out, s->cur_tok);
    }
    s->scanner_status = saved_status;
    s->warning_index = saved_warning;
    s->runaway_buffer = saved_runaway;
}
