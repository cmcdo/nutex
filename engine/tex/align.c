/* Alignments (docs/tex-core-roadmap.md 5.13a): \halign and \valign, after tex.web part 37 (alignment).
 *
 * An alignment in progress is transient state. A checkpoint needs outer vertical mode with nest depth 0 (roadmap 5.1)
 * and an alignment lives above that, so nothing here is a cell and nothing crosses a checkpoint: the preamble, the
 * span widths and the material taken out of the cells (insertions, marks, \vadjust) are in an AlignRec, which a fatal
 * error or a rewind frees with the nest (nest_reset). The user-visible state an alignment touches (\tabskip, the
 * group levels, \prevdepth, the boxes) goes through the usual cells and the save stack.
 *
 * Three nest levels are used, as in TeX: the alignment level (internal vertical mode for \halign, restricted
 * horizontal for \valign) holds the rows and the \noalign material; a row level (the other direction) holds the
 * unset cells and the tabskip glue between them; a cell level (the same mode as the row) holds one entry. The
 * preamble is an array of columns and an array of tabskip glue specifications (one more than there are columns). */
#include "tex.h"

#include <stdlib.h>
#include <string.h>

#define IGNORE_DEPTH (-65536000L)
#define MAX_SPAN 255                    /* TeX's max_quarterword: "256 spans" cannot be recorded */

static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }
static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }

typedef struct { long n; int32_t w; } SpanW;       /* a width recorded for a cell that spans n+1 columns, starting here */

typedef struct {
    TokList *u, *v;             /* the templates; v ends with \endtemplate */
    int32_t width;              /* the widest single-column entry (NULL_FLAG while there is none) */
    SpanW *spans;               /* sorted by n; widths of entries that span further columns */
    size_t nspans, cspans;
    long extra;                 /* TeX's extra_info: the command that began the entry, then the character that ended it */
} AlignCol;

struct AlignRec {
    struct AlignRec *prev;      /* the enclosing alignment (TeX's align_stack) */
    long saved_align_state;
    AlignCol *col;
    size_t ncol, ccol;
    long *skip;                 /* skip[k] is the tabskip glue before column k, skip[ncol] the one after the last */
    size_t nskip, cskip;
    long cur_align;             /* index of the column being filled; -1 until a row begins */
    long cur_span;              /* the first column of the entry being filled */
    long cur_loop;              /* first column of the periodic part of the preamble, or -1 */
    AdjustLists adj;            /* material taken out of the cells of the row in progress */
};

bool align_in_progress(const TexState *s) { return s->al != NULL; }

/* ---- the alignment stack ---- */

static void col_free(AlignCol *c) {
    if (c->u) toklist_release(c->u);
    if (c->v) toklist_release(c->v);
    free(c->spans);
}

static void rec_free(struct AlignRec *a) {
    for (size_t i = 0; i < a->ncol; ++i) col_free(&a->col[i]);
    free(a->col);
    free(a->skip);
    adjust_free(&a->adj);
    free(a);
}

void align_free_all(TexState *s) {
    while (s->al) {
        struct AlignRec *a = s->al;
        s->al = a->prev;
        rec_free(a);
    }
}

static struct AlignRec *push_alignment(TexState *s) {
    struct AlignRec *a = xcalloc(1, sizeof *a);
    a->prev = s->al;
    a->saved_align_state = s->align_state;
    a->cur_align = -1;
    a->cur_loop = -1;
    s->al = a;
    return a;
}

static void pop_alignment(TexState *s) {
    struct AlignRec *a = s->al;
    s->al = a->prev;
    s->align_state = a->saved_align_state;
    rec_free(a);
}

static void interwoven(TexState *s) { tex_fatal(s, "Emergency stop"); }   /* (interwoven alignment preambles are not allowed) */

static AlignCol *col_add(struct AlignRec *a) {
    a->col = xgrow(a->col, &a->ccol, a->ncol + 1, sizeof *a->col, 8);
    AlignCol *c = &a->col[a->ncol++];
    memset(c, 0, sizeof *c);
    c->width = (int32_t)NULL_FLAG;
    return c;
}

static void skip_add(struct AlignRec *a, long spec) {
    a->skip = xgrow(a->skip, &a->cskip, a->nskip + 1, sizeof *a->skip, 8);
    a->skip[a->nskip] = spec;
    ++a->nskip;
}

/* new_glue(glue_ptr(...)) for tabskip glue number k, with the subtype of \tabskip. */
static Node *tabskip_node(TexState *s, struct AlignRec *a, size_t k) {
    return new_glue_node(s, a->skip[k], GLUE_TABSKIP + 1);
}

/* Adds a width to the sorted list of a column (insert, or keep the larger). */
static void span_note(AlignCol *c, long n, int32_t w) {
    size_t i = 0;
    while (i < c->nspans && c->spans[i].n < n) ++i;
    if (i < c->nspans && c->spans[i].n == n) {
        if (c->spans[i].w < w) c->spans[i].w = w;
        return;
    }
    c->spans = xgrow(c->spans, &c->cspans, c->nspans + 1, sizeof *c->spans, 4);
    memmove(c->spans + i + 1, c->spans + i, (c->nspans - i) * sizeof *c->spans);
    c->spans[i].n = n;
    c->spans[i].w = w;
    ++c->nspans;
}

/* ---- get_x_or_protected (e-TeX): like get_x_token, but a \protected macro is returned unexpanded ---- */

void get_x_or_protected(TexState *s) {
    for (;;) {
        get_token(s);
        if (!IS_EXPANDABLE(s->cur_cmd)) return;
        if (s->cur_cmd >= CMD_CALL && s->cur_cmd < CMD_END_TEMPLATE) {
            const TokList *body = toktab_get(s, (uint32_t)s->cur_chr);
            if (body->length && body->tokens[0] == TOK_SPECIAL(SPEC_PROTECTED, 0)) return;
        }
        expand(s);
    }
}

/* ---- the preamble ---- */

static void get_preamble_token(TexState *s) {
restart:
    get_token(s);
    while (s->cur_chr == SPAN_CODE && s->cur_cmd == CAT_TAB_MARK) {
        get_token(s);                           /* this token will be expanded once */
        if (IS_EXPANDABLE(s->cur_cmd)) {
            expand(s);
            get_token(s);
        }
    }
    if (s->cur_cmd == CMD_ENDV) interwoven(s);
    if (s->cur_cmd == CMD_ASSIGN_GLUE && s->cur_chr == (long)CELL(REGION_GLUE, GLUE_TABSKIP)) {
        scan_optional_equals(s);
        scan_glue(s, GLUE_VAL);
        /* eq_define / geq_define of the glue parameter; unlike an assignment, no trap_zero_glue: a zero given here stays
         * a specification of its own (a glue node made from it prints a space in short_display) */
        if (s->glue_fresh && s->cur_val == 0) s->cur_val = glue_new(s, (GlueSpec){0, 0, 0, 0, 0, 1});
        cell_assign_ex(s, CELL(REGION_GLUE, GLUE_TABSKIP), (Value)s->cur_val, int_par(s, INT_GLOBALDEFS) > 0, s->glue_fresh);
        goto restart;
    }
}

static bool is_tab_or_cr(TexState *s) { return s->cur_cmd <= CAT_CAR_RET && s->cur_cmd >= CAT_TAB_MARK; }

static void scan_preamble(TexState *s, struct AlignRec *a, NameId save_cs) {
    s->scanner_status = SCAN_ALIGNING;
    s->warning_index = save_cs;
    s->align_state = -1000000;
    TokBuf *buf = tb_new(s);
    for (;;) {
        /* append the current tabskip glue to the preamble list */
        skip_add(a, (long)cell_get(s, CELL(REGION_GLUE, GLUE_TABSKIP)));
        if (s->cur_cmd == CAT_CAR_RET) break;                   /* \cr ends the preamble */
        /* scan the template <u_j> */
        buf->length = 0;
        s->runaway_buffer = buf;
        for (;;) {
            get_preamble_token(s);
            if (s->cur_cmd == CAT_MAC_PARAM) break;
            if (is_tab_or_cr(s) && s->align_state == -1000000) {
                if (buf->length == 0 && a->cur_loop < 0 && s->cur_cmd == CAT_TAB_MARK) a->cur_loop = (long)a->ncol;
                else {
                    print_err(s, "Missing # inserted in alignment preamble");
                    back_error_end(s);
                    break;
                }
            } else if (s->cur_cmd != CAT_SPACER || buf->length != 0) tok_push(s, buf, s->cur_tok);
        }
        AlignCol *c = col_add(a);                               /* a new alignrecord */
        c->u = toklist_from_buf(buf);
        /* scan the template <v_j> */
        buf->length = 0;
        for (;;) {
            get_preamble_token(s);
            if (is_tab_or_cr(s) && s->align_state == -1000000) break;
            if (s->cur_cmd == CAT_MAC_PARAM) {
                print_err(s, "Only one # is allowed per tab");
                error_end(s);
                continue;
            }
            tok_push(s, buf, s->cur_tok);
        }
        tok_push(s, buf, TOK_CS(s->frozen_end_template));       /* put \endtemplate at the end */
        c = &a->col[a->ncol - 1];
        c->v = toklist_from_buf(buf);
    }
    tb_free(s, buf);
    s->runaway_buffer = NULL;
    s->scanner_status = SCAN_NORMAL;
}

/* ---- rows and entries ---- */

static void init_span(TexState *s, long col) {
    push_nest(s, s->mode);
    NestFrame *f = CURF(s);
    if (s->mode == -HMODE_ID) f->space_factor = 1000;
    else {
        f->prev_depth = IGNORE_DEPTH;
        normal_paragraph(s);
    }
    s->al->cur_span = col;
}

static void init_row(TexState *s) {
    struct AlignRec *a = s->al;
    int mode = (-HMODE_ID - VMODE_ID) - s->mode;
    push_nest(s, mode);
    if (mode == -HMODE_ID) CURF(s)->space_factor = 0; else CURF(s)->prev_depth = 0;
    tail_append(s, tabskip_node(s, a, 0));
    a->cur_align = 0;
    adjust_free(&a->adj);                                       /* cur_tail:=cur_head */
    init_span(s, 0);
}

static void init_col(TexState *s) {
    struct AlignRec *a = s->al;
    AlignCol *c = &a->col[a->cur_align];
    c->extra = s->cur_cmd;
    if (s->cur_cmd == CMD_OMIT) s->align_state = 0;
    else {
        back_input(s);
        begin_token_list(s, toklist_retain(c->u), TT_U_TEMPLATE);       /* now align_state = 1000000 */
    }
}

/* get_next met an alignment tab or \cr (or \span) with align_state = 0: insert the <v_j> template of the current
 * column, or just \endtemplate when the entry began with \omit. */
bool align_insert_template(TexState *s) {
    struct AlignRec *a = s->al;
    if (s->scanner_status == SCAN_ALIGNING || !a || a->cur_align < 0) interwoven(s);
    AlignCol *c = &a->col[a->cur_align];
    s->cur_cmd = (int)c->extra;
    c->extra = s->cur_chr;
    if (s->cur_cmd == CMD_OMIT) {
        Token t = TOK_CS(s->frozen_end_template);
        begin_token_list(s, toklist_new(&t, 1), TT_V_TEMPLATE);
    } else begin_token_list(s, toklist_retain(c->v), TT_V_TEMPLATE);
    s->align_state = 1000000;
    return true;
}

static int order_of(const long *total) {
    if (total[3] != 0) return 3;
    if (total[2] != 0) return 2;
    if (total[1] != 0) return 1;
    return 0;
}

static void align_peek(TexState *s);
static void fin_align(TexState *s);

/* The entry has ended (an & or \cr): package it as an unset node and record its width. True when the row ended too. */
static bool fin_col(TexState *s) {
    struct AlignRec *a = s->al;
    if (!a || a->cur_align < 0) tex_fatal(s, "This can't happen (endv)");
    long cur = a->cur_align;
    if (s->align_state < 500000) interwoven(s);
    AlignCol *c = &a->col[cur];
    /* if the preamble list has been traversed, check that the row has ended */
    if ((size_t)cur + 1 == a->ncol && c->extra < CR_CODE) {
        if (a->cur_loop >= 0) {
            /* lengthen the preamble periodically: copy the templates of the next column of the periodic part */
            AlignCol *src = &a->col[a->cur_loop];
            AlignCol *n = col_add(a);
            src = &a->col[a->cur_loop];                         /* col_add may have moved the array */
            n->u = toklist_retain(src->u);
            n->v = toklist_retain(src->v);
            skip_add(a, a->skip[a->cur_loop + 1]);
            ++a->cur_loop;
            c = &a->col[cur];
        } else {
            print_err(s, "Extra alignment tab has been changed to ");
            print_esc_lit(s, "cr");
            error_end(s);
            c->extra = CR_CODE;
        }
    }
    long p = cur + 1;
    if (c->extra != SPAN_CODE) {
        unsave(s);
        new_save_level(s, ALIGN_GROUP);
        /* package an unset box for the current column and record its width */
        Node *u;
        int32_t w;
        if (s->mode == -HMODE_ID) {
            NodeSync *tags = sync_tags_of_frame(CURF(s), true);
            u = hpack(s, &CURF(s)->list, 0, ADDITIONAL, &a->adj);
            u->sync = sync_tags_merged(s, tags, box_list_count(u));
            u->hashed = false;
            w = u->width;
        } else {
            u = vpackage(s, &CURF(s)->list, 0, ADDITIONAL, 0);
            w = u->height;
        }
        long n = a->cur_span == cur ? 0 : cur - a->cur_span;     /* this represents a span count of 1 */
        if (n > MAX_SPAN) tex_fatal(s, "This can't happen (256 spans)");
        c = &a->col[cur];
        if (a->cur_span != cur) span_note(&a->col[a->cur_span], n, w);
        else if (w > c->width) c->width = w;
        u->type = N_UNSET;
        u->subtype = (uint8_t)n;
        int o = order_of(s->pack_stretch);
        u->glue_order = (uint8_t)o;
        u->a = (int32_t)s->pack_stretch[o];
        o = order_of(s->pack_shrink);
        u->glue_sign = (uint8_t)o;
        u->b = (int32_t)s->pack_shrink[o];
        u->glue_set = 0.0;
        pop_nest(s);
        tail_append(s, u);
        /* copy the tabskip glue between columns */
        tail_append(s, tabskip_node(s, a, (size_t)cur + 1));
        if (c->extra >= CR_CODE) return true;
        init_span(s, p);
    }
    s->align_state = 1000000;
    do get_x_or_protected(s); while (s->cur_cmd == CAT_SPACER);
    a->cur_align = p;
    init_col(s);
    return false;
}

static void fin_row(TexState *s) {
    struct AlignRec *a = s->al;
    Node *p;
    if (s->mode == -HMODE_ID) {
        p = hpack(s, &CURF(s)->list, 0, ADDITIONAL, NULL);
        pop_nest(s);
        p->type = N_UNSET; p->a = 0; p->b = 0; p->glue_set = 0.0;
        adjust_append(s, &a->adj, true);
        append_to_vlist(s, p);
        adjust_append(s, &a->adj, false);
    } else {
        p = vpackage(s, &CURF(s)->list, 0, ADDITIONAL, MAX_DIMEN);
        pop_nest(s);
        p->type = N_UNSET; p->a = 0; p->b = 0; p->glue_set = 0.0;
        tail_append(s, p);
        CURF(s)->space_factor = 1000;
    }
    uint32_t every = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYCR));
    if (every) begin_token_list(s, toklist_retain(toktab_get(s, every)), TT_EVERY_CR);
    align_peek(s);
}

void do_endv(TexState *s) {
    size_t base = s->input_length;
    while (base > 0) {
        const InputLevel *l = &s->input[base - 1];
        if (l->kind == LV_TOKENS && l->token_type != TT_V_TEMPLATE && l->index >= level_length(l)) --base;
        else break;
    }
    if (base == 0) interwoven(s);
    const InputLevel *l = &s->input[base - 1];
    if (l->kind != LV_TOKENS || l->token_type != TT_V_TEMPLATE || l->index < level_length(l)) interwoven(s);
    if (s->cur_group == ALIGN_GROUP) {
        end_graf(s);
        if (fin_col(s)) fin_row(s);
    } else off_save(s);
}

static void align_peek(TexState *s) {
restart:
    s->align_state = 1000000;
    do get_x_or_protected(s); while (s->cur_cmd == CAT_SPACER);
    if (s->cur_cmd == CMD_NO_ALIGN) {
        scan_left_brace(s);
        new_save_level(s, NO_ALIGN_GROUP);
        if (s->mode == -VMODE_ID) normal_paragraph(s);
    } else if (s->cur_cmd == CAT_RIGHT_BRACE) {
        fin_align(s);
    } else if (s->cur_cmd == CAT_CAR_RET && s->cur_chr == CR_CR_CODE) goto restart;     /* ignore \crcr */
    else {
        init_row(s);                                            /* start a new row */
        init_col(s);                                            /* start a new column and replace what we peeked at */
    }
}

void init_align(TexState *s) {
    NameId save_cs = s->cur_cs;                                 /* \halign or \valign, usually */
    struct AlignRec *a = push_alignment(s);
    s->align_state = -1000000;                                  /* enter a new alignment level */
    NestFrame *e = CURF(s);
    int emode = e->mode;
    long pd, sf = e->space_factor, cl = e->clang;
    if (abs(emode) == MMODE_ID) {
        math_check_display_align(s);                            /* "Improper \halign inside $$'s" */
        pd = math_enclosing_prev_depth(s);
        push_nest(s, -VMODE_ID);
    } else {
        pd = get_prev_depth(s);
        push_nest(s, emode > 0 ? -emode : emode);               /* enter a new semantic level */
    }
    NestFrame *f = CURF(s);
    if (abs(f->mode) == VMODE_ID) f->prev_depth = pd; else { f->space_factor = sf; f->clang = cl; }
    long spec_code, dimen;
    scan_spec(s, ALIGN_GROUP, &spec_code, &dimen);
    f = CURF(s);
    f->spec_code = spec_code;
    f->spec_dimen = dimen;
    f->group = ALIGN_GROUP;
    scan_preamble(s, a, save_cs);
    new_save_level(s, ALIGN_GROUP);
    uint32_t every = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYCR));
    if (every) begin_token_list(s, toklist_retain(toktab_get(s, every)), TT_EVERY_CR);
    align_peek(s);                                              /* look for \noalign or \omit */
}

/* ---- the end of the alignment ---- */

static Node *own(Node *n) {
    if (n->refs == 1) { n->hashed = false; return n; }
    Node *c = node_clone(n);
    node_release(n);
    return c;
}

static Node *null_box(TexState *s, bool vertical, int32_t size) {
    Node *u = node_new(&s->nodes, vertical ? N_VLIST : N_HLIST);
    if (vertical) u->height = size; else u->width = size;
    return u;
}

static void fin_align(TexState *s) {
    if (s->cur_group != ALIGN_GROUP) tex_fatal(s, "This can't happen (align1)");
    unsave(s);                                                  /* that align_group was for individual entries */
    if (s->cur_group != ALIGN_GROUP) tex_fatal(s, "This can't happen (align0)");
    unsave(s);                                                  /* that align_group was for the whole alignment */
    struct AlignRec *a = s->al;
    bool horizontal = s->mode == -VMODE_ID;                     /* \halign */
    long spec_code = CURF(s)->spec_code, spec_dimen = CURF(s)->spec_dimen;
    long mode_line = CURF(s)->mode_line;
    bool in_display = s->nest_len >= 2 && s->nest[s->nest_len - 2].mode == MMODE_ID;
    long oshift = in_display ? (long)cell_get(s, CELL(REGION_DIMEN, DIMEN_DISPLAYINDENT)) : 0;

    /* go through the preamble list, determining the column widths */
    for (size_t k = 0; k < a->ncol; ++k) {
        AlignCol *q = &a->col[k];
        if (q->width == (int32_t)NULL_FLAG) {                   /* nullify width(q) and the tabskip glue following this column */
            q->width = 0;
            a->skip[k + 1] = 0;
        }
        if (q->nspans && k + 1 < a->ncol) {                     /* merge the widths in the span nodes of q with those of p */
            int32_t t = add32(q->width, glue_get(s, a->skip[k + 1]).width);
            AlignCol *p = &a->col[k + 1];
            for (size_t i = 0; i < q->nspans; ++i) {
                int32_t w = sub32(q->spans[i].w, t);
                if (q->spans[i].n == 1) { if (w > p->width) p->width = w; }
                else span_note(p, q->spans[i].n - 1, w);
            }
        }
    }

    /* package the preamble list, to determine the actual tabskip glue amounts, and let p point to this prototype box */
    NodeVec pre = {0};
    for (size_t k = 0; k < a->ncol; ++k) {
        nv_push(&pre, tabskip_node(s, a, k));
        Node *u = node_new(&s->nodes, N_UNSET);
        if (horizontal) u->width = a->col[k].width; else u->height = a->col[k].width;
        nv_push(&pre, u);
    }
    nv_push(&pre, tabskip_node(s, a, a->ncol));
    s->pack_begin_line = -labs(mode_line);
    Node *p;
    if (horizontal) {
        s->pack_no_rule = true;                                 /* TeX sets \overfullrule to 0 for this one packing */
        p = hpack(s, &pre, spec_dimen, (int)spec_code, NULL);
        s->pack_no_rule = false;
    } else p = vpackage(s, &pre, spec_dimen, (int)spec_code, MAX_DIMEN);
    s->pack_begin_line = 0;
    nv_free(&pre);

    bool trailing_box = false;
    /* set the glue in all the unset boxes of the current list */
    NodeVec *list = &CURF(s)->list;
    for (size_t i = 0; i < list->count; ++i) {
        Node *q = list->items[i];
        if (q->type == N_UNSET) {
            /* set the unset nodes in the current list */
            q = own(q);
            list->items[i] = q;
            if (horizontal) { q->type = N_HLIST; q->width = p->width; }
            else { q->type = N_VLIST; q->height = p->height; }
            q->glue_order = p->glue_order;
            q->glue_sign = p->glue_sign;
            q->glue_set = p->glue_set;
            q->shift = (int32_t)oshift;
            if (horizontal && in_display) q->subtype = 2;       /* e-TeX's set_box_lr(q)(dlist), for ship_out */
            q->a = q->b = 0;
            NodeList *old = q->list;
            NodeVec row = {0};
            size_t col = 0;                                     /* the prototype column the next entry starts in */
            for (uint32_t j = 0; old && j < old->count; ++j) {
                Node *r = old->items[j];
                if ((j & 1) == 0 || r->type != N_UNSET) { nv_push(&row, node_retain(r)); continue; }
                /* set the glue in node r and change it from an unset node */
                r = node_clone(r);
                long n = r->subtype;
                int32_t t = a->col[col].width, w = t;
                NodeVec extra = {0};
                while (n > 0) {
                    --n;
                    /* append tabskip glue and an empty box to the list, and update t as the prototype nodes are passed */
                    GlueSpec v = glue_get(s, a->skip[col + 1]);
                    nv_push(&extra, tabskip_node(s, a, col + 1));
                    t = add32(t, v.width);
                    if (p->glue_sign == GLUE_STRETCHING) {
                        if (v.stretch_order == p->glue_order) t = add32(t, (int32_t)tex_round(p->glue_set * (double)v.stretch));
                    } else if (p->glue_sign == GLUE_SHRINKING) {
                        if (v.shrink_order == p->glue_order) t = sub32(t, (int32_t)tex_round(p->glue_set * (double)v.shrink));
                    }
                    ++col;
                    nv_push(&extra, null_box(s, !horizontal, a->col[col].width));
                    t = add32(t, a->col[col].width);
                }
                if (horizontal) {
                    /* make the unset node r into an hlist_node of width w, setting the glue as if the width were t */
                    r->height = q->height;
                    r->depth = q->depth;
                    if (t == r->width) { r->glue_sign = GLUE_NORMAL; r->glue_order = 0; r->glue_set = 0.0; }
                    else if (t > r->width) {
                        r->glue_sign = GLUE_STRETCHING;
                        if (r->a == 0) r->glue_set = 0.0;
                        else r->glue_set = (double)sub32(t, r->width) / (double)r->a;
                    } else {
                        r->glue_order = r->glue_sign;
                        r->glue_sign = GLUE_SHRINKING;
                        if (r->b == 0) r->glue_set = 0.0;
                        else if (r->glue_order == 0 && sub32(r->width, t) > r->b) r->glue_set = 1.0;
                        else r->glue_set = (double)sub32(r->width, t) / (double)r->b;
                    }
                    r->width = w;
                    r->type = N_HLIST;
                } else {
                    /* make the unset node r into a vlist_node of height w, setting the glue as if the height were t */
                    r->width = q->width;
                    if (t == r->height) { r->glue_sign = GLUE_NORMAL; r->glue_order = 0; r->glue_set = 0.0; }
                    else if (t > r->height) {
                        r->glue_sign = GLUE_STRETCHING;
                        if (r->a == 0) r->glue_set = 0.0;
                        else r->glue_set = (double)sub32(t, r->height) / (double)r->a;
                    } else {
                        r->glue_order = r->glue_sign;
                        r->glue_sign = GLUE_SHRINKING;
                        if (r->b == 0) r->glue_set = 0.0;
                        else if (r->glue_order == 0 && sub32(r->height, t) > r->b) r->glue_set = 1.0;
                        else r->glue_set = (double)sub32(r->height, t) / (double)r->b;
                    }
                    r->height = w;
                    r->type = N_VLIST;
                }
                r->shift = 0;
                r->subtype = 0;                                 /* the span count is not a box_lr (e-TeX prints 2 as "display") */
                r->a = r->b = 0;
                nv_push(&row, r);
                for (size_t e = 0; e < extra.count; ++e) nv_push(&row, extra.items[e]);
                free(extra.items);
                ++col;
            }
            q->list = nv_freeze(&row);
            nv_free(&row);
            nodelist_release(old);
        } else if (q->type == N_RULE) {
            /* make the running dimensions in rule q extend to the boundaries of the alignment */
            bool rw = q->width == (int32_t)NULL_FLAG, rh = q->height == (int32_t)NULL_FLAG, rd = q->depth == (int32_t)NULL_FLAG;
            if (rw || rh || rd) {
                q = own(q);
                list->items[i] = q;
                if (rw) q->width = p->width;
                if (rh) q->height = p->height;
                if (rd) q->depth = p->depth;
            }
            if (oshift != 0) {
                /* in a display the rule goes into a box of its own, shifted like the rows: link(s):=hpack(q,natural) */
                NodeVec one = {0};
                nv_push(&one, node_retain(q));
                Node *bx = hpack(s, &one, 0, ADDITIONAL, NULL);
                nv_free(&one);
                bx->shift = (int32_t)oshift;
                bx->hashed = false;
                node_release(list->items[i]);
                list->items[i] = bx;
                if (i + 1 == list->count) trailing_box = true;
            }
        }
    }
    node_release(p);
    pop_alignment(s);

    /* insert the current list into its environment */
    NestFrame *am = CURF(s);
    long pd = am->prev_depth, sf = am->space_factor, cl = am->clang;
    NodeVec moved = *list;
    list->items = NULL;
    list->count = list->cap = 0;
    pop_nest(s);
    if (abs(s->mode) == MMODE_ID) {
        math_finish_display_align(s, &moved, pd, trailing_box);
        return;
    }
    if (abs(s->mode) == VMODE_ID) set_prev_depth(s, pd);
    else { CURF(s)->space_factor = sf; CURF(s)->clang = cl; }
    for (size_t i = 0; i < moved.count; ++i) tail_append(s, moved.items[i]);
    free(moved.items);
    if (s->mode == VMODE_ID) page_build(s);
}

/* ---- the commands ---- */

void align_group_end(TexState *s) {
    back_input(s);
    s->cur_tok = TOK_CS(s->frozen_cr);
    print_err(s, "Missing ");
    print_esc_lit(s, "cr");
    print_str(s, " inserted");
    ins_error_end(s);
}

void no_align_group_end(TexState *s) {
    end_graf(s);
    unsave(s);
    align_peek(s);
}

void no_align_error(TexState *s) {
    print_err(s, "Misplaced ");
    print_esc_lit(s, "noalign");
    error_end(s);
}

void omit_error(TexState *s) {
    print_err(s, "Misplaced ");
    print_esc_lit(s, "omit");
    error_end(s);
}
