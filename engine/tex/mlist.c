/* Math lists to horizontal lists: TeX's mlist_to_hlist and its subroutines (tex.web parts 35 and 36, Appendix G of
 * The TeXbook), with e-TeX's \middle. A math list is a NodeList of nodes and noads (node.h); the conversion consumes
 * it and returns the horizontal list as a NodeVec. Noads are changed in place, which is safe because an mlist is built
 * for one conversion and never shared. The global variables of tex.web (cur_style, cur_size, cur_mu, mlist_penalties)
 * are the fields of an MC that is passed down; a recursive call gets a copy, which is what tex.web's save and restore
 * of cur_style amounts to. */
#include "tex.h"
#include "font.h"
#include "native.h"

#include <stdlib.h>
#include <string.h>

static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }
static int32_t mul32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a * (uint32_t)b); }
static int32_t half(int32_t x) { return (x & 1) ? (int32_t)((x + 1) / 2) : x / 2; }
static int32_t iabs(int32_t x) { return x < 0 ? (int32_t)(0u - (uint32_t)x) : x; }

enum { DISPLAY_STYLE = 0, TEXT_STYLE = 2, SCRIPT_STYLE = 4, SCRIPT_SCRIPT_STYLE = 6, CRAMPED = 1 };
enum { TEXT_SIZE = 0, SCRIPT_SIZE = 16, SCRIPT_SCRIPT_SIZE = 32 };
#define CRAMPED_STYLE(c) (2 * ((c) / 2) + CRAMPED)
#define SUB_STYLE(c) (2 * ((c) / 4) + SCRIPT_STYLE + CRAMPED)
#define SUP_STYLE(c) (2 * ((c) / 4) + SCRIPT_STYLE + ((c) % 2))
#define NUM_STYLE(c) ((c) + 2 - 2 * ((c) / 6))
#define DENOM_STYLE(c) (2 * ((c) / 2) + CRAMPED + 2 - 2 * ((c) / 6))
#define INF_PENALTY 10000
#define LIMITS_DEFAULT_ LIMITS_DEFAULT

/* XeTeX's cur_f: the font of the math character that fetch looked at last. XeTeX keeps it in a global that the layout of a fraction or
 * of scripts consults (is_new_mathfont(cur_f)) without fetching first, so that what a formula does can depend on what was fetched
 * before it, in it or in an earlier formula. One conversion keeps it here: `known` once read from its cell (PS_MATH_CUR_F, what the
 * formula before left) or set by a fetch, `fetched` once a fetch has set it, so that the cell takes it at the end. */
typedef struct { long cur_f; bool known, fetched; } MathRun;

typedef struct { TexState *s; int style, size; long mu; bool penalties; MathCols *cols; MathRun *run; } MC;   /* cols: the outer list's only (5.91) */
typedef struct { long f; int c; const CharInfo *i; bool native; } Cur;   /* native: f is a native font (i is NULL) */

static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }
static long dimen_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_DIMEN, which)); }
/* the font of family fam (0..255) at size `size` (TEXT_SIZE, SCRIPT_SIZE or SCRIPT_SCRIPT_SIZE) */
static long fam_fnt(TexState *s, int fam, int size) { return (long)cell_get(s, CELL(REGION_FONTSEL, fontsel_family(fam, size))); }
static int32_t fparam(TexState *s, long f, int k) { return (int32_t)cell_get(s, FONTPAR_CELL(f, k)); }

/* XeTeX's is_ot_font (a native font) and is_new_mathfont (a native font with an OpenType MATH table, as unicode-math loads) */
static bool ot_font(TexState *s, long f) { return font_of(s, f)->ot != NULL; }
static bool new_math_font(TexState *s, long f) {
    if (font_of(s, f)->ot == NULL) {
        return false;
    }
    return otfont_has_math(s, f);
}

/* XeTeX's cur_f (MathRun) */
static long math_cur_f(MC *c) {
    MathRun *r = c->run;
    if (!r->known) {
        r->cur_f = (long)cell_get(c->s, CELL(REGION_PSEUDO, PS_MATH_CUR_F));
        r->known = true;
    }
    return r->cur_f;
}
static void set_cur_font(MC *c, long f) {
    c->run->cur_f = f;
    c->run->known = true;
    c->run->fetched = true;
}
/* is_new_mathfont(cur_f); a pdfTeX document has no native fonts and never reads the cell */
static bool cur_new_math(MC *c) {
    if (!c->s->unicode) {
        return false;
    }
    return new_math_font(c->s, math_cur_f(c));
}

/* XeTeX's get_native_mathsy_param and get_native_mathex_param: the \fontdimen parameters of families 2 and 3 for a font with a MATH
 * table, from the table's constants (XeTeXOTMath.cpp's TeX_sym_to_OT_map and TeX_ext_to_OT_map); 0 for those the maps leave out */
static int32_t native_mathsy_param(TexState *s, long f, int n) {
    switch (n) {
    case 5: return otfont_math_constant(s, f, OTM_ACCENT_BASE_HEIGHT);
    case 6: return font_of(s, f)->size;
    case 8: return otfont_math_constant(s, f, OTM_FRACTION_NUMERATOR_DISPLAY_STYLE_SHIFT_UP);
    case 9: return otfont_math_constant(s, f, OTM_FRACTION_NUMERATOR_SHIFT_UP);
    case 10: return otfont_math_constant(s, f, OTM_STACK_TOP_SHIFT_UP);
    case 11: return otfont_math_constant(s, f, OTM_FRACTION_DENOMINATOR_DISPLAY_STYLE_SHIFT_DOWN);
    case 12: return otfont_math_constant(s, f, OTM_FRACTION_DENOMINATOR_SHIFT_DOWN);
    case 13: return otfont_math_constant(s, f, OTM_SUPERSCRIPT_SHIFT_UP);
    case 14: return otfont_math_constant(s, f, OTM_SUPERSCRIPT_SHIFT_UP);
    case 15: return otfont_math_constant(s, f, OTM_SUPERSCRIPT_SHIFT_UP_CRAMPED);
    case 16: return otfont_math_constant(s, f, OTM_SUBSCRIPT_SHIFT_DOWN);
    case 17: return otfont_math_constant(s, f, OTM_SUBSCRIPT_SHIFT_DOWN);
    case 18: return otfont_math_constant(s, f, OTM_SUPERSCRIPT_BASELINE_DROP_MAX);
    case 19: return otfont_math_constant(s, f, OTM_SUBSCRIPT_BASELINE_DROP_MIN);
    case 20: return otfont_math_constant(s, f, OTM_DELIMITED_SUB_FORMULA_MIN_HEIGHT);
    case 21: {
        /* XeTeX: 1.5 em (std::min<int> truncates the product), at most delim1 */
        int32_t delim2 = (int32_t)(1.5 * (double)font_of(s, f)->size);
        int32_t delim1 = native_mathsy_param(s, f, 20);
        if (delim1 < delim2) {
            delim2 = delim1;
        }
        return delim2;
    }
    case 22: return otfont_math_constant(s, f, OTM_AXIS_HEIGHT);
    }
    return 0;
}

static int32_t native_mathex_param(TexState *s, long f, int n) {
    switch (n) {
    case 5: return otfont_math_constant(s, f, OTM_ACCENT_BASE_HEIGHT);
    case 6: return font_of(s, f)->size;
    case 8: return otfont_math_constant(s, f, OTM_FRACTION_RULE_THICKNESS);
    case 9: return otfont_math_constant(s, f, OTM_UPPER_LIMIT_GAP_MIN);
    case 10: return otfont_math_constant(s, f, OTM_LOWER_LIMIT_GAP_MIN);
    case 11: return otfont_math_constant(s, f, OTM_UPPER_LIMIT_BASELINE_RISE_MIN);
    case 12: return otfont_math_constant(s, f, OTM_LOWER_LIMIT_BASELINE_DROP_MIN);
    case 13: return otfont_math_constant(s, f, OTM_STACK_GAP_MIN);
    }
    return 0;
}

/* \fontdimen k of the symbol font (family 2) at a size, or of the extension font (family 3) at the current size; for a font with a
 * MATH table, what its constants give */
static int32_t mathsy_at(const MC *c, int k, int size) {
    long f = fam_fnt(c->s, 2, size);
    if (new_math_font(c->s, f)) {
        return native_mathsy_param(c->s, f, k);
    }
    return fparam(c->s, f, k);
}
static int32_t mathsy(const MC *c, int k) { return mathsy_at(c, k, c->size); }
static int32_t mathex(const MC *c, int k) {
    long f = fam_fnt(c->s, 3, c->size);
    if (new_math_font(c->s, f)) {
        return native_mathex_param(c->s, f, k);
    }
    return fparam(c->s, f, k);
}
#define MATH_X_HEIGHT(c) mathsy(c, 5)
#define MATH_QUAD(c) mathsy(c, 6)
#define NUM1(c) mathsy(c, 8)
#define NUM2(c) mathsy(c, 9)
#define NUM3(c) mathsy(c, 10)
#define DENOM1(c) mathsy(c, 11)
#define DENOM2(c) mathsy(c, 12)
#define SUP1(c) mathsy(c, 13)
#define SUP2(c) mathsy(c, 14)
#define SUP3(c) mathsy(c, 15)
#define SUB1(c) mathsy(c, 16)
#define SUB2(c) mathsy(c, 17)
#define DELIM1(c) mathsy(c, 20)
#define DELIM2(c) mathsy(c, 21)
#define AXIS_HEIGHT(c) mathsy(c, 22)
#define DEFAULT_RULE_THICKNESS(c) mathex(c, 8)
#define BIG_OP_SPACING(c, k) mathex(c, 8 + (k))

static void set_size_and_mu(MC *c) {
    TexState *s = c->s;
    if (c->style < SCRIPT_STYLE) c->size = TEXT_SIZE;
    else c->size = 16 * ((c->style - TEXT_STYLE) / 2);
    long rem;
    c->mu = x_over_n(s, MATH_QUAD(c), 18, &rem);
    s->remainder = rem;
}

/* ---- native fonts ---- */

/* XeTeX's glyph node of glyph gid of native font f, measured by set_native_glyph_metrics(p, 1): the glyph's own height and depth */
static Node *native_math_glyph_node(TexState *s, long f, uint32_t gid) {
    Node *p = node_new(&s->nodes, N_WHATSIT);
    p->subtype = WS_NATIVE_GLYPH;
    p->font = (uint16_t)f;
    p->chr = gid;
    int32_t width = 0;
    int32_t height = 0;
    int32_t depth = 0;
    otfont_glyph_metrics(s, f, gid, true, &width, &height, &depth);
    p->width = width;
    p->height = height;
    p->depth = depth;
    return p;
}

/* XeTeX's get_native_glyph(new_native_character(f, c), 0): the first glyph of the character's shaping (through the font's mapping
 * and features), 0 when it has none. new_native_character reports a character the font lacks (\tracinglostchars). */
static uint32_t native_math_char_glyph(TexState *s, long f, int c) {
    Node *z = native_character(s, f, (uint32_t)c);
    long first = native_edge_glyph(s, z, 0);
    node_release(z);
    if (first < 0) {
        return 0;
    }
    return (uint32_t)first;
}

/* a math character of a native font: its glyph node */
static Node *native_math_char(TexState *s, long f, int c) {
    uint32_t gid = native_math_char_glyph(s, f, c);
    return native_math_glyph_node(s, f, gid);
}

/* ---- nodes ---- */

/* A node we may change: the node itself when only we hold it, else a copy. */
static Node *own(Node *n) {
    if (n->refs == 1) { n->hashed = false; return n; }
    Node *c = node_clone(n);
    node_release(n);
    return c;
}

static Node *new_null_box(TexState *s) { return node_new(&s->nodes, N_HLIST); }

static Node *fraction_rule(TexState *s, int32_t t) {
    Node *p = node_new(&s->nodes, N_RULE);
    p->height = t;
    p->depth = 0;
    p->width = (int32_t)NULL_FLAG;
    return p;
}

static Node *hpack_vec(TexState *s, NodeVec *v, long w, int m) {
    Node *b = hpack(s, v, w, m, NULL);
    nv_free(v);
    return b;
}

static Node *vpack_vec(TexState *s, NodeVec *v, long h, int m) {
    Node *b = vpackage(s, v, h, m, MAX_DIMEN);
    nv_free(v);
    return b;
}

static Node *overbar(TexState *s, Node *b, int32_t k, int32_t t) {
    NodeVec v = {0};
    nv_push(&v, new_kern_node(s, t, SUB_NORMAL));
    nv_push(&v, fraction_rule(s, t));
    nv_push(&v, new_kern_node(s, k, SUB_NORMAL));
    nv_push(&v, b);
    return vpack_vec(s, &v, 0, ADDITIONAL);
}

static int32_t char_height_depth(const CharInfo *i) { return add32(i->ht, i->dp); }

/* a box holding the character c of font f, as wide as the character with its italic correction */
static Node *char_box(TexState *s, long f, int c) {
    const CharInfo *q = font_info_of(font_of(s, f), c);
    Node *b = new_null_box(s);
    b->width = add32(q->wd, q->ic);
    b->height = q->ht;
    b->depth = q->dp;
    Node *p = char_node(s, f, c);
    b->list = nodelist_from_nodes(&p, 1);
    return b;
}

/* stack_into_box: the character goes in front of the box's list */
static void stack_into_box(TexState *s, NodeVec *items, Node *b, long f, int c) {
    Node *p = char_box(s, f, c);
    nv_push(items, p);
    b->height = p->height;
}

static int32_t height_plus_depth(TexState *s, long f, int c) {
    const CharInfo *q = font_info_of(font_of(s, f), c);
    return add32(q->ht, q->dp);
}

/* ---- delimiters ---- */

/* XeTeX's build_opentype_assembly: a box at least `size` long (high, or wide with horiz) out of the parts of a glyph assembly, with
 * as many copies of each extender as that takes and glue that stretches the overlaps between the parts. XeTeX stacks the glyphs of a
 * vertical assembly into a vlist from the bottom up and gives the box the width of the widest glyph above the last glue (its
 * stack_glue_into_box takes the "width" of a glue node, which is the node's null leader pointer); an hlist's height and depth are
 * those of its glyphs but the first. */
#define XETEX_NULL_POINTER (-0xFFFFFFF)
static Node *build_assembly(TexState *s, long f, const OtMathPart *a, unsigned count, int32_t size, bool horiz) {
    int32_t min_o = otfont_min_connector_overlap(s, f);
    /* how many copies of each extender: the fewest that reach the size */
    long n = -1;
    bool no_extenders = true;
    int32_t last_max = 0;
    for (;;) {
        n += 1;
        int32_t s_max = 0;
        int32_t prev_o = 0;
        for (unsigned i = 0; i < count; ++i) {
            long copies = 1;
            if (a[i].extender) {
                no_extenders = false;
                copies = n;
            }
            for (long j = 1; j <= copies; ++j) {
                int32_t o = a[i].start_connector;
                if (min_o < o) {
                    o = min_o;
                }
                if (prev_o < o) {
                    o = prev_o;
                }
                s_max = add32(sub32(s_max, o), a[i].full_advance);
                prev_o = a[i].end_connector;
            }
        }
        if (s_max >= size || no_extenders) {
            break;
        }
        if (n > 0 && s_max <= last_max) {
            /* XeTeX would add extenders for ever */
            tex_unsupported(s, "a glyph assembly of the font %s whose extenders do not make it longer", font_of(s, f)->name);
        }
        if (n >= 100000) {
            tex_unsupported(s, "a glyph assembly of the font %s with more than 100000 copies of an extender", font_of(s, f)->name);
        }
        last_max = s_max;
    }
    Node *b = new_null_box(s);
    if (horiz) {
        b->type = N_HLIST;
    } else {
        b->type = N_VLIST;
    }
    NodeVec items = {0};
    int32_t width = 0;
    int32_t height = 0;
    int32_t depth = 0;
    int32_t nat = 0;
    int32_t str = 0;
    int32_t prev_o = 0;
    for (unsigned i = 0; i < count; ++i) {
        long copies = 1;
        if (a[i].extender) {
            copies = n;
        }
        for (long j = 1; j <= copies; ++j) {
            int32_t o = a[i].start_connector;
            if (prev_o < o) {
                o = prev_o;
            }
            int32_t oo = o;
            if (min_o < o) {
                o = min_o;
            }
            if (oo > 0) {
                /* stack_glue_into_box(b, -oo, -o) */
                GlueSpec g = {0};
                g.width = (int32_t)(0u - (uint32_t)oo);
                g.stretch = sub32(oo, o);
                long spec = glue_new(s, g);
                nv_push(&items, new_glue_node(s, spec, SUB_NORMAL));
                nat = add32(nat, g.width);
                str = add32(str, g.stretch);
                if (!horiz) {
                    width = XETEX_NULL_POINTER;
                }
            }
            /* stack_glyph_into_box */
            Node *p = native_math_glyph_node(s, f, a[i].glyph);
            if (horiz) {
                if (items.count > 0) {
                    if (height < p->height) {
                        height = p->height;
                    }
                    if (depth < p->depth) {
                        depth = p->depth;
                    }
                }
                nat = add32(nat, p->width);
            } else {
                if (width < p->width) {
                    width = p->width;
                }
                nat = add32(nat, add32(p->height, p->depth));
            }
            nv_push(&items, p);
            prev_o = a[i].end_connector;
        }
    }
    if (!horiz) {
        /* a vlist is stacked from the bottom up: its list reads from the last part to the first */
        for (size_t i = 0, j = items.count; i + 1 < j; ++i, --j) {
            Node *x = items.items[i];
            items.items[i] = items.items[j - 1];
            items.items[j - 1] = x;
        }
    }
    b->list = nv_freeze(&items);
    nv_free(&items);
    /* the glue stretches the connections as far as they may go towards the size */
    int32_t length = nat;
    if (size > nat && str > 0) {
        int32_t o = sub32(size, nat);
        if (o > str) {
            o = str;
        }
        b->glue_order = 0;
        b->glue_sign = GLUE_STRETCHING;
        b->glue_set = (double)o / (double)str;
        length = add32(nat, (int32_t)tex_round((double)str * b->glue_set));
    }
    if (horiz) {
        b->width = length;
        b->height = height;
        b->depth = depth;
    } else {
        b->width = width;
        b->height = length;
        b->depth = 0;
    }
    return b;
}

static Node *var_delimiter(MC *c, const Delim *d, int size, int32_t v) {
    TexState *s = c->s;
    long f = 0;
    int ch = 0;
    int32_t w = 0;
    bool large_attempt = false;
    int fam = d->sfam;
    int x = (int)(d->schr % 0x10000);           /* XeTeX's small_char: the character without its plane */
    const CharInfo *q = NULL;
    OtMathPart *parts = NULL;
    unsigned nparts = 0;
    for (;;) {
        if (fam != 0 || x != 0) {
            int z = size + 16;
            do {
                z -= 16;
                long g = fam_fnt(s, fam, z);
                if (g != 0 && ot_font(s, g)) {
                    /* XeTeX: the character's glyph, then its size variants and its assembly (a font without a MATH table has
                     * neither). The glyph stands, whatever its size, until a better character of a later font; x is the glyph from
                     * here on, for the smaller sizes as well. */
                    x = (int)otfont_char_glyph(s, g, (uint32_t)x);
                    f = g;
                    ch = x;
                    w = 0;
                    unsigned n = 0;
                    int32_t u = 0;
                    do {
                        uint32_t y = otfont_math_variant(s, g, (uint32_t)x, n, false, &u);
                        if (u > w) {
                            ch = (int)y;
                            w = u;
                            if (u >= v) {
                                goto found;
                            }
                        }
                        n += 1;
                    } while (u >= 0);
                    /* no variant is big enough: the assembly, when the glyph has one */
                    nparts = otfont_math_assembly(s, g, (uint32_t)x, false, &parts);
                    if (nparts > 0) {
                        goto found;
                    }
                    continue;
                }
                if (g != 0) {
                    const Font *G = font_of(s, g);
                    int y = x;
                    if (y >= G->bc && y <= G->ec) {
                        for (;;) {
                            q = font_info_of(G, y);
                            if (!q || !q->exists) break;
                            if (q->tag == EXT_TAG) { f = g; ch = y; goto found; }
                            int32_t u = char_height_depth(q);
                            if (u > w) {
                                f = g; ch = y; w = u;
                                if (u >= v) goto found;
                            }
                            if (q->tag == LIST_TAG) { y = q->rem; continue; }
                            break;
                        }
                    }
                }
            } while (z >= 16);
        }
        if (large_attempt) goto found;
        large_attempt = true;
        fam = d->lfam;
        x = (int)(d->lchr % 0x10000);
    }
found:;
    Node *b;
    if (f != 0 && ot_font(s, f)) {
        if (nparts > 0) {
            b = build_assembly(s, f, parts, nparts, v, false);
        } else {
            /* XeTeX: for a native font, ch is the glyph, in a vlist box of its own size */
            Node *g = native_math_glyph_node(s, f, (uint32_t)ch);
            b = new_null_box(s);
            b->type = N_VLIST;
            b->width = g->width;
            b->height = g->height;
            b->depth = g->depth;
            b->list = nodelist_from_nodes(&g, 1);
        }
    } else if (f != 0) {
        const Font *F = font_of(s, f);
        const CharInfo *qc = font_info_of(F, ch);
        if (qc->tag == EXT_TAG) {
            /* Construct an extensible character in a new box b, using recipe rem_byte(q) and font f */
            const Exten *r = &F->ext[qc->rem];
            NodeVec items = {0};
            b = new_null_box(s);
            b->type = N_VLIST;
            int c1 = r->rep;
            int32_t u = height_plus_depth(s, f, c1);
            w = 0;
            const CharInfo *qr = font_info_of(F, c1);
            b->width = add32(qr->wd, qr->ic);
            c1 = r->bot; if (c1 != 0) w = add32(w, height_plus_depth(s, f, c1));
            c1 = r->mid; if (c1 != 0) w = add32(w, height_plus_depth(s, f, c1));
            c1 = r->top; if (c1 != 0) w = add32(w, height_plus_depth(s, f, c1));
            long n = 0;
            if (u > 0)
                while (w < v) {
                    w = add32(w, u);
                    ++n;
                    if (r->mid != 0) w = add32(w, u);
                }
            c1 = r->bot;
            if (c1 != 0) stack_into_box(s, &items, b, f, c1);
            c1 = r->rep;
            for (long m = 1; m <= n; ++m) stack_into_box(s, &items, b, f, c1);
            c1 = r->mid;
            if (c1 != 0) {
                stack_into_box(s, &items, b, f, c1);
                c1 = r->rep;
                for (long m = 1; m <= n; ++m) stack_into_box(s, &items, b, f, c1);
            }
            c1 = r->top;
            if (c1 != 0) stack_into_box(s, &items, b, f, c1);
            b->depth = sub32(w, b->height);
            /* the characters were stacked at the front, so the list reads from the last one stacked to the first */
            for (size_t i = 0, j = items.count; i + 1 < j; ++i, --j) { Node *t = items.items[i]; items.items[i] = items.items[j - 1]; items.items[j - 1] = t; }
            b->list = nv_freeze(&items);
            nv_free(&items);
        } else b = char_box(s, f, ch);
    } else {
        b = new_null_box(s);
        b->width = (int32_t)dimen_par(s, DIMEN_NULLDELIMITERSPACE);
    }
    b->shift = sub32(half(sub32(b->height, b->depth)), mathsy_at(c, 22, size));
    free(parts);
    return b;
}

/* ---- boxes around noad fields ---- */

static Node *rebox(MC *c, Node *b, int32_t w) {
    TexState *s = c->s;
    if (b->width != w && b->list) {
        NodeVec v = {0};
        long ss = glue_new(s, (GlueSpec){0, UNITY, UNITY, 1, 1, 0});
        nv_push(&v, new_glue_node(s, ss, SUB_NORMAL));
        if (b->type == N_VLIST) nv_push(&v, node_retain(b));
        else {
            nv_append_list(&v, b->list);
            if (b->list->count == 1 && b->list->items[0]->type == N_CHAR) {
                const Node *p = b->list->items[0];
                int32_t vw = font_info_of(font_of(s, p->font), p->chr)->wd;
                if (vw != b->width) nv_push(&v, new_kern_node(s, sub32(b->width, vw), SUB_NORMAL));
            }
        }
        nv_push(&v, new_glue_node(s, ss, SUB_NORMAL));
        node_release(b);
        return hpack_vec(s, &v, w, EXACTLY);
    }
    b = own(b);
    b->width = w;
    return b;
}

typedef struct { Node **a; size_t n, cap; } WL;          /* the working list of one conversion */

static void wl_insert(WL *w, size_t at, Node *n) {
    w->a = xgrow(w->a, &w->cap, w->n + 1, sizeof *w->a, 16);
    memmove(w->a + at + 1, w->a + at, (w->n - at) * sizeof *w->a);
    w->a[at] = n;
    ++w->n;
}

static void wl_remove(WL *w, size_t at) {
    node_release(w->a[at]);
    memmove(w->a + at, w->a + at + 1, (w->n - at - 1) * sizeof *w->a);
    --w->n;
}

static NodeVec convert(MC *c, NodeList *mlist);

static const char *size_name(int size) { return size == TEXT_SIZE ? "textfont" : size == SCRIPT_SIZE ? "scriptfont" : "scriptscriptfont"; }

static Cur fetch(MC *c, NoadField *a) {
    TexState *s = c->s;
    Cur r;
    r.c = a->chr;
    r.f = fam_fnt(s, a->fam, c->size);
    r.i = NULL;
    r.native = false;
    if (s->unicode) {
        set_cur_font(c, r.f);
    }
    if (r.f == 0) {
        print_err(s, "");
        print_esc_lit(s, size_name(c->size));
        print_char(s, ' ');
        print_int(s, a->fam);
        print_str(s, " is undefined (character ");
        if (r.c < 0x10000) {
            print_code(s, r.c);
        } else {
            /* XeTeX prints the character with print, which takes a code beyond 0xFFFF for the number of a string: "???" when
             * there is no such string (DEVIATIONS.md) */
            print_str(s, "???");
        }
        print_char(s, ')');
        error_end(s);
        a->type = MF_EMPTY;
        return r;
    }
    if (ot_font(s, r.f)) {
        /* XeTeX's fetch leaves a native font's characters to its glyph lookup, which reports a missing one */
        r.native = true;
        return r;
    }
    const CharInfo *i = font_info_of(font_of(s, r.f), r.c);
    if (!i || !i->exists) {
        char_warning(s, r.f, r.c);
        a->type = MF_EMPTY;
        return r;
    }
    r.i = i;
    return r;
}

static int tag_of(const Cur *r) { return r->i ? r->i->tag : NO_TAG; }
static int32_t italic_of(const Cur *r) { return r->i ? r->i->ic : 0; }

/* A hlist for a noad field as a box (clean_box). The field's contents are consumed: its box or mlist moves into the result,
 * and the field keeps its type, which the callers test afterwards. */
static Node *clean_box(MC *c, NoadField *p, int style) {
    TexState *s = c->s;
    NodeVec hl = {0};
    Node *x;
    NodeList *ml = NULL;
    Node *tmp = NULL;
    switch (p->type) {
    case MF_MATH_CHAR: {
        tmp = new_noad_node(&s->nodes, N_ORD);
        tmp->noad->nucleus.type = p->type; tmp->noad->nucleus.fam = p->fam; tmp->noad->nucleus.chr = p->chr;
        Node *one = tmp;
        ml = nodelist_from_nodes(&one, 1);
        break;
    }
    case MF_SUB_BOX:
        nv_push(&hl, p->box);
        p->box = NULL;
        goto found;
    case MF_SUB_MLIST:
        ml = p->list;
        p->list = NULL;
        break;
    default:
        nv_push(&hl, new_null_box(s));
        goto found;
    }
    {
        MC sub = *c;
        sub.style = style;
        sub.penalties = false;
        sub.cols = NULL;
        set_size_and_mu(&sub);
        if (ml) hl = convert(&sub, ml);
        nodelist_release(ml);
        /* the caller's size and mu are unchanged: the sub-context was a copy */
    }
found:
    if (hl.count == 1 && (hl.items[0]->type == N_HLIST || hl.items[0]->type == N_VLIST) && hl.items[0]->shift == 0) {
        x = hl.items[0];
        hl.count = 0;
        nv_free(&hl);
    } else x = hpack_vec(s, &hl, 0, ADDITIONAL);
    /* Simplify a trivial box: an unneeded italic correction after a lone character */
    if (x->list && x->list->count == 2 && x->list->items[0]->type == N_CHAR && x->list->items[1]->type == N_KERN) {
        x = own(x);
        NodeList *old = x->list;
        Node *ch = node_retain(old->items[0]);
        x->list = nodelist_from_nodes(&ch, 1);
        nodelist_release(old);
    }
    return x;
}

/* ---- the pieces of the conversion ---- */

static void math_kern_node(MC *c, Node *p, int32_t m) {
    TexState *s = c->s;
    if (p->subtype == SUB_MU_GLUE) {
        long f, rem;
        long n = x_over_n(s, m, 0200000, &rem);
        f = rem;
        if (f < 0) { --n; f += 0200000; }
        p->width = (int32_t)mult_and_add(s, n, p->width, tex_xn_over_d(s, p->width, f, 0200000), 07777777777L);
        p->subtype = SUB_EXPLICIT;
        p->hashed = false;
    }
}

static long math_glue(TexState *s, long spec, long m) {
    long rem;
    long n = x_over_n(s, m, 0200000, &rem);
    long f = rem;
    if (f < 0) { --n; f += 0200000; }
#define MU_MULT(x) nx_plus_y(s, n, (x), tex_xn_over_d(s, (x), f, 0200000))
    GlueSpec g = glue_get(s, spec), p;
    p.width = (int32_t)MU_MULT(g.width);
    p.stretch_order = g.stretch_order;
    p.stretch = p.stretch_order == 0 ? (int32_t)MU_MULT(g.stretch) : g.stretch;
    p.shrink_order = g.shrink_order;
    p.shrink = p.shrink_order == 0 ? (int32_t)MU_MULT(g.shrink) : g.shrink;
#undef MU_MULT
    return glue_new(s, p);
}

static void make_over(MC *c, Node *q) {
    TexState *s = c->s;
    Noad *d = q->noad;
    Node *b = clean_box(c, &d->nucleus, CRAMPED_STYLE(c->style));
    int32_t t = DEFAULT_RULE_THICKNESS(c);
    Node *x = overbar(s, b, mul32(3, t), t);
    d->nucleus.type = MF_SUB_BOX;
    node_release(d->nucleus.box);
    d->nucleus.box = x;
}

static void make_under(MC *c, Node *q) {
    TexState *s = c->s;
    Noad *d = q->noad;
    Node *x = clean_box(c, &d->nucleus, c->style);
    int32_t t = DEFAULT_RULE_THICKNESS(c);
    int32_t xh = x->height;
    NodeVec v = {0};
    nv_push(&v, x);
    nv_push(&v, new_kern_node(s, mul32(3, t), SUB_NORMAL));
    nv_push(&v, fraction_rule(s, t));
    Node *y = vpack_vec(s, &v, 0, ADDITIONAL);
    int32_t delta = add32(add32(y->height, y->depth), t);
    y->height = xh;
    y->depth = sub32(delta, y->height);
    d->nucleus.type = MF_SUB_BOX;
    node_release(d->nucleus.box);
    d->nucleus.box = y;
}

static void make_vcenter(MC *c, Node *q) {
    Noad *d = q->noad;
    Node *v = d->nucleus.box;
    if (!v || v->type != N_VLIST) tex_fatal(c->s, "This can't happen (vcenter)");
    v = own(v);
    d->nucleus.box = v;
    int32_t delta = add32(v->height, v->depth);
    v->height = add32(AXIS_HEIGHT(c), half(delta));
    v->depth = sub32(delta, v->height);
}

/* a constant of the MATH table of XeTeX's cur_f */
static int32_t cur_constant(MC *c, int k) {
    return otfont_math_constant(c->s, math_cur_f(c), k);
}

static void make_radical(MC *c, Node *q) {
    TexState *s = c->s;
    Noad *d = q->noad;
    /* XeTeX: a radical whose delimiter's family holds a font with a MATH table takes its rule and gaps from the table, and its sign is
     * as high as the rule is thick */
    long f = fam_fnt(s, d->ldel.sfam, c->size);
    bool ot = new_math_font(s, f);
    int32_t rule_thickness;
    if (ot) {
        rule_thickness = otfont_math_constant(s, f, OTM_RADICAL_RULE_THICKNESS);
    } else {
        rule_thickness = DEFAULT_RULE_THICKNESS(c);
    }
    Node *x = clean_box(c, &d->nucleus, CRAMPED_STYLE(c->style));
    int32_t clr;
    if (ot) {
        if (c->style < TEXT_STYLE) {
            clr = otfont_math_constant(s, f, OTM_RADICAL_DISPLAY_STYLE_VERTICAL_GAP);
        } else {
            clr = otfont_math_constant(s, f, OTM_RADICAL_VERTICAL_GAP);
        }
    } else if (c->style < TEXT_STYLE) {
        clr = add32(rule_thickness, iabs(MATH_X_HEIGHT(c)) / 4);
    } else {
        clr = rule_thickness;
        clr = add32(clr, iabs(clr) / 4);
    }
    Node *y = var_delimiter(c, &d->ldel, c->size, add32(add32(add32(x->height, x->depth), clr), rule_thickness));
    if (ot) {
        y->depth = sub32(add32(y->height, y->depth), rule_thickness);
        y->height = rule_thickness;
    }
    int32_t delta = sub32(y->depth, add32(add32(x->height, x->depth), clr));
    if (delta > 0) {
        clr = add32(clr, half(delta));
    }
    y->shift = (int32_t)(0u - (uint32_t)add32(x->height, clr));
    int32_t yh = y->height;
    NodeVec v = {0};
    nv_push(&v, y);
    nv_push(&v, overbar(s, x, clr, yh));
    Node *h = hpack_vec(s, &v, 0, ADDITIONAL);
    d->nucleus.type = MF_SUB_BOX;
    node_release(d->nucleus.box);
    d->nucleus.box = h;
}

/* Swap the subscript and superscript into box x */
static void accent_swap_scripts(MC *c, Noad *d, Node **x, int32_t *delta, int32_t *h) {
    TexState *s = c->s;
    if (d->supscr.type == MF_EMPTY && d->subscr.type == MF_EMPTY) {
        return;
    }
    if (d->nucleus.type != MF_MATH_CHAR) {
        return;
    }
    node_release(*x);
    Node *nx = new_noad_node(&s->nodes, N_ORD);
    nx->noad->nucleus = d->nucleus;
    nx->noad->supscr = d->supscr;
    nx->noad->subscr = d->subscr;
    memset(&d->supscr, 0, sizeof d->supscr);
    memset(&d->subscr, 0, sizeof d->subscr);
    d->nucleus.list = nodelist_from_nodes(&nx, 1);
    d->nucleus.box = NULL;
    d->nucleus.type = MF_SUB_MLIST;
    *x = clean_box(c, &d->nucleus, c->style);
    *delta = sub32(add32(*delta, (*x)->height), *h);
    *h = (*x)->height;
}

/* XeTeX's is_bottom_acc, and its non-growing accents (odd(subtype)) */
static bool bottom_accent(const Node *q) {
    return q->subtype == ACCENT_BOTTOM || q->subtype == ACCENT_BOTTOM + ACCENT_FIXED;
}
static bool fixed_accent(const Node *q) {
    return q->subtype == ACCENT_FIXED || q->subtype == ACCENT_BOTTOM + ACCENT_FIXED;
}

static void accent_finish(MC *c, Node *q, Node *x, Node *y, int32_t delta, int32_t h);

#define NO_ACCENT_POS 0x7FFFFFFF        /* XeTeX's "7FFFFFFF: no attachment point */

/* XeTeX's compute_ot_math_accent_pos: where an accent of a native font goes over the accentee, from the accentee's first glyph (a
 * character, or the nucleus of an accent that begins a subformula). XeTeX takes the character through new_native_character in the
 * accentee's own font, whatever kind of font that is; on a character of a TFM font it stops ("Internal error: bad native font flag
 * in `measure_native_node'"). NuTeX gives such an accentee no attachment point, so that the accent is centred (DEVIATIONS.md). */
static int32_t native_accent_pos(MC *c, Noad *d) {
    TexState *s = c->s;
    if (d->nucleus.type == MF_MATH_CHAR) {
        Cur n = fetch(c, &d->nucleus);
        if (n.f == 0) {
            return NO_ACCENT_POS;
        }
        if (!n.native) {
            return NO_ACCENT_POS;
        }
        uint32_t gid = native_math_char_glyph(s, n.f, n.c);
        return otfont_math_accent_pos(s, n.f, gid);
    }
    if (d->nucleus.type == MF_SUB_MLIST) {
        const NodeList *l = d->nucleus.list;
        if (l != NULL && l->count > 0 && l->items[0]->type == N_ACCENT) {
            return native_accent_pos(c, l->items[0]->noad);
        }
    }
    return NO_ACCENT_POS;
}

/* make_math_accent with an accent of a native font, as XeTeX does it: unless the accent is fixed, the widest of its horizontal
 * variants that is no wider than the accentee, or its assembly when even the widest is narrower; placed by the attachment points of
 * the accent's and the accentee's glyphs (a bottom accent and an accentee without one are centred) */
static void make_native_math_accent(MC *c, Node *q, const Cur *a) {
    TexState *s = c->s;
    Noad *d = q->noad;
    long f = a->f;
    int ch = a->c;
    bool bottom = bottom_accent(q);
    int32_t sk = 0;
    if (!bottom) {
        sk = native_accent_pos(c, d);
    }
    Node *x = clean_box(c, &d->nucleus, CRAMPED_STYLE(c->style));
    int32_t w = x->width;
    int32_t h = x->height;
    int32_t delta;
    if (new_math_font(s, f)) {
        int32_t base = otfont_math_constant(s, f, OTM_ACCENT_BASE_HEIGHT);
        if (bottom) {
            delta = 0;
        } else if (h < base) {
            delta = h;
        } else {
            delta = base;
        }
    } else {
        delta = fparam(s, f, 5);
        if (h < delta) {
            delta = h;
        }
    }
    accent_swap_scripts(c, d, &x, &delta, &h);
    Node *p = native_math_char(s, f, ch);
    if (!fixed_accent(q)) {
        uint32_t base_glyph = p->chr;
        unsigned n = 0;
        int32_t w2 = 0;
        for (;;) {
            uint32_t g = otfont_math_variant(s, f, base_glyph, n, true, &w2);
            if (w2 > 0 && w2 <= w) {
                node_release(p);
                p = native_math_glyph_node(s, f, g);
                n += 1;
            }
            if (w2 < 0 || w2 >= w) {
                break;
            }
            if (w2 == 0) {
                /* XeTeX would ask for this variant for ever */
                tex_unsupported(s, "a horizontal variant of advance 0 in the font %s", font_of(s, f)->name);
            }
        }
        if (w2 < 0) {
            OtMathPart *parts = NULL;
            unsigned count = otfont_math_assembly(s, f, base_glyph, true, &parts);
            if (count > 0) {
                node_release(p);
                p = build_assembly(s, f, parts, count, w, true);
            }
            free(parts);
        }
    }
    Node *y = new_null_box(s);
    y->width = p->width;
    y->height = p->height;
    y->depth = p->depth;
    if (bottom) {
        if (y->height < 0) {
            y->height = 0;
        }
    } else if (y->depth < 0) {
        y->depth = 0;
    }
    int32_t sa;
    if (native_is_glyph(p)) {
        sa = otfont_math_accent_pos(s, f, p->chr);
        if (sa == NO_ACCENT_POS) {
            sa = half(y->width);
        }
    } else {
        sa = half(y->width);
    }
    if (bottom || sk == NO_ACCENT_POS) {
        sk = half(w);
    }
    y->shift = sub32(sk, sa);
    y->list = nodelist_from_nodes(&p, 1);
    accent_finish(c, q, x, y, delta, h);
}

static void make_math_accent(MC *c, Node *q) {
    TexState *s = c->s;
    Noad *d = q->noad;
    Cur a = fetch(c, &d->accent);
    if (a.native) {
        make_native_math_accent(c, q, &a);
        return;
    }
    if (!a.i) return;
    const CharInfo *i = a.i;
    int ch = a.c;
    long f = a.f;
    const Font *F = font_of(s, f);
    int32_t sk = 0;
    /* Compute the amount of skew */
    if (d->nucleus.type == MF_MATH_CHAR) {
        Cur n = fetch(c, &d->nucleus);
        if (tag_of(&n) == LIG_TAG) {
            const Font *NF = font_of(s, n.f);
            long k = n.i->rem;
            const LigKern *l = &NF->lk[k];
            if (l->skip > 128) { k = 256 * l->op + l->rem; l = &NF->lk[k]; }
            long skew = (long)cell_get(s, FONTPAR_CELL(n.f, FP_SKEW));
            for (;;) {
                if (l->next == skew) {
                    if (l->op >= 128 && l->skip <= 128) sk = NF->kerns[256 * (l->op - 128) + l->rem];
                    break;
                }
                if (l->skip >= 128) break;
                k += l->skip + 1;
                l = &NF->lk[k];
            }
        }
    }
    Node *x = clean_box(c, &d->nucleus, CRAMPED_STYLE(c->style));
    int32_t w = x->width, h = x->height;
    /* Switch to a larger accent if available and appropriate */
    for (;;) {
        if (i->tag != LIST_TAG) break;
        int y = i->rem;
        const CharInfo *ni = font_info_of(F, y);
        if (!ni || !ni->exists) break;
        if (ni->wd > w) break;
        ch = y;
        i = ni;
    }
    int32_t delta;
    int32_t xh = fparam(s, f, 5);
    if (h < xh) delta = h; else delta = xh;
    accent_swap_scripts(c, d, &x, &delta, &h);
    Node *y = char_box(s, f, ch);
    y->shift = add32(sk, half(sub32(w, y->width)));
    accent_finish(c, q, x, y, delta, h);
}

/* the rest of make_math_accent, for both kinds of font: box y holds the accent, shifted; x is the accentee. A bottom accent goes
 * under it, the pair shifted so that the accentee keeps its baseline. */
static void accent_finish(MC *c, Node *q, Node *x, Node *y, int32_t delta, int32_t h) {
    TexState *s = c->s;
    Noad *d = q->noad;
    y->width = 0;
    int32_t xw = x->width;
    NodeVec v = {0};
    if (bottom_accent(q)) {
        nv_push(&v, x);
        nv_push(&v, y);
        y = vpack_vec(s, &v, 0, ADDITIONAL);
        y->shift = sub32(y->height, h);
    } else {
        nv_push(&v, y);
        nv_push(&v, new_kern_node(s, (int32_t)(0u - (uint32_t)delta), SUB_NORMAL));
        nv_push(&v, x);
        y = vpack_vec(s, &v, 0, ADDITIONAL);
        if (y->height < h) {
            /* Make the height of box y equal to h */
            NodeVec u = {0};
            nv_push(&u, new_kern_node(s, sub32(h, y->height), SUB_NORMAL));
            if (y->list) nv_append_list(&u, y->list);
            nodelist_release(y->list);
            y->list = nv_freeze(&u);
            nv_free(&u);
            y->height = h;
        }
    }
    y->width = xw;
    d->nucleus.type = MF_SUB_BOX;
    noad_field_free(&d->nucleus);
    d->nucleus.box = y;
}

static void make_fraction(MC *c, Node *q) {
    TexState *s = c->s;
    Noad *d = q->noad;
    int32_t shift_up, shift_down, clr, delta, delta1, delta2;
    if (d->thickness == DEFAULT_CODE) d->thickness = DEFAULT_RULE_THICKNESS(c);
    Node *x = clean_box(c, &d->supscr, NUM_STYLE(c->style));
    Node *z = clean_box(c, &d->subscr, DENOM_STYLE(c->style));
    if (x->width < z->width) x = rebox(c, x, z->width);
    else z = rebox(c, z, x->width);
    if (c->style < TEXT_STYLE) { shift_up = NUM1(c); shift_down = DENOM1(c); }
    else {
        shift_down = DENOM2(c);
        shift_up = d->thickness != 0 ? NUM2(c) : NUM3(c);
    }
    /* XeTeX takes the gaps from the MATH table of cur_f, the font of the character fetched last (in the denominator, as a rule) */
    if (d->thickness == 0) {
        if (cur_new_math(c)) {
            if (c->style < TEXT_STYLE) {
                clr = cur_constant(c, OTM_STACK_DISPLAY_STYLE_GAP_MIN);
            } else {
                clr = cur_constant(c, OTM_STACK_GAP_MIN);
            }
        } else {
            int32_t t = DEFAULT_RULE_THICKNESS(c);
            if (c->style < TEXT_STYLE) {
                clr = mul32(7, t);
            } else {
                clr = mul32(3, t);
            }
        }
        delta = half(sub32(clr, sub32(sub32(shift_up, x->depth), sub32(z->height, shift_down))));
        if (delta > 0) { shift_up = add32(shift_up, delta); shift_down = add32(shift_down, delta); }
    } else {
        delta = half(d->thickness);
        if (cur_new_math(c)) {
            if (c->style < TEXT_STYLE) {
                clr = cur_constant(c, OTM_FRACTION_NUM_DISPLAY_STYLE_GAP_MIN);
            } else {
                clr = cur_constant(c, OTM_FRACTION_NUMERATOR_GAP_MIN);
            }
            delta1 = sub32(clr, sub32(sub32(shift_up, x->depth), add32(AXIS_HEIGHT(c), delta)));
            if (c->style < TEXT_STYLE) {
                clr = cur_constant(c, OTM_FRACTION_DENOM_DISPLAY_STYLE_GAP_MIN);
            } else {
                clr = cur_constant(c, OTM_FRACTION_DENOMINATOR_GAP_MIN);
            }
            delta2 = sub32(clr, sub32(sub32(AXIS_HEIGHT(c), delta), sub32(z->height, shift_down)));
        } else {
            if (c->style < TEXT_STYLE) {
                clr = mul32(3, d->thickness);
            } else {
                clr = d->thickness;
            }
            delta1 = sub32(clr, sub32(sub32(shift_up, x->depth), add32(AXIS_HEIGHT(c), delta)));
            delta2 = sub32(clr, sub32(sub32(AXIS_HEIGHT(c), delta), sub32(z->height, shift_down)));
        }
        if (delta1 > 0) shift_up = add32(shift_up, delta1);
        if (delta2 > 0) shift_down = add32(shift_down, delta2);
    }
    /* Construct a vlist box for the fraction, according to shift_up and shift_down */
    Node *v = new_null_box(s);
    v->type = N_VLIST;
    v->height = add32(shift_up, x->height);
    v->depth = add32(z->depth, shift_down);
    v->width = x->width;
    NodeVec lv = {0};
    int32_t xdepth = x->depth;
    nv_push(&lv, x);
    if (d->thickness == 0) {
        nv_push(&lv, new_kern_node(s, sub32(sub32(shift_up, xdepth), sub32(z->height, shift_down)), SUB_NORMAL));
        nv_push(&lv, z);
    } else {
        nv_push(&lv, new_kern_node(s, sub32(sub32(shift_up, xdepth), add32(AXIS_HEIGHT(c), delta)), SUB_NORMAL));
        nv_push(&lv, fraction_rule(s, d->thickness));
        nv_push(&lv, new_kern_node(s, sub32(sub32(AXIS_HEIGHT(c), delta), sub32(z->height, shift_down)), SUB_NORMAL));
        nv_push(&lv, z);
    }
    v->list = nv_freeze(&lv);
    nv_free(&lv);
    /* Put the fraction into a box with its delimiters, and make new_hlist(q) point to it */
    delta = c->style < TEXT_STYLE ? DELIM1(c) : DELIM2(c);
    NodeVec hv = {0};
    nv_push(&hv, var_delimiter(c, &d->ldel, c->size, delta));
    nv_push(&hv, v);
    nv_push(&hv, var_delimiter(c, &d->rdel, c->size, delta));
    nv_clear(&d->hl);
    nv_push(&d->hl, hpack_vec(s, &hv, 0, ADDITIONAL));
}

/* the list of box b with its first node replaced by `first` (the reference is taken) */
static void replace_first(Node *b, Node *first) {
    NodeVec v = {0};
    nv_push(&v, first);
    for (uint32_t k = 1; k < b->list->count; ++k) {
        nv_push(&v, node_retain(b->list->items[k]));
    }
    nodelist_release(b->list);
    b->list = nv_freeze(&v);
    nv_free(&v);
}

/* XeTeX's make_op for an operator of a font with a MATH table, its nucleus boxed as x: in display style the first of its vertical
 * variants at least as high as DisplayOperatorMinHeight (and 5/4 of the glyph), else its assembly at that height; the italic
 * correction is the table's. The box takes the glyph's dimensions. */
static int32_t native_op(MC *c, Node *x) {
    TexState *s = c->s;
    long f = math_cur_f(c);
    Node *p = x->list->items[0];
    if (c->style < TEXT_STYLE) {
        int32_t h1 = otfont_math_constant(s, f, OTM_DISPLAY_OPERATOR_MIN_HEIGHT);
        int32_t larger = mul32(add32(p->height, p->depth), 5) / 4;
        if (h1 < larger) {
            h1 = larger;
        }
        uint32_t base_glyph = p->chr;
        uint32_t chosen = base_glyph;
        unsigned n = 0;
        int32_t h2 = 0;
        for (;;) {
            uint32_t g = otfont_math_variant(s, f, base_glyph, n, false, &h2);
            if (h2 > 0) {
                chosen = g;
            }
            n += 1;
            if (h2 < 0 || h2 >= h1) {
                break;
            }
        }
        if (h2 < 0) {
            OtMathPart *parts = NULL;
            unsigned count = otfont_math_assembly(s, f, base_glyph, false, &parts);
            if (count > 0) {
                /* the assembly is the box's whole list */
                Node *a = build_assembly(s, f, parts, count, h1, false);
                free(parts);
                nodelist_release(x->list);
                x->list = nodelist_from_nodes(&a, 1);
                x->width = a->width;
                x->height = a->height;
                x->depth = a->depth;
                return 0;
            }
            free(parts);
        }
        if (chosen != p->chr) {
            replace_first(x, native_math_glyph_node(s, f, chosen));
            p = x->list->items[0];
        }
    }
    int32_t delta = otfont_math_italic(s, f, p->chr);
    x->width = p->width;
    x->height = p->height;
    x->depth = p->depth;
    return delta;
}

static int32_t make_op(MC *c, Node *q) {
    TexState *s = c->s;
    Noad *d = q->noad;
    int32_t delta = 0;
    if (q->subtype == LIMITS_DEFAULT && c->style < TEXT_STYLE) q->subtype = LIMITS_ON;
    if (d->nucleus.type == MF_MATH_CHAR) {
        Cur a = fetch(c, &d->nucleus);
        if (!a.native) {
            if (c->style < TEXT_STYLE && tag_of(&a) == LIST_TAG) {
                int ch = a.i->rem;
                const CharInfo *i = font_info_of(font_of(s, a.f), ch);
                if (i && i->exists) { a.c = ch; a.i = i; d->nucleus.chr = (uint32_t)ch; }
            }
            delta = italic_of(&a);
        }
        Node *x = clean_box(c, &d->nucleus, c->style);
        x = own(x);
        if (cur_new_math(c) && x->list != NULL && x->list->count > 0 && native_is_glyph(x->list->items[0])) {
            delta = native_op(c, x);
        }
        if (d->subscr.type != MF_EMPTY && q->subtype != LIMITS_ON) x->width = sub32(x->width, delta);
        x->shift = sub32(half(sub32(x->height, x->depth)), AXIS_HEIGHT(c));
        d->nucleus.type = MF_SUB_BOX;
        node_release(d->nucleus.box);
        d->nucleus.box = x;
    }
    if (q->subtype == LIMITS_ON) {
        /* Construct a box with limits above and below it, skewed by delta (XeTeX keeps cur_f as it was before the three boxes) */
        MathRun saved = *c->run;
        Node *x = clean_box(c, &d->supscr, SUP_STYLE(c->style));
        Node *y = clean_box(c, &d->nucleus, c->style);
        Node *z = clean_box(c, &d->subscr, SUB_STYLE(c->style));
        *c->run = saved;
        Node *v = new_null_box(s);
        v->type = N_VLIST;
        v->width = y->width;
        if (x->width > v->width) v->width = x->width;
        if (z->width > v->width) v->width = z->width;
        x = rebox(c, x, v->width);
        y = rebox(c, y, v->width);
        z = rebox(c, z, v->width);
        x = own(x); z = own(z);
        x->shift = half(delta);
        z->shift = (int32_t)(0u - (uint32_t)x->shift);
        v->height = y->height;
        v->depth = y->depth;
        /* Attach the limits to y and adjust height(v), depth(v) to account for their presence */
        NodeVec lv = {0};
        int32_t spacing5 = BIG_OP_SPACING(c, 5);
        if (d->supscr.type == MF_EMPTY) node_release(x);
        else {
            int32_t shift_up = sub32(BIG_OP_SPACING(c, 3), x->depth);
            if (shift_up < BIG_OP_SPACING(c, 1)) shift_up = BIG_OP_SPACING(c, 1);
            nv_push(&lv, new_kern_node(s, spacing5, SUB_NORMAL));
            int32_t xh = x->height, xd = x->depth;
            nv_push(&lv, x);
            nv_push(&lv, new_kern_node(s, shift_up, SUB_NORMAL));
            v->height = add32(add32(add32(add32(v->height, spacing5), xh), xd), shift_up);
        }
        nv_push(&lv, y);
        if (d->subscr.type == MF_EMPTY) node_release(z);
        else {
            int32_t shift_down = sub32(BIG_OP_SPACING(c, 4), z->height);
            if (shift_down < BIG_OP_SPACING(c, 2)) shift_down = BIG_OP_SPACING(c, 2);
            nv_push(&lv, new_kern_node(s, shift_down, SUB_NORMAL));
            int32_t zh = z->height, zd = z->depth;
            nv_push(&lv, z);
            nv_push(&lv, new_kern_node(s, spacing5, SUB_NORMAL));
            v->depth = add32(add32(add32(add32(v->depth, spacing5), zh), zd), shift_down);
        }
        v->list = nv_freeze(&lv);
        nv_free(&lv);
        nv_clear(&d->hl);
        nv_push(&d->hl, v);
    }
    return delta;
}

/* make_ord: ligatures and kerns between adjacent ordinary characters of one family. w is the working list and i the index of q */
static void make_ord(MC *c, WL *w, size_t i) {
    TexState *s = c->s;
    Node *q = w->a[i];
restart:;
    Noad *d = q->noad;
    if (d->subscr.type == MF_EMPTY && d->supscr.type == MF_EMPTY && d->nucleus.type == MF_MATH_CHAR) {
        if (i + 1 >= w->n) return;
        Node *p = w->a[i + 1];
        if (p->type >= N_ORD && p->type <= N_PUNCT && p->noad->nucleus.type == MF_MATH_CHAR && p->noad->nucleus.fam == d->nucleus.fam) {
            d->nucleus.type = MF_MATH_TEXT_CHAR;
            Cur a = fetch(c, &d->nucleus);
            if (tag_of(&a) == LIG_TAG) {
                const Font *F = font_of(s, a.f);
                long k = a.i->rem;
                int cur_c = (int)(p->noad->nucleus.chr % 0x10000);         /* XeTeX's character(): without the plane */
                const LigKern *l = &F->lk[k];
                if (l->skip > 128) { k = 256 * l->op + l->rem; l = &F->lk[k]; }
                for (;;) {
                    if (l->next == cur_c && l->skip <= 128) {
                        if (l->op >= 128) {
                            Node *kn = new_kern_node(s, F->kerns[256 * (l->op - 128) + l->rem], SUB_NORMAL);
                            wl_insert(w, i + 1, kn);
                            return;
                        }
                        switch (l->op) {
                        case 1: case 5: d->nucleus.chr = l->rem; break;
                        case 2: case 6: p->noad->nucleus.chr = l->rem; break;
                        case 3: case 7: case 11: {
                            Node *r = new_noad_node(&s->nodes, N_ORD);
                            r->noad->nucleus.chr = l->rem;
                            r->noad->nucleus.fam = d->nucleus.fam;
                            r->noad->nucleus.type = l->op < 11 ? MF_MATH_CHAR : MF_MATH_TEXT_CHAR;
                            wl_insert(w, i + 1, r);
                            break;
                        }
                        default: {
                            d->nucleus.chr = l->rem;
                            Noad *pd = p->noad;
                            noad_field_free(&d->subscr); noad_field_free(&d->supscr);
                            d->subscr = pd->subscr; d->supscr = pd->supscr;
                            memset(&pd->subscr, 0, sizeof pd->subscr); memset(&pd->supscr, 0, sizeof pd->supscr);
                            wl_remove(w, i + 1);
                            break;
                        }
                        }
                        if (l->op > 3) return;
                        d->nucleus.type = MF_MATH_CHAR;
                        goto restart;
                    }
                    if (l->skip >= 128) return;
                    k += l->skip + 1;
                    l = &F->lk[k];
                }
            }
        }
    }
}

/* XeTeX's "Fetch first character of a sub/superscript", for the math kerning of a font with a MATH table: the first character of a
 * script, passing over kerns and glue, following style changes and the branch of a \mathchoice (in the style XeTeX starts from, the
 * subscript's, for a superscript as well). *font is its font and *glyph its glyph when that font has a MATH table, else 0. The fetch
 * reports a missing character or family as XeTeX's does, and leaves cur_f as it was. */
static void script_first_glyph(MC *c, NoadField *script, long *font, uint32_t *glyph) {
    TexState *s = c->s;
    *font = 0;
    *glyph = 0;
    if (!s->unicode) {
        /* (pdfTeX does not look: its fetch would report a missing character or family early, and empty the field) */
        return;
    }
    NoadField *head = script;
    int this_style = SUB_STYLE(c->style);
    if (script->type == MF_SUB_MLIST) {
        head = NULL;
        const NodeList *l = script->list;
        uint32_t k = 0;
        while (l != NULL && k < l->count) {
            Node *n = l->items[k];
            if (n->type == N_KERN || n->type == N_GLUE) {
                k += 1;
                continue;
            }
            if (n->type == N_STYLE) {
                this_style = n->subtype;
                k += 1;
                continue;
            }
            if (n->type == N_CHOICE) {
                l = n->noad->choice[this_style / 2];
                k = 0;
                continue;
            }
            if (n->type >= N_ORD && n->type <= N_PUNCT) {
                head = &n->noad->nucleus;
            }
            break;
        }
    }
    if (head == NULL || head->type != MF_MATH_CHAR) {
        return;
    }
    MathRun saved = *c->run;
    MC sub = *c;
    sub.style = this_style;
    set_size_and_mu(&sub);
    Cur r = fetch(&sub, head);
    if (r.f != 0 && new_math_font(s, r.f)) {
        *glyph = native_math_char_glyph(s, r.f, r.c);
        *font = r.f;
    }
    *c->run = saved;
    set_size_and_mu(c);
}

/* XeTeX's math kerning of a script against the glyph p that the nucleus made (nothing unless it is a glyph): a kern after the
 * nucleus, also returned */
static int32_t attach_math_kern(MC *c, NodeVec *hl, const Node *p, long script_f, uint32_t script_g, bool sub, int32_t shift) {
    TexState *s = c->s;
    if (p == NULL || !native_is_glyph(p)) {
        return 0;
    }
    int32_t kern = otfont_math_kern(s, p->font, p->chr, script_f, script_g, sub, shift);
    if (kern != 0) {
        nv_push(hl, new_kern_node(s, kern, SUB_NORMAL));
    }
    return kern;
}

static void make_scripts(MC *c, Node *q, int32_t delta) {
    TexState *s = c->s;
    Noad *d = q->noad;
    NodeVec *hl = &d->hl;
    int32_t shift_up, shift_down, clr;
    int32_t sup_kern = 0;
    int32_t sub_kern = 0;
    long script_f = 0;
    uint32_t script_g = 0;
    const Node *p = NULL;
    if (hl->count > 0) {
        p = hl->items[0];
    }
    bool lone_char = false;
    if (p != NULL) {
        if (p->type == N_CHAR || native_is_glyph(p)) {
            lone_char = true;               /* XeTeX: is_char_node(p) or is_glyph_node(p) */
        }
    }
    if (lone_char) { shift_up = 0; shift_down = 0; }
    else {
        NodeVec tmp = {0};
        for (size_t i = 0; i < hl->count; ++i) nv_push(&tmp, node_retain(hl->items[i]));
        Node *z = hpack_vec(s, &tmp, 0, ADDITIONAL);
        int t = c->style < SCRIPT_STYLE ? SCRIPT_SIZE : SCRIPT_SCRIPT_SIZE;
        shift_up = sub32(z->height, mathsy_at(c, 18, t));
        shift_down = add32(z->depth, mathsy_at(c, 19, t));
        node_release(z);
    }
    Node *x;
    int32_t script_space = (int32_t)dimen_par(s, DIMEN_SCRIPTSPACE);
    if (d->supscr.type == MF_EMPTY) {
        /* Construct a subscript box x when there is no superscript */
        script_first_glyph(c, &d->subscr, &script_f, &script_g);
        MathRun saved = *c->run;
        x = own(clean_box(c, &d->subscr, SUB_STYLE(c->style)));
        *c->run = saved;
        x->width = add32(x->width, script_space);
        if (shift_down < SUB1(c)) shift_down = SUB1(c);
        if (cur_new_math(c)) {
            clr = sub32(x->height, cur_constant(c, OTM_SUBSCRIPT_TOP_MAX));
        } else {
            clr = sub32(x->height, iabs(mul32(MATH_X_HEIGHT(c), 4)) / 5);
        }
        if (shift_down < clr) shift_down = clr;
        x->shift = shift_down;
        if (cur_new_math(c)) {
            attach_math_kern(c, hl, p, script_f, script_g, true, shift_down);
        }
    } else {
        /* Construct a superscript box x */
        script_first_glyph(c, &d->supscr, &script_f, &script_g);
        MathRun saved = *c->run;
        x = own(clean_box(c, &d->supscr, SUP_STYLE(c->style)));
        *c->run = saved;
        x->width = add32(x->width, script_space);
        if (c->style & 1) clr = SUP3(c);
        else if (c->style < TEXT_STYLE) clr = SUP1(c);
        else clr = SUP2(c);
        if (shift_up < clr) shift_up = clr;
        if (cur_new_math(c)) {
            clr = add32(x->depth, cur_constant(c, OTM_SUPERSCRIPT_BOTTOM_MIN));
        } else {
            clr = add32(x->depth, iabs(MATH_X_HEIGHT(c)) / 4);
        }
        if (shift_up < clr) shift_up = clr;
        if (cur_new_math(c) && d->subscr.type == MF_EMPTY) {
            sup_kern = attach_math_kern(c, hl, p, script_f, script_g, false, shift_up);
        }
        if (d->subscr.type == MF_EMPTY) x->shift = (int32_t)(0u - (uint32_t)shift_up);
        else {
            /* Construct a sub/superscript combination box x, with the superscript offset by delta */
            MathRun saved_sub = *c->run;
            script_first_glyph(c, &d->subscr, &script_f, &script_g);
            Node *y = own(clean_box(c, &d->subscr, SUB_STYLE(c->style)));
            *c->run = saved_sub;
            y->width = add32(y->width, script_space);
            if (shift_down < SUB2(c)) shift_down = SUB2(c);
            int32_t gap = sub32(sub32(shift_up, x->depth), sub32(y->height, shift_down));
            if (cur_new_math(c)) {
                clr = sub32(cur_constant(c, OTM_SUB_SUPERSCRIPT_GAP_MIN), gap);
            } else {
                clr = sub32(mul32(4, DEFAULT_RULE_THICKNESS(c)), gap);
            }
            if (clr > 0) {
                shift_down = add32(shift_down, clr);
                if (cur_new_math(c)) {
                    clr = sub32(cur_constant(c, OTM_SUPERSCRIPT_BOTTOM_MAX_WITH_SUBSCRIPT), sub32(shift_up, x->depth));
                } else {
                    clr = sub32(iabs(mul32(MATH_X_HEIGHT(c), 4)) / 5, sub32(shift_up, x->depth));
                }
                if (clr > 0) {
                    shift_up = add32(shift_up, clr);
                    shift_down = sub32(shift_down, clr);
                }
            }
            if (cur_new_math(c)) {
                /* (XeTeX kerns the superscript only when there is no subscript) */
                sub_kern = attach_math_kern(c, hl, p, script_f, script_g, true, shift_down);
            }
            x->shift = sub32(add32(sup_kern, delta), sub_kern);
            NodeVec v = {0};
            int32_t k = sub32(sub32(shift_up, x->depth), sub32(y->height, shift_down));
            nv_push(&v, x);
            nv_push(&v, new_kern_node(s, k, SUB_NORMAL));
            nv_push(&v, y);
            x = vpack_vec(s, &v, 0, ADDITIONAL);
            x->shift = shift_down;
        }
    }
    nv_push(hl, x);
}

static int32_t make_left_right(MC *c, Node *q, int style, int32_t max_d, int32_t max_h) {
    TexState *s = c->s;
    c->style = style;
    set_size_and_mu(c);
    int32_t delta2 = add32(max_d, AXIS_HEIGHT(c));
    int32_t delta1 = sub32(add32(max_h, max_d), delta2);
    if (delta2 > delta1) delta1 = delta2;
    int32_t delta = mul32(delta1 / 500, (int32_t)int_par(s, INT_DELIMITERFACTOR));
    delta2 = sub32(add32(delta1, delta1), (int32_t)dimen_par(s, DIMEN_DELIMITERSHORTFALL));
    if (delta < delta2) delta = delta2;
    nv_clear(&q->noad->hl);
    nv_push(&q->noad->hl, var_delimiter(c, &q->noad->ldel, c->size, delta));
    return q->type - (N_LEFT - N_OPEN);
}

static const char math_spacing[] =
    "02340001" "22*40001" "33**3**3" "44*04004" "00*00000" "02340001" "11*11111" "12341011";

/* height and depth of the box an hlist would make, without keeping the box */
static void list_extent(TexState *s, NodeVec *v, int32_t *h, int32_t *d) {
    NodeVec tmp = {0};
    for (size_t i = 0; i < v->count; ++i) nv_push(&tmp, node_retain(v->items[i]));
    Node *z = hpack_vec(s, &tmp, 0, ADDITIONAL);
    *h = z->height;
    *d = z->depth;
    node_release(z);
}

/* (the first character a noad of the outer list made has the column of the token that made the noad: cursor sync, 5.91) */
static void math_cols_push(MathCols *m, uint32_t at, uint32_t col) {
    if (m->n == m->cap) {
        uint32_t cap = 16;
        if (m->cap > 0) {
            cap = m->cap * 2;
        }
        m->at = xrealloc(m->at, 2 * (size_t)cap * sizeof *m->at);
        m->cap = cap;
    }
    m->at[2 * m->n] = at;
    m->at[2 * m->n + 1] = col;
    m->n += 1;
}

static NodeVec convert(MC *c, NodeList *mlist) {
    TexState *s = c->s;
    WL w = {0};
    NodeVec out = {0};
    if (mlist) for (uint32_t i = 0; i < mlist->count; ++i) wl_insert(&w, w.n, node_retain(mlist->items[i]));
    int style = c->style;
    bool penalties = c->penalties;
    Node *r = NULL;
    int r_type = N_OP;
    int32_t max_h = 0, max_d = 0;
    set_size_and_mu(c);
    for (size_t i = 0; i < w.n; ++i) {
        Node *q = w.a[i];
        int32_t delta = 0;
        if (q->type == N_CHAR || q->type > N_RIGHT) tex_fatal(s, "This can't happen (mlist1)");
    reswitch:
        delta = 0;
        switch (q->type) {
        case N_BIN:
            switch (r_type) {
            case N_BIN: case N_OP: case N_REL: case N_OPEN: case N_PUNCT: case N_LEFT:
                q->type = N_ORD;
                goto reswitch;
            default: break;
            }
            break;
        case N_REL: case N_CLOSE: case N_PUNCT: case N_RIGHT:
            if (r_type == N_BIN) r->type = N_ORD;
            if (q->type == N_RIGHT) goto done_with_noad;
            break;
        case N_LEFT: goto done_with_noad;
        case N_FRACTION: make_fraction(c, q); goto check_dimensions;
        case N_OP:
            delta = make_op(c, q);
            if (q->subtype == LIMITS_ON) goto check_dimensions;
            break;
        case N_ORD: make_ord(c, &w, i); break;
        case N_OPEN: case N_INNER: break;
        case N_RADICAL: make_radical(c, q); break;
        case N_OVER: make_over(c, q); break;
        case N_UNDER: make_under(c, q); break;
        case N_ACCENT: make_math_accent(c, q); break;
        case N_VCENTER: make_vcenter(c, q); break;
        case N_STYLE:
            c->style = q->subtype;
            set_size_and_mu(c);
            goto done_with_node;
        case N_CHOICE: {
            /* Change this node to a style node followed by the correct choice, then goto done_with_node */
            NodeList *p = q->noad->choice[c->style / 2];
            q->noad->choice[c->style / 2] = NULL;
            for (int k = 0; k < 4; ++k) nodelist_release(q->noad->choice[k]);
            free(q->noad);
            q->noad = NULL;
            q->type = N_STYLE;
            q->subtype = (uint8_t)c->style;
            q->width = 0;
            q->depth = 0;
            q->hashed = false;
            if (p) {
                for (uint32_t k = 0; k < p->count; ++k) wl_insert(&w, i + 1 + k, node_retain(p->items[k]));
                nodelist_release(p);
            }
            goto done_with_node;
        }
        case N_INS: case N_MARK: case N_ADJUST: case N_WHATSIT: case N_PENALTY: case N_DISC:
            goto done_with_node;
        case N_RULE:
            if (q->height > max_h) max_h = q->height;
            if (q->depth > max_d) max_d = q->depth;
            goto done_with_node;
        case N_GLUE:
            if (q->subtype == SUB_MU_GLUE) {
                long y = math_glue(s, q->b, c->mu);
                q->b = (int32_t)y;
                q->a = y == 0;
                q->subtype = SUB_NORMAL;
                q->hashed = false;
            } else if (c->size != TEXT_SIZE && q->subtype == SUB_COND_MATH_GLUE) {
                if (i + 1 < w.n && (w.a[i + 1]->type == N_GLUE || w.a[i + 1]->type == N_KERN)) wl_remove(&w, i + 1);
            }
            goto done_with_node;
        case N_KERN:
            math_kern_node(c, q, (int32_t)c->mu);
            goto done_with_node;
        default:
            tex_fatal(s, "This can't happen (mlist1)");
        }
        /* Convert nucleus(q) to an hlist and attach the sub/superscripts */
        {
            Noad *d = q->noad;
            NodeVec p = {0};
            switch (d->nucleus.type) {
            case MF_MATH_CHAR: case MF_MATH_TEXT_CHAR: {
                Cur a = fetch(c, &d->nucleus);
                if (a.native) {
                    /* XeTeX: a glyph node; the italic correction is the MATH table's (get_ot_math_ital_corr, 0 without one), none in
                     * the middle of a word of a text font; a kern unless there is a subscript */
                    Node *g = native_math_char(s, a.f, a.c);
                    delta = otfont_math_italic(s, a.f, g->chr);
                    nv_push(&p, g);
                    if (d->nucleus.type == MF_MATH_TEXT_CHAR && !new_math_font(s, a.f)) {
                        delta = 0;
                    }
                    if (d->subscr.type == MF_EMPTY && delta != 0) {
                        nv_push(&p, new_kern_node(s, delta, SUB_NORMAL));
                        delta = 0;
                    }
                } else if (a.i) {
                    delta = a.i->ic;
                    Node *ch = char_node(s, a.f, a.c);
                    nv_push(&p, ch);
                    if (d->nucleus.type == MF_MATH_TEXT_CHAR && fparam(s, a.f, 2) != 0) delta = 0;
                    if (d->subscr.type == MF_EMPTY && delta != 0) {
                        nv_push(&p, new_kern_node(s, delta, SUB_NORMAL));
                        delta = 0;
                    }
                }
                break;
            }
            case MF_EMPTY: break;
            case MF_SUB_BOX:
                nv_push(&p, d->nucleus.box);
                d->nucleus.box = NULL;
                break;
            case MF_SUB_MLIST: {
                MC sub = *c;
                sub.penalties = false;
                sub.cols = NULL;
                NodeList *ml = d->nucleus.list;
                d->nucleus.list = NULL;
                NodeVec inner = ml ? convert(&sub, ml) : (NodeVec){0};
                nodelist_release(ml);
                nv_push(&p, hpack_vec(s, &inner, 0, ADDITIONAL));
                break;
            }
            default: tex_fatal(s, "This can't happen (mlist2)");
            }
            nv_clear(&d->hl);
            free(d->hl.items);
            d->hl = p;
            if (d->subscr.type != MF_EMPTY || d->supscr.type != MF_EMPTY) make_scripts(c, q, delta);
        }
    check_dimensions:;
        {
            int32_t h, dd;
            list_extent(s, &q->noad->hl, &h, &dd);
            if (h > max_h) max_h = h;
            if (dd > max_d) max_d = dd;
        }
    done_with_noad:
        r = q;
        r_type = r->type;
        if (r_type == N_RIGHT) {
            r_type = N_LEFT;
            c->style = style;
            set_size_and_mu(c);
        }
    done_with_node:;
    }
    /* Convert a final bin_noad to an ord_noad */
    if (r_type == N_BIN) r->type = N_ORD;
    /* Make a second pass over the mlist, removing all noads and inserting the proper spacing and penalties */
    int r2 = 0;
    c->style = style;
    set_size_and_mu(c);
    for (size_t i = 0; i < w.n; ++i) {
        Node *q = w.a[i];
        int t = N_ORD, pen = INF_PENALTY;
        switch (q->type) {
        case N_OP: case N_OPEN: case N_CLOSE: case N_PUNCT: case N_INNER: t = q->type; break;
        case N_BIN: t = N_BIN; pen = (int)int_par(s, INT_BINOPPENALTY); break;
        case N_REL: t = N_REL; pen = (int)int_par(s, INT_RELPENALTY); break;
        case N_ORD: case N_VCENTER: case N_OVER: case N_UNDER: break;
        case N_RADICAL: case N_ACCENT: break;
        case N_FRACTION: break;                 /* pdfTeX spaces a generalized fraction as an ordinary atom, not as an inner one (found with a fraction spliced in by \mathchoice) */
        case N_LEFT: case N_RIGHT: t = make_left_right(c, q, style, max_d, max_h); break;
        case N_STYLE:
            c->style = q->subtype;
            set_size_and_mu(c);
            continue;
        case N_WHATSIT: case N_PENALTY: case N_RULE: case N_DISC: case N_ADJUST: case N_INS: case N_MARK: case N_GLUE: case N_KERN:
            nv_push(&out, q);
            w.a[i] = NULL;
            continue;
        default: tex_fatal(s, "This can't happen (mlist3)");
        }
        /* Append inter-element spacing based on r_type and t */
        if (r2 > 0) {
            int x = 0;
            switch (math_spacing[(r2 - N_ORD) * 8 + (t - N_ORD)]) {
            case '0': x = 0; break;
            case '1': x = c->style < SCRIPT_STYLE ? 1 : 0; break;
            case '2': x = 1; break;
            case '3': x = c->style < SCRIPT_STYLE ? 2 : 0; break;
            case '4': x = c->style < SCRIPT_STYLE ? 3 : 0; break;
            default: tex_fatal(s, "This can't happen (mlist4)");
            }
            if (x != 0) {
                long y = math_glue(s, (long)cell_get(s, CELL(REGION_MUGLUE, x == 1 ? MUGLUE_THINMUSKIP : x == 2 ? MUGLUE_MEDMUSKIP : MUGLUE_THICKMUSKIP)), c->mu);
                int param = x == 1 ? 15 : x == 2 ? 16 : 17;
                Node *z = new_glue_node(s, y, param + 1);
                z->a = y == 0;
                nv_push(&out, z);
            }
        }
        /* Append any new_hlist entries for q, and any appropriate penalties */
        if (q->noad) {
            bool col_noted = c->cols == NULL || q->noad->col == SYNC_COL_NONE;
            for (size_t k = 0; k < q->noad->hl.count; ++k) {
                const Node *x = q->noad->hl.items[k];
                if (!col_noted && (x->type == N_CHAR || x->type == N_LIGATURE || native_is_glyph(x))) {
                    math_cols_push(c->cols, (uint32_t)out.count, q->noad->col);
                    col_noted = true;
                }
                nv_push(&out, q->noad->hl.items[k]);
            }
            q->noad->hl.count = 0;
        }
        if (penalties && i + 1 < w.n && pen < INF_PENALTY) {
            int nt = w.a[i + 1]->type;
            if (nt != N_PENALTY && nt != N_REL) nv_push(&out, new_penalty_node(s, pen));
        }
        if (q->type == N_RIGHT) t = N_OPEN;
        r2 = t;
    }
    for (size_t i = 0; i < w.n; ++i) node_release(w.a[i]);
    free(w.a);
    return out;
}

/* ---- entry points ---- */

/* mlist_to_hlist for a finished formula: the list is consumed (the caller's reference is not) and the horizontal list returned. */
NodeVec math_to_hlist(TexState *s, NodeList *mlist, int style, bool penalties, MathCols *cols) {
    MathRun run = {0, false, false};
    MC c = {s, style, 0, 0, penalties, cols, &run};
    NodeVec out = convert(&c, mlist);
    if (s->unicode && run.fetched) {
        /* XeTeX's cur_f outlives the formula */
        cell_set(s, CELL(REGION_PSEUDO, PS_MATH_CUR_F), run.cur_f, true);
    }
    return out;
}

/* the parameters of the symbol and extension fonts that TeX checks before it typesets a formula */
int math_fonts_status(TexState *s) {
    /* XeTeX takes a font with a MATH table as the symbol or extension font, whatever its parameters: its layout comes from the table */
    for (int k = 0; k < 3; ++k) {
        long f = fam_fnt(s, 2, 16 * k);
        if ((long)cell_get(s, FONTPAR_CELL(f, FP_COUNT)) < 22 && !new_math_font(s, f)) {
            return 1;
        }
    }
    for (int k = 0; k < 3; ++k) {
        long f = fam_fnt(s, 3, 16 * k);
        if ((long)cell_get(s, FONTPAR_CELL(f, FP_COUNT)) < 13 && !new_math_font(s, f)) {
            return 2;
        }
    }
    return 0;
}

/* math_quad(text_size) */
long math_quad_text(TexState *s) {
    long f = fam_fnt(s, 2, TEXT_SIZE);
    if (new_math_font(s, f)) {
        return native_mathsy_param(s, f, 6);
    }
    return fparam(s, f, 6);
}
