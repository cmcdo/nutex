/* pdfTeX's font expansion and character protrusion (roadmap 5.19): the per-font code tables and the commands that set
 * them, \pdffontexpand, \pdfnoligatures, the margin kern nodes, and the arithmetic the line breaker and hpack share. */
#include "tex.h"
#include "font.h"
#include "pdfout.h"
#include "native.h"
#include "otfont.h"

#include <string.h>

/* ---- the code tables: \lpcode \rpcode \efcode \knbscode \stbscode \shbscode \knbccode \knaccode \tagcode ---- */

static int code_kind(int fic) {
    switch (fic) {
    case FIC_LP: return FC_LP;
    case FIC_RP: return FC_RP;
    case FIC_KNBS: return FC_KNBS;
    case FIC_STBS: return FC_STBS;
    case FIC_SHBS: return FC_SHBS;
    case FIC_KNBC: return FC_KNBC;
    case FIC_KNAC: return FC_KNAC;
    default: return -1;
    }
}

/* ---- XeTeX's \lpcode and \rpcode (a Unicode document) ----
 *
 * XeTeX keeps the protrusion codes in one map from (font, code) to value, global and never restored by a group, with no clamping:
 * the code is a character for a TFM font and a glyph number for a native font (set_cp_code and get_cp_code). A TFM font's codes are
 * its FONTCODE cells, as in pdfTeX. A native font's are a block of the CPCODE region, its left codes and then its right codes, one
 * per glyph of the font, handed out at its first assignment of a value other than 0 (FX_CP_BASE, PS_CPCODE_TOP). A code the cells
 * cannot hold (a character above 255 of a TFM font, a glyph number the native font does not have) can only ever be read back: setting
 * it to 0 does nothing, as reading it gives 0 either way, and setting it to anything else is an error that names it. */

/* XeTeX's scan_glyph_number: a glyph of native font f by its name (/name), by a character it maps (u<character>) or by number. */
static long scan_glyph_number(TexState *s, long f) {
    if (scan_keyword(s, "/")) {
        StrBuf *name = sb_new(s);
        scan_file_name(s, name);
        long gid = (long)otfont_glyph_by_name(s, f, (const char *)name->data, name->length);
        sb_free(s, name);
        return gid;
    }
    if (scan_keyword(s, "u")) {
        long c = scan_char_num(s);
        return (long)otfont_char_glyph(s, f, (uint32_t)c);
    }
    return scan_int(s);
}

/* The cell of the code of glyph `gid` of native font f on `side` (0 left, 1 right). False when there is none: a glyph the font does
 * not have, or a font without a block yet when `allocate` is false. */
static bool cp_cell(TexState *s, long f, int side, long gid, bool allocate, Cell *out) {
    long count = (long)otfont_glyph_count(s, f);
    if (gid < 0 || gid >= count) {
        return false;
    }
    Cell base_cell = FONTEXP_CELL(f, FX_CP_BASE);
    long base = (long)cell_get(s, base_cell);
    if (base == 0) {
        if (!allocate) {
            return false;
        }
        Cell top_cell = CELL(REGION_PSEUDO, PS_CPCODE_TOP);
        long top = (long)cell_get(s, top_cell);
        long end = top + 2 * count;
        if (end > (long)CPCODE_MAX) {
            overflow(s, "protrusion codes", (long)CPCODE_MAX);
        }
        cell_set(s, top_cell, end, true);
        base = top + 1;
        cell_set(s, base_cell, base, true);
    }
    long index = base - 1 + (long)side * count + gid;
    if (index < 0 || index >= (long)CPCODE_MAX) {
        return false;           /* (a damaged session's base: no code) */
    }
    *out = CELL(REGION_CPCODE, (uint32_t)index);
    return true;
}

/* XeTeX's get_cp_code for a native font */
static long native_cp_code(TexState *s, long f, int side, long gid) {
    Cell cell;
    if (!cp_cell(s, f, side, gid, false, &cell)) {
        return 0;
    }
    return (long)cell_get(s, cell);
}

static int cp_side(int fic) {
    if (fic == FIC_LP) {
        return 0;
    }
    return 1;
}

static long unicode_code_get(TexState *s, long f, int fic) {
    if (font_is_native(s, f)) {
        long gid = scan_glyph_number(s, f);
        return native_cp_code(s, f, cp_side(fic), gid);
    }
    long c = scan_char_num(s);
    if (c > 255) {
        return 0;
    }
    return (long)cell_get(s, FONTCODE_CELL(f, code_kind(fic), c));
}

static void unicode_code_set(TexState *s, long f, int fic) {
    if (font_is_native(s, f)) {
        long gid = scan_glyph_number(s, f);
        scan_optional_equals(s);
        long v = scan_int(s);
        Cell cell;
        if (cp_cell(s, f, cp_side(fic), gid, v != 0, &cell)) {
            cell_set(s, cell, v, true);
            return;
        }
        if (v != 0) {
            tex_unsupported(s, "\\lpcode or \\rpcode of glyph %ld, which the native font does not have", gid);
        }
        return;
    }
    long c = scan_char_num(s);
    scan_optional_equals(s);
    long v = scan_int(s);
    if (c <= 255) {
        cell_set(s, FONTCODE_CELL(f, code_kind(fic), c), v, true);
        return;
    }
    if (v != 0) {
        tex_unsupported(s, "\\lpcode or \\rpcode of character %ld of a TFM font", c);
    }
}

/* XeTeX's char_pw for a native word (its first glyph on the left, its last on the right: get_native_word_cp) or a native glyph:
 * the code of the glyph in thousandths of the font's quad. `gid` < 0: a word without glyphs, which does not protrude. */
static int32_t native_protrusion(TexState *s, long f, long gid, int side) {
    if (gid < 0) {
        return 0;
    }
    long code = native_cp_code(s, f, side, gid);
    return round_mul_div((int32_t)cell_get(s, FONTPAR_CELL(f, 6)), code, 1000);
}

/* \lpcode<font><char>: scans the character and returns the value. */
long font_code_get(TexState *s, long f, int fic) {
    if (s->unicode) {
        return unicode_code_get(s, f, fic);
    }
    long c = scan_char_num(s);
    if (fic == FIC_EF) return (long)cell_get(s, FONTEF_CELL(f, c));
    if (fic == FIC_TAG) {
        const CharInfo *ci = font_info_of(font_of(s, f), (int)c);
        if (!ci || !ci->exists) return -1;                     /* a character the font does not have */
        if (font_tag_cleared(s, f, (int)c)) return 0;
        return ci->tag;
    }
    return (long)cell_get(s, FONTCODE_CELL(f, code_kind(fic), c));
}

static long clamp(long v, long lo, long hi) { return v < lo ? lo : v > hi ? hi : v; }

/* \lpcode<font><char>=<number>: pdfTeX clamps the protrusion and kerning codes to -1000..1000 and \efcode to 0..1000;
 * \tagcode only acts for -1, which takes the ligature/kern program of the character away. */
void font_code_set(TexState *s, long f, int fic) {
    if (s->unicode) {
        unicode_code_set(s, f, fic);
        return;
    }
    long c = scan_char_num(s);
    scan_optional_equals(s);
    long v = scan_int(s);
    if (fic == FIC_EF) cell_set(s, FONTEF_CELL(f, c), clamp(v, 0, 1000), true);
    else if (fic == FIC_TAG) {
        if (v == -1) {
            cell_set(s, FONTCODE_CELL(f, FC_TAGCLR, c), 1, true);
            if (cell_get(s, FONTEXP_CELL(f, FX_NOLIG)) == 0) cell_set(s, FONTEXP_CELL(f, FX_NOLIG), 2, true);
        }
    } else cell_set(s, FONTCODE_CELL(f, code_kind(fic), c), clamp(v, -1000, 1000), true);
}

/* ---- \pdfnoligatures and \pdffontexpand ---- */

void pdf_no_ligatures(TexState *s) {
    scan_font_ident(s);
    long f = s->cur_val;
    cell_set(s, FONTEXP_CELL(f, FX_NOLIG), 1, true);
}

void pdf_font_expand(TexState *s) {
    scan_font_ident(s);
    long font = s->cur_val;
    if (font == 0) {
        pdf_fatal_error(s, "font expansion", "invalid font identifier");
    }
    scan_optional_equals(s);
    long stretch = clamp(scan_int(s), 0, 1000);
    long shrink = clamp(scan_int(s), 0, 500);
    long step = clamp(scan_int(s), 0, 100);
    if (step == 0) {
        pdf_fatal_error(s, "font expansion", "invalid step");
    }
    stretch -= stretch % step;
    shrink -= shrink % step;
    if (stretch == 0 && shrink == 0) {
        pdf_fatal_error(s, "font expansion", "invalid limit(s)");
    }
    bool automatic = scan_keyword(s, "autoexpand");
    if (automatic) {
        get_x_token(s);
        if (s->cur_cmd != CAT_SPACER) {
            back_input(s);
        }
    }
    if (cell_get(s, FONTEXP_CELL(font, FX_STEP)) != 0) {
        const int fields[] = {FX_STEP, FX_STRETCH, FX_SHRINK, FX_AUTO};
        const long requested[] = {step, stretch, shrink, automatic};
        const char *const errors[] = {
            "font has been expanded with different expansion step",
            "font has been expanded with different stretch limit",
            "font has been expanded with different shrink limit",
            "font has been expanded with different auto expansion value"
        };
        for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
            if ((long)cell_get(s, FONTEXP_CELL(font, fields[i])) != requested[i]) {
                pdf_fatal_error(s, "font expansion", errors[i]);
            }
        }
        return;
    }
    if (!automatic) {
        tex_unsupported(s, "pdffontexpand without autoexpand");
    }
    /* pdfTeX warns when the font has been put on a page (its pdf_font_type is set then: a font of its own, not a virtual one; a
     * font of its own is the font that pdf_font_first_use marks) */
    if (font_root(s, font) == font && cell_get(s, FONTEXP_CELL(font, FX_PDF_USED)) != 0) {
        /* (pdf_warning(..., true, true); pdf_warn would print the name of the warning as a control sequence) */
        print_ln(s);
        print_str(s, "pdfTeX warning (font expansion): font should be expanded before its first use");
        print_ln(s);
        history_at_least(s, HISTORY_WARNING);
    }
    cell_set(s, FONTEXP_CELL(font, FX_STEP), step, true);
    cell_set(s, FONTEXP_CELL(font, FX_STRETCH), stretch, true);
    cell_set(s, FONTEXP_CELL(font, FX_SHRINK), shrink, true);
    cell_set(s, FONTEXP_CELL(font, FX_AUTO), automatic, true);
    /* pdfTeX makes the fonts at the limits now, so the font claims them (font_expansion_claim) */
    if (stretch != 0) {
        font_expansion_claim(s, font, (int)stretch);
    }
    if (shrink != 0) {
        font_expansion_claim(s, font, (int)-shrink);
    }
}

/* ---- character protrusion ---- */

/* Positive d and per-mille n bound the intermediate to int64_t. Positive
 * products round nearest; a negative code truncates toward zero. The sign
 * of x is applied separately (see protrusion-round.tex). */
int32_t round_mul_div(int32_t x, long n, long d) {
    int64_t magnitude = x;
    if (x < 0) {
        magnitude = -magnitude;
    }
    int64_t product = magnitude * n;
    int64_t rounded = product / d;
    if (product % d >= (d + 1) / 2) {
        ++rounded;
    }
    if (x < 0) {
        rounded = -rounded;
    }
    return (int32_t)rounded;
}

/* The protrusion of a character or ligature node at the margin: its \lpcode or \rpcode in thousandths of the quad (fontdimen 6)
 * of the font, as a positive width when the character hangs into the margin. */
int32_t char_protrusion(TexState *s, const Node *c, int side) {
    if (native_is_glyph(c)) {
        return native_protrusion(s, c->font, (long)c->chr, side);
    }
    if (native_is_word(c)) {
        return native_protrusion(s, c->font, native_edge_glyph(s, c, side), side);
    }
    long f = font_base(s, c->font);
    long code = (long)cell_get(s, FONTCODE_CELL(f, side == 0 ? FC_LP : FC_RP, c->chr));
    if (code == 0) return 0;
    return round_mul_div((int32_t)cell_get(s, FONTPAR_CELL(f, 6)), code, 1000);
}

Node *new_margin_kern_node(TexState *s, int32_t w, const Node *c, int side) {
    Node *k = node_new(&s->nodes, N_KERN);
    k->subtype = SUB_MARGIN;
    k->width = w;
    k->a = side;
    k->font = c->font;
    k->chr = c->chr;
    return k;
}

/* What a node is to the search for the character at a margin (pdfTeX's and XeTeX's cp_skipable). The engines differ in two
 * places: pdfTeX passes over every whatsit (its images and forms are rules here) and over its automatic kerns (none here), while
 * XeTeX passes over no whatsit, and takes a native word or glyph as the character. */
int pc_class(const TexState *s, const Node *p) {
    switch (p->type) {
    case N_CHAR:
    case N_LIGATURE:
        return PC_CHAR;
    case N_HLIST:
        if (p->list && p->list->count != 0) {
            return PC_BOX;
        }
        if (p->width == 0 && p->height == 0 && p->depth == 0) {
            return PC_SKIP;
        }
        return PC_STOP;
    case N_WHATSIT:
        if (!s->unicode) {
            return PC_SKIP;
        }
        if (native_has_width(p)) {
            return PC_CHAR;
        }
        return PC_STOP;
    case N_INS:
    case N_MARK:
    case N_ADJUST:
    case N_PENALTY:
        return PC_SKIP;
    case N_DISC:
        if (!p->list && !p->list2 && p->subtype == 0) {
            return PC_SKIP;
        }
        return PC_STOP;
    case N_KERN:
        if (p->width == 0 || p->subtype == SUB_NORMAL) {
            return PC_SKIP;
        }
        return PC_STOP;
    case N_MATH:
        if (p->width == 0) {
            return PC_SKIP;
        }
        return PC_STOP;
    case N_GLUE:
        if (p->b == 0 && p->a == 0) {
            return PC_SKIP;
        }
        return PC_STOP;
    case N_VLIST:
    case N_RULE:
    case N_UNSET:
        return PC_STOP;
    default:
        return PC_STOP;
    }
}

/* One directional traversal serves both edges. A box which contains only
 * transparent nodes is itself transparent; an obstruction inside it is not. */
static const Node *edge_in_array(const TexState *s, Node *const *items, size_t count, bool right, bool *through) {
    *through = false;
    for (size_t scanned = 0; scanned < count; ++scanned) {
        size_t index = scanned;
        if (right) {
            index = count - 1 - scanned;
        }
        const Node *node = items[index];
        int category = pc_class(s, node);
        if (category == PC_CHAR) {
            return node;
        }
        if (category == PC_STOP) {
            return NULL;
        }
        if (category == PC_BOX) {
            bool transparent;
            const Node *found = edge_in_array(s, node->list->items, node->list->count, right, &transparent);
            if (!transparent) {
                return found;
            }
        }
    }
    *through = true;
    return NULL;
}

const Node *pc_search_left(const TexState *s, Node *const *a, size_t n, bool *through) {
    return edge_in_array(s, a, n, false, through);
}

const Node *pc_search_right(const TexState *s, Node *const *a, size_t n, bool *through) {
    return edge_in_array(s, a, n, true, through);
}


/* ---- font expansion ---- */

static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }

/* An empty paragraph has not yet contributed an expanded font. */
void expand_ctx_init(ExpCtx *x) {
    x->step = -1;
    x->max_stretch = -1;
    x->max_shrink = -1;
}

void expand_check_font(TexState *s, ExpCtx *x, long f) {
    f = font_base(s, f);
    long step = (long)cell_get(s, FONTEXP_CELL(f, FX_STEP));
    if (step == 0) {
        return;
    }
    long stretch = (long)cell_get(s, FONTEXP_CELL(f, FX_STRETCH));
    long shrink = (long)cell_get(s, FONTEXP_CELL(f, FX_SHRINK));
    if (x->step < 0) {
        x->step = step;
    } else if (x->step != step) {
        pdf_fatal_error(s, "font expansion", "using fonts with different step of expansion in one paragraph is not allowed");
    }
    if (stretch > 0) {
        if (x->max_stretch < 0) {
            x->max_stretch = stretch;
        } else if (x->max_stretch != stretch) {
            pdf_fatal_error(s, "font expansion", "using fonts with different limit of expansion in one paragraph is not allowed");
        }
    }
    if (shrink > 0) {
        if (x->max_shrink < 0) {
            x->max_shrink = shrink;
        } else if (x->max_shrink != shrink) {
            pdf_fatal_error(s, "font expansion", "using fonts with different limit of expansion in one paragraph is not allowed");
        }
    }
}

/* width * limit / 1000 * efcode / 1000, each step rounded: what a character can stretch. */
static int32_t char_amount(int32_t wd, long ef, long lim) {
    return round_mul_div(round_mul_div(wd, lim, 1000), ef, 1000);
}
/* ... and shrink: a half of the first step goes down (in magnitude), of the second up. */
static int32_t char_amount_shrink(int32_t wd, long ef, long lim) {
    int64_t mag = ((int64_t)(wd < 0 ? -(int64_t)wd : wd) * lim * 2 + 999) / 2000;
    return round_mul_div((int32_t)(wd < 0 ? -mag : mag), ef, 1000);
}

/* How far a character can stretch (shrink): its width times the limit of the font times its \efcode. */
int32_t char_expand_stretch(TexState *s, long f, int c) {
    f = font_base(s, f);
    long step = (long)cell_get(s, FONTEXP_CELL(f, FX_STEP));
    if (step == 0) return 0;
    long ef = (long)cell_get(s, FONTEF_CELL(f, c));
    const CharInfo *ci = font_info_of(font_of(s, f), c);
    if (ef == 0 || !ci) return 0;
    return char_amount(ci->wd, ef, (long)cell_get(s, FONTEXP_CELL(f, FX_STRETCH)));
}

int32_t char_expand_shrink(TexState *s, long f, int c) {
    f = font_base(s, f);
    long step = (long)cell_get(s, FONTEXP_CELL(f, FX_STEP));
    if (step == 0) return 0;
    long ef = (long)cell_get(s, FONTEF_CELL(f, c));
    const CharInfo *ci = font_info_of(font_of(s, f), c);
    if (ef == 0 || !ci) return 0;
    return char_amount_shrink(ci->wd, ef, (long)cell_get(s, FONTEXP_CELL(f, FX_SHRINK)));
}

/* The width of a font kern (subtype normal) between left and right once hpack has put the characters of the line into their
 * expanded fonts (pdfTeX's hpack with subst_ex_font): where the left character kept its font and the right one was of that font,
 * a kern that could stretch (shrink, for a line that shrinks) at all, kern_stretch or kern_shrink, takes the font's kern for the
 * pair (the ligature's character for a ligature), 0 when the pair has none. So a math italic correction or a kern made for the
 * characters a ligature stands for becomes that kern; every other kern keeps its width. */
int32_t kern_for_pair(TexState *s, const Node *left, const Node *right, int32_t width, bool stretching) {
    long f = left->font;
    if (font_base(s, f) != f) {
        return width;                                   /* (the left character is in an expanded font: font(l) <> font(r)) */
    }
    if (font_base(s, right->font) != f) {
        return width;
    }
    int32_t amount = 0;
    if (stretching) {
        amount = kern_expand_stretch(s, left, right, width);
    } else {
        amount = kern_expand_shrink(s, left, right, width);
    }
    if (amount == 0) {
        return width;
    }
    int32_t now = 0;
    font_pair_kern(font_of(s, f), left->chr, right->chr, &now);
    return now;
}

/* The kern between left and right in font f's instance at `ratio`: the font's kern for the pair (the ligature's character for a
 * ligature) scaled as auto_expand_font scales it, 0 when the pair has none. */
static int32_t expanded_pair_kern(TexState *s, long f, const Node *left, const Node *right, long ratio) {
    int32_t pair = 0;
    if (!font_pair_kern(font_of(s, f), left->chr, right->chr, &pair)) {
        return 0;
    }
    return round_mul_div(pair, 1000 + ratio, 1000);
}

/* pdfTeX's kern_stretch and kern_shrink: a kern of subtype normal between two characters of one font that can expand stretches
 * by the difference between the font's kern for the pair at the limit of expansion (0 when the pair has none, as for a math
 * italic correction) and the kern's width, times the \efcode of the left character. Characters of two fonts give nothing. */
int32_t kern_expand_stretch(TexState *s, const Node *left, const Node *right, int32_t width) {
    long f = font_base(s, left->font);
    if (font_base(s, right->font) != f) {
        return 0;
    }
    if ((long)cell_get(s, FONTEXP_CELL(f, FX_STEP)) == 0) {
        return 0;
    }
    long limit = (long)cell_get(s, FONTEXP_CELL(f, FX_STRETCH));
    if (limit == 0) {
        return 0;
    }
    int32_t at_limit = expanded_pair_kern(s, f, left, right, limit);
    long ef = (long)cell_get(s, FONTEF_CELL(f, left->chr));
    return round_mul_div(sub32(at_limit, width), ef, 1000);
}

int32_t kern_expand_shrink(TexState *s, const Node *left, const Node *right, int32_t width) {
    long f = font_base(s, left->font);
    if (font_base(s, right->font) != f) {
        return 0;
    }
    if ((long)cell_get(s, FONTEXP_CELL(f, FX_STEP)) == 0) {
        return 0;
    }
    long limit = (long)cell_get(s, FONTEXP_CELL(f, FX_SHRINK));
    if (limit == 0) {
        return 0;
    }
    int32_t at_limit = expanded_pair_kern(s, f, left, right, -limit);
    long ef = (long)cell_get(s, FONTEF_CELL(f, left->chr));
    return round_mul_div(sub32(width, at_limit), ef, 1000);
}

/* The kern the ligature/kern program of font F gives the pair (c1, c2): false when the pair has none (or a ligature, which is not a kern). */
bool font_pair_kern(const Font *F, int c1, int c2, int32_t *kern) {
    *kern = 0;
    const CharInfo *ci = font_info_of(F, c1);
    if (ci == NULL || ci->tag != LIG_TAG) {
        return false;
    }
    int k = ci->rem;
    const LigKern *q = &F->lk[k];
    if (q->skip > 128) {
        k = 256 * q->op + q->rem;
        q = &F->lk[k];
    }
    for (;;) {
        if (q->next == c2 && q->skip <= 128) {
            if (q->op >= 128) {
                *kern = F->kerns[256 * (q->op - 128) + q->rem];
                return true;
            }
            return false;
        }
        if (q->skip >= 128) {
            return false;
        }
        k += q->skip + 1;
        q = &F->lk[k];
    }
}

/* The share (thousandths, signed, at most 1000 in magnitude) of what the fonts of a line can stretch (x > 0) or shrink (x < 0) at
 * their limits that x is: pdfTeX's divide_scaled(x, total, 3). */
long expansion_fraction(const ExpCtx *c, int32_t x, int32_t fs, int32_t fh) {
    if (c->step <= 0) return 0;
    if (x > 0) {
        if (fs <= 0 || c->max_stretch <= 0) return 0;
        long r = (long)(((int64_t)x * 2000 + fs) / (2 * (int64_t)fs));
        return r > 1000 ? 1000 : r;
    }
    if (fh <= 0 || c->max_shrink <= 0) return 0;
    long r = (long)((-(int64_t)x * 2000 + fh) / (2 * (int64_t)fh));
    return -(r > 1000 ? 1000 : r);
}

/* ---- text for \pdffontsize, \leftmarginkern and \rightmarginkern ---- */

static void scaled_text(StrBuf *out, long value) {
    char buf[40];
    int n = 0;
    if (value < 0) { buf[n++] = '-'; value = -value; }
    n += snprintf(buf + n, sizeof buf - (size_t)n, "%ld.", value / 65536);
    value = 10 * (value % 65536) + 5;
    long delta = 10;
    do {
        if (delta > 65536) value = value + 32768 - 50000;
        buf[n++] = (char)('0' + value / 65536);
        value = 10 * (value % 65536);
        delta *= 10;
    } while (value > delta);
    buf[n++] = 'p'; buf[n++] = 't';
    for (int i = 0; i < n; ++i) strbuf_append(out, (uint8_t)buf[i]);
}

void pdf_conv_fontsize(TexState *s, StrBuf *out) {
    scan_font_ident(s);
    long f = s->cur_val;
    if (f == 0) pdf_fatal_error(s, "font", "invalid font identifier");
    scaled_text(out, font_of(s, f)->size);
}

/* \leftmarginkern<box>: the width of the margin kern a line has at its left edge (its first node), 0 when it has none;
 * \rightmarginkern: the one before the \rightskip glue that ends it. */
void pdf_conv_marginkern(TexState *s, StrBuf *out, bool left) {
    long n = scan_register_num(s);
    const Node *b = box_fetch(s, n);
    if (!b || b->type != N_HLIST) pdf_fatal_error(s, "marginkern", "a non-empty hbox expected");
    const NodeList *l = b->list;
    long w = 0;
    if (!l || l->count == 0) { strbuf_append_text(out, "0pt"); return; }
    if (left) {
        uint32_t k = 0;
        if (l->items[0]->type == N_GLUE && l->items[0]->subtype == GLUE_LEFTSKIP + 1 && l->count > 1) k = 1;
        const Node *p = l->items[k];
        if (p->type == N_KERN && p->subtype == SUB_MARGIN && p->a == 0) w = p->width;
    } else {
        long k = (long)l->count - 1;
        const Node *e = l->items[k];
        if (e->type == N_GLUE && e->subtype == GLUE_RIGHTSKIP + 1 && k > 0) {
            e = l->items[--k];
            /* the last line of a paragraph: a \parfillskip that is zero in all three parts is passed over, any other hides the kern */
            while (e->type == N_GLUE && k > 0) {
                GlueSpec g = glue_get(s, e->b);
                if (g.width != 0 || g.stretch != 0 || g.shrink != 0) break;
                e = l->items[--k];
            }
        } else if (e->type != N_KERN) e = NULL;
        if (e && e->type == N_KERN && e->subtype == SUB_MARGIN && e->a == 1) w = e->width;
    }
    if (w == 0) strbuf_append_text(out, "0pt"); else scaled_text(out, w);       /* (pdfTeX writes plain 0pt when the line has no margin kern) */
}
