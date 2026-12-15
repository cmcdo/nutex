/* Paragraphs: TeX's line breaker (tex.web parts 38-43 with e-TeX's last-line fit and penalty arrays).
 *
 * The algorithm is TeX's, step for step: the active list of feasible breakpoints with delta nodes, the passes
 * (pretolerance, tolerance, emergency stretch), demerits and fitness classes, looseness, hanging indentation and
 * \parshape, hyphenation of the next word at each glue on the later passes with the reconstitution of
 * ligatures and kerns, and post_line_break, which cuts the list into lines, packages them and appends them to the
 * enclosing vertical list with their penalties.
 *
 * The paragraph is held for the duration of the breaker as a doubly linked list of LN cells (each owns one
 * reference to an immutable Node) because hyphenation edits the list in the middle and the breaker keeps
 * pointers into it; all of that is scratch (struct LineBreak), freed at the end, by nest_reset after an unwind,
 * or by state_free. Nothing of it survives a command, so it is not interpreter state in the sense of rule 7. */
#include "tex.h"
#include "font.h"
#include "native.h"

#include <stdlib.h>
#include <string.h>

#define AWFUL_BAD 07777777777L
#define INF_BAD 10000L
#define EJECT_PENALTY (-10000L)
#define INF_PENALTY 10000L
#define MAX_HALFWORD 0xFFFFFFFL

enum { UNHYPHENATED = 0, HYPHENATED = 1, DELTA = 2 };
enum { VERY_LOOSE_FIT = 0, LOOSE_FIT, DECENT_FIT, TIGHT_FIT };
enum { SUB_AFTER = 1 };

static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }
static int32_t mul32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a * (uint32_t)b); }

/* sync: the line id whose material begins at n, or 0 (5.90); col: the column word of n (sync.c, 5.91), of a discretionary that of the
 * first character after it in the word */
typedef struct LN { struct LN *next, *prev; Node *n; uint32_t sync, col; } LN;

typedef struct Pas { struct Pas *link, *prev_break, *next_break; LN *cur_break; long serial; } Pas;

typedef struct Act {
    struct Act *link;
    uint8_t type, fitness;
    Pas *brk;
    long line;
    int32_t demerits, shortfall, glue;
    int32_t d[9];
} Act;

typedef struct Chunk { struct Chunk *next; } Chunk;
typedef struct { size_t isize; void *freelist; Chunk *chunks; size_t left; char *cur; } Pool;

static void *pool_alloc(Pool *p) {
    if (p->freelist) { void *x = p->freelist; p->freelist = *(void **)x; return x; }
    if (!p->left) {
        size_t n = 512;
        Chunk *c = xmalloc(sizeof(Chunk) + n * p->isize);
        c->next = p->chunks;
        p->chunks = c;
        p->cur = (char *)(c + 1);
        p->left = n;
    }
    void *x = p->cur;
    p->cur += p->isize;
    --p->left;
    return x;
}
static void pool_put(Pool *p, void *x) { *(void **)x = p->freelist; p->freelist = x; }
static void pool_free_all(Pool *p) {
    while (p->chunks) { Chunk *c = p->chunks; p->chunks = c->next; free(c); }
    p->freelist = NULL; p->cur = NULL; p->left = 0;
}

typedef struct LineBreak {
    TexState *s;
    Pool ln_pool, act_pool, pas_pool;
    LN temp_head;
    /* the break search */
    LN *cur_p;
    bool second_pass, final_pass;
    long threshold;
    long minimal_demerits[4]; long minimum_demerits;
    Pas *best_place[4]; long best_pl_line[4];
    int32_t disc_width;
    int32_t background[9], break_width[9], active_width[9], cur_active_width[9];
    int nw;                     /* the widths the search keeps: 6, or 8 with font expansion in the search (the last two are what the fonts can stretch and shrink) */
    ExpCtx expctx;
    int32_t disc_fs, disc_fh;   /* font stretch and shrink of the pre-break material of the discretionary being tried */
    bool no_shrink_error_yet;
    int32_t first_width, second_width, first_indent, second_indent;
    long last_special_line, easy_line;
    const TokList *par_shape;
    Act active;                 /* TeX's active == last_active */
    Pas *passive;
    LN *printed_node;
    long pass_number;
    Act *best_bet;
    long best_line, actual_looseness;
    long fewest_demerits;
    long prev_graf;
    /* e-TeX */
    bool do_last_line_fit;
    int32_t fill_width[3];
    int32_t best_pl_short[4], best_pl_glue[4];
    LN *last_line_fill;
    /* parameters, read once */
    long line_penalty, hyphen_penalty, ex_hyphen_penalty, adj_demerits, double_hyphen_demerits, final_hyphen_demerits;
    long looseness;
    /* hyphenation */
    int cur_lang, init_cur_lang, l_hyf, r_hyf, init_l_hyf, init_r_hyf;
    int hc[70], hu[70];
    uint32_t hcol[70];          /* the column word of hu[j] (5.91) */
    uint8_t hyf[70];
    int hn;
    LN *ha, *hb;
    long hf;
    int hyf_char, hyf_bchar;
    int hyphen_passed;
    NodeVec hold;
    Node **init_items; size_t init_count; bool init_lig, init_lft;
    bool tracing, diag_old;
    long protrude;              /* \\pdfprotrudechars (\\XeTeXprotrudechars in a Unicode document) at the start of the paragraph */
} LB;

void lb_free(TexState *s) {
    LB *b = s->lb;
    if (!b) return;
    nv_free(&b->hold);
    pool_free_all(&b->ln_pool); pool_free_all(&b->act_pool); pool_free_all(&b->pas_pool);
    free(b);
    s->lb = NULL;
}

/* ---- helpers ---- */

static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }
static long dimen_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_DIMEN, which)); }
static long glue_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_GLUE, which)); }

static LN *ln_new(LB *b, Node *owned) {
    LN *x = pool_alloc(&b->ln_pool);
    x->next = x->prev = NULL;
    x->n = owned;
    x->sync = 0;
    x->col = SYNC_COL_NONE;
    return x;
}
static void ln_free(LB *b, LN *x) { node_release(x->n); pool_put(&b->ln_pool, x); }

static LN *ln_after(LB *b, LN *after, Node *owned) {
    LN *x = ln_new(b, owned);
    x->next = after->next;
    x->prev = after;
    if (after->next) after->next->prev = x;
    after->next = x;
    return x;
}

/* frees the cells from `from` on (following next) */
static void ln_flush(LB *b, LN *from) {
    while (from) { LN *nx = from->next; ln_free(b, from); from = nx; }
}

/* a node we may change: itself when only we hold it, else a copy */
static Node *writable(Node *n) {
    if (n->refs == 1) { n->hashed = false; return n; }
    Node *c = node_clone(n);
    node_release(n);
    return c;
}

#define IS_CHAR(x) ((x)->n->type == N_CHAR)
#define TYPE(x) ((x)->n->type)

static int32_t char_wd(TexState *s, const Node *n) {
    const CharInfo *ci = font_info_of(font_of(s, n->font), n->chr);
    return ci ? ci->wd : 0;
}

/* the width of a node that may sit in a discretionary or its replacement text */
static int32_t disc_node_width(LB *b, const Node *p, const char *what) {
    switch (p->type) {
    case N_CHAR: case N_LIGATURE: return char_wd(b->s, p);
    case N_HLIST: case N_VLIST: case N_RULE: case N_KERN: return p->width;
    case N_WHATSIT:
        if (native_has_width(p)) {
            return p->width;
        }
        tex_fatal(b->s, "This can't happen (%s)", what);
        return 0;
    default: tex_fatal(b->s, "This can't happen (%s)", what); return 0;
    }
}

static void disc_node_fonts(LB *b, const Node *p, const Node *prev, const Node *next, int32_t *fs, int32_t *fh) {
    int32_t stretch = 0;
    int32_t shrink = 0;
    if (p->type == N_CHAR || p->type == N_LIGATURE) {
        expand_check_font(b->s, &b->expctx, p->font);
        stretch = char_expand_stretch(b->s, p->font, p->chr);
        shrink = char_expand_shrink(b->s, p->font, p->chr);
    } else if (p->type == N_KERN && p->subtype == SUB_NORMAL && prev && next &&
               (prev->type == N_CHAR || prev->type == N_LIGATURE) &&
               (next->type == N_CHAR || next->type == N_LIGATURE)) {
        stretch = kern_expand_stretch(b->s, prev, next, p->width);
        shrink = kern_expand_shrink(b->s, prev, next, p->width);
    }
    *fs = add32(*fs, stretch);
    *fh = add32(*fh, shrink);
}

static void check_shrinkage_glue(LB *b, long *spec_index) {
    GlueSpec g = glue_get(b->s, *spec_index);
    if (g.shrink_order != 0 && g.shrink != 0) {
        TexState *s = b->s;
        if (b->no_shrink_error_yet) {
            b->no_shrink_error_yet = false;
            if (b->tracing) end_diagnostic(s, true, b->diag_old);
            print_err(s, "Infinite glue shrinkage found in a paragraph");
            error_end(s);
            if (b->tracing) b->diag_old = begin_diagnostic(s);
        }
        g.shrink_order = 0;
        *spec_index = glue_new(s, g);
    }
}

static void char_fonts(LB *b, const Node *p) {
    expand_check_font(b->s, &b->expctx, p->font);
    b->active_width[7] = add32(b->active_width[7], char_expand_stretch(b->s, p->font, p->chr));
    b->active_width[8] = add32(b->active_width[8], char_expand_shrink(b->s, p->font, p->chr));
}

/* A nearest-step choice leaves at most half one expansion quantum. */
static int32_t half_step(int32_t f, long step, long lim) {
    if (step <= 0 || lim <= 0) {
        return 0;
    }
    return f / (2 * (lim / step));
}

/* ---- tracing ---- */

static void print_list_range(LB *b, LN *from_excl, LN *to_incl) {
    NodeVec tmp = {0};
    for (LN *x = from_excl->next; x; x = x->next) {
        nv_push(&tmp, x->n);
        if (x == to_incl) break;
    }
    short_display_nodes(b->s, tmp.items, tmp.count);
    free(tmp.items);
}

/* ---- protrusion (pdfTeX): the character at each margin of a line ---- */

static const Node *ln_prot_left(LB *b, LN *l, bool d) {
    while (l) {
        const Node *node = l->n;
        if (d) {
            if (node->type == N_GLUE || node->type == N_PENALTY || node->type == N_MATH ||
                (node->type == N_KERN && node->subtype != SUB_NORMAL)) {
                l = l->next;
                continue;
            }
            d = false;
        }
        int category = pc_class(b->s, node);
        if (category == PC_CHAR) {
            return node;
        }
        if (category == PC_STOP) {
            return NULL;
        }
        if (category == PC_BOX) {
            bool transparent;
            const Node *found = pc_search_left(b->s, node->list->items, node->list->count, &transparent);
            if (!transparent) {
                return found;
            }
        }
        l = l->next;
    }
    return NULL;
}

static const Node *ln_prot_right(LB *b, LN *r, const LN *stop) {
    while (r && r != stop && r != &b->temp_head) {
        const Node *node = r->n;
        int category = pc_class(b->s, node);
        if (category == PC_CHAR) {
            return node;
        }
        if (category == PC_STOP) {
            return NULL;
        }
        if (category == PC_BOX) {
            bool transparent;
            const Node *found = pc_search_right(b->s, node->list->items, node->list->count, &transparent);
            if (!transparent) {
                return found;
            }
        }
        r = r->prev;
    }
    return NULL;
}

/* Read the two virtual edges of a candidate without modifying the paragraph.
 * A chosen discretionary contributes post text on the left and pre text on
 * the right; its replacement nodes belong to neither of those edges. */
static void candidate_edges(LB *b, const Act *active, LN *end, const Node **left, const Node **right) {
    LN *begin = b->temp_head.next;
    LN *previous = NULL;
    bool discard = true;
    *left = NULL;
    *right = NULL;
    if (active->brk) {
        previous = active->brk->cur_break;
    }
    if (previous) {
        begin = previous->next;
        discard = true;
        if (TYPE(previous) == N_DISC) {
            for (int i = 0; begin && i < previous->n->subtype; ++i) {
                begin = begin->next;
            }
            const NodeList *post = previous->n->list2;
            if (post && post->count) {
                bool transparent;
                *left = pc_search_left(b->s, post->items, post->count, &transparent);
                if (!transparent) {
                    goto right_edge;
                }
                discard = false;
            }
        }
    }
    *left = ln_prot_left(b, begin, discard);
right_edge:
    if (end && TYPE(end) == N_DISC && end->n->list) {
        bool transparent;
        *right = pc_search_right(b->s, end->n->list->items, end->n->list->count, &transparent);
        if (!transparent) {
            return;
        }
    }
    LN *last;
    if (end) {
        last = end->prev;
    } else {
        last = begin;
        while (last && last->next) {
            last = last->next;
        }
    }
    *right = ln_prot_right(b, last, previous);
}

/* The font at the limit of font f's expansion that do_subst_font gives character c for ex_ratio = +1000 (direction 1) or -1000
 * (direction -1): its ratio, 0 when the character stays in f (pdfTeX's ext_xn_over_d and fix_expand_value). */
static long margin_limit_ratio(TexState *s, long f, int c, int direction) {
    long step = (long)cell_get(s, FONTEXP_CELL(f, FX_STEP));
    if (step == 0) {
        return 0;
    }
    long ef = (long)cell_get(s, FONTEF_CELL(f, c));
    if (ef == 0) {
        return 0;
    }
    long limit = 0;
    if (direction > 0) {
        limit = (long)cell_get(s, FONTEXP_CELL(f, FX_STRETCH));
    } else {
        limit = (long)cell_get(s, FONTEXP_CELL(f, FX_SHRINK));
    }
    if (limit == 0) {
        return 0;
    }
    int64_t num = (int64_t)1000 * ef * limit;
    int64_t den = 1000000;
    long e = (long)((2 * num + den) / (2 * den));
    if (e == 0) {
        return 0;
    }
    if (e > limit) {
        e = limit;
    } else if (e % step > 0) {
        e = (e * 2 + step) / (2 * step) * step;
    }
    if (direction > 0) {
        return e;
    }
    return -e;
}

/* pdfTeX's "Calculate variations of marginal kerns" for the character at one margin (cal_margin_kern_var): the character in the
 * fonts at its expansion limits, its left protrusion there subtracted from its left protrusion in its own font (the left one on
 * both sides). A character node has the same protrusion in every instance, so only a ligature counts: pdfTeX hands
 * char_pw the ligature's character word, which is not a character node, so the protrusion "in its own font" is 0. The fonts the
 * character is looked up in are not claimed (font_expansion_claim): the oracle's names show none (arXiv 2611.10948). */
static void margin_kern_variation(LB *b, const Node *edge, int32_t *stretch, int32_t *shrink) {
    if (edge == NULL) {
        return;
    }
    if (edge->type != N_CHAR && edge->type != N_LIGATURE) {
        return;
    }
    TexState *s = b->s;
    long f = font_base(s, edge->font);
    int32_t own = 0;
    int32_t expanded = char_protrusion(s, edge, 0);
    if (edge->type == N_CHAR) {
        own = expanded;
    }
    long up = margin_limit_ratio(s, f, edge->chr, 1);
    if (up != 0) {
        *stretch = add32(*stretch, sub32(own, expanded));
    }
    long down = margin_limit_ratio(s, f, edge->chr, -1);
    if (down != 0) {
        *shrink = add32(*shrink, sub32(expanded, own));
    }
}

static int32_t candidate_protrusion_sum(LB *b, const Act *r, LN *cur_p, const Node **left_edge, const Node **right_edge) {
    const Node *left;
    const Node *right;
    candidate_edges(b, r, cur_p, &left, &right);
    *left_edge = left;
    *right_edge = right;
    int32_t width = 0;
    if (left) {
        width = char_protrusion(b->s, left, 0);
    }
    if (right) {
        width = add32(width, char_protrusion(b->s, right, 1));
    }
    return width;
}

/* ---- try_break ---- */

static void try_break(LB *b, long pi, int break_type) {
    TexState *s = b->s;
    Act *r, *prev_r, *prev_prev_r = NULL;
    long old_l = 0;
    bool no_break_yet = true;
    bool node_r_stays_active;
    int32_t line_width = 0;
    int fit_class = DECENT_FIT;
    long bd;
    int32_t d;
    bool artificial_demerits;
    int32_t shortfall, g = 0;
    LN *cur_p = b->cur_p;

    if (labs(pi) >= INF_PENALTY) {
        if (pi > 0) goto exit_;
        pi = EJECT_PENALTY;
    }
    prev_r = &b->active;
    for (int k = 1; k <= 6; ++k) b->cur_active_width[k] = b->active_width[k];
    if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->cur_active_width[k] = b->active_width[k];
    for (;;) {
    continue_:
        r = prev_r->link;
        if (r->type == DELTA) {
            for (int k = 1; k <= 6; ++k) b->cur_active_width[k] = add32(b->cur_active_width[k], r->d[k]);
            if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->cur_active_width[k] = add32(b->cur_active_width[k], r->d[k]);
            prev_prev_r = prev_r;
            prev_r = r;
            goto continue_;
        }
        {
            long l = r->line;
            if (l > old_l) {
                if (b->minimum_demerits < AWFUL_BAD && (old_l != b->easy_line || r == &b->active)) {
                    /* Create new active nodes for the best feasible breaks just found */
                    if (no_break_yet) {
                        /* Compute the values of break_width */
                        no_break_yet = false;
                        for (int k = 1; k <= 6; ++k) b->break_width[k] = b->background[k];
                        if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->break_width[k] = b->background[k];
                        LN *sn = cur_p;
                        if (break_type > UNHYPHENATED && cur_p != NULL) {
                            /* Compute the discretionary break_width values */
                            const Node *dn = cur_p->n;
                            long t = dn->subtype;
                            LN *v = cur_p;
                            while (t > 0) {
                                --t;
                                v = v->next;
                                b->break_width[1] = sub32(b->break_width[1], disc_node_width(b, v->n, "disc1"));
                                if (b->nw > 6) {
                                    int32_t fs = 0, fh = 0;
                                    disc_node_fonts(b, v->n, v->prev ? v->prev->n : NULL, v->next ? v->next->n : NULL, &fs, &fh);
                                    b->break_width[7] = sub32(b->break_width[7], fs);
                                    b->break_width[8] = sub32(b->break_width[8], fh);
                                }
                            }
                            if (dn->list2)
                                for (uint32_t i = 0; i < dn->list2->count; ++i) {
                                    b->break_width[1] = add32(b->break_width[1], disc_node_width(b, dn->list2->items[i], "disc2"));
                                    if (b->nw > 6) {
                                        int32_t fs = 0, fh = 0;
                                        disc_node_fonts(b, dn->list2->items[i], i ? dn->list2->items[i - 1] : NULL, i + 1 < dn->list2->count ? dn->list2->items[i + 1] : NULL, &fs, &fh);
                                        b->break_width[7] = add32(b->break_width[7], fs);
                                        b->break_width[8] = add32(b->break_width[8], fh);
                                    }
                                }
                            b->break_width[1] = add32(b->break_width[1], b->disc_width);
                            if (b->nw > 6) {
                                b->break_width[7] = add32(b->break_width[7], b->disc_fs);
                                b->break_width[8] = add32(b->break_width[8], b->disc_fh);
                            }
                            sn = dn->list2 == NULL ? v->next : NULL;
                        }
                        while (sn != NULL) {
                            const Node *sp = sn->n;
                            if (sp->type == N_CHAR) break;
                            if (sp->type == N_GLUE) {
                                GlueSpec v = glue_get(s, sp->b);
                                b->break_width[1] = sub32(b->break_width[1], v.width);
                                b->break_width[2 + v.stretch_order] = sub32(b->break_width[2 + v.stretch_order], v.stretch);
                                b->break_width[6] = sub32(b->break_width[6], v.shrink);
                            } else if (sp->type == N_PENALTY) {
                            } else if (sp->type == N_MATH) b->break_width[1] = sub32(b->break_width[1], sp->width);
                            else if (sp->type == N_KERN) {
                                if (sp->subtype != SUB_EXPLICIT) break;
                                b->break_width[1] = sub32(b->break_width[1], sp->width);
                            } else break;
                            sn = sn->next;
                        }
                    }
                    /* Insert a delta node to prepare for breaks at cur_p */
                    if (prev_r->type == DELTA) {
                        for (int k = 1; k <= 6; ++k)
                            prev_r->d[k] = add32(sub32(prev_r->d[k], b->cur_active_width[k]), b->break_width[k]);
                        if (b->nw > 6) for (int k = 7; k <= 8; ++k)
                            prev_r->d[k] = add32(sub32(prev_r->d[k], b->cur_active_width[k]), b->break_width[k]);
                    } else if (prev_r == &b->active) {
                        for (int k = 1; k <= 6; ++k) b->active_width[k] = b->break_width[k];
                        if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->active_width[k] = b->break_width[k];
                    } else {
                        Act *q = pool_alloc(&b->act_pool);
                        memset(q, 0, sizeof *q);
                        q->link = r;
                        q->type = DELTA;
                        for (int k = 1; k <= 6; ++k) q->d[k] = sub32(b->break_width[k], b->cur_active_width[k]);
                        if (b->nw > 6) for (int k = 7; k <= 8; ++k) q->d[k] = sub32(b->break_width[k], b->cur_active_width[k]);
                        prev_r->link = q;
                        prev_prev_r = prev_r;
                        prev_r = q;
                    }
                    if (labs(b->adj_demerits) >= AWFUL_BAD - b->minimum_demerits) b->minimum_demerits = AWFUL_BAD - 1;
                    else b->minimum_demerits += labs(b->adj_demerits);
                    for (fit_class = VERY_LOOSE_FIT; fit_class <= TIGHT_FIT; ++fit_class) {
                        if (b->minimal_demerits[fit_class] <= b->minimum_demerits) {
                            /* Insert a new active node from best_place[fit_class] to cur_p */
                            Pas *q = pool_alloc(&b->pas_pool);
                            q->link = b->passive;
                            b->passive = q;
                            q->cur_break = cur_p;
                            ++b->pass_number;
                            q->serial = b->pass_number;
                            q->prev_break = b->best_place[fit_class];
                            q->next_break = NULL;
                            Act *a = pool_alloc(&b->act_pool);
                            memset(a, 0, sizeof *a);
                            a->brk = q;
                            a->line = b->best_pl_line[fit_class] + 1;
                            a->fitness = (uint8_t)fit_class;
                            a->type = (uint8_t)break_type;
                            a->demerits = (int32_t)b->minimal_demerits[fit_class];
                            if (b->do_last_line_fit) {
                                a->shortfall = b->best_pl_short[fit_class];
                                a->glue = b->best_pl_glue[fit_class];
                            }
                            a->link = r;
                            prev_r->link = a;
                            prev_r = a;
                            if (b->tracing) {
                                print_nl(s, "@@");
                                print_int(s, b->passive->serial);
                                print_str(s, ": line ");
                                print_int(s, a->line - 1);
                                print_char(s, '.');
                                print_int(s, fit_class);
                                if (break_type == HYPHENATED) print_char(s, '-');
                                print_str(s, " t=");
                                print_int(s, a->demerits);
                                if (b->do_last_line_fit) {
                                    print_str(s, " s=");
                                    print_scaled(s, a->shortfall);
                                    if (cur_p == NULL) print_str(s, " a="); else print_str(s, " g=");
                                    print_scaled(s, a->glue);
                                }
                                print_str(s, " -> @@");
                                if (b->passive->prev_break == NULL) print_char(s, '0');
                                else print_int(s, b->passive->prev_break->serial);
                            }
                        }
                        b->minimal_demerits[fit_class] = AWFUL_BAD;
                    }
                    b->minimum_demerits = AWFUL_BAD;
                    /* Insert a delta node to prepare for the next active node */
                    if (r != &b->active) {
                        Act *q = pool_alloc(&b->act_pool);
                        memset(q, 0, sizeof *q);
                        q->link = r;
                        q->type = DELTA;
                        for (int k = 1; k <= 6; ++k) q->d[k] = sub32(b->cur_active_width[k], b->break_width[k]);
                        if (b->nw > 6) for (int k = 7; k <= 8; ++k) q->d[k] = sub32(b->cur_active_width[k], b->break_width[k]);
                        prev_r->link = q;
                        prev_prev_r = prev_r;
                        prev_r = q;
                    }
                }
                if (r == &b->active) goto exit_;
                /* Compute the new line width */
                if (l > b->easy_line) {
                    line_width = b->second_width;
                    old_l = MAX_HALFWORD - 1;
                } else {
                    old_l = l;
                    if (l > b->last_special_line) line_width = b->second_width;
                    else if (b->par_shape == NULL) line_width = b->first_width;
                    else line_width = (int32_t)b->par_shape->tokens[2 * l];
                }
            }
        }
        /* Consider a demerit for a line from r to cur_p */
        artificial_demerits = false;
        shortfall = sub32(line_width, b->cur_active_width[1]);
        const Node *left_edge = NULL;
        const Node *right_edge = NULL;
        if (b->protrude > 1) {
            shortfall = add32(shortfall, candidate_protrusion_sum(b, r, cur_p, &left_edge, &right_edge));
        }
        if (b->nw > 6 && shortfall != 0) {
            int32_t stretch = b->cur_active_width[7];
            int32_t shrink = b->cur_active_width[8];
            if (b->protrude > 1) {
                int32_t margin_stretch = 0;
                int32_t margin_shrink = 0;
                margin_kern_variation(b, left_edge, &margin_stretch, &margin_shrink);
                margin_kern_variation(b, right_edge, &margin_stretch, &margin_shrink);
                stretch = add32(stretch, margin_stretch);
                shrink = add32(shrink, margin_shrink);
            }
            if (shortfall > 0 && stretch > 0) {
                if (shortfall > stretch) {
                    shortfall = sub32(shortfall, stretch);
                } else {
                    shortfall = half_step(stretch, b->expctx.step, b->expctx.max_stretch);
                }
            } else if (shortfall < 0 && shrink > 0) {
                if (-shortfall > shrink) {
                    shortfall = add32(shortfall, shrink);
                } else {
                    shortfall = -half_step(shrink, b->expctx.step, b->expctx.max_shrink);
                }
            }
        }
        if (shortfall > 0) {
            if (b->cur_active_width[3] != 0 || b->cur_active_width[4] != 0 || b->cur_active_width[5] != 0) {
                if (b->do_last_line_fit) {
                    if (cur_p == NULL) {
                        /* Perform computations for last line and goto found */
                        if (r->shortfall == 0 || r->glue <= 0) goto not_found;
                        if (b->cur_active_width[3] != b->fill_width[0] || b->cur_active_width[4] != b->fill_width[1] ||
                            b->cur_active_width[5] != b->fill_width[2])
                            goto not_found;
                        if (r->shortfall > 0) g = b->cur_active_width[2];
                        else g = b->cur_active_width[6];
                        if (g <= 0) goto not_found;
                        s->arith_error = false;
                        g = (int32_t)tex_fract(s, g, r->shortfall, r->glue, MAX_DIMEN);
                        if (int_par(s, INT_LASTLINEFIT) < 1000) g = (int32_t)tex_fract(s, g, int_par(s, INT_LASTLINEFIT), 1000, MAX_DIMEN);
                        if (s->arith_error) g = r->shortfall > 0 ? (int32_t)MAX_DIMEN : -(int32_t)MAX_DIMEN;
                        if (g > 0) {
                            /* the badness of the last line for stretching */
                            if (g > shortfall) g = shortfall;
                            if (g > 7230584 && b->cur_active_width[2] < 1663497) { bd = INF_BAD; fit_class = VERY_LOOSE_FIT; goto found; }
                            bd = badness(g, b->cur_active_width[2]);
                            fit_class = bd > 12 ? (bd > 99 ? VERY_LOOSE_FIT : LOOSE_FIT) : DECENT_FIT;
                            goto found;
                        } else if (g < 0) {
                            /* the badness of the last line for shrinking */
                            if (-g > b->cur_active_width[6]) g = -b->cur_active_width[6];
                            bd = badness(-g, b->cur_active_width[6]);
                            fit_class = bd > 12 ? TIGHT_FIT : DECENT_FIT;
                            goto found;
                        }
                    not_found:;
                    }
                    shortfall = 0;
                }
                bd = 0;
                fit_class = DECENT_FIT;
            } else {
                if (shortfall > 7230584 && b->cur_active_width[2] < 1663497) {
                    bd = INF_BAD;
                    fit_class = VERY_LOOSE_FIT;
                } else {
                    bd = badness(shortfall, b->cur_active_width[2]);
                    fit_class = bd > 12 ? (bd > 99 ? VERY_LOOSE_FIT : LOOSE_FIT) : DECENT_FIT;
                }
            }
        } else {
            if (-shortfall > b->cur_active_width[6]) bd = INF_BAD + 1;
            else bd = badness(-shortfall, b->cur_active_width[6]);
            fit_class = bd > 12 ? TIGHT_FIT : DECENT_FIT;
        }
        if (b->do_last_line_fit) {
            /* Adjust the additional data for last line */
            if (cur_p == NULL) shortfall = 0;
            if (shortfall > 0) g = b->cur_active_width[2];
            else if (shortfall < 0) g = b->cur_active_width[6];
            else g = 0;
        }
    found:
        if (bd > INF_BAD || pi == EJECT_PENALTY) {
            /* Prepare to deactivate node r, and goto deactivate unless there is a reason to consider lines of text
             * from r to cur_p */
            if (b->final_pass && b->minimum_demerits == AWFUL_BAD && r->link == &b->active && prev_r == &b->active)
                artificial_demerits = true;
            else if (bd > b->threshold) goto deactivate;
            node_r_stays_active = false;
        } else {
            prev_r = r;
            if (bd > b->threshold) goto continue_;
            node_r_stays_active = true;
        }
        /* Record a new feasible break */
        if (artificial_demerits) d = 0;
        else {
            /* Compute the demerits, d, from r to cur_p */
            d = (int32_t)(b->line_penalty + bd);
            if (labs(d) >= 10000) d = 100000000;
            else d = mul32(d, d);
            if (pi != 0) {
                if (pi > 0) d = add32(d, (int32_t)(pi * pi));
                else if (pi > EJECT_PENALTY) d = sub32(d, (int32_t)(pi * pi));
            }
            if (break_type == HYPHENATED && r->type == HYPHENATED) {
                if (cur_p != NULL) d = add32(d, (int32_t)b->double_hyphen_demerits);
                else d = add32(d, (int32_t)b->final_hyphen_demerits);
            }
            if (abs(fit_class - r->fitness) > 1) d = add32(d, (int32_t)b->adj_demerits);
        }
        if (b->tracing) {
            /* Print a symbolic description of this feasible break */
            if (b->printed_node != cur_p) {
                print_nl(s, "");
                if (cur_p == NULL) print_list_range(b, b->printed_node, NULL);
                else {
                    print_nl(s, "");
                    print_list_range(b, b->printed_node, cur_p);
                }
                b->printed_node = cur_p;
            }
            print_nl(s, "@");
            if (cur_p == NULL) print_esc_lit(s, "par");
            else if (TYPE(cur_p) != N_GLUE) {
                if (TYPE(cur_p) == N_PENALTY) print_esc_lit(s, "penalty");
                else if (TYPE(cur_p) == N_DISC) print_esc_lit(s, "discretionary");
                else if (TYPE(cur_p) == N_KERN) print_esc_lit(s, "kern");
                else print_esc_lit(s, "math");
            }
            print_str(s, " via @@");
            if (r->brk == NULL) print_char(s, '0');
            else print_int(s, r->brk->serial);
            print_str(s, " b=");
            if (bd > INF_BAD) print_char(s, '*'); else print_int(s, bd);
            print_str(s, " p=");
            print_int(s, pi);
            print_str(s, " d=");
            if (artificial_demerits) print_char(s, '*'); else print_int(s, d);
        }
        d = add32(d, r->demerits);
        if (d <= b->minimal_demerits[fit_class]) {
            b->minimal_demerits[fit_class] = d;
            b->best_place[fit_class] = r->brk;
            b->best_pl_line[fit_class] = r->line;
            if (b->do_last_line_fit) {
                b->best_pl_short[fit_class] = shortfall;
                b->best_pl_glue[fit_class] = g;
            }
            if (d < b->minimum_demerits) b->minimum_demerits = d;
        }
        if (node_r_stays_active) goto continue_;
    deactivate:
        /* Deactivate node r */
        prev_r->link = r->link;
        pool_put(&b->act_pool, r);
        if (prev_r == &b->active) {
            /* Update the active widths, since the first active node has been deleted */
            r = b->active.link;
            if (r->type == DELTA) {
                for (int k = 1; k <= 6; ++k) b->active_width[k] = add32(b->active_width[k], r->d[k]);
                if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->active_width[k] = add32(b->active_width[k], r->d[k]);
                for (int k = 1; k <= 6; ++k) b->cur_active_width[k] = b->active_width[k];
                if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->cur_active_width[k] = b->active_width[k];
                b->active.link = r->link;
                pool_put(&b->act_pool, r);
            }
        } else if (prev_r->type == DELTA) {
            r = prev_r->link;
            if (r == &b->active) {
                for (int k = 1; k <= 6; ++k) b->cur_active_width[k] = sub32(b->cur_active_width[k], prev_r->d[k]);
                if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->cur_active_width[k] = sub32(b->cur_active_width[k], prev_r->d[k]);
                prev_prev_r->link = &b->active;
                pool_put(&b->act_pool, prev_r);
                prev_r = prev_prev_r;
            } else if (r->type == DELTA) {
                for (int k = 1; k <= 6; ++k) b->cur_active_width[k] = add32(b->cur_active_width[k], r->d[k]);
                if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->cur_active_width[k] = add32(b->cur_active_width[k], r->d[k]);
                for (int k = 1; k <= 6; ++k) prev_r->d[k] = add32(prev_r->d[k], r->d[k]);
                if (b->nw > 6) for (int k = 7; k <= 8; ++k) prev_r->d[k] = add32(prev_r->d[k], r->d[k]);
                prev_r->link = r->link;
                pool_put(&b->act_pool, r);
            }
        }
    }
exit_:
    if (b->tracing && cur_p == b->printed_node && cur_p != NULL && TYPE(cur_p) == N_DISC) {
        long t = cur_p->n->subtype;
        while (t > 0) { --t; b->printed_node = b->printed_node->next; }
    }
}

/* ---- hyphenation (tex.web parts 40-43) ---- */

static int lc_code(LB *b, int c) { return hyph_lc_code(b->s, b->cur_lang, c); }

static void adv_past_whatsit(LB *b, const Node *w) {
    if (w->subtype == WS_LANGUAGE) {
        b->cur_lang = w->a;
        b->l_hyf = w->width;
        b->r_hyf = w->height;
    }
}

typedef struct { int c; Node *lp; } LigStk;

/* tex.web part 41: appends to b->hold the nodes for the characters hu[j..] (as far as one cursor move
 * goes), returning the index of the last character consumed. */
static int reconstitute(LB *b, int j, int n, int bchar, int hchar) {
    TexState *s = b->s;
    const Font *F = font_of(s, b->hf);
    long hf = b->hf;
    Value nolig_v = cell_get(s, FONTEXP_CELL(hf, FX_NOLIG));
    NodeVec *H = &b->hold;
    int cur_l, cur_r = 0, cur_rh = 0, test_char;
    size_t cur_q;
    int32_t w = 0;
    long k;
    const LigKern *q;
    bool ligature_present = false, lft_hit = false, rt_hit = false;
    LigStk stk_buf[16], *stk = stk_buf;
    size_t nstk = 0, stk_cap = 16;

#define STK_PUSH(item) do { \
        if (nstk == stk_cap) { \
            LigStk *bigger = xmalloc(stk_cap * 2 * sizeof *bigger); \
            memcpy(bigger, stk, nstk * sizeof *bigger); \
            if (stk != stk_buf) free(stk); \
            stk = bigger; stk_cap *= 2; \
        } \
        stk[nstk++] = (item); } while (0)
#define SET_CUR_R do { \
        cur_r = j < n ? b->hu[j + 1] : bchar; \
        cur_rh = (b->hyf[j] & 1) ? hchar : NON_CHAR; } while (0)
#define WRAP_LIG(rt) do { \
        if (ligature_present) { \
            Node *p_ = node_new(&s->nodes, N_LIGATURE); \
            p_->font = (uint16_t)hf; p_->chr = (uint16_t)cur_l; \
            p_->list = nv_freeze_range(H, cur_q); \
            if (lft_hit) { p_->subtype = 2; lft_hit = false; } \
            if ((rt) && nstk == 0) { ++p_->subtype; rt_hit = false; } \
            nv_push(H, p_); ligature_present = false; } } while (0)
#define POP_LIG_STACK do { \
        if (stk[nstk - 1].lp) { nv_push(H, stk[nstk - 1].lp); ++j; } \
        --nstk; \
        if (nstk == 0) SET_CUR_R; else cur_r = stk[nstk - 1].c; } while (0)

    nv_clear(H);
    b->hyphen_passed = 0;
    /* Set up data structures with the cursor following position j */
    cur_l = b->hu[j];
    cur_q = H->count;
    if (j == 0) {
        ligature_present = b->init_lig;
        if (ligature_present) lft_hit = b->init_lft;
        for (size_t i = 0; i < b->init_count; ++i) nv_push(H, char_node(s, hf, b->init_items[i]->chr));
    } else if (cur_l < NON_CHAR) nv_push(H, char_node(s, hf, cur_l));
    SET_CUR_R;

continue_:
    /* If there's a ligature or kern at the cursor position, update the data structures, possibly advancing j */
    if (cur_l == NON_CHAR) {
        k = F->bchar_label;
        if (k < 0) goto done;
        q = &F->lk[k];
    } else {
        const CharInfo *ci = font_info_of(F, cur_l);
        if (!ci || ci->tag != LIG_TAG || font_tag_cleared_with(s, b->hf, nolig_v, cur_l)) goto done;
        k = ci->rem;
        q = &F->lk[k];
        if (q->skip > 128) { k = 256 * q->op + q->rem; q = &F->lk[k]; }
    }
    test_char = cur_rh < NON_CHAR ? cur_rh : cur_r;
    for (;;) {
        if (q->next == test_char && q->skip <= 128) {
            if (cur_rh < NON_CHAR) {
                b->hyphen_passed = j;
                hchar = NON_CHAR;
                cur_rh = NON_CHAR;
                goto continue_;
            }
            if (hchar < NON_CHAR && (b->hyf[j] & 1)) { b->hyphen_passed = j; hchar = NON_CHAR; }
            if (q->op < 128) {
                /* Carry out a ligature replacement */
                if (cur_l == NON_CHAR) lft_hit = true;
                if (j == n && nstk == 0) rt_hit = true;
                switch (q->op) {
                case 1: case 5:
                    cur_l = q->rem;
                    ligature_present = true;
                    break;
                case 2: case 6:
                    cur_r = q->rem;
                    if (nstk > 0) stk[nstk - 1].c = cur_r;
                    else {
                        LigStk item = {cur_r, NULL};
                        if (j == n) bchar = NON_CHAR;
                        else item.lp = char_node(s, hf, b->hu[j + 1]);
                        STK_PUSH(item);
                    }
                    break;
                case 3: {
                    cur_r = q->rem;
                    LigStk item = {cur_r, NULL};
                    STK_PUSH(item);
                    break;
                }
                case 7: case 11:
                    WRAP_LIG(false);
                    cur_q = H->count;
                    cur_l = q->rem;
                    ligature_present = true;
                    break;
                default:
                    cur_l = q->rem;
                    ligature_present = true;
                    if (nstk > 0) { POP_LIG_STACK; }
                    else if (j == n) goto done;
                    else {
                        nv_push(H, char_node(s, hf, cur_r));
                        ++j;
                        SET_CUR_R;
                    }
                    break;
                }
                if (q->op > 4 && q->op != 7) goto done;
                goto continue_;
            }
            w = F->kerns[256 * (q->op - 128) + q->rem];
            goto done;
        }
        if (q->skip >= 128) {
            if (cur_rh == NON_CHAR) goto done;
            cur_rh = NON_CHAR;
            goto continue_;
        }
        k += q->skip + 1;
        q = &F->lk[k];
    }
done:
    /* Append a ligature and/or kern to the translation; goto continue if the stack of inserted ligatures is nonempty */
    WRAP_LIG(rt_hit);
    if (w != 0) { nv_push(H, new_kern_node(s, w, SUB_NORMAL)); w = 0; }
    if (nstk > 0) {
        cur_q = H->count;
        cur_l = stk[nstk - 1].c;
        ligature_present = true;
        POP_LIG_STACK;
        goto continue_;
    }
    if (stk != stk_buf) free(stk);
    return j;
#undef STK_PUSH
#undef SET_CUR_R
#undef WRAP_LIG
#undef POP_LIG_STACK
}

/* moves the nodes of b->hold after cell `s`; returns the last cell */
static LN *append_hold(LB *b, LN *after) {
    for (size_t i = 0; i < b->hold.count; ++i) after = ln_after(b, after, b->hold.items[i]);
    b->hold.count = 0;
    return after;
}

static void move_hold(LB *b, NodeVec *to) {
    for (size_t i = 0; i < b->hold.count; ++i) nv_push(to, b->hold.items[i]);
    b->hold.count = 0;
}

/* The columns of the nodes hyphenate made after `before` (up to `end`), from those of the letters they are made of, hu[first] on:
 * a character or ligature takes the column of its first letter, a discretionary has its own already. */
static void hyph_cols(LB *b, LN *before, int first, LN *end) {
    int index = first;
    for (LN *x = before->next; x != NULL && x != end; x = x->next) {
        if (IS_CHAR(x) || TYPE(x) == N_LIGATURE) {
            if (index >= 0 && index <= b->hn) {
                x->col = b->hcol[index];
            }
            index += (int)sync_node_chars(x->n);
        }
    }
}

static void hyphenate(LB *b) {
    TexState *s = b->s;
    int hn = b->hn;
    if (!hyph_find(s, b->cur_lang, b->hc, hn, b->hyf, b->l_hyf, b->r_hyf)) return;
    bool any = false;
    for (int j = b->l_hyf; j <= hn - b->r_hyf; ++j) if (b->hyf[j] & 1) { any = true; break; }
    if (!any) return;

    /* Replace nodes ha..hb by a sequence of nodes that includes the discretionary hyphens */
    LN *ha = b->ha, *hb = b->hb;
    LN *q = hb->next;
    hb->next = NULL;
    LN *r = ha->next;
    ha->next = NULL;
    int bchar = b->hyf_bchar;
    long hf = b->hf;
    LN *sn;
    int j;
    b->init_items = NULL; b->init_count = 0; b->init_lig = false; b->init_lft = false;
    NodeList *init_nl = NULL;
    Node *init_one[1] = {NULL};
    if (ha->n->type == N_CHAR) {
        if (ha->n->font != hf) goto found2;
        init_one[0] = node_retain(ha->n);
        b->init_items = init_one; b->init_count = 1;
        b->init_lig = false;
        b->hu[0] = ha->n->chr;
    } else if (ha->n->type == N_LIGATURE) {
        if (ha->n->font != hf) goto found2;
        init_nl = nodelist_retain(ha->n->list);
        if (init_nl) { b->init_items = init_nl->items; b->init_count = init_nl->count; }
        b->init_lig = true;
        b->init_lft = ha->n->subtype > 1;
        b->hu[0] = ha->n->chr;
        if (!init_nl && b->init_lft) { b->hu[0] = 256; b->init_lig = false; }
    } else {
        /* no punctuation found; look for left boundary */
        if (r->n->type != N_CHAR && r->n->type == N_LIGATURE && r->n->subtype > 1) goto found2;
        j = 1;
        sn = ha;
        goto common_ending;
    }
    /* the cell before ha; ha itself goes away (its characters are rebuilt from the initial list) */
    sn = ha->prev;
    sn->next = NULL;
    ln_free(b, ha);
    j = 0;
    goto common_ending;
found2:
    sn = ha;
    j = 0;
    b->hu[0] = 256;
    b->init_lig = false;
    b->init_items = NULL; b->init_count = 0;
    nodelist_release(init_nl);
    init_nl = NULL;
common_ending:
    ln_flush(b, r);
    LN *before_word = sn;                       /* (the nodes made below follow it: their columns, 5.91) */
    int first_index = j;
    if (j == 0 && b->hu[0] >= NON_CHAR) {
        first_index = 1;                        /* (no node is made for hu[0]) */
    }
    /* Reconstitute nodes for the hyphenated word, inserting discretionary hyphens */
    {
        const Font *F = font_of(s, hf);
        int hyf_char = b->hyf_char;
        do {
            int l = j;
            j = reconstitute(b, j, hn, bchar, hyf_char) + 1;
            if (b->hyphen_passed == 0) {
                sn = append_hold(b, sn);
                if (b->hyf[j - 1] & 1) {
                    l = j;
                    b->hyphen_passed = j - 1;
                }
            }
            if (b->hyphen_passed > 0) {
                /* Create and append a discretionary node as an alternative to the unhyphenated word, and continue to
                 * develop both branches until they become equivalent */
                do {
                    NodeVec major = {0}, pre = {0}, post = {0};
                    move_hold(b, &major);
                    long r_count = (long)major.count;
                    int i = b->hyphen_passed;
                    uint32_t after_col = b->hcol[i + 1];     /* (the column of what the line after a break here begins with) */
                    b->hyf[i] = 0;
                    /* Put the characters hu[l..i] and a hyphen into pre_break(r) */
                    Node *hyf_node = new_character(s, hf, hyf_char);
                    int c = 0;
                    if (hyf_node) { ++i; c = b->hu[i]; b->hu[i] = hyf_char; node_release(hyf_node); }
                    while (l <= i) {
                        l = reconstitute(b, l, i, F->bchar, NON_CHAR) + 1;
                        move_hold(b, &pre);
                    }
                    if (hyf_node) { b->hu[i] = c; l = i; --i; }
                    /* Put the characters hu[i+1..] into post_break(r), appending to this list and to major_tail until
                     * synchronization has been achieved */
                    int c_loc = 0;
                    c = 0;
                    if (F->bchar_label >= 0) {
                        --l;
                        c = b->hu[l];
                        c_loc = l;
                        b->hu[l] = 256;
                    }
                    while (l < j) {
                        do {
                            l = reconstitute(b, l, hn, bchar, NON_CHAR) + 1;
                            if (c_loc > 0) { b->hu[c_loc] = c; c_loc = 0; }
                            move_hold(b, &post);
                        } while (l < j);
                        while (l > j) {
                            j = reconstitute(b, j, hn, bchar, NON_CHAR) + 1;
                            r_count += (long)b->hold.count;
                            move_hold(b, &major);
                        }
                    }
                    /* Move pointer s to the end of the current list, and set replace_count(r) appropriately */
                    if (r_count > 127) {
                        nv_free(&pre);
                        nv_free(&post);
                    } else {
                        Node *dn = node_new(&s->nodes, N_DISC);
                        dn->subtype = (uint8_t)r_count;
                        dn->list = nv_freeze(&pre);
                        dn->list2 = nv_freeze(&post);
                        sn = ln_after(b, sn, dn);
                        sn->col = after_col;
                        nv_free(&pre);
                        nv_free(&post);
                    }
                    for (size_t m = 0; m < major.count; ++m) sn = ln_after(b, sn, major.items[m]);
                    free(major.items);
                    b->hyphen_passed = j - 1;
                    b->hold.count = 0;
                } while (b->hyf[j - 1] & 1);
            }
        } while (j <= hn);
    }
    hyph_cols(b, before_word, first_index, q);
    sn->next = q;
    if (q) q->prev = sn;
    if (init_one[0] && b->init_items == init_one) node_release(init_one[0]);
    nodelist_release(init_nl);
}

/* The character at index l of UTF-16 text, a surrogate pair as one; *units is how many code units it takes. */
static uint32_t usv_at(const uint16_t *text, size_t len, size_t l, size_t *units) {
    uint32_t c = text[l];
    *units = 1;
    if (c >= 0xD800 && c < 0xDC00 && l + 1 < len && text[l + 1] >= 0xDC00 && text[l + 1] < 0xE000) {
        c = 0x10000 + (c - 0xD800) * 1024 + ((uint32_t)text[l + 1] - 0xDC00);
        *units = 2;
    }
    return c;
}

/* Whether a native word has a letter (a character with a nonzero \lccode); *first gets the first one */
static bool native_has_letter(LB *b, const Node *p, uint32_t *first) {
    size_t len = 0;
    uint16_t *text = native_text(p, &len);
    bool found = false;
    size_t l = 0;
    *first = 0;
    while (l < len) {
        size_t units = 1;
        uint32_t c = usv_at(text, len, l, &units);
        if (lc_code(b, (int)c) != 0) {
            found = true;
            *first = c;
            break;
        }
        l += units;
    }
    free(text);
    return found;
}

/* A native word made of `len` code units of `text` from `from` on, in a new cell after `after` */
static LN *native_after(LB *b, LN *after, long f, const uint16_t *text, size_t from, size_t len) {
    Node *p = native_word_new(b->s, f, text + from, len);
    return ln_after(b, after, p);
}

/* XeTeX's hyphenation of the word in native word ha (its hyphenate, for a native word): a fragment of the word before each hyphen
 * found, each followed by a discretionary whose pre-break text is the hyphen character, and the rest of the word after the last. */
static void hyphenate_native(LB *b) {
    TexState *s = b->s;
    int hn = b->hn;
    if (!hyph_find(s, b->cur_lang, b->hc, hn, b->hyf, b->l_hyf, b->r_hyf)) {
        return;
    }
    bool any = false;
    for (int j = b->l_hyf; j <= hn - b->r_hyf; ++j) {
        if ((b->hyf[j] & 1) != 0) {
            any = true;
            break;
        }
    }
    if (!any) {
        return;
    }
    LN *ha = b->ha;
    long hf = b->hf;
    size_t len = 0;
    uint16_t *text = native_text(ha->n, &len);
    LN *sn = ha->prev;
    size_t passed = 0;
    for (int j = b->l_hyf; j <= hn - b->r_hyf; ++j) {
        if ((b->hyf[j] & 1) == 0) {
            continue;
        }
        sn = native_after(b, sn, hf, text, passed, (size_t)j - passed);
        if (passed == 0) {
            sn->col = ha->col;
        }
        Node *disc = node_new(&s->nodes, N_DISC);
        Node *hyphen = native_character(s, hf, (uint32_t)b->hyf_char);
        disc->list = nodelist_from_nodes(&hyphen, 1);
        sn = ln_after(b, sn, disc);
        passed = (size_t)j;
    }
    sn = native_after(b, sn, hf, text, passed, len - passed);
    free(text);
    /* ha follows the new cells: it goes */
    sn->next = ha->next;
    if (ha->next != NULL) {
        ha->next->prev = sn;
    }
    ln_free(b, ha);
}

/* try_hyphenate for a native word ha that has a letter (XeTeX): the letters of its first word go into hu and hc; text before them
 * is split off into a native word of its own before ha, text after them into one after it (which XeTeX does whether the word is
 * then hyphenated or not). */
static void try_hyphenate_native(LB *b, LN *ha) {
    TexState *s = b->s;
    long hf = ha->n->font;
    b->hf = hf;
    long hyf_char = (long)cell_get(s, FONTPAR_CELL(hf, FP_HYPHEN));
    if (hyf_char < 0 || hyf_char > 0x10FFFF) {
        return;
    }
    b->hyf_char = (int)hyf_char;
    b->ha = ha;
    if (b->l_hyf + b->r_hyf > 63) {
        return;
    }
    /* what follows the word must allow hyphenation */
    for (LN *x = ha->next; x != NULL; x = x->next) {
        if (IS_CHAR(x)) {
            continue;
        }
        bool stop = false;
        switch (TYPE(x)) {
        case N_LIGATURE:
            break;
        case N_KERN:
            if (x->n->subtype != SUB_NORMAL) {
                stop = true;
            }
            break;
        case N_WHATSIT: case N_GLUE: case N_PENALTY: case N_INS: case N_ADJUST: case N_MARK:
            stop = true;
            break;
        default:
            return;
        }
        if (stop) {
            break;
        }
    }
    int hn = 0;
    bool restart = true;
    while (restart) {
        restart = false;
        size_t len = 0;
        uint16_t *text = native_text(ha->n, &len);
        size_t l = 0;
        while (l < len) {
            size_t units = 1;
            uint32_t c = usv_at(text, len, l, &units);
            int hc0 = lc_code(b, (int)c);
            if (hc0 == 0) {
                if (hn > 0) {
                    /* the letters end here: the rest becomes a native word after ha */
                    LN *tail = native_after(b, ha, hf, text, l, len - l);
                    (void)tail;
                    Node *head = native_word_new(s, hf, text, l);
                    node_release(ha->n);
                    ha->n = head;
                    break;
                }
            } else if (hn == 0 && l > 0) {
                /* the first letter after text that has none: that text becomes a native word before ha */
                LN *before = native_after(b, ha->prev, hf, text, 0, l);
                before->col = ha->col;
                ha->col = SYNC_COL_NONE;
                Node *rest = native_word_new(s, hf, text + l, len - l);
                node_release(ha->n);
                ha->n = rest;
                restart = true;
                break;
            } else if (hn == 63) {
                free(text);
                return;
            } else {
                hn += 1;
                if (c < 0x10000) {
                    b->hu[hn] = (int)c;
                    b->hc[hn] = hc0;
                } else {
                    b->hu[hn] = (int)((c - 0x10000) / 1024 + 0xD800);
                    b->hc[hn] = hc0;
                    hn += 1;
                    b->hu[hn] = (int)((c - 0x10000) % 1024 + 0xDC00);
                    b->hc[hn] = hc0;
                }
                b->hcol[hn] = SYNC_COL_NONE;
                b->hyf_bchar = NON_CHAR;
            }
            l += units;
        }
        free(text);
    }
    if (hn < b->l_hyf + b->r_hyf) {
        return;
    }
    b->hn = hn;
    hyphenate_native(b);
}

/* Try to hyphenate the following word (tex.web part 40); b->cur_p is the glue node */
static void try_hyphenate(LB *b) {
    TexState *s = b->s;
    LN *prev_s = b->cur_p, *sn = prev_s->next;
    long hf = 0;
    int c, hc0;
    uint32_t first_letter = 0;
    if (!sn) return;
    /* Skip to node ha, or return if no hyphenation should be attempted */
    for (;;) {
        if (IS_CHAR(sn)) { c = sn->n->chr; hf = sn->n->font; }
        else if (TYPE(sn) == N_LIGATURE) {
            if (!sn->n->list) goto cont;
            const Node *q = sn->n->list->items[0];
            c = q->chr; hf = q->font;
        } else if (TYPE(sn) == N_KERN && sn->n->subtype == SUB_NORMAL) goto cont;
        else if (native_is_word(sn->n) && native_has_letter(b, sn->n, &first_letter)) {
            /* XeTeX: the word is hyphenated when its first letter is its own lowercase, or with \uchyph */
            if (lc_code(b, (int)first_letter) == (int)first_letter || int_par(s, INT_UCHYPH) > 0) {
                try_hyphenate_native(b, sn);
            }
            return;
        }
        else if (TYPE(sn) == N_WHATSIT) { adv_past_whatsit(b, sn->n); goto cont; }
        else return;
        hc0 = lc_code(b, c);
        if (hc0 != 0) {
            if (hc0 == c || int_par(s, INT_UCHYPH) > 0) break;
            return;
        }
    cont:
        prev_s = sn;
        sn = prev_s->next;
    }
    b->hf = hf;
    b->hcol[0] = prev_s->col;
    b->hyf_char = (int)cell_get(s, FONTPAR_CELL(hf, FP_HYPHEN));
    if (b->hyf_char < 0 || b->hyf_char > 255) return;
    b->ha = prev_s;
    if (b->l_hyf + b->r_hyf > 63) return;
    /* Skip to node hb, putting letters into hu and hc */
    const Font *F = font_of(s, hf);
    int hn = 0;
    for (;;) {
        if (IS_CHAR(sn)) {
            if (sn->n->font != hf) break;
            b->hyf_bchar = sn->n->chr;
            c = sn->n->chr;
            hc0 = lc_code(b, c);
            if (hc0 == 0) break;
            if (hn == 63) break;
            b->hb = sn;
            ++hn;
            b->hu[hn] = c;
            b->hc[hn] = hc0;
            b->hcol[hn] = sn->col;
            b->hyf_bchar = NON_CHAR;
        } else if (TYPE(sn) == N_LIGATURE) {
            if (sn->n->font != hf) break;
            int j = hn;
            const NodeList *ql = sn->n->list;
            if (ql && ql->count) b->hyf_bchar = ql->items[0]->chr;
            bool ok = true;
            if (ql)
                for (uint32_t i = 0; i < ql->count; ++i) {
                    c = ql->items[i]->chr;
                    hc0 = lc_code(b, c);
                    if (hc0 == 0) { ok = false; break; }
                    if (j == 63) { ok = false; break; }
                    ++j;
                    b->hu[j] = c;
                    b->hc[j] = hc0;
                    b->hcol[j] = sn->col;
                    if (sn->col < SYNC_COL_INEXACT) {
                        b->hcol[j] = sn->col + i;
                    }
                }
            if (!ok) break;
            b->hb = sn;
            hn = j;
            b->hyf_bchar = (sn->n->subtype & 1) ? F->bchar : NON_CHAR;
        } else if (TYPE(sn) == N_KERN && sn->n->subtype == SUB_NORMAL) {
            b->hb = sn;
            b->hyf_bchar = F->bchar;
        } else break;
        sn = sn->next;
    }
    /* Check that the nodes following hb permit hyphenation and that at least l_hyf+r_hyf letters have been found */
    if (hn < b->l_hyf + b->r_hyf) return;
    for (;;) {
        if (!IS_CHAR(sn)) {
            switch (TYPE(sn)) {
            case N_LIGATURE: break;
            case N_KERN: if (sn->n->subtype != SUB_NORMAL) goto done4; break;
            case N_WHATSIT: case N_GLUE: case N_PENALTY: case N_INS: case N_ADJUST: case N_MARK: goto done4;
            default: return;
            }
        }
        sn = sn->next;
    }
done4:
    b->hn = hn;
    hyphenate(b);
}

/* ---- post_line_break (tex.web part 39) ---- */

static void right_margin(LB *b, LN *anchor, LN **line_end) {
    const Node *edge = ln_prot_right(b, anchor, &b->temp_head);
    if (!edge) {
        return;
    }
    int32_t amount = char_protrusion(b->s, edge, 1);
    if (amount == 0) {
        return;
    }
    LN *inserted = ln_after(b, anchor, new_margin_kern_node(b->s, -amount, edge, 1));
    if (*line_end == anchor) {
        *line_end = inserted;
    }
}

static void post_line_break(LB *b, bool d) {
    TexState *s = b->s;
    long cur_line;
    Pas *q = b->best_bet->brk, *cur_p = NULL;
    /* Reverse the links of the relevant passive nodes, setting cur_p to the first breakpoint */
    do {
        Pas *r = q;
        q = q->prev_break;
        r->next_break = cur_p;
        cur_p = r;
    } while (q != NULL);
    cur_line = b->prev_graf + 1;
    long right_skip = glue_par(s, GLUE_RIGHTSKIP), left_skip = glue_par(s, GLUE_LEFTSKIP);
    uint32_t sync_now = 0;          /* the source line whose material the line being made goes on with (5.90) */
    do {
        bool disc_break = false, post_disc_break = false;
        LN *e = cur_p->cur_break;
        LN *qn;
        /* Modify the end of the line to reflect the nature of the break and to include \rightskip */
        if (e != NULL) {
            if (TYPE(e) == N_GLUE) {
                Node *g = writable(e->n);
                e->n = g;
                g->b = (int32_t)right_skip;
                g->subtype = (uint8_t)(GLUE_RIGHTSKIP + 1);
                g->a = 0;
                if (g->leader) { node_release(g->leader); g->leader = NULL; }
                qn = e;
                if (b->protrude > 0) {
                    right_margin(b, e->prev, &qn);
                }
                goto done;
            }
            qn = e;
            if (TYPE(e) == N_DISC) {
                /* Change discretionary to compulsory and set disc_break:=true */
                Node *dn = e->n;
                long t = dn->subtype;
                LN *r;
                if (t == 0) r = e->next;
                else {
                    LN *x = e;
                    while (t > 1) { x = x->next; --t; }
                    LN *last = x->next;
                    r = last->next;
                    last->next = NULL;
                    ln_flush(b, e->next);
                    e->next = r;
                    if (r) r->prev = e;
                }
                NodeList *pre = nodelist_retain(dn->list), *post = nodelist_retain(dn->list2);
                Node *nd = writable(dn);
                e->n = nd;
                nodelist_release(nd->list); nd->list = NULL;
                nodelist_release(nd->list2); nd->list2 = NULL;
                nd->subtype = 0;
                nd->hashed = false;
                if (post) {
                    /* Transplant the post-break list */
                    LN *first = NULL, *lastp = NULL;
                    for (uint32_t i = 0; i < post->count; ++i) {
                        LN *x = ln_new(b, node_retain(post->items[i]));
                        if (lastp) { lastp->next = x; x->prev = lastp; } else first = x;
                        lastp = x;
                    }
                    if (first != NULL) {
                        first->col = e->col;        /* (where the word goes on: 5.91) */
                    }
                    lastp->next = r;
                    if (r) r->prev = lastp;
                    r = first;
                    post_disc_break = true;
                }
                if (pre) {
                    /* Transplant the pre-break list */
                    LN *lastp = e;
                    for (uint32_t i = 0; i < pre->count; ++i) lastp = ln_after(b, lastp, node_retain(pre->items[i]));
                    lastp->next = NULL;
                    qn = lastp;
                }
                qn->next = r;
                {   /* the links back: the post-break nodes were chained forwards before the pre-break nodes went in */
                    LN *x = qn;
                    for (uint32_t i = 0; x->next && i <= (post ? post->count : 0); ++i, x = x->next) x->next->prev = x;
                }
                disc_break = true;
                nodelist_release(pre);
                nodelist_release(post);
            } else if (TYPE(e) == N_MATH || TYPE(e) == N_KERN) {
                Node *k = writable(e->n);
                e->n = k;
                k->width = 0;
            }
        } else {
            qn = &b->temp_head;
            while (qn->next) qn = qn->next;
        }
        if (b->protrude > 0) {
            LN *anchor = qn;
            if (anchor == b->last_line_fill || (e && qn == e)) {
                anchor = anchor->prev;
            }
            right_margin(b, anchor, &qn);
        }
        /* Put the \rightskip glue after node q */
        qn = ln_after(b, qn, new_param_glue(s, GLUE_RIGHTSKIP));
    done:
        {
            /* Put the \leftskip glue at the left and detach this line */
            LN *r = qn->next;
            qn->next = NULL;
            LN *first = b->temp_head.next;
            b->temp_head.next = r;
            if (r) r->prev = &b->temp_head;
            if (b->protrude > 0) {
                const Node *edge = ln_prot_left(b, first, false);
                if (edge) {
                    int32_t amount = char_protrusion(s, edge, 0);
                    if (amount != 0) {
                        LN *margin = ln_new(b, new_margin_kern_node(s, -amount, edge, 0));
                        margin->next = first;
                        if (first) {
                            first->prev = margin;
                        }
                        first = margin;
                    }
                }
            }
            if (left_skip != 0) {
                LN *g = ln_new(b, new_param_glue(s, GLUE_LEFTSKIP));
                g->next = first;
                first = g;
            }
            /* Call the packaging subroutine, setting just_box to the justified box */
            int32_t cur_width, cur_indent;
            if (cur_line > b->last_special_line) { cur_width = b->second_width; cur_indent = b->second_indent; }
            else if (b->par_shape == NULL) { cur_width = b->first_width; cur_indent = b->first_indent; }
            else {
                cur_width = (int32_t)b->par_shape->tokens[2 * cur_line];
                cur_indent = (int32_t)b->par_shape->tokens[2 * cur_line - 1];
            }
            NodeVec lv = {0};
            AdjustLists adj = {{0}, {0}};
            /* the line's tags: the line it goes on with at its start, then each line whose material begins in it */
            uint32_t *pairs = NULL;
            uint32_t npairs = 0;
            uint32_t cpairs = 0;
            if (sync_now != 0) {
                cpairs = 8;
                pairs = xmalloc(2 * (size_t)cpairs * sizeof *pairs);
                pairs[0] = 0;
                pairs[1] = sync_now;
                npairs = 1;
            }
            uint32_t *cols = NULL;
            uint32_t ncols = 0;
            uint32_t ccols = 0;
            for (LN *x = first; x;) {
                if (x->col != SYNC_COL_NONE && x->n->type != N_DISC) {
                    if (ncols == ccols) {
                        ccols = ccols * 2;
                        if (ccols == 0) {
                            ccols = 32;
                        }
                        cols = xrealloc(cols, 2 * (size_t)ccols * sizeof *cols);
                    }
                    cols[2 * ncols] = (uint32_t)lv.count;
                    cols[2 * ncols + 1] = x->col;
                    ncols += 1;
                }
                if (x->sync != 0 && x->sync != sync_now) {
                    if (npairs == cpairs) {
                        cpairs = cpairs * 2;
                        if (cpairs == 0) {
                            cpairs = 8;
                        }
                        pairs = xrealloc(pairs, 2 * (size_t)cpairs * sizeof *pairs);
                    }
                    pairs[2 * npairs] = (uint32_t)lv.count;
                    pairs[2 * npairs + 1] = x->sync;
                    npairs += 1;
                    sync_now = x->sync;
                }
                nv_push(&lv, x->n);
                LN *nx = x->next;
                pool_put(&b->ln_pool, x);
                x = nx;
            }
            NodeSync *tags = sync_tags_of_list(&lv, pairs, npairs, cols, ncols, true);
            free(pairs);
            free(cols);
            s->pack_expand = true;
            Node *just = hpack(s, &lv, cur_width, EXACTLY, &adj);
            s->pack_expand = false;
            just->sync = sync_tags_merged(s, tags, box_list_count(just));
            just->hashed = false;
            free(lv.items);
            just->shift = cur_indent;
            /* Append the new box to the current vertical list, followed by the list of special nodes taken out of the box
             * by the packager */
            adjust_append(s, &adj, true);
            if (d) {                                    /* a display follows: init_math looks at the last line (TeX's just_box) */
                if (s->just_box) node_release(s->just_box);
                s->just_box = node_retain(just);
            }
            append_to_vlist(s, just);
            adjust_append(s, &adj, false);
            adjust_free(&adj);
        }
        /* Append a penalty node, if a nonzero penalty is appropriate */
        if (cur_line + 1 != b->best_line) {
            long pen;
            uint32_t idx;
            const TokList *ql;
            idx = s->etex_mode ? (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_INTERLINEPENALTIES)) : 0;
            if (idx) {
                ql = toktab_get(s, idx);
                long r = cur_line;
                if (r > (long)ql->tokens[0]) r = (long)ql->tokens[0];
                pen = (int32_t)ql->tokens[r];
            } else pen = int_par(s, INT_INTERLINEPENALTY);
            idx = s->etex_mode ? (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_CLUBPENALTIES)) : 0;
            if (idx) {
                ql = toktab_get(s, idx);
                long r = cur_line - b->prev_graf;
                if (r > (long)ql->tokens[0]) r = (long)ql->tokens[0];
                pen += (int32_t)ql->tokens[r];
            } else if (cur_line == b->prev_graf + 1) pen += int_par(s, INT_CLUBPENALTY);
            idx = s->etex_mode ? (uint32_t)cell_get(s, CELL(REGION_PSEUDO, d ? PS_DISPLAYWIDOWPENALTIES : PS_WIDOWPENALTIES)) : 0;
            if (idx) {
                ql = toktab_get(s, idx);
                long r = b->best_line - cur_line - 1;
                if (r > (long)ql->tokens[0]) r = (long)ql->tokens[0];
                pen += (int32_t)ql->tokens[r];
            } else if (cur_line + 2 == b->best_line) {
                if (d) pen += int_par(s, INT_DISPLAYWIDOWPENALTY);
                else pen += int_par(s, INT_WIDOWPENALTY);
            }
            if (disc_break) pen += int_par(s, INT_BROKENPENALTY);
            pen = (int32_t)pen;
            if (pen != 0) {
                tail_append(s, shared_leaf(s, N_PENALTY, 0, 0, pen, 0));
            }
        }
        ++cur_line;
        cur_p = cur_p->next_break;
        if (cur_p != NULL && !post_disc_break) {
            /* Prune unwanted nodes at the beginning of the next line */
            LN *r = &b->temp_head, *qq;
            for (;;) {
                qq = r->next;
                if (qq == cur_p->cur_break) break;
                if (IS_CHAR(qq)) break;
                if (TYPE(qq) < N_MATH) break;
                if (TYPE(qq) == N_KERN && qq->n->subtype != SUB_EXPLICIT) break;
                r = qq;
            }
            if (r != &b->temp_head) {
                r->next = NULL;
                ln_flush(b, b->temp_head.next);
                b->temp_head.next = qq;
                if (qq) qq->prev = &b->temp_head;
            }
        }
    } while (cur_p != NULL);
    if (cur_line != b->best_line || b->temp_head.next != NULL) tex_fatal(s, "This can't happen (line breaking)");
    set_prev_graf(s, b->best_line - 1);
}

/* ---- line_break (tex.web part 38) ---- */

void line_break(TexState *s, bool d) {
    lb_free(s);
    LB *b = xcalloc(1, sizeof *b);
    s->lb = b;
    b->s = s;
    b->ln_pool.isize = sizeof(LN);
    b->act_pool.isize = sizeof(Act);
    b->pas_pool.isize = sizeof(Pas);
    b->tracing = int_par(s, INT_TRACINGPARAGRAPHS) > 0;
    b->nw = int_par(s, INT_PDFADJUSTSPACING) > 1 ? 8 : 6;
    expand_ctx_init(&b->expctx);
    if (s->unicode) {
        b->protrude = int_par(s, INT_XETEXPROTRUDECHARS);
    } else {
        b->protrude = int_par(s, INT_PDFPROTRUDECHARS);
    }
    if (dimen_par(s, DIMEN_PDFFIRSTLINEHEIGHT) != -65536000L || dimen_par(s, DIMEN_PDFEACHLINEHEIGHT) != -65536000L ||
        dimen_par(s, DIMEN_PDFEACHLINEDEPTH) != -65536000L || dimen_par(s, DIMEN_PDFLASTLINEDEPTH) != -65536000L)
        tex_unsupported(s, "\\pdffirstlineheight, \\pdfeachlineheight, \\pdfeachlinedepth and \\pdflastlinedepth");
    NestFrame *f = CURF(s);
    s->pack_begin_line = f->mode_line;
    /* Get ready to start line breaking */
    LN *tail = &b->temp_head;
    uint32_t k = 0;
    uint32_t kc = 0;
    for (size_t i = 0; i < f->list.count; ++i) {
        tail = ln_after(b, tail, f->list.items[i]);
        while (kc < f->ncols && f->cols[2 * kc] < i) {
            kc += 1;
        }
        if (kc < f->ncols && f->cols[2 * kc] == i) {
            tail->col = f->cols[2 * kc + 1];
        }
        /* (the source line whose material begins here, for the tags of the lines: the last pair at this index) */
        while (k < f->nsync && f->sync[2 * k] <= i) {
            tail->sync = f->sync[2 * k + 1];
            k += 1;
        }
    }
    f->list.count = 0;
    f->nsync = 0;
    f->ncols = 0;
    if (IS_CHAR(tail) || TYPE(tail) != N_GLUE) tail = ln_after(b, tail, new_penalty_node(s, INF_PENALTY));
    else {
        Node *p = new_penalty_node(s, INF_PENALTY);
        node_release(tail->n);
        tail->n = p;
    }
    b->last_line_fill = ln_after(b, tail, new_param_glue(s, GLUE_PARFILLSKIP));
    b->init_cur_lang = f->lang0;
    b->init_l_hyf = f->l_hyf;
    b->init_r_hyf = f->r_hyf;
    pop_nest(s);
    b->prev_graf = get_prev_graf(s);
    b->no_shrink_error_yet = true;
    long ls = glue_par(s, GLUE_LEFTSKIP), rs = glue_par(s, GLUE_RIGHTSKIP), tmp;
    tmp = ls; check_shrinkage_glue(b, &ls); if (ls != tmp) cell_set_keep_level(s, CELL(REGION_GLUE, GLUE_LEFTSKIP), ls);
    tmp = rs; check_shrinkage_glue(b, &rs); if (rs != tmp) cell_set_keep_level(s, CELL(REGION_GLUE, GLUE_RIGHTSKIP), rs);
    {
        GlueSpec q = glue_get(s, ls), r = glue_get(s, rs);
        b->background[1] = add32(q.width, r.width);
        for (int k = 2; k <= 5; ++k) b->background[k] = 0;
        b->background[2 + q.stretch_order] = q.stretch;
        b->background[2 + r.stretch_order] = add32(b->background[2 + r.stretch_order], r.stretch);
        b->background[6] = add32(q.shrink, r.shrink);
    }
    /* Check for special treatment of last line of paragraph */
    b->do_last_line_fit = false;
    if (int_par(s, INT_LASTLINEFIT) > 0) {
        GlueSpec q = glue_get(s, b->last_line_fill->n->b);
        if (q.stretch > 0 && q.stretch_order > 0)
            if (b->background[3] == 0 && b->background[4] == 0 && b->background[5] == 0) {
                b->do_last_line_fit = true;
                b->fill_width[0] = b->fill_width[1] = b->fill_width[2] = 0;
                b->fill_width[q.stretch_order - 1] = q.stretch;
            }
    }
    b->minimum_demerits = AWFUL_BAD;
    for (int k = 0; k < 4; ++k) b->minimal_demerits[k] = AWFUL_BAD;
    b->active.type = HYPHENATED;
    b->active.line = MAX_HALFWORD;
    b->line_penalty = int_par(s, INT_LINEPENALTY);
    b->hyphen_penalty = int_par(s, INT_HYPHENPENALTY);
    b->ex_hyphen_penalty = int_par(s, INT_EXHYPHENPENALTY);
    b->adj_demerits = int_par(s, INT_ADJDEMERITS);
    b->double_hyphen_demerits = int_par(s, INT_DOUBLEHYPHENDEMERITS);
    b->final_hyphen_demerits = int_par(s, INT_FINALHYPHENDEMERITS);
    b->looseness = int_par(s, INT_LOOSENESS);
    uint32_t shape = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_PARSHAPE));
    b->par_shape = shape ? toktab_get(s, shape) : NULL;
    if (b->par_shape == NULL) {
        long hang_indent = dimen_par(s, DIMEN_HANGINDENT), hang_after = int_par(s, INT_HANGAFTER);
        long hsize = dimen_par(s, DIMEN_HSIZE);
        if (hang_indent == 0) {
            b->last_special_line = 0;
            b->second_width = (int32_t)hsize;
            b->second_indent = 0;
        } else {
            /* Set line length parameters in preparation for hanging indentation */
            b->last_special_line = labs(hang_after);
            if (hang_after < 0) {
                b->first_width = sub32((int32_t)hsize, (int32_t)labs(hang_indent));
                b->first_indent = hang_indent >= 0 ? (int32_t)hang_indent : 0;
                b->second_width = (int32_t)hsize;
                b->second_indent = 0;
            } else {
                b->first_width = (int32_t)hsize;
                b->first_indent = 0;
                b->second_width = sub32((int32_t)hsize, (int32_t)labs(hang_indent));
                b->second_indent = hang_indent >= 0 ? (int32_t)hang_indent : 0;
            }
        }
    } else {
        long n = b->par_shape->tokens[0];
        b->last_special_line = n - 1;
        b->second_width = (int32_t)b->par_shape->tokens[2 * n];
        b->second_indent = (int32_t)b->par_shape->tokens[2 * n - 1];
    }
    b->easy_line = b->looseness == 0 ? b->last_special_line : MAX_HALFWORD;
    /* Find optimal breakpoints */
    b->threshold = int_par(s, INT_PRETOLERANCE);
    if (b->threshold >= 0) {
        if (b->tracing) { b->diag_old = begin_diagnostic(s); print_nl(s, "@firstpass"); }
        b->second_pass = false;
        b->final_pass = false;
    } else {
        b->threshold = int_par(s, INT_TOLERANCE);
        b->second_pass = true;
        b->final_pass = dimen_par(s, DIMEN_EMERGENCYSTRETCH) <= 0;
        if (b->tracing) b->diag_old = begin_diagnostic(s);
    }
    for (;;) {
        if (b->threshold > INF_BAD) b->threshold = INF_BAD;
        if (b->second_pass) {
            /* Initialize for hyphenating a paragraph */
            if (cell_get(s, CELL(REGION_PSEUDO, PS_TRIE_READY)) == 0) cell_set(s, CELL(REGION_PSEUDO, PS_TRIE_READY), 1, true);
            b->cur_lang = b->init_cur_lang;
            b->l_hyf = b->init_l_hyf;
            b->r_hyf = b->init_r_hyf;
        }
        /* Create an active breakpoint representing the beginning of the paragraph */
        {
            Act *q = pool_alloc(&b->act_pool);
            memset(q, 0, sizeof *q);
            q->type = UNHYPHENATED;
            q->fitness = DECENT_FIT;
            q->link = &b->active;
            q->brk = NULL;
            q->line = b->prev_graf + 1;
            q->demerits = 0;
            b->active.link = q;
            for (int k = 1; k <= 6; ++k) b->active_width[k] = b->background[k];
            if (b->nw > 6) for (int k = 7; k <= 8; ++k) b->active_width[k] = b->background[k];
            b->passive = NULL;
            b->printed_node = &b->temp_head;
            b->pass_number = 0;
            s->font_in_short_display = 0;
        }
        b->cur_p = b->temp_head.next;
        bool auto_breaking = true;
        LN *prev_p = b->cur_p;
        while (b->cur_p != NULL && b->active.link != &b->active) {
            /* Call try_break if cur_p is a legal breakpoint; on the second pass, also try to hyphenate the next word,
             * if cur_p is a glue node; then advance cur_p to the next node of the paragraph that could possibly be a
             * legal breakpoint */
            if (IS_CHAR(b->cur_p)) {
                prev_p = b->cur_p;
                do {
                    b->active_width[1] = add32(b->active_width[1], char_wd(s, b->cur_p->n));
                    if (b->nw > 6) char_fonts(b, b->cur_p->n);
                    b->cur_p = b->cur_p->next;
                } while (b->cur_p != NULL && IS_CHAR(b->cur_p));
                if (b->cur_p == NULL) break;
            }
            Node *cn = b->cur_p->n;
            switch (cn->type) {
            case N_HLIST: case N_VLIST: case N_RULE:
                b->active_width[1] = add32(b->active_width[1], cn->width);
                break;
            case N_WHATSIT:
                adv_past_whatsit(b, cn);
                if (native_has_width(cn)) {
                    b->active_width[1] = add32(b->active_width[1], cn->width);
                }
                break;
            case N_GLUE: {
                /* If node cur_p is a legal breakpoint, call try_break; then update the active widths by including the
                 * glue in glue_ptr(cur_p) */
                if (auto_breaking) {
                    if (IS_CHAR(prev_p)) try_break(b, 0, UNHYPHENATED);
                    else if (TYPE(prev_p) < N_MATH) try_break(b, 0, UNHYPHENATED);
                    else if (TYPE(prev_p) == N_KERN && prev_p->n->subtype != SUB_EXPLICIT) try_break(b, 0, UNHYPHENATED);
                }
                long spec = cn->b;
                long spec0 = spec;
                check_shrinkage_glue(b, &spec);
                if (spec != spec0) {
                    Node *g = writable(b->cur_p->n);
                    b->cur_p->n = g;
                    g->b = (int32_t)spec;
                    g->a = 0;
                    cn = g;
                }
                GlueSpec q = glue_get(s, spec);
                b->active_width[1] = add32(b->active_width[1], q.width);
                b->active_width[2 + q.stretch_order] = add32(b->active_width[2 + q.stretch_order], q.stretch);
                b->active_width[6] = add32(b->active_width[6], q.shrink);
                if (b->second_pass && auto_breaking) try_hyphenate(b);
                break;
            }
            case N_KERN:
                if (cn->subtype == SUB_EXPLICIT) goto kern_break;
                b->active_width[1] = add32(b->active_width[1], cn->width);
                if (b->nw > 6 && cn->subtype == SUB_NORMAL && b->cur_p->prev && b->cur_p->prev != &b->temp_head &&
                    (b->cur_p->prev->n->type == N_CHAR || b->cur_p->prev->n->type == N_LIGATURE) &&
                    b->cur_p->next && (IS_CHAR(b->cur_p->next) || TYPE(b->cur_p->next) == N_LIGATURE)) {       /* a kern between two characters only */
                    b->active_width[7] = add32(b->active_width[7], kern_expand_stretch(s, b->cur_p->prev->n, b->cur_p->next->n, cn->width));
                    b->active_width[8] = add32(b->active_width[8], kern_expand_shrink(s, b->cur_p->prev->n, b->cur_p->next->n, cn->width));
                }
                break;
            case N_LIGATURE:
                b->active_width[1] = add32(b->active_width[1], char_wd(s, cn));
                if (b->nw > 6) char_fonts(b, cn);
                break;
            case N_DISC: {
                /* Try to break after a discretionary fragment, then goto done5 */
                b->disc_width = 0;
                b->disc_fs = b->disc_fh = 0;
                if (cn->list == NULL) try_break(b, b->ex_hyphen_penalty, HYPHENATED);
                else {
                    for (uint32_t i = 0; i < cn->list->count; ++i) {
                        b->disc_width = add32(b->disc_width, disc_node_width(b, cn->list->items[i], "disc3"));
                        if (b->nw > 6) disc_node_fonts(b, cn->list->items[i], i ? cn->list->items[i - 1] : NULL, i + 1 < cn->list->count ? cn->list->items[i + 1] : NULL, &b->disc_fs, &b->disc_fh);
                    }
                    b->active_width[1] = add32(b->active_width[1], b->disc_width);
                    if (b->nw > 6) { b->active_width[7] = add32(b->active_width[7], b->disc_fs); b->active_width[8] = add32(b->active_width[8], b->disc_fh); }
                    try_break(b, b->hyphen_penalty, HYPHENATED);
                    b->active_width[1] = sub32(b->active_width[1], b->disc_width);
                    if (b->nw > 6) { b->active_width[7] = sub32(b->active_width[7], b->disc_fs); b->active_width[8] = sub32(b->active_width[8], b->disc_fh); }
                }
                long r = cn->subtype;
                LN *sn = b->cur_p->next;
                while (r > 0) {
                    b->active_width[1] = add32(b->active_width[1], disc_node_width(b, sn->n, "disc4"));
                    if (b->nw > 6) {
                        int32_t fs = 0, fh = 0;
                        disc_node_fonts(b, sn->n, sn->prev ? sn->prev->n : NULL, sn->next ? sn->next->n : NULL, &fs, &fh);
                        b->active_width[7] = add32(b->active_width[7], fs);
                        b->active_width[8] = add32(b->active_width[8], fh);
                    }
                    --r;
                    sn = sn->next;
                }
                prev_p = b->cur_p;
                b->cur_p = sn;
                continue;
            }
            case N_MATH:
                auto_breaking = cn->subtype == SUB_AFTER;
                goto kern_break;
            case N_PENALTY:
                try_break(b, cn->a, UNHYPHENATED);
                break;
            case N_MARK: case N_INS: case N_ADJUST:
                break;
            default:
                tex_fatal(s, "This can't happen (paragraph)");
            }
            goto advance;
        kern_break:
            if (b->cur_p->next && !IS_CHAR(b->cur_p->next) && auto_breaking && TYPE(b->cur_p->next) == N_GLUE)
                try_break(b, 0, UNHYPHENATED);
            b->active_width[1] = add32(b->active_width[1], cn->width);
        advance:
            prev_p = b->cur_p;
            b->cur_p = b->cur_p->next;
        }
        if (b->cur_p == NULL) {
            /* Try the final line break at the end of the paragraph, and goto done if the desired breakpoints have been
             * found */
            try_break(b, EJECT_PENALTY, HYPHENATED);
            if (b->active.link != &b->active) {
                /* Find an active node with fewest demerits */
                Act *r = b->active.link;
                b->fewest_demerits = AWFUL_BAD;
                do {
                    if (r->type != DELTA && r->demerits < b->fewest_demerits) {
                        b->fewest_demerits = r->demerits;
                        b->best_bet = r;
                    }
                    r = r->link;
                } while (r != &b->active);
                b->best_line = b->best_bet->line;
                if (b->looseness == 0) goto done;
                /* Find the best active node for the desired looseness */
                r = b->active.link;
                b->actual_looseness = 0;
                do {
                    if (r->type != DELTA) {
                        long line_diff = r->line - b->best_line;
                        if ((line_diff < b->actual_looseness && b->looseness <= line_diff) ||
                            (line_diff > b->actual_looseness && b->looseness >= line_diff)) {
                            b->best_bet = r;
                            b->actual_looseness = line_diff;
                            b->fewest_demerits = r->demerits;
                        } else if (line_diff == b->actual_looseness && r->demerits < b->fewest_demerits) {
                            b->best_bet = r;
                            b->fewest_demerits = r->demerits;
                        }
                    }
                    r = r->link;
                } while (r != &b->active);
                b->best_line = b->best_bet->line;
                if (b->actual_looseness == b->looseness || b->final_pass) goto done;
            }
        }
        /* Clean up the memory by removing the break nodes */
        pool_free_all(&b->act_pool);
        pool_free_all(&b->pas_pool);
        if (!b->second_pass) {
            if (b->tracing) print_nl(s, "@secondpass");
            b->threshold = int_par(s, INT_TOLERANCE);
            b->second_pass = true;
            b->final_pass = dimen_par(s, DIMEN_EMERGENCYSTRETCH) <= 0;
        } else {
            if (b->tracing) print_nl(s, "@emergencypass");
            b->background[2] = add32(b->background[2], (int32_t)dimen_par(s, DIMEN_EMERGENCYSTRETCH));
            b->final_pass = true;
        }
    }
done:
    if (b->tracing) {
        end_diagnostic(s, true, b->diag_old);
        s->log_only = false;                    /* tex.web's normalize_selector: whatever a nested diagnostic left behind is undone */
    }
    if (b->do_last_line_fit) {
        /* Adjust the final line of the paragraph */
        if (b->best_bet->shortfall == 0) b->do_last_line_fit = false;
        else {
            GlueSpec q = glue_get(s, b->last_line_fill->n->b);
            q.width = add32(q.width, sub32(b->best_bet->shortfall, b->best_bet->glue));
            q.stretch = 0;
            Node *g = writable(b->last_line_fill->n);
            b->last_line_fill->n = g;
            g->b = (int32_t)glue_new(s, q);
            g->a = 0;
        }
    }
    /* Break the paragraph at the chosen breakpoints, justify the resulting lines to the correct widths, and append them
     * to the current vertical list */
    post_line_break(b, d);
    /* Clean up the memory by removing the break nodes */
    ln_flush(b, b->temp_head.next);
    b->temp_head.next = NULL;
    lb_free(s);
    s->pack_begin_line = 0;
}
