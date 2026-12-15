/* Packaging lists into boxes: TeX's hpack and vpackage, with the underfull and overfull reports. */
#include "tex.h"
#include "font.h"
#include "native.h"

#include <string.h>

#define INF_BAD 10000L

/* TeX's integer arithmetic wraps; so does ours, without undefined behaviour. */
static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }

long badness(long t, long s) {
    if (t == 0) return 0;
    if (s <= 0) return INF_BAD;
    long r;
    if (t <= 7230584) r = (t * 297) / s;
    else if (s >= 1663497) r = t / (s / 297);
    else r = t;
    if (r > 1290) return INF_BAD;
    return (r * r * r + 0400000) / 01000000;
}

static long int_cell(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }
static long dimen_cell(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_DIMEN, which)); }

static bool ps_output_active(TexState *s) { return cell_get(s, CELL(REGION_PSEUDO, PS_OUTPUT_ACTIVE)) != 0; }

static void set_badness(TexState *s, long v) {
    cell_set(s, CELL(REGION_PSEUDO, PS_BADNESS), v, true);
}

/* The end of an overfull or underfull report: where it happened, the list, and the box (TeX 663 for an hbox, 675 for a vbox:
 * while \output is active neither says where, and an hbox still shows its list). */
static void finish_report(TexState *s, Node *r, bool horizontal) {
    if (ps_output_active(s)) {
        print_str(s, ") has occurred while ");
        print_esc_lit(s, "output");
        print_str(s, " is active");
    } else {
        if (s->pack_begin_line > 0) {
            print_str(s, ") in paragraph at lines ");
            print_int(s, labs(s->pack_begin_line));
            print_str(s, "--");
        } else if (s->pack_begin_line < 0) {
            print_str(s, ") in alignment at lines ");
            print_int(s, labs(s->pack_begin_line));
            print_str(s, "--");
        } else {
            print_str(s, ") detected at line ");
        }
        s->unit_uses_line = true;
        print_int(s, current_line(s));
        if (!horizontal) {
            print_ln(s);
        }
    }
    if (horizontal) {
        print_ln(s);
        s->font_in_short_display = 0;
        short_display(s, r->list);
        print_ln(s);
    }
    bool old = begin_diagnostic(s);
    show_box_node(s, r);
    end_diagnostic(s, true, old);
}

static int stretch_order_of(const long *total) {
    if (total[3] != 0) return 3;
    if (total[2] != 0) return 2;
    if (total[1] != 0) return 1;
    return 0;
}

/* pdfTeX's font expansion in hpack (roadmap 5.19). A line that comes out of the paragraph builder is packed after its characters
 * have been given the expansion ratio that makes up the difference between its natural width and the width wanted: the
 * ratio is that difference as a share of what the fonts of the line can stretch (or shrink) at their limits, rounded to the
 * step, and every character takes the ratio times its \\efcode. The characters then belong to expanded instances of their
 * fonts (widths scaled), the glue takes what is left. Returns the new excess. */
/* The expansion ratio of one character for the ratio r of the line: r times its \\efcode (rounded), then rounded to the step. */
static long char_ratio(TexState *s, long frac, long lim, long base, int c, long step) {
    long ef = (long)cell_get(s, FONTEF_CELL(base, c));
    int64_t num = (int64_t)(frac < 0 ? -frac : frac) * lim * ef, den = 1000000;
    long e = (long)((2 * num + den) / (2 * den));
    e = (e + step / 2) / step * step;
    return frac < 0 ? -e : e;
}

/* The characters of a list inside a discretionary, in the fonts a ratio r gives them (a new list; the old one is released by the clone). */
static NodeList *expand_list(TexState *s, const NodeList *l, long frac, long lim) {
    if (!l) return NULL;
    NodeVec v = {0};
    for (uint32_t k = 0; k < l->count; ++k) {
        const Node *q = l->items[k];
        if (q->type == N_CHAR || q->type == N_LIGATURE) {
            long base = font_base(s, q->font);
            long step = (long)cell_get(s, FONTEXP_CELL(base, FX_STEP));
            long e = step == 0 ? 0 : char_ratio(s, frac, lim, base, q->chr, step);
            if (e != 0) {
                long inst = font_expanded(s, q->font, (int)e);
                font_expansion_claim(s, q->font, (int)e);
                if (q->type == N_CHAR) { nv_push(&v, char_node(s, inst, q->chr)); continue; }
                Node *n = node_clone(q);
                n->font = (uint16_t)inst;
                n->hashed = false;
                if (n->list) {
                    NodeVec parts = {0};
                    for (uint32_t m = 0; m < n->list->count; ++m) {
                        const Node *c = n->list->items[m];
                        nv_push(&parts, c->type == N_CHAR ? char_node(s, inst, c->chr) : node_retain(n->list->items[m]));
                    }
                    nodelist_release(n->list);
                    n->list = nv_freeze(&parts);
                    nv_free(&parts);
                }
                nv_push(&v, n);
                continue;
            }
        }
        nv_push(&v, node_retain(l->items[k]));
    }
    NodeList *res = nv_freeze(&v);
    nv_free(&v);
    return res;
}

static int32_t hpack_expand(TexState *s, NodeVec *out, int32_t x, const long *total_stretch, const long *total_shrink) {
    ExpCtx ctx;
    expand_ctx_init(&ctx);
    int32_t fs = 0, fh = 0;
    const Node *prev = NULL;
    for (size_t i = 0; i < out->count; ++i) {
        const Node *p = out->items[i];
        if (p->type == N_CHAR || p->type == N_LIGATURE) {
            expand_check_font(s, &ctx, p->font);
            fs = add32(fs, char_expand_stretch(s, p->font, p->chr));
            fh = add32(fh, char_expand_shrink(s, p->font, p->chr));
        } else if (p->type == N_KERN && p->subtype == SUB_NORMAL && prev && (prev->type == N_CHAR || prev->type == N_LIGATURE) &&
                   i + 1 < out->count && (out->items[i + 1]->type == N_CHAR || out->items[i + 1]->type == N_LIGATURE)) {
            fs = add32(fs, kern_expand_stretch(s, prev, out->items[i + 1], p->width));
            fh = add32(fh, kern_expand_shrink(s, prev, out->items[i + 1], p->width));
        }
        prev = p;
    }
    if (x == 0) return x;
    if (x > 0 ? stretch_order_of(total_stretch) != 0 : stretch_order_of(total_shrink) != 0) return x;      /* infinite glue does the work: no expansion */
    long frac = expansion_fraction(&ctx, x, fs, fh);
    if (frac == 0) {
        /* the fonts could have taken part but the share rounds to nothing: pdfTeX returns the box of its cal_expand_ratio pass, whose
         * glue fields it never set; here they are "no glue set". pdfTeX's hold what its memory held (DEVIATIONS.md). */
        if (x > 0 ? (fs > 0 && ctx.max_stretch > 0) : (fh > 0 && ctx.max_shrink > 0)) return 0;
        return x;
    }
    long lim = frac > 0 ? ctx.max_stretch : ctx.max_shrink;
    for (size_t i = 0; i < out->count; ++i) {
        Node *p = out->items[i];
        if (p->type == N_DISC) {                       /* the characters of a discretionary are shown in the expanded fonts too */
            Node *n = node_clone(p);
            NodeList *l1 = expand_list(s, p->list, frac, lim), *l2 = expand_list(s, p->list2, frac, lim);
            nodelist_release(n->list); nodelist_release(n->list2);
            n->list = l1; n->list2 = l2;
            node_release(p);
            out->items[i] = n;
            continue;
        }
        if (p->type != N_CHAR && p->type != N_LIGATURE) continue;
        long base = font_base(s, p->font);
        long step = (long)cell_get(s, FONTEXP_CELL(base, FX_STEP));
        if (step == 0) continue;
        long e = char_ratio(s, frac, lim, base, p->chr, step);
        if (e == 0) continue;
        long inst = font_expanded(s, p->font, (int)e);
        font_expansion_claim(s, p->font, (int)e);
        int32_t old_wd = font_info_of(font_of(s, p->font), p->chr)->wd, new_wd = font_info_of(font_of(s, inst), p->chr)->wd;
        if (p->type == N_CHAR) {
            Node *n = char_node(s, inst, p->chr);
            node_release(p);
            out->items[i] = n;
        } else {
            Node *n = node_clone(p);
            n->font = (uint16_t)inst;
            n->hashed = false;
            if (n->list) {                          /* the characters the ligature was made of take the font too (\\showbox prints them) */
                NodeVec parts = {0};
                for (uint32_t k = 0; k < n->list->count; ++k) {
                    const Node *q = n->list->items[k];
                    nv_push(&parts, q->type == N_CHAR ? char_node(s, inst, q->chr) : node_retain(n->list->items[k]));
                }
                nodelist_release(n->list);
                n->list = nv_freeze(&parts);
                nv_free(&parts);
            }
            node_release(p);
            out->items[i] = n;
        }
        x = sub32(x, sub32(new_wd, old_wd));
    }
    /* A font kern between two characters of the line is looked up again, for the characters as they are now, wherever the left one is
     * not expanded and the kern could stretch or shrink (kern_for_pair): a math italic correction becomes the font's kern for the
     * pair, mostly none, and so does the kern made for the characters a ligature stands for. Next to an expanded character the
     * kern stays as it is. (pdfTeX; found with lines whose share of expansion rounds to nothing for some characters.) */
    for (size_t i = 1; i + 1 < out->count; ++i) {
        Node *k = out->items[i];
        if (k->type != N_KERN || k->subtype != SUB_NORMAL) {
            continue;
        }
        const Node *left = out->items[i - 1];
        const Node *right = out->items[i + 1];
        if (left->type != N_CHAR && left->type != N_LIGATURE) {
            continue;
        }
        if (right->type != N_CHAR && right->type != N_LIGATURE) {
            continue;
        }
        if (font_base(s, left->font) != left->font) {
            continue;
        }
        int32_t new_kern = kern_for_pair(s, left, right, k->width, frac > 0);
        if (new_kern == k->width) {
            continue;
        }
        Node *replacement = node_clone(k);
        replacement->width = new_kern;
        replacement->hashed = false;
        x = sub32(x, sub32(new_kern, k->width));
        node_release(k);
        out->items[i] = replacement;
    }
    return x;
}

void adjust_free(AdjustLists *a) {
    nv_free(&a->post);
    nv_free(&a->pre);
}

void adjust_append(TexState *s, AdjustLists *a, bool pre) {
    NodeVec *v = pre ? &a->pre : &a->post;
    for (size_t i = 0; i < v->count; ++i) tail_append(s, v->items[i]);        /* the contribution list, in outer vertical mode */
    v->count = 0;
}

/* A merge for sync_tags_merged: the word at `at` in the box took `count` items of the list after it. */
static void note_merge(TexState *s, size_t at, size_t count) {
    if (s->pack_nmerges == s->pack_cmerges) {
        uint32_t cap = s->pack_cmerges * 2;
        if (cap == 0) {
            cap = 16;
        }
        s->pack_merges = xrealloc(s->pack_merges, 2 * (size_t)cap * sizeof *s->pack_merges);
        s->pack_cmerges = cap;
    }
    s->pack_merges[2 * s->pack_nmerges] = (uint32_t)at;
    s->pack_merges[2 * s->pack_nmerges + 1] = (uint32_t)count;
    s->pack_nmerges += 1;
}

Node *hpack(TexState *s, NodeVec *list, long w, int m, AdjustLists *adjust) {
    set_badness(s, 0);
    s->pack_nmerges = 0;
    Node *r = node_new(&s->nodes, N_HLIST);
    int32_t h = 0, d = 0, x = 0;
    long total_stretch[4] = {0, 0, 0, 0}, total_shrink[4] = {0, 0, 0, 0};
    NodeVec out = {0};
    for (size_t i = 0; i < list->count; ++i) {
        Node *p = list->items[i];
        int32_t sh;
        const Node *chr = p;
        if (p->type == N_CHAR || p->type == N_LIGATURE) {
            const CharInfo *ci = font_info_of(font_of(s, chr->font), chr->chr);
            x = add32(x, ci->wd);
            if (ci->ht > h) h = ci->ht;
            if (ci->dp > d) d = ci->dp;
            nv_push(&out, p);
            continue;
        }
        switch (p->type) {
        case N_HLIST: case N_VLIST: case N_RULE: case N_UNSET:
            x = add32(x, p->width);
            sh = p->type >= N_RULE ? 0 : p->shift;
            if (sub32(p->height, sh) > h) h = sub32(p->height, sh);
            if (add32(p->depth, sh) > d) d = add32(p->depth, sh);
            break;
        case N_INS: case N_MARK: case N_ADJUST:
            if (adjust) {
                if (p->type == N_ADJUST) {
                    if (p->list) nv_append_list(p->subtype ? &adjust->pre : &adjust->post, p->list);
                    node_release(p);
                } else nv_push(&adjust->post, p);
                continue;
            }
            break;
        case N_GLUE: {
            GlueSpec g = glue_get(s, p->b);
            x = add32(x, g.width);
            total_stretch[g.stretch_order] = add32((int32_t)total_stretch[g.stretch_order], g.stretch);
            total_shrink[g.shrink_order] = add32((int32_t)total_shrink[g.shrink_order], g.shrink);
            if (p->subtype >= SUB_A_LEADERS) {
                if (p->leader->height > h) h = p->leader->height;
                if (p->leader->depth > d) d = p->leader->depth;
            }
            break;
        }
        case N_KERN: case N_MATH:
            x = add32(x, p->width);
            break;
        case N_WHATSIT:
            if (native_is_word(p)) {
                /* XeTeX merges a native word with the pieces of its font after it, the discretionaries between them going: what
                 * hyphenation split and did not break at is one word again, and a word broken at a hyphen ends with it */
                int k = 0;
                for (size_t back = 0; back < out.count && back < 256; ++back) {
                    const Node *before = out.items[out.count - 1 - back];
                    if (before->type == N_DISC) {
                        k = (int)before->subtype - (int)back;
                        break;
                    }
                }
                size_t end = i + 1;
                Node *merged = native_merge_chain(s, list->items, list->count, i, k, &end);
                if (merged != NULL) {
                    for (size_t j = i; j < end; ++j) {
                        node_release(list->items[j]);
                    }
                    note_merge(s, out.count, end - 1 - i);
                    p = merged;
                    i = end - 1;
                }
            }
            /* XeTeX: a native word or glyph is as wide as it is measured, and as high and deep */
            if (native_has_width(p)) {
                x = add32(x, p->width);
                if (p->height > h) {
                    h = p->height;
                }
                if (p->depth > d) {
                    d = p->depth;
                }
            }
            break;
        default: break;
        }
        nv_push(&out, p);
    }
    list->count = 0;                    /* the nodes are in `out` or were released */
    for (int k = 0; k < 4; ++k) s->hp_shrink[k] = total_shrink[k];     /* after_math reads them (TeX's total_shrink) */
    r->height = h;
    r->depth = d;
    if (m == 1) w = add32((int32_t)w, x);
    r->width = (int32_t)w;
    x = sub32((int32_t)w, x);           /* now x is the excess to be made up */
    if (s->pack_expand) {               /* a line of a paragraph: pdfTeX's font expansion */
        s->pack_expand = false;
        if (int_cell(s, INT_PDFADJUSTSPACING) > 0) x = hpack_expand(s, &out, x, total_stretch, total_shrink);
    }
    enum { DONE, REPORT } what = DONE;
    if (x == 0) {
        r->glue_sign = GLUE_NORMAL; r->glue_order = 0; r->glue_set = 0.0;
    } else if (x > 0) {
        int o = stretch_order_of(total_stretch);
        r->glue_order = (uint8_t)o;
        r->glue_sign = GLUE_STRETCHING;
        if (total_stretch[o] != 0) r->glue_set = (double)x / (double)total_stretch[o];
        else { r->glue_sign = GLUE_NORMAL; r->glue_set = 0.0; }
        if (o == 0 && out.count > 0) {
            long bad = badness(x, total_stretch[0]);
            set_badness(s, bad);
            if (bad > int_cell(s, INT_HBADNESS)) {
                print_ln(s);
                print_nl(s, bad > 100 ? "Underfull" : "Loose");
                print_str(s, " \\hbox (badness ");
                print_int(s, bad);
                what = REPORT;
            }
        }
    } else {
        int o = stretch_order_of(total_shrink);
        r->glue_order = (uint8_t)o;
        r->glue_sign = GLUE_SHRINKING;
        if (total_shrink[o] != 0) r->glue_set = (double)(-(int64_t)x) / (double)total_shrink[o];
        else { r->glue_sign = GLUE_NORMAL; r->glue_set = 0.0; }
        if (total_shrink[o] < -(long)x && o == 0 && out.count > 0) {
            set_badness(s, 1000000);
            r->glue_set = 1.0;
            long excess = -(long)x - total_shrink[0];
            if (excess > dimen_cell(s, DIMEN_HFUZZ) || int_cell(s, INT_HBADNESS) < 100) {
                long rule = dimen_cell(s, DIMEN_OVERFULLRULE);
                if (rule > 0 && excess > dimen_cell(s, DIMEN_HFUZZ) && !s->pack_no_rule) {
                    Node *q = node_new(&s->nodes, N_RULE);
                    q->width = (int32_t)rule; q->height = NULL_FLAG; q->depth = NULL_FLAG;
                    nv_push(&out, q);
                }
                print_ln(s);
                print_nl(s, "Overfull \\hbox (");
                print_scaled(s, excess);
                print_str(s, "pt too wide");
                what = REPORT;
            }
        } else if (o == 0 && out.count > 0) {
            long bad = badness(-(long)x, total_shrink[0]);
            set_badness(s, bad);
            if (bad > int_cell(s, INT_HBADNESS)) {
                print_ln(s);
                print_nl(s, "Tight \\hbox (badness ");
                print_int(s, bad);
                what = REPORT;
            }
        }
    }
    memcpy(s->pack_stretch, total_stretch, sizeof total_stretch);       /* fin_col packs an unset node from these */
    memcpy(s->pack_shrink, total_shrink, sizeof total_shrink);
    r->list = nv_freeze(&out);
    nv_free(&out);
    if (what == REPORT) finish_report(s, r, true);
    return r;
}

Node *vpackage(TexState *s, NodeVec *list, long h, int m, long l) {
    if (list == &CURF(s)->list) nest_settle_traps(s);       /* a display alignment that ended in a rule (build.c) */
    set_badness(s, 0);
    Node *r = node_new(&s->nodes, N_VLIST);
    int32_t w = 0, d = 0, x = 0;
    long total_stretch[4] = {0, 0, 0, 0}, total_shrink[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < list->count; ++i) {
        Node *p = list->items[i];
        if (p->type == N_CHAR) tex_fatal(s, "This can't happen (vpack)");
        switch (p->type) {
        case N_HLIST: case N_VLIST: case N_RULE: case N_UNSET: {
            x = add32(add32(x, d), p->height);
            d = p->depth;
            int32_t sh = p->type >= N_RULE ? 0 : p->shift;
            if (add32(p->width, sh) > w) w = add32(p->width, sh);
            break;
        }
        case N_GLUE: {
            x = add32(x, d);
            d = 0;
            GlueSpec g = glue_get(s, p->b);
            x = add32(x, g.width);
            total_stretch[g.stretch_order] = add32((int32_t)total_stretch[g.stretch_order], g.stretch);
            total_shrink[g.shrink_order] = add32((int32_t)total_shrink[g.shrink_order], g.shrink);
            if (p->subtype >= SUB_A_LEADERS && p->leader->width > w) w = p->leader->width;
            break;
        }
        case N_KERN:
            x = add32(add32(x, d), p->width);
            d = 0;
            break;
        default: break;
        }
    }
    r->width = w;
    if (d > l) {
        x = add32(x, sub32(d, (int32_t)l));
        r->depth = (int32_t)l;
    } else r->depth = d;
    if (m == 1) h = add32((int32_t)h, x);
    r->height = (int32_t)h;
    x = sub32((int32_t)h, x);
    bool report = false;
    bool nonempty = list->count > 0;
    long vbad = s->vpack_quiet ? INF_BAD : int_cell(s, INT_VBADNESS), vfuzz = s->vpack_quiet ? MAX_DIMEN : dimen_cell(s, DIMEN_VFUZZ);
    if (x == 0) {
        r->glue_sign = GLUE_NORMAL; r->glue_order = 0; r->glue_set = 0.0;
    } else if (x > 0) {
        int o = stretch_order_of(total_stretch);
        r->glue_order = (uint8_t)o;
        r->glue_sign = GLUE_STRETCHING;
        if (total_stretch[o] != 0) r->glue_set = (double)x / (double)total_stretch[o];
        else { r->glue_sign = GLUE_NORMAL; r->glue_set = 0.0; }
        if (o == 0 && nonempty) {
            long bad = badness(x, total_stretch[0]);
            set_badness(s, bad);
            if (bad > vbad) {
                print_ln(s);
                print_nl(s, bad > 100 ? "Underfull" : "Loose");
                print_str(s, " \\vbox (badness ");
                print_int(s, bad);
                report = true;
            }
        }
    } else {
        int o = stretch_order_of(total_shrink);
        r->glue_order = (uint8_t)o;
        r->glue_sign = GLUE_SHRINKING;
        if (total_shrink[o] != 0) r->glue_set = (double)(-(int64_t)x) / (double)total_shrink[o];
        else { r->glue_sign = GLUE_NORMAL; r->glue_set = 0.0; }
        if (total_shrink[o] < -(long)x && o == 0 && nonempty) {
            set_badness(s, 1000000);
            r->glue_set = 1.0;
            long excess = -(long)x - total_shrink[0];
            if (excess > vfuzz || vbad < 100) {
                print_ln(s);
                print_nl(s, "Overfull \\vbox (");
                print_scaled(s, excess);
                print_str(s, "pt too high");
                report = true;
            }
        } else if (o == 0 && nonempty) {
            long bad = badness(-(long)x, total_shrink[0]);
            set_badness(s, bad);
            if (bad > vbad) {
                print_ln(s);
                print_nl(s, "Tight \\vbox (badness ");
                print_int(s, bad);
                report = true;
            }
        }
    }
    memcpy(s->pack_stretch, total_stretch, sizeof total_stretch);
    memcpy(s->pack_shrink, total_shrink, sizeof total_shrink);
    r->list = nv_freeze(list);
    if (report) finish_report(s, r, false);
    return r;
}
