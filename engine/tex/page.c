/* The page builder, insertions, marks, \vsplit, the output routine and \shipout (tex.web parts 44 to 45, e-TeX's
 * extensions of them), docs/tex-core-roadmap.md 5.14.
 *
 * Every piece of state the page builder keeps between commands is a PSEUDO cell (state.h, "Pages (M8)"): the contribution
 * list (PS_CONTRIB), the current page (PS_PAGE_LIST, with the totals in PS_PAGE_SO_FAR+0..7), the insertion records
 * (PS_PAGE_INS), the marks (MARK_CELL), \\deadcycles, \\insertpenalties, the output-active flag, the saved discards.
 * build_page works on a copy of the lists (struct PageBuilder, vectors of nodes) and writes them back where TeX would let
 * other code run or return. Appending a node to the page therefore interns the whole list again: quadratic in the length of
 * one page (a page holds a bounded number of items), accepted in M8; M9's segments replace it. */
#include "tex.h"
#include "font.h"
#include "native.h"
#include "pdfimage.h"
#include "dvipdfmx.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define IGNORE_DEPTH (-65536000L)
#define INF_BAD 10000L
#define AWFUL_BAD 07777777777L
#define XETEX_PAPER_WIDTH_SP 39158276L      /* 210mm: A4, the paper of an XeTeX page that does not give its size */
#define XETEX_PAPER_HEIGHT_SP 55380990L     /* 297mm */
#define DEPLORABLE 100000L
#define INF_PENALTY 10000L
#define EJECT_PENALTY (-10000L)

enum { PAGE_GOAL = 0, PAGE_TOTAL = 1, PAGE_SHRINK = 6, PAGE_DEPTH = 7 };
enum { PC_EMPTY = 0, PC_INSERTS_ONLY = 1, PC_BOX_THERE = 2 };
enum { INSERTING = 0, SPLIT_UP = 1 };

static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }
static int32_t mul32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a * (uint32_t)b); }

static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }
static long dimen_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_DIMEN, which)); }
static Value ps_get(TexState *s, uint32_t which) { return cell_get(s, CELL(REGION_PSEUDO, which)); }
static void ps_set(TexState *s, uint32_t which, Value v) { cell_set(s, CELL(REGION_PSEUDO, which), v, true); }
static long page_so_far(TexState *s, int i) { return (long)ps_get(s, PS_PAGE_SO_FAR + i); }
static void set_page_so_far(TexState *s, int i, long v) { ps_set(s, PS_PAGE_SO_FAR + i, (int32_t)v); }
static void add_page_so_far(TexState *s, int i, long v) { set_page_so_far(s, i, add32((int32_t)page_so_far(s, i), (int32_t)v)); }

/* ---- list cells ---- */

static void page_cell_current(TexState *s);

static NodeList *list_cell_get(TexState *s, uint32_t which) {
    if (which == PS_PAGE_LIST) {
        page_cell_current(s);
    }
    uint32_t index = (uint32_t)ps_get(s, which);
    return index ? s->toktab.boxes[index]->list : NULL;
}

static void list_load(TexState *s, uint32_t which, NodeVec *v) { nv_append_list(v, list_cell_get(s, which)); }

/* Writes the nodes of v (which stays valid) into a list cell. */
static void list_store_from(TexState *s, uint32_t which, Node *const *items, size_t count) {
    uint32_t index = 0;
    if (count) {
        Node **copy = xmalloc(count * sizeof *copy);
        for (size_t i = 0; i < count; ++i) copy[i] = node_retain(items[i]);
        Node *b = node_new(&s->nodes, N_VLIST);
        b->list = nodelist_from_nodes(copy, count);
        free(copy);
        index = box_intern(s, b);
    }
    ps_set(s, which, index);
    toktab_drop_unheld(s, index);
}

static void list_store(TexState *s, uint32_t which, const NodeVec *v) { list_store_from(s, which, v->items, v->count); }

static void list_cell_clear(TexState *s, uint32_t which) { list_store_from(s, which, NULL, 0); }

/* A node we may change: a copy, since a node in a stored list is shared with the table. */
static Node *own(NodeVec *v, size_t i) {
    Node *c = node_clone(v->items[i]);
    node_release(v->items[i]);
    v->items[i] = c;
    return c;
}

/* ---- the page insertion records (TeX's page_ins_head list), kept sorted by class ---- */

typedef struct { long n, type, height, best_ins, last_ins, broken_ptr, broken_ins; } PageIns;   /* positions are index + 1, 0 = null */

/* When the builder is done it keeps its copy of the page (kept): the next call finds the page cell holding the list it stored
 * (the same index of the box table, and there the same node, which it holds so that no other node can take its place) and takes
 * the copy instead of copying the list again, which made every call cost the length of the page. Anything else in the cell (a
 * rewind, a replayed piece, an output routine) makes it copy the list. A kept copy is not part of the state: the count of live
 * nodes does not walk it. */
typedef struct PageBuilder {
    NodeVec page;               /* link(page_head) */
    NodeVec contrib;            /* link(contrib_head); the first `cs` entries have been consumed (NULL) */
    size_t cs;
    PageIns *ins;
    size_t nins, ins_cap;
    bool kept;                  /* the builder is done; `page` is the list that page_index held when it stored it */
    bool dirty;                 /* the builder is done with page_defer set (5.66): `page` is the current page, which the page cell does
                                   not hold yet (it holds what it held when the run began); the contribution list and the insertion
                                   records are in their cells. Only page_defer_end, fire_up and a call without page_defer store it */
    uint32_t page_index;        /* what pb_flush stored in the page cell, and the node there (held), or NULL for an empty page */
    Node *page_node;
} PageBuilder;

static void pb_free(PageBuilder *pb) {
    if (!pb) return;
    nv_free(&pb->page);
    for (size_t i = 0; i < pb->cs && i < pb->contrib.count; ++i) pb->contrib.items[i] = NULL;
    nv_free(&pb->contrib);
    free(pb->ins);
    node_release(pb->page_node);
    free(pb);
}

void page_builder_free(TexState *s) {
    if (s->pb) { PageBuilder *pb = s->pb; s->pb = NULL; pb_free(pb); }
}

/* The builder is done: the contribution list it worked on goes, the copy of the page stays for the next call (pb_load). */
static void page_builder_keep(TexState *s) {
    PageBuilder *pb = s->pb;
    if (pb == NULL) {
        return;
    }
    for (size_t i = 0; i < pb->cs && i < pb->contrib.count; ++i) {
        pb->contrib.items[i] = NULL;
    }
    nv_clear(&pb->contrib);
    pb->cs = 0;
    pb->nins = 0;
    pb->kept = true;
}

static void ins_store(TexState *s, PageBuilder *pb);
static void pb_flush(TexState *s, PageBuilder *pb);

/* The builder is done with this call. In a run of page pieces (page_defer, 5.66) the page stays in the copy and is stored once, when
 * the run ends (page_defer_end); the contribution list and the insertion records go into their cells as always. */
static void pb_done(TexState *s, PageBuilder *pb) {
    if (!s->page_defer) {
        pb_flush(s, pb);
        page_builder_keep(s);
        return;
    }
    list_store_from(s, PS_CONTRIB, pb->contrib.items + pb->cs, pb->contrib.count - pb->cs);
    ins_store(s, pb);
    page_builder_keep(s);
    pb->kept = false;
    pb->dirty = true;
}

static void ins_load(TexState *s, PageBuilder *pb) {
    uint32_t index = (uint32_t)ps_get(s, PS_PAGE_INS);
    pb->nins = 0;
    if (!index) return;
    const TokList *l = toktab_get(s, index);
    size_t n = l->length / PAGE_INS_WORDS;
    if (n > pb->ins_cap) { pb->ins_cap = n; pb->ins = xrealloc(pb->ins, n * sizeof *pb->ins); }
    for (size_t i = 0; i < n; ++i) {
        const Token *t = l->tokens + i * PAGE_INS_WORDS;
        pb->ins[i] = (PageIns){(int32_t)t[0], (int32_t)t[1], (int32_t)t[2], (int32_t)t[3], (int32_t)t[4], (int32_t)t[5], (int32_t)t[6]};
    }
    pb->nins = n;
}

static void ins_store(TexState *s, PageBuilder *pb) {
    uint32_t index = 0;
    if (pb->nins) {
        TokBuf *b = tb_new(s);
        for (size_t i = 0; i < pb->nins; ++i) {
            const PageIns *r = &pb->ins[i];
            tokbuf_push(b, (Token)(uint32_t)r->n); tokbuf_push(b, (Token)(uint32_t)r->type); tokbuf_push(b, (Token)(uint32_t)r->height);
            tokbuf_push(b, (Token)(uint32_t)r->best_ins); tokbuf_push(b, (Token)(uint32_t)r->last_ins);
            tokbuf_push(b, (Token)(uint32_t)r->broken_ptr); tokbuf_push(b, (Token)(uint32_t)r->broken_ins);
        }
        TokList *values = toklist_from_buf(b);
        values->kind = TOKLIST_VALUES;
        index = toktab_intern(s, values);
        tb_free(s, b);
    }
    ps_set(s, PS_PAGE_INS, index);
    toktab_drop_unheld(s, index);
}

/* Whether the copy of the page a done builder kept is the list in the page cell (a read of the cell, as loading it is). */
static bool pb_kept_fits(TexState *s, const PageBuilder *pb) {
    if (pb == NULL || !pb->kept) {
        return false;
    }
    if (rec_fault_page_keep()) {
        return true;
    }
    uint32_t index = (uint32_t)ps_get(s, PS_PAGE_LIST);
    if (index != pb->page_index) {
        return false;
    }
    if (index == 0) {
        return pb->page.count == 0;
    }
    return s->toktab.boxes[index] == pb->page_node;
}

static PageBuilder *pb_load(TexState *s) {
    PageBuilder *pb = s->pb;
    if (pb != NULL && pb->dirty) {
        /* (a run of page pieces, 5.66: the page is the copy, which nothing else has seen; the page cell is not read) */
        list_load(s, PS_CONTRIB, &pb->contrib);
        ins_load(s, pb);
        return pb;
    }
    if (pb_kept_fits(s, pb)) {
        pb->kept = false;
        list_load(s, PS_CONTRIB, &pb->contrib);
        ins_load(s, pb);
        return pb;
    }
    page_builder_free(s);
    pb = xcalloc(1, sizeof *pb);
    s->pb = pb;
    list_load(s, PS_CONTRIB, &pb->contrib);
    list_load(s, PS_PAGE_LIST, &pb->page);
    ins_load(s, pb);
    return pb;
}

/* The page goes into its cell; the builder notes what it stored (pb_kept_fits). */
static void pb_store_page(TexState *s, PageBuilder *pb) {
    size_t count = pb->page.count;
    uint32_t stored = 0;
    if (count) {
        NodeList *prefix = NULL;
        size_t start = 0;
        if (pb->page_node) {
            NodeList *old = pb->page_node->list;
            if (old && old->count < count && count - old->count <= old->room &&
                !memcmp(old->items, pb->page.items, old->count * sizeof *old->items)) {
                prefix = old;
                start = old->count;
            }
        }
        for (size_t i = start; i < count; ++i) {
            node_retain(pb->page.items[i]);
        }
        Node *box = node_new(&s->nodes, N_VLIST);
        box->list = nodelist_extend(prefix, pb->page.items + start, count - start, PAGE_LIST_ROOM);
        stored = box_intern(s, box);
    }
    ps_set(s, PS_PAGE_LIST, stored);
    toktab_drop_unheld(s, stored);
    uint32_t index = (uint32_t)cell_peek(s, CELL(REGION_PSEUDO, PS_PAGE_LIST));
    Node *node = NULL;
    if (index != 0) {
        node = node_retain(s->toktab.boxes[index]);
    }
    node_release(pb->page_node);
    pb->page_index = index;
    pb->page_node = node;
    pb->dirty = false;
}

static void pb_flush(TexState *s, PageBuilder *pb) {
    list_store_from(s, PS_CONTRIB, pb->contrib.items + pb->cs, pb->contrib.count - pb->cs);
    pb_store_page(s, pb);
    ins_store(s, pb);
}

static size_t pb_remaining(const PageBuilder *pb) { return pb->contrib.count - pb->cs; }

/* Puts nodes ahead of what is left on the contribution list. */
static void pb_contrib_prepend(PageBuilder *pb, NodeVec *front) {
    if (!front->count) return;
    NodeVec n = {0};
    for (size_t i = 0; i < front->count; ++i) nv_push(&n, front->items[i]);
    front->count = 0;
    for (size_t i = pb->cs; i < pb->contrib.count; ++i) nv_push(&n, pb->contrib.items[i]);
    pb->contrib.count = 0;
    free(pb->contrib.items);
    pb->contrib = n;
    pb->cs = 0;
}

/* ---- errors and small helpers ---- */

static void confusion(TexState *s, const char *what) { tex_fatal(s, "This can't happen (%s)", what); }

static void box_error(TexState *s, long n) {
    error_end(s);
    bool old = begin_diagnostic(s);
    print_nl(s, "The following box has been deleted:");
    Node *b = box_fetch(s, n);
    if (b) show_box_node(s, b);
    end_diagnostic(s, true, old);
    cell_set_keep_level(s, CELL(REGION_BOX, n), 0);
}

static void ensure_vbox(TexState *s, long n) {
    Node *p = box_fetch(s, n);
    if (p && p->type == N_HLIST) {
        print_err(s, "Insertions can only be added to a vbox");
        box_error(s, n);
    }
}

static void set_box_register(TexState *s, long n, Node *box) {          /* box(n) := box, at the level it has; takes the reference */
    uint32_t index = box ? box_intern(s, box) : 0;
    cell_set_keep_level(s, CELL(REGION_BOX, n), index);
    toktab_drop_unheld(s, index);
}

/* ---- marks ---- */

static long mark_get(TexState *s, long cls, int k) { return (long)cell_get(s, MARK_CELL(cls, k)); }   /* index + 1, or 0 */
static void mark_set(TexState *s, long cls, int k, long v) {
    if (cls > 0 && v != 0 && cls > (long)ps_get(s, PS_MARK_MAX)) ps_set(s, PS_MARK_MAX, cls);
    cell_set(s, MARK_CELL(cls, k), v, true);
}

/* The value of an index into the token-list table, as a mark. */
static long mark_of(TexState *s, TokList *toks) {
    uint32_t index = toktab_intern(s, toklist_retain(toks));
    return (long)index + 1;
}

static long mark_max(TexState *s) { return (long)ps_get(s, PS_MARK_MAX); }

/* \\topmark and its relatives: the tokens to read, or NULL for a null mark. Index 0 of the table is the empty list. */
TokList *mark_text(TexState *s, long cls, int k, bool *is_null) {
    long v = cls <= mark_max(s) ? mark_get(s, cls, k) : (cls == 0 ? mark_get(s, 0, k) : 0);
    *is_null = v == 0;
    if (v == 0) return NULL;
    return v == 1 ? NULL : toktab_get(s, (uint32_t)(v - 1));
}

/* ---- vert_break, prune_page_top ---- */

/* Finds the best place to break the vertical list v[from..] so that it is at most h high (tex.web 970). Returns the index of
 * the node to break before (v->count = the end). A glue made finite replaces its node in v. */
static size_t vert_break(TexState *s, NodeVec *v, size_t from, long h, long d) {
    long active_height[7] = {0, 0, 0, 0, 0, 0, 0};
    long prev_dp = 0, least_cost = AWFUL_BAD, best_place = (long)v->count;
    size_t prev_p = from, p = from;
    s->best_height_plus_depth = 0;
    for (;;) {
        long pi = 0, b;
        bool not_found = false, update_heights = false;
        if (p >= v->count) pi = EJECT_PENALTY;
        else {
            Node *n = v->items[p];
            switch (n->type) {
            case N_HLIST: case N_VLIST: case N_RULE:
                active_height[1] = add32((int32_t)active_height[1], add32((int32_t)prev_dp, n->height));
                prev_dp = n->depth;
                not_found = true;
                break;
            case N_WHATSIT: not_found = true; break;
            case N_GLUE:
                if (v->items[prev_p]->type < N_MATH) pi = 0; else update_heights = true;
                break;
            case N_KERN: {
                int t = p + 1 >= v->count ? N_PENALTY : v->items[p + 1]->type;
                if (t == N_GLUE) pi = 0; else update_heights = true;
                break;
            }
            case N_PENALTY: pi = n->a; break;
            case N_MARK: case N_INS: not_found = true; break;
            default: confusion(s, "vertbreak");
            }
        }
        if (!not_found && !update_heights) {
            if (pi < INF_PENALTY) {
                if (active_height[1] < h) {
                    if (active_height[3] != 0 || active_height[4] != 0 || active_height[5] != 0) b = 0;
                    else b = badness(h - active_height[1], active_height[2]);
                } else if (active_height[1] - h > active_height[6]) b = AWFUL_BAD;
                else b = badness(active_height[1] - h, active_height[6]);
                if (b < AWFUL_BAD) {
                    if (pi <= EJECT_PENALTY) b = pi;
                    else if (b < INF_BAD) b = b + pi;
                    else b = DEPLORABLE;
                }
                if (b <= least_cost) {
                    best_place = (long)p;
                    least_cost = b;
                    s->best_height_plus_depth = add32((int32_t)active_height[1], (int32_t)prev_dp);
                }
                if (b == AWFUL_BAD || pi <= EJECT_PENALTY) return (size_t)best_place;
            }
            if (v->items[p]->type < N_GLUE || v->items[p]->type > N_KERN) not_found = true;
            else update_heights = true;
        }
        if (update_heights) {
            Node *n = v->items[p];
            int32_t w;
            if (n->type == N_KERN) w = n->width;
            else {
                GlueSpec g = glue_get(s, n->b);
                active_height[2 + g.stretch_order] = add32((int32_t)active_height[2 + g.stretch_order], g.stretch);
                active_height[6] = add32((int32_t)active_height[6], g.shrink);
                if (g.shrink_order != 0 && g.shrink != 0) {
                    if (int_par(s, INT_IGNOREPRIMITIVEERROR) > 0) {
                        /* \ignoreprimitiveerror: the report is a line of the log and the glue is made finite all the same */
                        print_ln(s);
                        print_str(s, "ignored: Infinite glue shrinkage found in box being split");
                    } else {
                        print_err(s, "Infinite glue shrinkage found in box being split");
                        error_end(s);
                    }
                    g.shrink_order = 0;
                    Node *c = own(v, p);
                    c->b = (int32_t)glue_new(s, g);
                    c->a = 0;
                }
                w = g.width;
            }
            active_height[1] = add32((int32_t)active_height[1], add32((int32_t)prev_dp, w));
            prev_dp = 0;
        }
        if (prev_dp > d) {
            active_height[1] = add32((int32_t)active_height[1], (int32_t)(prev_dp - d));
            prev_dp = d;
        }
        prev_p = p;
        ++p;
    }
}

/* Removes the discardable items at the top of v[from..] and puts \\splittopskip glue ahead of the first box or rule
 * (tex.web 968). The discarded items go to `discards` when s_flag is set (e-TeX). Returns the new list. */
static void prune_page_top(TexState *s, NodeVec *v, size_t from, NodeVec *out, bool save, NodeVec *discards, long topskip) {
    size_t i = from;
    for (; i < v->count; ++i) {
        Node *p = v->items[i];
        if (p->type == N_HLIST || p->type == N_VLIST || p->type == N_RULE) {
            GlueSpec g = glue_get(s, topskip);
            g.width = g.width > p->height ? sub32(g.width, p->height) : 0;
            Node *q = new_glue_node(s, glue_new(s, g), GLUE_SPLITTOPSKIP + 1);       /* new_skip_param: a spec of its own */
            q->a = q->b == 0;
            nv_push(out, q);
            break;
        }
        if (p->type == N_WHATSIT || p->type == N_MARK || p->type == N_INS) { nv_push(out, node_retain(p)); continue; }
        if (p->type == N_GLUE || p->type == N_KERN || p->type == N_PENALTY) {
            if (save) nv_push(discards, node_retain(p));
            continue;
        }
        confusion(s, "pruning");
    }
    for (; i < v->count; ++i) nv_push(out, node_retain(v->items[i]));
}

/* ---- \\vsplit ---- */

static void marks_vsplit_init(TexState *s) {
    long max = mark_max(s);
    for (long c = 0; c <= max; ++c) {
        if (mark_get(s, c, MARK_SPLIT_FIRST) != 0) { mark_set(s, c, MARK_SPLIT_FIRST, 0); mark_set(s, c, MARK_SPLIT_BOT, 0); }
    }
}

Node *vsplit(TexState *s, long n, long h) {
    Node *v = box_fetch(s, n);
    list_cell_clear(s, PS_SPLIT_DISC);
    marks_vsplit_init(s);
    if (!v) return NULL;
    if (v->type != N_VLIST) {
        print_err(s, "");
        print_esc_lit(s, "vsplit");
        print_str(s, " needs a ");
        print_esc_lit(s, "vbox");
        error_end(s);
        return NULL;
    }
    v = node_retain(v);
    NodeVec L = {0};
    nv_append_list(&L, v->list);
    size_t q = vert_break(s, &L, 0, h, dimen_par(s, DIMEN_SPLITMAXDEPTH));
    /* Look at all the marks in nodes before the break */
    for (size_t i = 0; i < q; ++i) {
        Node *p = L.items[i];
        if (p->type != N_MARK) continue;
        long m = mark_of(s, p->toks);
        if (p->a != 0) {
            if (mark_get(s, p->a, MARK_SPLIT_FIRST) == 0) mark_set(s, p->a, MARK_SPLIT_FIRST, m);
            mark_set(s, p->a, MARK_SPLIT_BOT, m);
            toktab_drop_unheld(s, (uint32_t)(m - 1));
        } else {
            if (mark_get(s, 0, MARK_SPLIT_FIRST) == 0) mark_set(s, 0, MARK_SPLIT_FIRST, m);
            mark_set(s, 0, MARK_SPLIT_BOT, m);
            toktab_drop_unheld(s, (uint32_t)(m - 1));
        }
    }
    NodeVec rest = {0}, discards = {0};
    bool save = int_par(s, INT_SAVINGVDISCARDS) > 0;
    prune_page_top(s, &L, q, &rest, save, &discards, (long)cell_get(s, CELL(REGION_GLUE, GLUE_SPLITTOPSKIP)));
    NodeVec first = {0};
    for (size_t i = 0; i < q; ++i) nv_push(&first, node_retain(L.items[i]));
    nv_free(&L);
    if (discards.count) list_store(s, PS_SPLIT_DISC, &discards);
    nv_free(&discards);
    Node *remainder = NULL;
    if (rest.count) remainder = vpackage(s, &rest, 0, ADDITIONAL, MAX_DIMEN);
    nv_free(&rest);
    set_box_register(s, n, remainder);
    node_release(v);
    Node *result = vpackage(s, &first, h, EXACTLY, dimen_par(s, DIMEN_SPLITMAXDEPTH));
    nv_free(&first);
    return result;
}

/* ---- the page: totals ---- */

void print_totals(TexState *s) {
    print_scaled(s, page_so_far(s, PAGE_TOTAL));
    static const char *unit[4] = {"", "fil", "fill", "filll"};
    for (int i = 2; i <= 5; ++i) {
        long v = page_so_far(s, i);
        if (v != 0) {
            print_str(s, " plus ");
            print_scaled(s, v);
            print_str(s, unit[i - 2]);
        }
    }
    if (page_so_far(s, PAGE_SHRINK) != 0) {
        print_str(s, " minus ");
        print_scaled(s, page_so_far(s, PAGE_SHRINK));
    }
}

/* \\pagegoal and its relatives (tex.web 421): the page is empty when nothing has been put on it and no output is running. */
long page_dimen_value(TexState *s, long m) {
    if (ps_get(s, PS_PAGE_CONTENTS) == PC_EMPTY && ps_get(s, PS_OUTPUT_ACTIVE) == 0) return m == 0 ? MAX_DIMEN : 0;
    return page_so_far(s, (int)m);
}

/* ---- build_page ---- */

static void freeze_page_specs(TexState *s, int contents) {
    ps_set(s, PS_PAGE_CONTENTS, contents);
    set_page_so_far(s, PAGE_GOAL, dimen_par(s, DIMEN_VSIZE));
    ps_set(s, PS_PAGE_MAX_DEPTH, dimen_par(s, DIMEN_MAXDEPTH));
    set_page_so_far(s, PAGE_DEPTH, 0);
    for (int i = 1; i <= 6; ++i) set_page_so_far(s, i, 0);
    ps_set(s, PS_LEAST_PAGE_COST, AWFUL_BAD);
    if (int_par(s, INT_TRACINGPAGES) > 0) {
        bool old = begin_diagnostic(s);
        print_nl(s, "%% goal height=");
        print_scaled(s, page_so_far(s, PAGE_GOAL));
        print_str(s, ", max depth=");
        print_scaled(s, ps_get(s, PS_PAGE_MAX_DEPTH));
        end_diagnostic(s, false, old);
    }
}

static long count_reg(TexState *s, long n) { return (long)cell_get(s, CELL(REGION_COUNT, n)); }
static long dimen_reg(TexState *s, long n) { return (long)cell_get(s, CELL(REGION_DIMENREG, n)); }
static GlueSpec skip_reg(TexState *s, long n) { return glue_get(s, (long)cell_get(s, CELL(REGION_SKIP, n))); }

static void start_new_page(TexState *s) {
    ps_set(s, PS_PAGE_CONTENTS, PC_EMPTY);
    ps_set(s, PS_LAST_GLUE, 0);
    ps_set(s, PS_LAST_PENALTY, 0);
    ps_set(s, PS_LAST_KERN, 0);
    ps_set(s, PS_LAST_NODE_TYPE, -1);
    set_page_so_far(s, PAGE_DEPTH, 0);
    ps_set(s, PS_PAGE_MAX_DEPTH, 0);
}

void ship_out(TexState *s, Node *p);

/* Breaks the page at the best place found and starts the output routine or ships the page (tex.web 1012).
 * `c` is the index in the contribution list of the node that triggered it. Returns true if a user output routine
 * has been started (build_page must return). */
static bool fire_up(TexState *s, PageBuilder *pb, size_t c) {
    s->unit_fired = true;
    NodeVec *page = &pb->page;
    long bpb = ps_get(s, PS_BEST_PAGE_BREAK);
    /* The break node: an index into the page, or page->count for the node c itself, which is not linked in yet. */
    size_t best = bpb == 0 ? page->count : (size_t)(bpb - 1);
    if (best > page->count) best = page->count;
    /* Set the value of output_penalty */
    if (best < page->count) {
        if (page->items[best]->type == N_PENALTY) {
            cell_set(s, CELL(REGION_INT, INT_OUTPUTPENALTY), page->items[best]->a, true);
            own(page, best)->a = (int32_t)INF_PENALTY;
        } else cell_set(s, CELL(REGION_INT, INT_OUTPUTPENALTY), INF_PENALTY, true);
    } else {
        Node *cn = pb->contrib.items[c];
        if (cn->type == N_PENALTY) {
            cell_set(s, CELL(REGION_INT, INT_OUTPUTPENALTY), cn->a, true);
            Node *copy = node_clone(cn);
            copy->a = (int32_t)INF_PENALTY;
            node_release(cn);
            pb->contrib.items[c] = copy;
        } else cell_set(s, CELL(REGION_INT, INT_OUTPUTPENALTY), INF_PENALTY, true);
    }
    /* the marks: what was the bottom mark is now the top mark */
    long max = mark_max(s);
    for (long k = 1; k <= max; ++k) {
        long bot = mark_get(s, k, MARK_BOT);
        if (bot != 0) {
            mark_set(s, k, MARK_FIRST, 0);
            if (bot == 1) { bot = 0; mark_set(s, k, MARK_BOT, 0); }      /* an empty mark list is dropped in the classes above 0 */
            mark_set(s, k, MARK_TOP, bot);
        }
    }
    if (mark_get(s, 0, MARK_BOT) != 0) {
        mark_set(s, 0, MARK_TOP, mark_get(s, 0, MARK_BOT));
        mark_set(s, 0, MARK_FIRST, 0);
    }
    /* Ensure that box 255 is empty before output */
    if (box_fetch(s, 255)) {
        print_err(s, "");
        print_esc_lit(s, "box");
        print_str(s, "255 is not void");
        box_error(s, 255);
    }
    ps_set(s, PS_INSERTPENALTIES, 0);
    bool holding = int_par(s, INT_HOLDINGINSERTS) > 0;
    NodeVec *queues = NULL;
    if (!holding && pb->nins) {
        /* Prepare all the boxes involved in insertions to act as queues */
        queues = xcalloc(pb->nins, sizeof *queues);
        for (size_t i = 0; i < pb->nins; ++i) {
            PageIns *r = &pb->ins[i];
            if (r->best_ins != 0) {
                ensure_vbox(s, r->n);
                Node *bx = box_fetch(s, r->n);
                if (bx) nv_append_list(&queues[i], bx->list);
            }
        }
    }
    NodeVec hold = {0}, keep = {0};
    long held_count = 0;
    for (size_t pi = 0; pi < best; ++pi) {
        Node *p = page->items[pi];
        if (p->type == N_INS && !holding) {
            /* Either insert the material specified by node p into the appropriate box, or hold it for the next page */
            size_t ri = 0;
            while (ri < pb->nins && pb->ins[ri].n != p->subtype) ++ri;
            if (ri == pb->nins) confusion(s, "page insertion");
            PageIns *r = &pb->ins[ri];
            NodeVec *qv = &queues[ri];
            bool wait = true;
            if (r->best_ins != 0) {
                wait = false;
                if (r->best_ins == (long)pi + 1) {
                    /* Wrap up the box specified by node r, splitting node p if called for */
                    size_t upto = p->list ? p->list->count : 0;
                    bool split = r->type == SPLIT_UP && r->broken_ins == (long)pi + 1 && r->broken_ptr != 0;
                    if (split) {
                        upto = (size_t)(r->broken_ptr - 1);
                        /* (a break inside the list always, unless a damaged saved session put the record back: never past its end) */
                        size_t length = 0;
                        if (p->list != NULL) {
                            length = p->list->count;
                        }
                        if (upto > length) {
                            tex_fatal(s, "a split insertion breaks outside its list (internal error)");
                        }
                    }
                    for (size_t k = 0; k < upto && p->list; ++k) nv_push(qv, node_retain(p->list->items[k]));
                    if (split) {
                        NodeVec src = {0}, rest = {0};
                        nv_append_list(&src, p->list);
                        prune_page_top(s, &src, upto, &rest, false, NULL, p->b);
                        nv_free(&src);
                        Node *np = own(page, pi);
                        nodelist_release(np->list);
                        np->list = nv_freeze(&rest);
                        nv_free(&rest);
                        p = np;
                        if (p->list) {
                            NodeVec t = {0};
                            nv_append_list(&t, p->list);
                            Node *tp = vpackage(s, &t, 0, ADDITIONAL, MAX_DIMEN);
                            nv_free(&t);
                            p->height = add32(tp->height, tp->depth);
                            node_release(tp);
                            wait = true;
                        }
                        p->hashed = false;
                    }
                    r->best_ins = 0;
                    Node *packed = vpackage(s, qv, 0, ADDITIONAL, MAX_DIMEN);
                    set_box_register(s, r->n, packed);
                    qv->count = 0;
                } else {
                    for (size_t k = 0; p->list && k < p->list->count; ++k) nv_push(qv, node_retain(p->list->items[k]));
                }
            }
            if (wait) { nv_push(&hold, node_retain(p)); ++held_count; }
            continue;
        }
        if (p->type == N_MARK) {
            long m = mark_of(s, p->toks);
            long cls = p->a;
            if (mark_get(s, cls, MARK_FIRST) == 0) mark_set(s, cls, MARK_FIRST, m);
            mark_set(s, cls, MARK_BOT, m);
            toktab_drop_unheld(s, (uint32_t)(m - 1));
        }
        nv_push(&keep, node_retain(p));
    }
    ps_set(s, PS_INSERTPENALTIES, held_count);
    if (queues) { for (size_t i = 0; i < pb->nins; ++i) nv_free(&queues[i]); free(queues); }
    /* Break the current page at node p, put it in box 255, and put the remaining nodes on the contribution list */
    NodeVec tail = {0};
    for (size_t pi = best; pi < page->count; ++pi) nv_push(&tail, node_retain(page->items[pi]));
    pb_contrib_prepend(pb, &tail);
    nv_free(&tail);
    nv_free(page);
    s->vpack_quiet = true;
    Node *box = vpackage(s, &keep, (long)ps_get(s, PS_BEST_SIZE), EXACTLY, (long)ps_get(s, PS_PAGE_MAX_DEPTH));
    s->vpack_quiet = false;
    nv_free(&keep);
    set_box_register(s, 255, box);
    start_new_page(s);
    for (size_t i = 0; i < hold.count; ++i) nv_push(page, node_retain(hold.items[i]));    /* the held-over insertions start the new page */
    nv_free(&hold);
    pb->nins = 0;                                              /* Delete the page-insertion nodes */
    pb_flush(s, pb);
    for (long k = 0; k <= max; ++k)
        if (mark_get(s, k, MARK_TOP) != 0 && mark_get(s, k, MARK_FIRST) == 0) mark_set(s, k, MARK_FIRST, mark_get(s, k, MARK_TOP));
    uint32_t output_routine = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_OUTPUT));
    if (output_routine != 0) {
        if (ps_get(s, PS_DEADCYCLES) >= int_par(s, INT_MAXDEADCYCLES)) {
            print_err(s, "Output loop---");
            print_int(s, (long)ps_get(s, PS_DEADCYCLES));
            print_str(s, " consecutive dead cycles");
            error_end(s);
        } else {
            /* Fire up the user's output routine and return */
            ps_set(s, PS_OUTPUT_ACTIVE, 1);
            s->unit_calls_output = s->unit_calls;      /* (the output routine's calls do not count for a loop checkpoint: 5.94) */
            ps_set(s, PS_DEADCYCLES, ps_get(s, PS_DEADCYCLES) + 1);
            push_nest(s, -VMODE_ID);
            CURF(s)->prev_depth = IGNORE_DEPTH;
            CURF(s)->mode_line = -current_line_raw(s);
            begin_token_list(s, toklist_retain(toktab_get(s, output_routine)), TT_OUTPUT_TEXT);
            new_save_level(s, OUTPUT_GROUP);
            normal_paragraph(s);
            scan_left_brace(s);
            return true;
        }
    }
    /* Perform the default output routine: the held-over insertions go back in front of the contribution list */
    if (pb->page.count) {
        NodeVec held = pb->page;
        pb->page.items = NULL; pb->page.count = pb->page.cap = 0;
        pb_contrib_prepend(pb, &held);
        nv_free(&held);
        pb_flush(s, pb);
    }
    list_cell_clear(s, PS_PAGE_DISC);
    Node *b = box_fetch(s, 255);
    Node *shipped = b ? node_retain(b) : NULL;
    ship_out(s, shipped);
    set_box_register(s, 255, NULL);
    return false;
}

/* The page builder (tex.web 994): moves nodes from the contribution list to the current page, fires the output routine when
 * it is time for a page break. */
static void page_build_inner(TexState *s);

/* The page builder, and with it the page phase of the running unit (record.c): the phase lasts until the builder is done and the
 * output routine it may have started has ended. */
void page_build(TexState *s) {
    rec_g_enter(s);
    ++s->g_pb_depth;
    page_build_inner(s);
    --s->g_pb_depth;
    rec_g_leave(s);
}

static void page_build_inner(TexState *s) {
    if (!ps_get(s, PS_CONTRIB) || ps_get(s, PS_OUTPUT_ACTIVE)) {
        /* reading both is the whole check: nothing else is touched */
        return;
    }
    PageBuilder *pb = pb_load(s);
    while (pb_remaining(pb) > 0) {
        bool done1 = false, contribute = false, update_heights = false, redo = false;
        Node *p = pb->contrib.items[pb->cs];
        long pi = 0;
        /* Update the values of last_glue, last_penalty, and last_kern */
        ps_set(s, PS_LAST_PENALTY, p->type == N_PENALTY ? p->a : 0);
        ps_set(s, PS_LAST_KERN, p->type == N_KERN ? p->width : 0);
        ps_set(s, PS_LAST_GLUE, p->type == N_GLUE ? (long)p->b + 1 : 0);
        ps_set(s, PS_LAST_NODE_TYPE, (long)p->type + 1);
        long contents = (long)ps_get(s, PS_PAGE_CONTENTS);
        bool legal_break = false;
        switch (p->type) {
        case N_HLIST: case N_VLIST: case N_RULE:
            if (contents < PC_BOX_THERE) {
                /* Initialize the current page, insert the \topskip glue ahead of p, and goto continue */
                if (contents == PC_EMPTY) freeze_page_specs(s, PC_BOX_THERE); else ps_set(s, PS_PAGE_CONTENTS, PC_BOX_THERE);
                GlueSpec g = glue_get(s, (long)cell_get(s, CELL(REGION_GLUE, GLUE_TOPSKIP)));
                g.width = g.width > p->height ? sub32(g.width, p->height) : 0;
                Node *q = new_glue_node(s, glue_new(s, g), GLUE_TOPSKIP + 1);
                q->a = q->b == 0;
                /* q goes ahead of p on the contribution list */
                if (pb->cs > 0) { --pb->cs; pb->contrib.items[pb->cs] = q; pb->contrib.items[pb->cs + 1] = p; }
                else {
                    nv_push(&pb->contrib, NULL);
                    memmove(pb->contrib.items + 1, pb->contrib.items, (pb->contrib.count - 1) * sizeof *pb->contrib.items);
                    pb->contrib.items[0] = q;
                    pb->contrib.items[1] = p;
                }
                redo = true;
            } else {
                add_page_so_far(s, PAGE_TOTAL, add32((int32_t)page_so_far(s, PAGE_DEPTH), p->height));
                set_page_so_far(s, PAGE_DEPTH, p->depth);
                contribute = true;
            }
            break;
        case N_WHATSIT: contribute = true; break;
        case N_GLUE:
            if (contents < PC_BOX_THERE) done1 = true;
            else if (pb->page.count > 0 && pb->page.items[pb->page.count - 1]->type < N_MATH) { pi = 0; legal_break = true; }
            else update_heights = true;
            break;
        case N_KERN:
            if (contents < PC_BOX_THERE) done1 = true;
            else if (pb_remaining(pb) == 1) { pb_done(s, pb); return; }
            else if (pb->contrib.items[pb->cs + 1]->type == N_GLUE) { pi = 0; legal_break = true; }
            else update_heights = true;
            break;
        case N_PENALTY:
            if (contents < PC_BOX_THERE) done1 = true;
            else { pi = p->a; legal_break = true; }
            break;
        case N_MARK: contribute = true; break;
        case N_INS: {
            /* Append an insertion to the current page and goto contribute */
            if (contents == PC_EMPTY) freeze_page_specs(s, PC_INSERTS_ONLY);
            long n = p->subtype;
            PageIns *r = NULL;
            size_t ri = 0;
            while (ri < pb->nins && pb->ins[ri].n < n) ++ri;
            if (ri < pb->nins && pb->ins[ri].n == n) r = &pb->ins[ri];
            else {
                /* Create a page insertion node with subtype(r)=n, and include the glue correction for box n in the current page state */
                pb->ins = xgrow(pb->ins, &pb->ins_cap, pb->nins + 1, sizeof *pb->ins, 4);
                memmove(pb->ins + ri + 1, pb->ins + ri, (pb->nins - ri) * sizeof *pb->ins);
                ++pb->nins;
                r = &pb->ins[ri];
                memset(r, 0, sizeof *r);
                r->n = n;
                r->type = INSERTING;
                ensure_vbox(s, n);
                Node *bx = box_fetch(s, n);
                r->height = bx ? add32(bx->height, bx->depth) : 0;
                GlueSpec q = skip_reg(s, n);
                long h = count_reg(s, n) == 1000 ? r->height : mul32(x_over_n(s, r->height, 1000, &s->remainder), (int32_t)count_reg(s, n));
                set_page_so_far(s, PAGE_GOAL, sub32(sub32((int32_t)page_so_far(s, PAGE_GOAL), (int32_t)h), q.width));
                add_page_so_far(s, 2 + q.stretch_order, q.stretch);
                add_page_so_far(s, PAGE_SHRINK, q.shrink);
                if (q.shrink_order != 0 && q.shrink != 0) {
                    print_err(s, "Infinite glue shrinkage inserted from ");
                    print_esc_lit(s, "skip");
                    print_int(s, n);
                    error_end(s);
                }
            }
            if (r->type == SPLIT_UP) ps_set(s, PS_INSERTPENALTIES, (int32_t)ps_get(s, PS_INSERTPENALTIES) + p->a);
            else {
                r->last_ins = (long)pb->page.count + 1;
                long delta = add32(sub32(sub32((int32_t)page_so_far(s, PAGE_GOAL), (int32_t)page_so_far(s, PAGE_TOTAL)), (int32_t)page_so_far(s, PAGE_DEPTH)), (int32_t)page_so_far(s, PAGE_SHRINK));
                long h = count_reg(s, n) == 1000 ? p->height : mul32(x_over_n(s, p->height, 1000, &s->remainder), (int32_t)count_reg(s, n));
                if ((h <= 0 || h <= delta) && add32(p->height, (int32_t)r->height) <= dimen_reg(s, n)) {
                    set_page_so_far(s, PAGE_GOAL, sub32((int32_t)page_so_far(s, PAGE_GOAL), (int32_t)h));
                    r->height = add32((int32_t)r->height, p->height);
                } else {
                    /* Find the best way to split the insertion, and change type(r) to split_up */
                    long w;
                    if (count_reg(s, n) <= 0) w = MAX_DIMEN;
                    else {
                        w = sub32(sub32((int32_t)page_so_far(s, PAGE_GOAL), (int32_t)page_so_far(s, PAGE_TOTAL)), (int32_t)page_so_far(s, PAGE_DEPTH));
                        if (count_reg(s, n) != 1000) w = mul32(x_over_n(s, w, count_reg(s, n), &s->remainder), 1000);
                    }
                    if (w > sub32((int32_t)dimen_reg(s, n), (int32_t)r->height)) w = sub32((int32_t)dimen_reg(s, n), (int32_t)r->height);
                    NodeVec src = {0};
                    nv_append_list(&src, p->list);
                    size_t q = vert_break(s, &src, 0, w, p->depth);
                    long bhd = s->best_height_plus_depth;
                    r->height = add32((int32_t)r->height, (int32_t)bhd);
                    if (int_par(s, INT_TRACINGPAGES) > 0) {
                        bool old = begin_diagnostic(s);
                        print_nl(s, "% split");
                        print_int(s, n);
                        print_str(s, " to ");
                        print_scaled(s, w);
                        print_char(s, ',');
                        print_scaled(s, bhd);
                        print_str(s, " p=");
                        if (q >= src.count) print_int(s, EJECT_PENALTY);
                        else if (src.items[q]->type == N_PENALTY) print_int(s, src.items[q]->a);
                        else print_char(s, '0');
                        end_diagnostic(s, false, old);
                    }
                    if (count_reg(s, n) != 1000) bhd = mul32(x_over_n(s, bhd, 1000, &s->remainder), (int32_t)count_reg(s, n));
                    set_page_so_far(s, PAGE_GOAL, sub32((int32_t)page_so_far(s, PAGE_GOAL), (int32_t)bhd));
                    r->type = SPLIT_UP;
                    r->broken_ptr = q >= src.count ? 0 : (long)q + 1;
                    r->broken_ins = (long)pb->page.count + 1;
                    if (q >= src.count) ps_set(s, PS_INSERTPENALTIES, (int32_t)ps_get(s, PS_INSERTPENALTIES) + EJECT_PENALTY);
                    else if (src.items[q]->type == N_PENALTY) ps_set(s, PS_INSERTPENALTIES, (int32_t)ps_get(s, PS_INSERTPENALTIES) + src.items[q]->a);
                    /* a glue made finite by vert_break changed the list: the node keeps the new one */
                    bool changed = src.count != (p->list ? p->list->count : 0);
                    for (size_t k = 0; !changed && k < src.count; ++k) changed = src.items[k] != p->list->items[k];
                    if (changed) {
                        Node *np = node_clone(p);
                        nodelist_release(np->list);
                        np->list = nv_freeze(&src);
                        np->hashed = false;
                        pb->contrib.items[pb->cs] = np;
                        node_release(p);
                        p = np;
                    }
                    nv_free(&src);
                }
            }
            contribute = true;
            break;
        }
        default: confusion(s, "page");
        }
        if (redo) continue;
        if (!done1 && !contribute && !update_heights) {
            /* Check if node p is a new champion breakpoint; then if it is time for a page break, prepare for output */
            (void)legal_break;
            if (pi < INF_PENALTY) {
                long total = page_so_far(s, PAGE_TOTAL), goal = page_so_far(s, PAGE_GOAL), b, c;
                if (total < goal) {
                    if (page_so_far(s, 3) != 0 || page_so_far(s, 4) != 0 || page_so_far(s, 5) != 0) b = 0;
                    else b = badness(sub32((int32_t)goal, (int32_t)total), page_so_far(s, 2));
                } else if (sub32((int32_t)total, (int32_t)goal) > page_so_far(s, PAGE_SHRINK)) b = AWFUL_BAD;
                else b = badness(sub32((int32_t)total, (int32_t)goal), page_so_far(s, PAGE_SHRINK));
                long insert_penalties = (int32_t)ps_get(s, PS_INSERTPENALTIES);
                if (b < AWFUL_BAD) {
                    if (pi <= EJECT_PENALTY) c = pi;
                    else if (b < INF_BAD) c = add32((int32_t)b, add32((int32_t)pi, (int32_t)insert_penalties));
                    else c = DEPLORABLE;
                } else c = b;
                if (insert_penalties >= 10000) c = AWFUL_BAD;
                if (int_par(s, INT_TRACINGPAGES) > 0) {
                    bool old = begin_diagnostic(s);
                    print_nl(s, "%");
                    print_str(s, " t=");
                    print_totals(s);
                    print_str(s, " g=");
                    print_scaled(s, goal);
                    print_str(s, " b=");
                    if (b == AWFUL_BAD) print_char(s, '*'); else print_int(s, b);
                    print_str(s, " p=");
                    print_int(s, pi);
                    print_str(s, " c=");
                    if (c == AWFUL_BAD) print_char(s, '*'); else print_int(s, c);
                    if (c <= (long)ps_get(s, PS_LEAST_PAGE_COST)) print_char(s, '#');
                    end_diagnostic(s, false, old);
                }
                if (c <= (long)ps_get(s, PS_LEAST_PAGE_COST)) {
                    ps_set(s, PS_BEST_PAGE_BREAK, (long)pb->page.count + 1);
                    ps_set(s, PS_BEST_SIZE, goal);
                    ps_set(s, PS_LEAST_PAGE_COST, c);
                    for (size_t k = 0; k < pb->nins; ++k) pb->ins[k].best_ins = pb->ins[k].last_ins;
                }
                if (c == AWFUL_BAD || pi <= EJECT_PENALTY) {
                    bool started = fire_up(s, pb, pb->cs);
                    if (started) { page_builder_free(s); return; }
                    continue;                                   /* the page has been shipped out by the default output routine */
                }
            }
            if (p->type < N_GLUE || p->type > N_KERN) contribute = true;
            else update_heights = true;
        }
        if (done1) {
            /* Recycle node p */
            pb->contrib.items[pb->cs++] = NULL;
            if (int_par(s, INT_SAVINGVDISCARDS) > 0) {
                NodeVec d = {0};
                list_load(s, PS_PAGE_DISC, &d);
                nv_push(&d, p);
                list_store(s, PS_PAGE_DISC, &d);
                nv_free(&d);
            } else node_release(p);
            continue;
        }
        if (update_heights) {
            int32_t w;
            Node *q = p;
            if (p->type == N_KERN) w = p->width;
            else {
                GlueSpec g = glue_get(s, p->b);
                add_page_so_far(s, 2 + g.stretch_order, g.stretch);
                add_page_so_far(s, PAGE_SHRINK, g.shrink);
                if (g.shrink_order != 0 && g.shrink != 0) {
                    print_err(s, "Infinite glue shrinkage found on current page");
                    error_end(s);
                    g.shrink_order = 0;
                    q = node_clone(p);
                    q->b = (int32_t)glue_new(s, g);
                    q->a = 0;
                    q->hashed = false;
                    pb->contrib.items[pb->cs] = q;
                    node_release(p);
                    p = q;
                }
                w = g.width;
            }
            add_page_so_far(s, PAGE_TOTAL, add32((int32_t)page_so_far(s, PAGE_DEPTH), w));
            set_page_so_far(s, PAGE_DEPTH, 0);
        }
        /* contribute: Make sure that page_max_depth is not exceeded */
        long maxd = (long)ps_get(s, PS_PAGE_MAX_DEPTH);
        if (page_so_far(s, PAGE_DEPTH) > maxd) {
            add_page_so_far(s, PAGE_TOTAL, sub32((int32_t)page_so_far(s, PAGE_DEPTH), (int32_t)maxd));
            set_page_so_far(s, PAGE_DEPTH, maxd);
        }
        /* Link node p into the current page */
        nv_push(&pb->page, p);
        pb->contrib.items[pb->cs++] = NULL;
    }
    pb_done(s, pb);
}

/* A run of page pieces begins (rec_pagerun.c, 5.66): until page_defer_end the builder keeps the page it builds in its copy. */
void page_defer_begin(TexState *s) {
    s->page_defer = true;
}

/* The run ends: the page the builder kept goes into the page cell. */
void page_defer_end(TexState *s) {
    s->page_defer = false;
    PageBuilder *pb = s->pb;
    if (pb == NULL || !pb->dirty) {
        return;
    }
    pb_store_page(s, pb);
    pb->kept = true;
}

/* The page cell is about to be read outside the builder: it must hold the page (a run of page pieces stores it when it ends). */
static void page_cell_current(TexState *s) {
    if (page_deferred(s)) {
        tex_fatal(s, "internal error: the page cell was read while a run of page pieces kept the page");
    }
}

/* Whether the page cell is behind the builder's copy (a run of page pieces between two calls). */
bool page_deferred(const TexState *s) {
    return s->pb != NULL && s->pb->dirty;
}

/* ---- the end of an output routine, \end ---- */

/* The right brace that ends an output routine (tex.web 1026). */
void output_group_end(TexState *s) {
    InputLevel *top = s->input_length ? &s->input[s->input_length - 1] : NULL;
    bool balanced = top && top->kind == LV_TOKENS && (top->token_type == TT_OUTPUT_TEXT || top->token_type == TT_BACKED_UP) &&
                    top->index >= level_length(top);
    if (!balanced) {
        /* Recover from an unbalanced output routine */
        print_err(s, "Unbalanced output routine");
        error_end(s);
        do get_token(s); while (s->input_length && s->input[s->input_length - 1].kind == LV_TOKENS &&
                                s->input[s->input_length - 1].index < level_length(&s->input[s->input_length - 1]));
    }
    if (s->input_length && s->input[s->input_length - 1].kind == LV_TOKENS) end_token_list(s);       /* conserve stack space in case more outputs are triggered */
    end_graf(s);
    unsave(s);
    ps_set(s, PS_OUTPUT_ACTIVE, 0);
    if (s->unit_calls > s->unit_calls_output) {
        s->unit_calls = s->unit_calls_output;
    }
    ps_set(s, PS_INSERTPENALTIES, 0);
    if (box_fetch(s, 255)) {
        print_err(s, "Output routine didn't use all of ");
        print_esc_lit(s, "box");
        print_int(s, 255);
        box_error(s, 255);
    }
    /* the current list goes after heldover insertions, and both go before heldover contributions */
    NodeVec page = {0}, contrib = {0};
    list_load(s, PS_PAGE_LIST, &page);
    NestFrame *f = CURF(s);
    for (size_t i = 0; i < f->list.count; ++i) nv_push(&page, node_retain(f->list.items[i]));
    if (page.count) {
        list_load(s, PS_CONTRIB, &contrib);
        NodeVec all = {0};
        for (size_t i = 0; i < page.count; ++i) nv_push(&all, node_retain(page.items[i]));
        for (size_t i = 0; i < contrib.count; ++i) nv_push(&all, node_retain(contrib.items[i]));
        list_store(s, PS_CONTRIB, &all);
        nv_free(&all);
        list_cell_clear(s, PS_PAGE_LIST);
    }
    nv_free(&page);
    nv_free(&contrib);
    list_cell_clear(s, PS_PAGE_DISC);
    pop_nest(s);
    page_build(s);
}

/* \end in outer vertical mode (tex.web 1054): true when the job may end. */
bool its_all_over_page(TexState *s) {
    page_cell_current(s);
    if (ps_get(s, PS_PAGE_LIST) == 0 && ps_get(s, PS_CONTRIB) == 0 && !s->oscript.count && ps_get(s, PS_DEADCYCLES) == 0) return true;
    /* back_input; tail_append(new_null_box with width hsize); tail_append(new_glue(fill_glue)); tail_append(new_penalty(-2^30)) */
    back_input(s);
    Node *b = node_new(&s->nodes, N_HLIST);
    b->width = (int32_t)dimen_par(s, DIMEN_HSIZE);
    tail_append(s, b);
    tail_append(s, new_glue_node(s, glue_new(s, (GlueSpec){0, UNITY, 0, 2, 0, 0}), SUB_NORMAL));
    tail_append(s, new_penalty_node(s, -0x40000000L));
    page_build(s);
    return false;
}

/* ---- \shipout (tex.web 592; pdfTeX's pdf_ship_out) ----
 *
 * The box tree is walked as hlist_out and vlist_out walk it, with TeX's arithmetic for glue and leaders, but the output
 * is not DVI: it is a PdfItem, the flat list of what the PDF needs, with positions in scaled points. Deferred \write,
 * \openout and \closeout run here, in the order the walk meets them. */
/* A form of xdvipdfmx's pdf:bxobj being made (ship_dvipdfmx): its object number, the frame of TexState.ship_frames that holds the item
 * it is inside, the resources pdf:put @resources gave it (a dictionary; NULL: none), and what the ship had of the item it is inside. */
enum { DV_COORD_MAX = 256, DV_FORM_MAX = 32 };
typedef struct {
    long num;
    size_t frame;
    StrBuf *res;
    size_t nsaved;
    long group_val;
    bool want_sync;
} DvOpenForm;

typedef struct {
    TexState *s;
    PdfItem *item;
    int32_t cur_h, cur_v;
    bool doing_leaders;
    size_t nsaved;              /* the \pdfsave in effect: h, v and the matrix level of each, in TexState.ship_saved */
    int depth;                  /* pdfTeX's cur_s: the nesting of the boxes being output (the page box is 0) */
    Node *box;                  /* the innermost box being output */
    bool link_off;              /* \pdfrunninglinkoff */
    struct LinkRec *links;      /* the links that are open, innermost last (their persistent part is a cell, see link_store) */
    size_t nlinks, link_cap;
    uint8_t *vfstate; size_t nvf;   /* per font: 0 not asked yet, 1 real, 2 virtual, 3 letterspaced from a virtual font (asked once per
                                       page, which also records the lookup), and SHIP_FONT_FIRST_USED */
    bool want_sync;             /* a page (not a form): its boxes' tags become the page's rectangles of source lines (5.90) */
    PdfSync *sync;
    size_t nsync, csync;
    /* the line and column of the next glyph (5.91): the line of the innermost tagged box's pair in force (0: none), the column word
     * of the node being output; and the glyphs' codes so far (pdfout.h, PdfItem.gcodes: written into the item as they grow) */
    uint32_t glyph_id, glyph_col;
    uint32_t last_id, last_col;
    size_t gcode_cap, gx_cap;
    bool glyph_any;
    long group_val;             /* pdfTeX's pdf_page_group_val: the object number of the page group the images shown so far give (0 none) */
    /* pdfTeX's x and y of the innermost box, which annotations, links and destinations with running dimensions take: the left edge
     * and the baseline of an hlist, the left edge and the top edge plus the height of a vlist */
    int32_t box_x, box_y;
    /* what pdfTeX keeps from one shipout to the next (the cell PS_SHIPCARRY), once loaded: the \pdfsetmatrix stack (nmat matrices
     * in TexState.ship_matrix), the last rectangle a matrix transformed (llx, lly, urx, ury, in PDF's coordinates) and
     * \pdfrunninglinkoff (link_off) */
    bool carry_loaded;
    uint32_t carry_id;
    size_t nmat;
    int32_t last_rect[4];
    int vf_depth;               /* the virtual fonts being expanded, one inside the other (pdfTeX's vf_cur_s) */
    /* xdvipdfmx's specials of a Unicode document (ship_dvipdfmx): the points where pdf:bcontent began the content's coordinates,
     * innermost last; the forms of pdf:bxobj being made, innermost last; the resources pdf:put @resources gave the page */
    int32_t dv_coord_h[DV_COORD_MAX];
    int32_t dv_coord_v[DV_COORD_MAX];
    size_t dv_ncoord;
    DvOpenForm dv_forms[DV_FORM_MAX];
    size_t dv_nforms;
    StrBuf *dv_res;
    /* XeTeX's height of the page for \pdfsavepos when \pdfpageheight is 0 (the box's height and depth and twice 1in plus \voffset;
     * the page itself has xdvipdfmx's paper then), 0 otherwise: the item's height */
    int32_t savepos_height;
} Ship;

/* A glyph operation was added to the page (out_char, vf_put_char): its line and column, coded (pdfout.h, PdfItem.gcodes). */
static void ship_glyph_col(Ship *sh) {
    if (!sh->want_sync) {
        return;
    }
    PdfItem *it = sh->item;
    uint32_t id = sh->glyph_id;
    uint32_t col = sh->glyph_col;
    if (id != 0) {
        sh->glyph_any = true;
    }
    uint32_t code = pdf_gcode_of(it->ngcodes > 0, sh->last_id, sh->last_col, id, col);
    if (it->ngcodes / 4 >= sh->gcode_cap) {
        size_t cap = 256;
        if (sh->gcode_cap > 0) {
            cap = sh->gcode_cap * 2;
        }
        it->gcodes = xrealloc(it->gcodes, cap);
        memset(it->gcodes + sh->gcode_cap, 0, cap - sh->gcode_cap);
        sh->gcode_cap = cap;
    }
    it->gcodes[it->ngcodes / 4] |= (uint8_t)(code << (2 * (it->ngcodes % 4)));
    it->ngcodes += 1;
    if (code == GCODE_OTHER) {
        if (it->ngx == sh->gx_cap) {
            size_t cap = 64;
            if (sh->gx_cap > 0) {
                cap = sh->gx_cap * 2;
            }
            it->gx = xrealloc(it->gx, 2 * cap * sizeof *it->gx);
            sh->gx_cap = cap;
        }
        it->gx[2 * it->ngx] = id;
        it->gx[2 * it->ngx + 1] = col;
        it->ngx += 1;
    }
    sh->last_id = id;
    sh->last_col = col;
}

/* The rectangles of source lines of a box being output (cursor sync, roadmap 5.90): at each index of the box's list where its tags
 * say a line's material begins, a rectangle from there (the line's height and depth being the box's) that ends where the next line's
 * begins, or at the box's right edge. Leaders repeat a box and are left out. */
typedef struct { const NodeSync *tags; uint32_t k; size_t open_from, open_n; } ShipSync;

static void ship_sync_close(Ship *sh, ShipSync *ss, int32_t right) {
    for (size_t q = ss->open_from; q < ss->open_from + ss->open_n; ++q) {
        PdfSync *e = &sh->sync[q];
        int32_t w = right - e->x;
        if (w < 0) {
            w = 0;
        }
        e->w = w;
    }
    ss->open_n = 0;
}

static void ship_sync_at(Ship *sh, ShipSync *ss, uint32_t index, int32_t base_line, const Node *box) {
    if (!sh->want_sync) {
        return;                                 /* (inside a form of pdf:bxobj: the rectangles are the page's) */
    }
    if (ss->tags == NULL || ss->k >= ss->tags->n || ss->tags->at[2 * ss->k] > index) {
        return;
    }
    ship_sync_close(sh, ss, sh->cur_h);
    ss->open_from = sh->nsync;
    while (ss->k < ss->tags->n && ss->tags->at[2 * ss->k] <= index) {
        if (sh->nsync == sh->csync) {
            size_t cap = 64;
            if (sh->csync > 0) {
                cap = sh->csync * 2;
            }
            sh->sync = xrealloc(sh->sync, cap * sizeof *sh->sync);
            sh->csync = cap;
            sh->item->sync = sh->sync;          /* (the item owns the array meanwhile: an error inside ship_out releases it) */
        }
        PdfSync *e = &sh->sync[sh->nsync];
        e->id = ss->tags->at[2 * ss->k + 1];
        sh->glyph_id = e->id;
        e->x = sh->cur_h;
        e->y = base_line;
        e->w = 0;
        e->h = box->height;
        e->d = box->depth;
        sh->nsync += 1;
        sh->item->nsync = sh->nsync;
        ss->open_n += 1;
        ss->k += 1;
    }
}
static void ship_literal(Ship *sh, const uint8_t *text, size_t len, int mode);

/* ---- links ----
 * A \pdfstartlink is a record on a stack that is kept from page to page (a chain of the identity table, the cell PS_LINKTOP: a link
 * may end on a later page than it began). While the boxes of a page are output, a link that was started in a box at nesting level L
 * has a piece open in every box of the same level that follows: the piece is closed at the right edge of the box and an annotation
 * is made of it, and the next box of the level opens a new one at its left edge. \pdfendlink closes the last piece wherever it is. */
typedef struct LinkRec {
    int32_t level;
    long obj;                   /* the object number of the first annotation (-1: not known, the writer numbers it), 0 once it is made */
    int32_t dims[3];            /* width, height, depth as given (NULL_FLAG = running) */
    bool user;
    char *packed;               /* name SOH attr SOH action */
    /* transient: the operation of the link's last piece on this page (pdfTeX's ref_link_node), which \pdfendlink ends */
    bool has_piece;
    size_t piece_op;
} LinkRec;

static void link_load(Ship *sh) {
    TexState *s = sh->s;
    uint32_t id = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_LINKTOP));
    size_t n = 0;
    for (uint32_t k = id; k; k = ident_node(s, k)->parent) ++n;
    sh->nlinks = n;
    if (n > sh->link_cap) { sh->links = xrealloc(sh->links, n * sizeof *sh->links); sh->link_cap = n; }
    for (uint32_t k = id; k; k = ident_node(s, k)->parent) {
        const HyphNode *h = ident_node(s, k);
        LinkRec *r = &sh->links[--n];
        memset(r, 0, sizeof *r);
        memcpy(&r->level, h->data, 4);
        int32_t obj;
        memcpy(&obj, h->data + 4, 4);
        r->obj = obj;
        memcpy(r->dims, h->data + 8, 12);
        r->user = h->data[20] != 0;
        r->packed = xmalloc(h->length - 21 + 1);
        memcpy(r->packed, h->data + 21, h->length - 21);
        r->packed[h->length - 21] = 0;
    }
}

static void link_store(Ship *sh) {
    TexState *s = sh->s;
    uint32_t id = 0;
    for (size_t i = 0; i < sh->nlinks; ++i) {
        LinkRec *r = &sh->links[i];
        size_t plen = strlen(r->packed);
        uint8_t *d = xmalloc(21 + plen);
        int32_t obj = (int32_t)r->obj;
        memcpy(d, &r->level, 4);
        memcpy(d + 4, &obj, 4);
        memcpy(d + 8, r->dims, 12);
        d[20] = r->user;
        memcpy(d + 21, r->packed, plen);
        id = ident_intern(s, id, HK_LINK_, 0, d, 21 + plen);
        free(d);
    }
    cell_set(s, CELL(REGION_PSEUDO, PS_LINKTOP), id, true);
}

static void link_free(Ship *sh) {
    free(sh->vfstate);
    sh->vfstate = NULL;
    sh->nvf = 0;
    for (size_t i = 0; i < sh->nlinks; ++i) free(sh->links[i].packed);
    free(sh->links);
    sh->links = NULL;
    sh->nlinks = sh->link_cap = 0;
}

/* Every font the glyphs of a shipped page or form use must be one the writer can embed (pdf_font_check). A page holds a run of glyphs
 * per font change and only a few fonts, so each font is checked once, in the order the glyphs first use it: the first font that
 * cannot be written is the one an error names, as when every run was checked. The fonts remembered are a fixed number (no memory
 * that an error's jump out of pdf_font_check could lose); a font past them is checked at each of its runs, which is the same check. */
enum { SHIP_FONTS_SEEN = 32 };

static void ship_fonts_check(TexState *s, const PdfItem *item) {
    int32_t seen[SHIP_FONTS_SEEN];
    size_t nseen = 0;
    bool have_previous = false;
    int32_t previous = 0;
    for (size_t k = 0; k < item->nops; ++k) {
        if (PDF_OP(item, k)->kind != PO_CHAR) {
            continue;
        }
        int32_t font = PDF_OP(item, k)->font;
        if (have_previous && font == previous) {
            continue;                       /* (the font of the glyph before: checked already) */
        }
        have_previous = true;
        previous = font;
        bool known = false;
        for (size_t i = 0; i < nseen; ++i) {
            if (seen[i] == font) {
                known = true;
                break;
            }
        }
        if (known) {
            continue;
        }
        if (nseen < SHIP_FONTS_SEEN) {
            seen[nseen] = font;
            nseen += 1;
        }
        pdf_font_check(s, font);
    }
}

static bool is_running(int32_t d) { return d == (int32_t)NULL_FLAG; }

/* ---- what pdfTeX keeps from one shipout to the next ----
 * pdfTeX (utils.c) keeps a stack of the matrices \pdfsetmatrix composes, on a page only (not in a form): \pdfsave remembers its
 * height and \pdfrestore cuts it back to that height. An annotation, a piece of a link or a destination made while the stack is not
 * empty has its rectangle transformed by the matrix on top. The stack is never emptied between pages: a \pdfsetmatrix outside every
 * \pdfsave stays for the pages after. \pdfendlink of a link of running width transforms again the last rectangle that was
 * transformed, whichever it was, and \pdfrunninglinkoff lasts until \pdfrunninglinkon, from page to page. These are the cell
 * PS_SHIPCARRY (an entry of the identity table: the rectangle, the flag, then the matrices), read when a shipout first needs them
 * and written back when it changed them. */
enum { CARRY_HEAD_BYTES = 4 * 4 + 1, CARRY_MATRIX_BYTES = 6 * 8 };

static void ship_carry_load(Ship *sh) {
    if (sh->carry_loaded) {
        return;
    }
    TexState *s = sh->s;
    sh->carry_loaded = true;
    sh->nmat = 0;
    memset(sh->last_rect, 0, sizeof sh->last_rect);
    sh->link_off = false;
    uint32_t id = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_SHIPCARRY));
    sh->carry_id = id;
    if (id == 0) {
        return;
    }
    const HyphNode *h = ident_node(s, id);
    if (h->length < CARRY_HEAD_BYTES || (h->length - CARRY_HEAD_BYTES) % CARRY_MATRIX_BYTES != 0) {
        confusion(s, "shipout carry");
    }
    memcpy(sh->last_rect, h->data, sizeof sh->last_rect);
    sh->link_off = h->data[16] != 0;
    size_t n = (h->length - CARRY_HEAD_BYTES) / CARRY_MATRIX_BYTES;
    s->ship_matrix = xgrow(s->ship_matrix, &s->ship_matrix_cap, n, 6 * sizeof *s->ship_matrix, 8);
    memcpy(s->ship_matrix, h->data + CARRY_HEAD_BYTES, n * CARRY_MATRIX_BYTES);
    sh->nmat = n;
}

/* At the end of a shipout: the cell takes what the shipout changed (nothing when it never loaded it). */
static void ship_carry_store(Ship *sh) {
    if (!sh->carry_loaded) {
        return;
    }
    TexState *s = sh->s;
    bool empty = sh->nmat == 0 && !sh->link_off;
    for (int k = 0; k < 4; ++k) {
        if (sh->last_rect[k] != 0) {
            empty = false;
        }
    }
    uint32_t id = 0;
    if (!empty) {
        size_t length = CARRY_HEAD_BYTES + sh->nmat * CARRY_MATRIX_BYTES;
        uint8_t *data = xmalloc(length);
        memcpy(data, sh->last_rect, sizeof sh->last_rect);
        data[16] = 0;
        if (sh->link_off) {
            data[16] = 1;
        }
        memcpy(data + CARRY_HEAD_BYTES, s->ship_matrix, sh->nmat * CARRY_MATRIX_BYTES);
        id = ident_intern(s, 0, HK_SHIPCARRY_, 0, data, length);
        free(data);
    }
    if (id != sh->carry_id) {
        cell_set(s, CELL(REGION_PSEUDO, PS_SHIPCARRY), id, true);
        sh->carry_id = id;
    }
}

static bool ship_is_page(const Ship *sh) {
    return sh->item->kind == PI_PAGE;
}

/* pdfTeX's coordinates of the page being shipped: h from the left edge of the page and v down from its top, the origins
 * (\pdfhorigin, \pdfvorigin) in them, where the ship's leave them to the writer. */
static int32_t ship_h(const Ship *sh, int32_t h) {
    return add32(h, sh->item->h_origin);
}

static int32_t ship_v(const Ship *sh, int32_t v) {
    return add32(v, sh->item->v_origin);
}

/* pdfTeX's \pdfsetmatrix on a page (utils.c, pdfsetmatrix): the matrix (a b c d) about the current point, composed with the one on
 * top of the stack, is pushed. */
static void ship_matrix_push(Ship *sh, double a, double b, double c, double d) {
    TexState *s = sh->s;
    ship_carry_load(sh);
    double h = (double)ship_h(sh, sh->cur_h);
    double v = (double)sub32(sh->item->height, ship_v(sh, sh->cur_v));
    double e = h * (1.0 - a) - v * c;
    double f = v * (1.0 - d) - h * b;
    s->ship_matrix = xgrow(s->ship_matrix, &s->ship_matrix_cap, sh->nmat + 1, 6 * sizeof *s->ship_matrix, 8);
    double *z = s->ship_matrix + 6 * sh->nmat;
    if (sh->nmat > 0) {
        const double *y = s->ship_matrix + 6 * (sh->nmat - 1);
        z[0] = a * y[0] + b * y[2];
        z[1] = a * y[1] + b * y[3];
        z[2] = c * y[0] + d * y[2];
        z[3] = c * y[1] + d * y[3];
        z[4] = e * y[0] + f * y[2] + y[4];
        z[5] = e * y[1] + f * y[3] + y[5];
    } else {
        z[0] = a;
        z[1] = b;
        z[2] = c;
        z[3] = d;
        z[4] = e;
        z[5] = f;
    }
    sh->nmat += 1;
}

/* utils.c's DO_ROUND and the conversion to scaled (kept within the range of a scaled, where C leaves the result undefined) */
static int32_t matrix_round(double x) {
    double r = 0.0;
    if (x > 0) {
        r = x + 0.5;
    } else {
        r = x - 0.5;
    }
    if (r != r) {
        return 0;                   /* (a NaN, from a matrix of infinities) */
    }
    if (r >= 2147483647.0) {
        return INT32_MAX;
    }
    if (r <= -2147483648.0) {
        return INT32_MIN;
    }
    return (int32_t)r;
}

static void matrix_point(const Ship *sh, int32_t x, int32_t y, int32_t *rx, int32_t *ry) {
    const double *m = sh->s->ship_matrix + 6 * (sh->nmat - 1);
    double x_old = x;
    double y_old = y;
    double x_new = x_old * m[0] + y_old * m[2] + m[4];
    double y_new = x_old * m[1] + y_old * m[3] + m[5];
    *rx = matrix_round(x_new);
    *ry = matrix_round(y_new);
}

static int32_t min32(int32_t a, int32_t b) {
    if (a < b) {
        return a;
    }
    return b;
}

static int32_t max32(int32_t a, int32_t b) {
    if (a > b) {
        return a;
    }
    return b;
}

/* utils.c's matrixtransformrect, the stack not empty: the rectangle (llx, lly, urx, ury, in PDF's coordinates) that holds the four
 * corners transformed. The rectangle given becomes the last one. */
static void matrix_rect(Ship *sh, const int32_t in[4], int32_t out[4]) {
    memcpy(sh->last_rect, in, sizeof sh->last_rect);
    int32_t x1, y1, x2, y2, x3, y3, x4, y4;
    matrix_point(sh, in[0], in[1], &x1, &y1);
    matrix_point(sh, in[0], in[3], &x2, &y2);
    matrix_point(sh, in[2], in[1], &x3, &y3);
    matrix_point(sh, in[2], in[3], &x4, &y4);
    out[0] = min32(min32(x1, x2), min32(x3, x4));
    out[1] = min32(min32(y1, y2), min32(y3, y4));
    out[2] = max32(max32(x1, x2), max32(x3, x4));
    out[3] = max32(max32(y1, y2), max32(y3, y4));
}

/* A rectangle in pdfTeX's coordinates of the page (ship_h, ship_v) */
typedef struct {
    int32_t left, top, right, bottom;
} ShipRect;

/* Whether a rectangle made now is transformed: on a page, while the stack of \pdfsetmatrix is not empty. */
static bool ship_matrix_used(Ship *sh) {
    if (!ship_is_page(sh)) {
        return false;
    }
    ship_carry_load(sh);
    return sh->nmat > 0;
}

/* pdfTeX's set_rect_dimens: the rectangle of an annotation, a piece of a link or a destination at the current point, of width,
 * height and depth w, h and d (NULL_FLAG: the innermost box's, from its x and y), transformed by the matrix in force, then widened
 * by the margin on every side. */
static ShipRect ship_rect(Ship *sh, int32_t w, int32_t h, int32_t d, int32_t margin) {
    const Node *box = sh->box;
    int32_t box_w = 0;
    int32_t box_h = 0;
    int32_t box_d = 0;
    if (box != NULL) {
        box_w = box->width;
        box_h = box->height;
        box_d = box->depth;
    }
    int32_t cur_h = ship_h(sh, sh->cur_h);
    int32_t cur_v = ship_v(sh, sh->cur_v);
    int32_t x = ship_h(sh, sh->box_x);
    int32_t y = ship_v(sh, sh->box_y);
    ShipRect r;
    r.left = cur_h;
    if (is_running(w)) {
        r.right = add32(x, box_w);
    } else {
        r.right = add32(cur_h, w);
    }
    if (is_running(h)) {
        r.top = sub32(y, box_h);
    } else {
        r.top = sub32(cur_v, h);
    }
    if (is_running(d)) {
        r.bottom = add32(y, box_d);
    } else {
        r.bottom = add32(cur_v, d);
    }
    if (ship_matrix_used(sh)) {
        int32_t height = sh->item->height;
        int32_t in[4] = {r.left, sub32(height, r.bottom), r.right, sub32(height, r.top)};
        int32_t out[4];
        matrix_rect(sh, in, out);
        r.left = out[0];
        r.bottom = sub32(height, out[1]);
        r.right = out[2];
        r.top = sub32(height, out[3]);
    }
    r.left = sub32(r.left, margin);
    r.top = sub32(r.top, margin);
    r.right = add32(r.right, margin);
    r.bottom = add32(r.bottom, margin);
    return r;
}

/* An annotation operation's rectangle: the writer adds the origins back; the margin is in the rectangle already. */
static void op_set_rect(const Ship *sh, POp *op, ShipRect r) {
    op->x = sub32(r.left, sh->item->h_origin);
    op->y = sub32(r.bottom, sh->item->v_origin);
    op->w = sub32(r.right, r.left);
    op->h = sub32(r.bottom, r.top);
    op->d = 0;
    op->m = 0;
}

/* A new piece of link r at the current point (pdfTeX's do_link for the first, append_link for the ones that continue it in the
 * boxes that follow at its level): an annotation of the page, whose rectangle is made now; \pdfendlink may move its right edge. */
static void link_piece(Ship *sh, LinkRec *r) {
    TexState *s = sh->s;
    /* The first piece of a link has the number its \pdfstartlink took when it was scanned (if \pdflastlink asked for it; else the
     * writer numbers it). pdfTeX takes a number for each piece that continues the link over a line or page break (append_link): it is
     * counted without a read (pdf_objects_add), and the writer numbers the piece (pdfout.c, `annot_cont`). Each piece is a dictionary
     * pdfTeX writes with the page, and a destination its action names takes a number the first time. */
    long obj = 0;
    if (r->obj != 0) {
        if (r->obj > 0) {
            obj = r->obj;
        }
        r->obj = 0;
    } else {
        pdf_objects_add(s, 1, 0);
    }
    pdf_object_written(s, 1);
    {
        const char *end = strchr(r->packed, 1);
        if (end != NULL && end != r->packed) {
            pdf_destination_name_used(s, (const uint8_t *)r->packed, (size_t)(end - r->packed));
        }
    }
    ShipRect rect = ship_rect(sh, r->dims[0], r->dims[1], r->dims[2], (int32_t)dimen_par(s, DIMEN_PDFLINKMARGIN));
    POp *op = pdf_item_op(sh->item);
    op->kind = PO_ANNOT;
    if (r->user) {
        op->mode = 2;
    } else {
        op->mode = 1;
    }
    op->font = (int32_t)obj;
    op_set_rect(sh, op, rect);
    /* the text: name SOH attr SOH action; the item keeps  attr NUL action  and the name apart (the writer looks for it first) */
    const char *name = r->packed;
    const char *soh1 = strchr(name, 1);
    const char *soh2 = NULL;
    const char *soh3 = NULL;
    if (soh1 != NULL) {
        soh2 = strchr(soh1 + 1, 1);
    }
    if (soh2 != NULL) {
        soh3 = strchr(soh2 + 1, 1);
    }
    if (soh3 == NULL) {
        confusion(s, "link text");
    }
    StrBuf *b = sb_new(s);
    for (const char *q = name; q < soh1; ++q) {
        strbuf_append(b, (uint8_t)*q);
    }
    strbuf_append(b, 1);
    for (const char *q = soh1 + 1; q < soh2; ++q) {
        strbuf_append(b, (uint8_t)*q);
    }
    strbuf_append(b, 0);
    for (const char *q = soh3 + 1; *q; ++q) {
        strbuf_append(b, (uint8_t)*q);
    }
    size_t at = sh->item->nops - 1;
    uint32_t off = pdf_item_text(sh->item, b->data, b->length);
    op = &sh->item->ops[at];                                /* (the array may have moved) */
    op->off = off;
    op->len = (uint32_t)b->length;
    sb_free(s, b);
    r->has_piece = true;
    r->piece_op = at;
}

/* pdfTeX's end_link: a link of running width ends at the current point, plus the margin. Under a matrix pdfTeX transforms again the
 * last rectangle it transformed (whichever annotation's it was) with this right edge, and the piece takes that. */
static void link_end(Ship *sh, LinkRec *r) {
    TexState *s = sh->s;
    if (!is_running(r->dims[0]) || !r->has_piece) {
        return;                     /* (a piece made on an earlier page was written with it: pdfTeX's change comes too late) */
    }
    int32_t margin = (int32_t)dimen_par(s, DIMEN_PDFLINKMARGIN);
    POp *op = &sh->item->ops[r->piece_op];
    int32_t right = add32(ship_h(sh, sh->cur_h), margin);
    if (ship_matrix_used(sh)) {
        int32_t in[4] = {sh->last_rect[0], sh->last_rect[1], right, sh->last_rect[3]};
        int32_t out[4];
        matrix_rect(sh, in, out);
        int32_t height = sh->item->height;
        ShipRect rect;
        rect.left = sub32(out[0], margin);
        rect.top = sub32(sub32(height, out[3]), margin);
        rect.right = add32(out[2], margin);
        rect.bottom = add32(sub32(height, out[1]), margin);
        op_set_rect(sh, op, rect);
        return;
    }
    int32_t left = ship_h(sh, op->x);
    op->w = sub32(right, left);
}

/* A box at the nesting level of open links begins: each gets a piece here, unless \pdfrunninglinkoff is in force. */
static void link_box_enter(Ship *sh) {
    ship_carry_load(sh);
    if (sh->link_off) {
        return;
    }
    bool changed = false;
    for (size_t i = 0; i < sh->nlinks; ++i) {
        LinkRec *r = &sh->links[i];
        if (r->level != sh->depth) {
            continue;
        }
        long had = r->obj;
        link_piece(sh, r);
        if (had != r->obj) {
            changed = true;
        }
    }
    if (changed) {
        link_store(sh);
    }
}

#define BILLION 1000000000.0
static double vet_glue(double g) { return g > BILLION ? BILLION : g < -BILLION ? -BILLION : g; }

static void out_rule(Ship *sh, int32_t x, int32_t y_bottom, int32_t w, int32_t h);

static void ship_char(Ship *sh, long font, int code, int32_t h, int32_t v);
static void vf_put_char(void *ctx, long font, int code, int32_t h, int32_t v) {
    Ship *sh = ctx;
    ship_char(sh, font, code, h, v);
}
static void vf_put_rule(void *ctx, int32_t h, int32_t v_bottom, int32_t w, int32_t ht) { out_rule(ctx, h, v_bottom, w, ht); }
/* True when text (of len bytes) has the bytes of prefix from byte `at` on (pdfTeX's str_in_str). */
static bool special_has_prefix(const uint8_t *text, size_t len, size_t at, const char *prefix) {
    size_t n = strlen(prefix);
    if (len < at + n) {
        return false;
    }
    return memcmp(text + at, prefix, n) == 0;
}

/* The characters of a special that is not for PDF that pdfTeX's warning shows (slow_print_substr(s, 64)): 65, then "...". */
enum { SPECIAL_SHOWN_MAX = 65 };

/* pdfTeX's literal(s, scan_special, warn), for a \special shipped at (h, v) and for a special in the packet of a virtual font: a
 * text that begins "PDF:" or "pdf:" is a literal, of the direct mode after "direct:", of the page mode after "page:", and otherwise
 * of the default mode, which moves the origin to (h, v). Any other text is dropped; with warn (a \special, not a virtual font's) it
 * is reported, unless it is empty or begins "SRC:" or "src:". */
static void special_literal(Ship *sh, const uint8_t *text, size_t len, int32_t h, int32_t v, bool warn) {
    TexState *s = sh->s;
    bool is_pdf = special_has_prefix(text, len, 0, "PDF:") || special_has_prefix(text, len, 0, "pdf:");
    if (!is_pdf) {
        if (!warn) {
            return;
        }
        if (len == 0 || special_has_prefix(text, len, 0, "SRC:") || special_has_prefix(text, len, 0, "src:")) {
            return;
        }
        print_nl(s, "Non-PDF special ignored!");
        print_nl(s, "<special> ");
        size_t shown = len;
        if (shown > SPECIAL_SHOWN_MAX) {
            shown = SPECIAL_SHOWN_MAX;
        }
        for (size_t i = 0; i < shown; ++i) {
            print_code(s, text[i]);
        }
        if (shown < len) {
            print_str(s, "...");
        }
        print_ln(s);
        return;
    }
    size_t start = strlen("PDF:");
    int mode = 0;
    if (special_has_prefix(text, len, start, "direct:")) {
        start += strlen("direct:");
        mode = 2;
    } else if (special_has_prefix(text, len, start, "page:")) {
        start += strlen("page:");
        mode = 1;
    }
    POp *op = pdf_item_op(sh->item);
    uint32_t off = pdf_item_text(sh->item, text + start, len - start);
    op = &sh->item->ops[sh->item->nops - 1];            /* (the array may have moved) */
    op->kind = PO_LITERAL;
    op->mode = (uint8_t)mode;
    op->x = h;
    op->y = v;
    op->off = off;
    op->len = (uint32_t)(len - start);
}

static void vf_special(void *ctx, const uint8_t *text, size_t len, int32_t h, int32_t v) {
    Ship *sh = ctx;
    special_literal(sh, text, len, h, v, false);
}

static void out_char(Ship *sh, int font, int code) {
    TexState *s = sh->s;
    if (ps_get(s, PS_MAP_LOADED) == 0 && int_par(s, INT_PDFOUTPUT) > 0) {
        ps_set(s, PS_MAP_LOADED, 1);
        pdf_announce_map(s);
    }
    if (int_par(s, INT_PDFOUTPUT) > 0) {
        ship_char(sh, font, code, sh->cur_h, sh->cur_v);
        return;
    }
    if (s->unicode) {
        ship_char(sh, font, code, sh->cur_h, sh->cur_v);      /* (xdvipdfmx expands virtual fonts as pdfTeX does) */
        return;
    }
    POp *op = pdf_item_op(sh->item);
    op->kind = PO_CHAR; op->font = font; op->code = (uint16_t)code; op->x = sh->cur_h; op->y = sh->cur_v;
    ship_glyph_col(sh);
}

/* Ship.vfstate: the state of a font (ship_font_state) in the low bits; SHIP_FONT_FIRST_USED once pdf_font_first_use was called for it
 * in this shipout. That call reads the font's FX_PDF_USED cell and sets it when it is 0, so a second call in the same shipout reads
 * what the first left and does nothing: ship_char makes it once per font (it was made for every glyph). */
enum { SHIP_FONT_STATE_MASK = 0x0f, SHIP_FONT_FIRST_USED = 0x10 };

/* Whether a font is real (1), virtual (2), letterspaced from a virtual font (3), or an expanded instance of one of those (4), asked
 * once per page. pdfTeX's letterspaced font is a virtual font whose packets set the characters of the font it was made from: the
 * writer places those of a real font itself (pdfout.c), those of a virtual font are expanded here. An expanded instance of a
 * letterspaced virtual font is an auto-expanded virtual font (auto_expand_vf): its packet sets the character of an instance of the
 * font it was made from at its own ratio, made for it alone (auto_expand_font, font_vf_expanded), with the moves unscaled. */
static int ship_font_state(Ship *sh, long font) {
    TexState *s = sh->s;
    if ((size_t)font >= sh->nvf) {
        size_t n = (size_t)font + 16;
        sh->vfstate = xrealloc(sh->vfstate, n);
        memset(sh->vfstate + sh->nvf, 0, n - sh->nvf);
        sh->nvf = n;
    }
    if (sh->vfstate[font] != 0) {
        return sh->vfstate[font] & SHIP_FONT_STATE_MASK;
    }
    const Font *f = font_of(s, font);
    uint8_t state = 1;
    if (f->is_ls && f->src1 != 0) {
        long source = (long)f->src1 - 1;
        if (ship_font_state(sh, source) != 1) {
            state = 3;
        }
    } else if (f->is_ls && f->base1 != 0) {
        long base = (long)f->base1 - 1;
        if (ship_font_state(sh, base) != 1) {
            state = 4;
        }
    } else if (vf_probe(s, &s->vf_cache, font)) {
        state = 2;
    }
    if ((size_t)font >= sh->nvf) {
        tex_fatal(s, "This can't happen (font state)");
    }
    sh->vfstate[font] = state;
    return state;
}

/* A character put on the page: a glyph of a real font, or the packet of a virtual one, expanded (pdfTeX's output_one_char and
 * do_vf_packet, at most vf_max_recursion = 10 virtual fonts deep). */
static void ship_char(Ship *sh, long font, int code, int32_t h, int32_t v) {
    TexState *s = sh->s;
    int state = ship_font_state(sh, font);
    if (state == 1) {
        if (int_par(s, INT_PDFOUTPUT) > 0 && (sh->vfstate[font] & SHIP_FONT_FIRST_USED) == 0) {
            pdf_font_first_use(s, font);                /* (pdfTeX's map and encoding files; a Unicode document has neither in its log) */
            sh->vfstate[font] |= SHIP_FONT_FIRST_USED;
        }
        POp *op = pdf_item_op(sh->item);
        op->kind = PO_CHAR;
        op->font = (int32_t)font;
        op->code = (uint16_t)code;
        op->x = h;
        op->y = v;
        ship_glyph_col(sh);
        return;
    }
    sh->vf_depth += 1;
    if (sh->vf_depth > 10) {
        overflow(s, "max level recursion of virtual fonts", 10);
    }
    if (state == 2) {
        VfSink sink = {sh, vf_put_char, vf_put_rule, vf_special};
        vf_char(s, &s->vf_cache, font, code, h, v, &sink);
    } else if (state == 3) {
        long source = (long)font_of(s, font)->src1 - 1;
        ship_char(sh, source, code, h + font_letterspace_move(s, font), v);
    } else {
        long base = (long)font_of(s, font)->base1 - 1;
        long base_source = (long)font_of(s, base)->src1 - 1;
        long source = font_vf_expanded(s, font, 0, 1, base_source);
        ship_char(sh, source, code, h + font_letterspace_move(s, font), v);
    }
    sh->vf_depth -= 1;
}

/* A native word or glyph (XeTeX): its glyphs where the shaping put them, from the reference point of the node; the codes are the
 * glyph ids of the font file (pdfotf.c). */
static void out_native(Ship *sh, const Node *p) {
    TexState *s = sh->s;
    if (native_is_glyph(p)) {
        POp *op = pdf_item_op(sh->item);
        op->kind = PO_CHAR;
        op->font = p->font;
        op->code = p->chr;
        op->x = sh->cur_h;
        op->y = sh->cur_v;
        ship_glyph_col(sh);
        return;
    }
    OtShaped shaped;
    native_shape(s, p, &shaped);
    for (uint32_t k = 0; k < shaped.count; ++k) {
        POp *op = pdf_item_op(sh->item);
        op->kind = PO_CHAR;
        op->font = p->font;
        op->code = shaped.glyphs[k];
        op->x = add32(sh->cur_h, shaped.xy[2 * k]);
        op->y = add32(sh->cur_v, shaped.xy[2 * k + 1]);
        ship_glyph_col(sh);
    }
    ot_shaped_free(&shaped);
}

static void out_rule(Ship *sh, int32_t x, int32_t y_bottom, int32_t w, int32_t h) {
    POp *op = pdf_item_op(sh->item);
    op->kind = PO_RULE; op->x = x; op->y = y_bottom; op->w = w; op->h = h;
}

/* \\pdfrefxform and \\pdfrefximage: the lower left corner and the size of the box that holds them */
/* pdfTeX's out_image for an image with a group: the first one shown in a page or form gives it its group (pdf_page_group_val). A PNG
 * file with an alpha channel gives the one transparency group of all of them; a PDF page its own group, whose object number is made
 * here the first time. */
static void ship_image_group(Ship *sh, long image, int group) {
    TexState *s = sh->s;
    switch (group) {
    case IMAGE_GROUP_NONE:
        return;
    case IMAGE_GROUP_PNG: {
        long ref = (long)ps_get(s, PS_PNGGROUP);
        if (ref > 0 && sh->group_val == 0) {
            sh->group_val = ref;
        }
        return;
    }
    case IMAGE_GROUP_PDF: {
        if (sh->group_val != 0) {
            return;
        }
        uint32_t cell = PS_IMGWRITTEN_BASE + (uint32_t)image;
        Value state = ps_get(s, cell);
        long ref = (long)((state >> IMGW_GROUPREF_SHIFT) & IMGW_GROUPREF_MASK);
        if (ref == 0) {
            ref = pdf_allocate_object_number(s);
            if (ref > IMGW_GROUPREF_MASK) {
                pdf_fatal_error(s, "ext1", "page group object number out of range");
            }
            Value cleared = state & ~((Value)IMGW_GROUPREF_MASK << IMGW_GROUPREF_SHIFT);
            ps_set(s, cell, cleared | (Value)ref << IMGW_GROUPREF_SHIFT);
        }
        sh->group_val = ref;
        return;
    }
    default:
        tex_fatal(s, "This can't happen (image group)");
    }
}

static void out_xobject(Ship *sh, const Node *p, int32_t x, int32_t y_bottom, int32_t w, int32_t h) {
    TexState *s = sh->s;
    POp *op = pdf_item_op(sh->item);
    op->kind = p->subtype == RULE_FORM ? PO_REFXFORM : PO_REFXIMAGE;
    op->font = p->a; op->x = x; op->y = y_bottom; op->w = w; op->h = h;
    int32_t bw, bh;
    if (p->subtype == RULE_IMAGE && pdf_ximage_pdfbox(s, p->a, &bw, &bh) && bw > 0 && bh > 0) { op->mode = 1; op->d = bw; op->m = bh; }
    if (p->subtype == RULE_IMAGE) {
        int flags = pdf_ximage_flags(s, p->a);
        op->code = (uint16_t)flags;                         /* (the /ProcSet and /Group the image gives the page or form) */
        ship_image_group(sh, p->a, (flags >> 4) & 0xf);
    }
}

/* A PDF page's group, as pdfTeX's write_epdf puts it into the image when it writes it, marked in the operation `op` that writes the
 * image: while the page or form has a group (group_val), the first image written gets it, and writes its group as that object when it
 * made the number (else it refers to the object another made); a later one copies its group into the form, with a warning. */
static ImageWriteGroup ship_image_group_written(TexState *s, POp *op, long image_ref, long *group_val, const char *file,
                                                size_t file_len) {
    if (*group_val == 0) {
        op->code |= IMGOP_GROUP_INLINE;
        /* (a Unicode document has XeTeX's log, in which xdvipdfmx writes nothing) */
        if (int_par(s, INT_PDFSUPPRESSWARNINGPAGEGROUP) <= 0 && !s->unicode) {
            print_ln(s);
            print_ln(s);
            print_str(s, "pdfTeX warning: pdftex (file ");
            for (size_t i = 0; i < file_len; ++i) {
                print_code(s, (uint8_t)file[i]);
            }
            print_str(s, "): PDF inclusion: multiple pdfs with page group included in a single page");
            print_ln(s);
        }
        return IMAGE_WRITE_GROUP_INLINE;
    }
    if (image_ref == *group_val) {
        op->code |= IMGOP_GROUP_OBJECT;
    }
    *group_val = 0;
    return IMAGE_WRITE_GROUP_OBJECT;           /* (pdfTeX writes the group under the page's number, whichever image made it) */
}

/* The images a shipped page or form uses for the first time: pdfTeX writes their objects after the contents (Finish shipping, "Write
 * out pending images"), in the order the contents first use them, and names each file in the log as it writes it, after whatever
 * the contents printed (\write, encoding files). The operation that first uses each is marked IMGOP_WRITES. */
static void ship_images_name(TexState *s, PdfItem *item, long group_val) {
    if (item->packed != NULL || item->far) {
        tex_fatal(s, "This can't happen (images of a shipped item)");
    }
    for (size_t k = 0; k < item->nops; ++k) {
        POp *op = &item->ops[k];
        if (op->kind != PO_REFXIMAGE) {
            continue;
        }
        uint32_t image = (uint32_t)op->font;
        uint32_t cell = PS_IMGWRITTEN_BASE + image;
        Value state = ps_get(s, cell);
        if ((state & IMGW_WRITTEN) != 0) {
            continue;
        }
        ps_set(s, cell, state | IMGW_WRITTEN);
        op->code |= IMGOP_WRITES;
        size_t len = 0;
        size_t file_len = 0;
        const char *label = pdf_ximage_label(s, (long)image, &len, &file_len);
        ImageWriteGroup write_group = IMAGE_WRITE_NO_GROUP;
        if (label == NULL) {
            pdf_image_written(s, (long)image, write_group);
            continue;
        }
        /* (pdfTeX names the file in the log; a Unicode document has XeTeX's log, in which xdvipdfmx writes nothing) */
        bool named = !s->unicode;
        if (named) {
            print_char(s, ' ');                         /* (pdfTeX's writeimage: " <%s", whatever the columns) */
            print_char(s, '<');
            for (size_t i = 0; i < len; ++i) {
                print_code(s, (uint8_t)label[i]);
            }
            if ((op->code & IMAGE_FLAG_LARGE_INTERLACED) != 0) {
                pdf_image_large_interlaced_warning(s, label, file_len);
            }
        }
        int group = (op->code >> 4) & 0xf;
        if (group == IMAGE_GROUP_PDF) {
            long image_ref = (long)((state >> IMGW_GROUPREF_SHIFT) & IMGW_GROUPREF_MASK);
            write_group = ship_image_group_written(s, op, image_ref, &group_val, label, file_len);
        }
        if (named) {
            print_char(s, '>');
        }
        pdf_image_written(s, (long)image, write_group);
    }
}

/* The forms a shipped page or form uses that are not shipped yet: pdfTeX ships them after its images (Finish shipping, "Write out
 * pending forms"), in the order the contents first use them, each as a box of its own (pdf_xform_ship, ship_xform). */
static void ship_forms_pending(TexState *s, const PdfItem *item) {
    for (size_t k = 0; k < item->nops; ++k) {
        const POp *op = PDF_OP(item, k);
        if (op->kind != PO_REFXFORM) {
            continue;
        }
        long form = (long)op->font;
        if (pdf_xform_pending(s, form)) {
            pdf_xform_ship(s, form);
        }
    }
}

static void ship_whatsit(Ship *sh, Node *p);
static void dv_resources_finish(Ship *sh, PdfItem *it, StrBuf *res);
static void hlist_out(Ship *sh, Node *this_box);
static void vlist_out(Ship *sh, Node *this_box);

static void hlist_out(Ship *sh, Node *this_box) {
    TexState *s = sh->s;
    long cur_g = 0;
    double cur_glue = 0.0;
    int g_order = this_box->glue_order, g_sign = this_box->glue_sign;
    int32_t base_line = sh->cur_v, left_edge = sh->cur_h;
    NodeList *list = this_box->list;
    Node *outer_box = sh->box;
    int32_t outer_x = sh->box_x;
    int32_t outer_y = sh->box_y;
    sh->box = this_box;
    sh->box_x = left_edge;
    sh->box_y = base_line;
    ++sh->depth;
    if (sh->nlinks) {
        link_box_enter(sh);
    }
    ShipSync ss = {NULL, 0, 0, 0};
    if (sh->want_sync && !sh->doing_leaders) {
        ss.tags = this_box->sync;
    }
    uint32_t outer_id = sh->glyph_id;           /* (the line in force outside this box comes back after it: 5.91) */
    SyncColCursor cc;
    sync_col_begin(&cc, ss.tags);
    for (uint32_t i = 0; list && i < list->count; ++i) {
        Node *p = list->items[i];
        int32_t rule_ht = 0, rule_dp = 0, rule_wd = 0;
        ship_sync_at(sh, &ss, i, base_line, this_box);
        uint32_t col = SYNC_COL_NONE;
        if (sh->want_sync) {
            col = sync_col_next(&cc, i, p);
        }
        if (p->type == N_CHAR || p->type == N_LIGATURE) {
            const Font *f = font_of(s, p->font);
            const CharInfo *ci = font_info_of(f, p->chr);
            if (col == SYNC_COL_NONE && sh->glyph_id == sh->last_id && sh->last_col != SYNC_COL_NONE) {
                col = sh->last_col | SYNC_COL_INEXACT;      /* (material with no column of its own: that of the glyph before it) */
            }
            sh->glyph_col = col;
            out_char(sh, p->font, p->chr);
            sh->cur_h = add32(sh->cur_h, ci ? ci->wd : 0);
            continue;
        }
        if (native_has_width(p)) {
            if (col == SYNC_COL_NONE && sh->glyph_id == sh->last_id && sh->last_col != SYNC_COL_NONE) {
                col = sh->last_col | SYNC_COL_INEXACT;
            }
            sh->glyph_col = col;
            out_native(sh, p);
            sh->cur_h = add32(sh->cur_h, p->width);
            continue;
        }
        bool fin_rule = false;
        switch (p->type) {
        case N_HLIST: case N_VLIST:
            if (!p->list) sh->cur_h = add32(sh->cur_h, p->width);
            else {
                sh->cur_v = add32(base_line, p->shift);
                int32_t edge = sh->cur_h;
                if (p->type == N_VLIST) vlist_out(sh, p); else hlist_out(sh, p);
                sh->cur_h = add32(edge, p->width);
                sh->cur_v = base_line;
            }
            break;
        case N_RULE: rule_ht = p->height; rule_dp = p->depth; rule_wd = p->width; fin_rule = true; break;
        case N_WHATSIT: ship_whatsit(sh, p); break;
        case N_GLUE: {
            GlueSpec g = glue_get(s, p->b);
            rule_wd = sub32(g.width, (int32_t)cur_g);
            if (g_sign != GLUE_NORMAL) {
                if (g_sign == GLUE_STRETCHING) {
                    if (g.stretch_order == g_order) {
                        cur_glue += g.stretch;
                        cur_g = tex_round(vet_glue(this_box->glue_set * cur_glue));
                    }
                } else if (g.shrink_order == g_order) {
                    cur_glue -= g.shrink;
                    cur_g = tex_round(vet_glue(this_box->glue_set * cur_glue));
                }
            }
            rule_wd = add32(rule_wd, (int32_t)cur_g);
            if (p->subtype >= SUB_A_LEADERS) {
                /* Output leaders in an hlist, goto fin_rule if a rule or to next_p if done */
                Node *leader_box = p->leader;
                if (leader_box->type == N_RULE) { rule_ht = leader_box->height; rule_dp = leader_box->depth; fin_rule = true; break; }
                int32_t leader_wd = leader_box->width;
                if (leader_wd > 0 && rule_wd > 0) {
                    rule_wd = add32(rule_wd, 10);
                    int32_t edge = add32(sh->cur_h, rule_wd), lx = 0;
                    if (p->subtype == SUB_A_LEADERS) {
                        int32_t save_h = sh->cur_h;
                        sh->cur_h = add32(left_edge, mul32(leader_wd, sub32(sh->cur_h, left_edge) / leader_wd));
                        if (sh->cur_h < save_h) sh->cur_h = add32(sh->cur_h, leader_wd);
                    } else {
                        int32_t lq = rule_wd / leader_wd, lr = rule_wd % leader_wd;
                        if (p->subtype == SUB_C_LEADERS) sh->cur_h = add32(sh->cur_h, lr / 2);
                        else {
                            lx = lr / (lq + 1);
                            sh->cur_h = add32(sh->cur_h, sub32(lr, mul32(lq - 1, lx)) / 2);
                        }
                    }
                    while (add32(sh->cur_h, leader_wd) <= edge) {
                        /* Output a leader box at cur_h, then advance cur_h by leader_wd + lx */
                        sh->cur_v = add32(base_line, leader_box->shift);
                        int32_t save_h = sh->cur_h;
                        bool outer = sh->doing_leaders;
                        sh->doing_leaders = true;
                        if (leader_box->type == N_VLIST) vlist_out(sh, leader_box); else hlist_out(sh, leader_box);
                        sh->doing_leaders = outer;
                        sh->cur_v = base_line;
                        sh->cur_h = add32(add32(save_h, leader_wd), lx);
                    }
                    sh->cur_h = sub32(edge, 10);
                    continue;
                }
            }
            sh->cur_h = add32(sh->cur_h, rule_wd);
            break;
        }
        case N_KERN: case N_MATH: sh->cur_h = add32(sh->cur_h, p->width); break;
        default: break;
        }
        if (fin_rule) {
            /* Output a rule in an hlist */
            if (is_running(rule_ht)) rule_ht = this_box->height;
            if (is_running(rule_dp)) rule_dp = this_box->depth;
            rule_ht = add32(rule_ht, rule_dp);
            if (p->type == N_RULE && p->subtype) out_xobject(sh, p, sh->cur_h, add32(base_line, rule_dp), rule_wd, rule_ht);
            else if (rule_ht > 0 && rule_wd > 0) out_rule(sh, sh->cur_h, add32(base_line, rule_dp), rule_wd, rule_ht);
            sh->cur_v = base_line;
            sh->cur_h = add32(sh->cur_h, rule_wd);
        }
    }
    ship_sync_close(sh, &ss, add32(left_edge, this_box->width));
    sh->glyph_id = outer_id;
    --sh->depth;
    sh->box = outer_box;
    sh->box_x = outer_x;
    sh->box_y = outer_y;
}

static void vlist_out(Ship *sh, Node *this_box) {
    TexState *s = sh->s;
    long cur_g = 0;
    double cur_glue = 0.0;
    int g_order = this_box->glue_order, g_sign = this_box->glue_sign;
    int32_t left_edge = sh->cur_h;
    sh->cur_v = sub32(sh->cur_v, this_box->height);
    int32_t top_edge = sh->cur_v;
    NodeList *list = this_box->list;
    Node *outer_box = sh->box;
    int32_t outer_x = sh->box_x;
    int32_t outer_y = sh->box_y;
    sh->box = this_box;
    sh->box_x = left_edge;
    sh->box_y = add32(top_edge, this_box->height);
    ++sh->depth;
    for (uint32_t i = 0; list && i < list->count; ++i) {
        Node *p = list->items[i];
        int32_t rule_ht = 0, rule_dp = 0, rule_wd = 0;
        bool fin_rule = false;
        if (p->type == N_CHAR || p->type == N_LIGATURE) confusion(s, "vlistout");
        switch (p->type) {
        case N_HLIST: case N_VLIST:
            if (!p->list) sh->cur_v = add32(sh->cur_v, add32(p->height, p->depth));
            else {
                sh->cur_v = add32(sh->cur_v, p->height);
                int32_t save_v = sh->cur_v;
                sh->cur_h = add32(left_edge, p->shift);
                if (p->type == N_VLIST) vlist_out(sh, p); else hlist_out(sh, p);
                sh->cur_v = add32(save_v, p->depth);
                sh->cur_h = left_edge;
            }
            break;
        case N_RULE: rule_ht = p->height; rule_dp = p->depth; rule_wd = p->width; fin_rule = true; break;
        case N_WHATSIT:
            if (native_is_glyph(p)) {
                /* XeTeX: a glyph in a vlist (a delimiter of a native font) sits on its baseline at the left edge */
                sh->cur_v = add32(sh->cur_v, p->height);
                sh->cur_h = left_edge;
                sh->glyph_col = SYNC_COL_NONE;
                out_native(sh, p);
                sh->cur_v = add32(sh->cur_v, p->depth);
                sh->cur_h = left_edge;
                break;
            }
            ship_whatsit(sh, p);
            break;
        case N_GLUE: {
            GlueSpec g = glue_get(s, p->b);
            rule_ht = sub32(g.width, (int32_t)cur_g);
            if (g_sign != GLUE_NORMAL) {
                if (g_sign == GLUE_STRETCHING) {
                    if (g.stretch_order == g_order) {
                        cur_glue += g.stretch;
                        cur_g = tex_round(vet_glue(this_box->glue_set * cur_glue));
                    }
                } else if (g.shrink_order == g_order) {
                    cur_glue -= g.shrink;
                    cur_g = tex_round(vet_glue(this_box->glue_set * cur_glue));
                }
            }
            rule_ht = add32(rule_ht, (int32_t)cur_g);
            if (p->subtype >= SUB_A_LEADERS) {
                Node *leader_box = p->leader;
                if (leader_box->type == N_RULE) { rule_wd = leader_box->width; rule_dp = 0; fin_rule = true; break; }
                int32_t leader_ht = add32(leader_box->height, leader_box->depth);
                if (leader_ht > 0 && rule_ht > 0) {
                    rule_ht = add32(rule_ht, 10);
                    int32_t edge = add32(sh->cur_v, rule_ht), lx = 0;
                    if (p->subtype == SUB_A_LEADERS) {
                        int32_t save_v = sh->cur_v;
                        sh->cur_v = add32(top_edge, mul32(leader_ht, sub32(sh->cur_v, top_edge) / leader_ht));
                        if (sh->cur_v < save_v) sh->cur_v = add32(sh->cur_v, leader_ht);
                    } else {
                        int32_t lq = rule_ht / leader_ht, lr = rule_ht % leader_ht;
                        if (p->subtype == SUB_C_LEADERS) sh->cur_v = add32(sh->cur_v, lr / 2);
                        else {
                            lx = lr / (lq + 1);
                            sh->cur_v = add32(sh->cur_v, sub32(lr, mul32(lq - 1, lx)) / 2);
                        }
                    }
                    while (add32(sh->cur_v, leader_ht) <= edge) {
                        sh->cur_h = add32(left_edge, leader_box->shift);
                        sh->cur_v = add32(sh->cur_v, leader_box->height);
                        int32_t save_v = sh->cur_v;
                        bool outer = sh->doing_leaders;
                        sh->doing_leaders = true;
                        if (leader_box->type == N_VLIST) vlist_out(sh, leader_box); else hlist_out(sh, leader_box);
                        sh->doing_leaders = outer;
                        sh->cur_h = left_edge;
                        sh->cur_v = add32(sub32(save_v, leader_box->height), add32(leader_ht, lx));
                    }
                    sh->cur_v = sub32(edge, 10);
                    continue;
                }
            }
            sh->cur_v = add32(sh->cur_v, rule_ht);
            break;
        }
        case N_KERN: sh->cur_v = add32(sh->cur_v, p->width); break;
        default: break;
        }
        if (fin_rule) {
            /* Output a rule in a vlist */
            if (is_running(rule_wd)) rule_wd = this_box->width;
            rule_ht = add32(rule_ht, rule_dp);
            sh->cur_v = add32(sh->cur_v, rule_ht);
            if (p->type == N_RULE && p->subtype) out_xobject(sh, p, sh->cur_h, sh->cur_v, rule_wd, rule_ht);
            else if (rule_ht > 0 && rule_wd > 0) out_rule(sh, sh->cur_h, sh->cur_v, rule_wd, rule_ht);
        }
    }
    --sh->depth;
    sh->box = outer_box;
    sh->box_x = outer_x;
    sh->box_y = outer_y;
}

/* The origin and the size of a page shipped from a box `width` wide and `total` high and deep: \pdfpagewidth and \pdfpageheight, or
 * where one is zero the box with \hoffset and \pdfhorigin (\voffset and \pdfvorigin) on both sides, as pdfTeX's ship_out. */
static void page_frame(TexState *s, PdfItem *item, int32_t width, int32_t total) {
    int32_t h_offset = (int32_t)dimen_par(s, DIMEN_HOFFSET);
    int32_t v_offset = (int32_t)dimen_par(s, DIMEN_VOFFSET);
    item->h_origin = (int32_t)dimen_par(s, DIMEN_PDFHORIGIN);
    item->v_origin = (int32_t)dimen_par(s, DIMEN_PDFVORIGIN);
    long pw = dimen_par(s, DIMEN_PDFPAGEWIDTH);
    long ph = dimen_par(s, DIMEN_PDFPAGEHEIGHT);
    if (s->unicode) {
        /* A Unicode document: a page whose size is not given has xdvipdfmx's paper, A4 in TeX Live's dvipdfmx.cfg ("p a4"; the file
         * is not read: docs/tex-core-deviations.md), not the size of the box */
        if (pw == 0) {
            pw = XETEX_PAPER_WIDTH_SP;
        }
        if (ph == 0) {
            ph = XETEX_PAPER_HEIGHT_SP;
        }
    }
    if (pw != 0) {
        item->width = (int32_t)pw;
    } else {
        item->width = add32(add32(width, mul32(h_offset, 2)), mul32(item->h_origin, 2));
    }
    if (ph != 0) {
        item->height = (int32_t)ph;
    } else {
        item->height = add32(add32(total, mul32(v_offset, 2)), mul32(item->v_origin, 2));
    }
}

/* The end of a job that shipped no page and met no error (under --draft, none but undefined control sequences: the errors of a job
 * that is committed, rec_build.c build_failed), when it writes a PDF (DEVIATIONS.md, "A document that ships no pages"): pdfTeX
 * writes no file, NuTeX one blank page, so that the viewer of a new or emptied document shows an empty page. The page has the
 * size of an empty box shipped now (page_frame) and nothing on it: no contents, no \pdfpageattr, no \pdfpageresources. The log and
 * what TeX sees do not change: the pages the transcript counts ("No pages of output."), \pdflastobj and the other numbers stay
 * pdfTeX's, for the job is over. The page is an item of the final unit, so that a warm build replays it as a cold one ships it. */
void ship_blank_page(TexState *s) {
    if (ps_get(s, PS_TOTAL_PAGES) != 0) {
        return;
    }
    s->unit_reads_history = true;
    int history_limit = HISTORY_MESSAGE;        /* (a build with an error writes no new PDF) */
    if (s->draft) {
        history_limit = HISTORY_ERROR;          /* (under --draft one whose errors are undefined control sequences is committed) */
    }
    if (s->history >= history_limit) {
        return;
    }
    if (pdf_output_failed(s)) {
        return;
    }
    PdfItem *item = pdf_item_new(PI_PAGE);
    page_frame(s, item, 0, 0);
    item->compress = (int)int_par(s, INT_PDFCOMPRESSLEVEL);
    item->minor = (int)int_par(s, INT_PDFMINORVERSION);
    item->digits = (int)int_par(s, INT_PDFDECIMALDIGITS);
    /* (\count0 to \count9 stay 0: no page number was printed, and the writer does not read them; reading them would make the end
     * of the job depend on every change of a counter) */
    pdf_ship(s, item);
}

void ship_out(TexState *s, Node *p) {
    if (!p) return;
    long tracing = int_par(s, INT_TRACINGOUTPUT);
    if (tracing > 0) {
        print_nl(s, "");
        print_ln(s);
        print_str(s, "Completed box being shipped out");
    }
    print_gap(s, (long)s->max_print_line - 9, true);
    print_char(s, '[');
    long counts[10];
    for (int k = 0; k < 10; ++k) counts[k] = (int32_t)cell_get(s, CELL(REGION_COUNT, k));
    int j = 9;
    while (counts[j] == 0 && j > 0) --j;
    for (int k = 0; k <= j; ++k) {
        print_int(s, counts[k]);
        if (k < j) print_char(s, '.');
    }
    if (tracing > 0) {
        print_char(s, ']');
        bool old = begin_diagnostic(s);
        show_box_node(s, p);
        end_diagnostic(s, true, old);
    }
    /* Ship box p out */
    long h_offset = dimen_par(s, DIMEN_HOFFSET), v_offset = dimen_par(s, DIMEN_VOFFSET);
    if (p->height > MAX_DIMEN || p->depth > MAX_DIMEN || add32(add32(p->height, p->depth), (int32_t)v_offset) > MAX_DIMEN ||
        add32(p->width, (int32_t)h_offset) > MAX_DIMEN) {
        print_err(s, "Huge page cannot be shipped out");
        error_end(s);
        if (tracing <= 0) {
            bool old = begin_diagnostic(s);
            print_nl(s, "The following box has been deleted:");
            show_box_node(s, p);
            end_diagnostic(s, true, old);
        }
    } else {
        if (int_par(s, INT_PDFOUTPUT) <= 0 && ps_get(s, PS_TOTAL_PAGES) == 0) prepare_mag(s);      /* (the DVI preamble holds \mag) */
        PdfItem *item = pdf_item_new(PI_PAGE);
        s->ship_item = item;
        page_frame(s, item, p->width, add32(p->height, p->depth));
        item->compress = (int)int_par(s, INT_PDFCOMPRESSLEVEL);
        item->minor = (int)int_par(s, INT_PDFMINORVERSION);
        for (int k = 0; k < 10; ++k) item->count[k] = counts[k];
        item->digits = (int)int_par(s, INT_PDFDECIMALDIGITS);
        /* what changes the PDF and is not built: say so, rather than write a file that ignores it */
        /* \pdfobjcompresslevel above 0 asks for object and cross-reference streams; the writer keeps every object in the body
         * (docs/tex-core-deviations.md): the pdfTeX configuration of every LaTeX format sets it to 2 */
        if (int_par(s, INT_PDFDRAFTMODE) > 0) tex_unsupported(s, "\\pdfdraftmode");
        if (int_par(s, INT_PDFPAGEBOX) > 0) tex_unsupported(s, "\\pdfpagebox (page boxes other than the media box)");
        if (int_par(s, INT_PDFOMITPROCSET) > 0) {
            tex_unsupported(s, "\\pdfomitprocset above zero (resources without /ProcSet)");
        }
        for (int which = 0; which < 2; ++which) {
            uint32_t index = (uint32_t)cell_get(s, CELL(REGION_TOKS, which ? TOKS_PDFPAGERESOURCES : TOKS_PDFPAGEATTR));
            if (!index) continue;
            StrBuf *text = sb_new(s);
            StrBuf *saved = s->capture;
            s->capture = text;
            token_show(s, toktab_get(s, index));
            s->capture = saved;
            uint32_t off = pdf_item_text(item, text->data, text->length);
            if (which) { item->res_off = off; item->res_len = (uint32_t)text->length; } else { item->attr_off = off; item->attr_len = (uint32_t)text->length; }
            sb_free(s, text);
        }
        /* pdfTeX takes numbers for the page's resources, its contents and (unless one was reserved) its dictionary, and one for a node
         * of the page tree every six pages; the dictionaries go into object streams */
        pdf_check_version(s);
        long shipped_before = (long)ps_get(s, PS_TOTAL_PAGES);
        pdf_objects_add(s, 2, 0);
        pdf_page_shipped(s, shipped_before + 1);
        if (shipped_before % 6 == 0) {
            pdf_objects_add(s, 1, 0);
        }
        if (ps_get(s, PS_PKRES) == 0) {
            ps_set(s, PS_PKRES, pdf_fixed_pk_resolution(s));
        }
        Ship sh = {s, item, (int32_t)h_offset, add32(p->height, (int32_t)v_offset), false, 0, -1, NULL, false, NULL, 0, 0, NULL, 0, true, NULL, 0, 0,
               0, SYNC_COL_NONE, 0, SYNC_COL_NONE, 0, 0, false, 0, 0, 0, false, 0, 0, {0, 0, 0, 0}, 0,
               {0}, {0}, 0, {{0}}, 0, NULL, 0};
        if (s->unicode && dimen_par(s, DIMEN_PDFPAGEHEIGHT) == 0) {
            int32_t v_margin = add32((int32_t)v_offset, (int32_t)(65536L * 7227 / 100));
            sh.savepos_height = add32(add32(p->height, p->depth), mul32(v_margin, 2));
        }
        link_load(&sh);
        for (long n = 0; n < pdf_cstack_total(s); ++n) {      /* the colour stacks that are page-wise write their colour first */
            StrBuf *text = sb_new(s);
            int mode = 0;
            if (pdf_cstack_page_start(s, n, text, &mode)) ship_literal(&sh, text->data, text->length, mode);
            sb_free(s, text);
        }
        if (p->type == N_VLIST) vlist_out(&sh, p); else hlist_out(&sh, p);
        if (sh.dv_nforms > 0) {
            tex_unsupported(s, "a page that ends inside a form of pdf:bxobj (without its pdf:exobj)");
        }
        dv_resources_finish(&sh, item, sh.dv_res);
        if (sh.dv_res != NULL) {
            sb_free(s, sh.dv_res);
            sh.dv_res = NULL;
        }
        ship_carry_store(&sh);
        link_free(&sh);
        item->sync = NULL;                      /* (taken back from the item, then given to it trimmed) */
        item->nsync = 0;
        pdf_item_set_sync(item, sh.sync, sh.nsync);
        pdf_item_trim_gcodes(item, sh.glyph_any);
        item->num2 = sh.group_val;              /* (the page's /Group) */
        ship_images_name(s, item, sh.group_val);
        ship_fonts_check(s, item);
        ship_forms_pending(s, item);                /* (the page stays s->ship_item: an error in a form frees it) */
        s->ship_item = NULL;
        pdf_objects_add(s, 0, 2 * pdf_streamed(s, 1));        /* (the page's dictionary and its resources) */
        pdf_ship(s, item);
        ps_set(s, PS_TOTAL_PAGES, (long)ps_get(s, PS_TOTAL_PAGES) + 1);
    }
    if (tracing <= 0) print_char(s, ']');
    ps_set(s, PS_DEADCYCLES, 0);
    if (int_par(s, INT_TRACINGSTATS) > 1) tex_unsupported(s, "\\tracingstats above 1 (the memory usage report after \\shipout)");
    node_release(p);
}


/* The text of a token list as the PDF will have it: printed, the way \\message prints it. */
static void tokens_to_item(Ship *sh, TokList *l, uint32_t *off, uint32_t *len) {
    TexState *s = sh->s;
    StrBuf *text = sb_new(s);
    StrBuf *saved = s->capture;
    s->capture = text;
    token_show(s, l);
    s->capture = saved;
    *off = pdf_item_text(sh->item, text->data, text->length);
    *len = (uint32_t)text->length;
    sb_free(s, text);
}

/* A \pdfliteral-like operation at the current position: mode 0 origin, 1 page, 2 direct. */
static void ship_literal(Ship *sh, const uint8_t *text, size_t len, int mode) {
    POp *op = pdf_item_op(sh->item);
    uint32_t off = pdf_item_text(sh->item, text, len);
    op = &sh->item->ops[sh->item->nops - 1];
    op->kind = PO_LITERAL;
    op->mode = (uint8_t)mode;
    op->x = sh->cur_h; op->y = sh->cur_v; op->off = off; op->len = (uint32_t)len;
}

/* \pdfsave (and xdvipdfmx's gsave): the operation, and the position and the height of the \pdfsetmatrix stack to check and restore
 * at the \pdfrestore (utils.c's checkpdfsave) */
static void ship_save(Ship *sh) {
    TexState *s = sh->s;
    POp *op = pdf_item_op(sh->item);
    op->kind = PO_SAVE;
    op->x = sh->cur_h;
    op->y = sh->cur_v;
    int32_t level = 0;
    if (ship_is_page(sh)) {
        ship_carry_load(sh);
        level = (int32_t)sh->nmat;
    }
    s->ship_saved = xgrow(s->ship_saved, &s->ship_saved_cap, sh->nsaved + 3, sizeof *s->ship_saved, 48);
    s->ship_saved[sh->nsaved] = sh->cur_h;
    s->ship_saved[sh->nsaved + 1] = sh->cur_v;
    s->ship_saved[sh->nsaved + 2] = level;
    sh->nsaved += 3;
}

/* \pdfrestore (and xdvipdfmx's grestore): utils.c's checkpdfrestore, which warns of a restore away from its save (pdfTeX's warnings,
 * when `pdftex_warnings`: xdvipdfmx writes none to the log) and on a page cuts the \pdfsetmatrix stack back to the height it had at
 * its save */
static void ship_restore(Ship *sh, bool pdftex_warnings) {
    TexState *s = sh->s;
    POp *op = pdf_item_op(sh->item);
    op->kind = PO_RESTORE;
    op->x = sh->cur_h;
    op->y = sh->cur_v;
    if (sh->nsaved < 3) {
        if (pdftex_warnings) {
            pdf_warn(s, true, NULL, "", "pdfrestore", ": missing \\pdfsave");
        }
        return;
    }
    int32_t dh = sub32(sh->cur_h, s->ship_saved[sh->nsaved - 3]);
    int32_t dv = sub32(sh->cur_v, s->ship_saved[sh->nsaved - 2]);
    int32_t level = s->ship_saved[sh->nsaved - 1];
    if (!pdftex_warnings) {
        /* xdvipdfmx's grestore gives back the state of its gsave wherever it is: the writer's origin goes back to where the save
         * was (pdfTeX's \pdfrestore moves it to the restore's point, which is the save's unless it is misplaced) */
        op = &sh->item->ops[sh->item->nops - 1];
        op->x = s->ship_saved[sh->nsaved - 3];
        op->y = s->ship_saved[sh->nsaved - 2];
    }
    sh->nsaved -= 3;
    if ((dh != 0 || dv != 0) && pdftex_warnings) {
        char tail[96];
        snprintf(tail, sizeof tail, " by (%dsp, %dsp)", (int)dh, (int)dv);
        pdf_warn(s, true, NULL, "Misplaced ", "pdfrestore", tail);
    }
    if (ship_is_page(sh)) {
        ship_carry_load(sh);
        sh->nmat = (size_t)level;
    }
}

/* one number of a matrix as the operation's text has it: six decimals at most, without the zeros at the end */
static void put_matrix_number(StrBuf *out, double v) {
    char buf[64];
    snprintf(buf, sizeof buf, "%.6f", v);
    size_t len = strlen(buf);
    while (len > 0 && buf[len - 1] == '0') {
        len -= 1;
    }
    if (len > 0 && buf[len - 1] == '.') {
        len -= 1;
    }
    buf[len] = 0;
    if (strcmp(buf, "-0") == 0) {
        strcpy(buf, "0");
    }
    strbuf_append_text(out, buf);
}

/* \pdfsetmatrix with the four numbers m at the current point */
static void ship_setmatrix(Ship *sh, const double m[4]) {
    TexState *s = sh->s;
    StrBuf *text = sb_new(s);
    for (int i = 0; i < 4; ++i) {
        if (i > 0) {
            strbuf_append(text, ' ');
        }
        put_matrix_number(text, m[i]);
    }
    POp *op = pdf_item_op(sh->item);
    uint32_t off = pdf_item_text(sh->item, text->data, text->length);
    op = &sh->item->ops[sh->item->nops - 1];                /* (the array may have moved) */
    op->kind = PO_SETMATRIX;
    op->mode = 0;
    op->x = sh->cur_h;
    op->y = sh->cur_v;
    op->off = off;
    op->len = (uint32_t)text->length;
    sb_free(s, text);
    if (ship_is_page(sh)) {
        ship_matrix_push(sh, m[0], m[1], m[2], m[3]);
    }
}

static long dv_page_obj(void *ctx, long page) {
    return pdf_page_objnum((TexState *)ctx, page);
}

static long dv_named_obj(void *ctx, const uint8_t *name, size_t length, char *why, size_t why_len) {
    (void)why;
    (void)why_len;
    return pdf_dvnamed_reference((TexState *)ctx, name, length);
}

/* The page being shipped, inside the forms of pdf:bxobj too (NULL: a form of pdfTeX's is being shipped). */
static PdfItem *dv_page_item(Ship *sh) {
    TexState *s = sh->s;
    PdfItem *it = sh->item;
    if (sh->dv_nforms > 0) {
        it = s->ship_frames[sh->dv_forms[0].frame].outer;
    }
    if (it == NULL || it->kind != PI_PAGE) {
        return NULL;
    }
    return it;
}

/* The text of a special's objects with xdvipdfmx's references resolved (dvipdfmx_resolve): false when one is not implemented (said
 * already) */
static bool dv_resolved(Ship *sh, const uint8_t *in, size_t n, StrBuf *out) {
    TexState *s = sh->s;
    char why[200];
    DvRefs refs;
    refs.ctx = s;
    refs.this_page = 0;
    refs.page_number = 0;
    refs.page_obj = dv_page_obj;
    refs.named = dv_named_obj;
    if (dv_page_item(sh) != NULL) {
        refs.page_number = (long)ps_get(s, PS_TOTAL_PAGES) + 1;
        refs.this_page = pdf_page_objnum(s, refs.page_number);
    }
    if (!dvipdfmx_resolve(in, n, out, &refs, why, sizeof why)) {
        tex_unsupported(s, "%s in a special", why);
        return false;
    }
    return true;
}

/* The entries of a dictionary's text (between its << and >>), trimmed, to `out`. */
static void dv_entries(const StrBuf *dict, StrBuf *out) {
    size_t from = 0;
    size_t to = dict->length;
    while (from < to && dict->data[from] != '<') {
        from += 1;
    }
    from += 2;
    while (to > from && dict->data[to - 1] != '>') {
        to -= 1;
    }
    if (to >= from + 2) {
        to -= 2;
    } else {
        to = from;
    }
    while (from < to && (dict->data[from] == ' ' || dict->data[from] == '\n' || dict->data[from] == '\r' || dict->data[from] == '\t')) {
        from += 1;
    }
    while (to > from && (dict->data[to - 1] == ' ' || dict->data[to - 1] == '\n' || dict->data[to - 1] == '\r' || dict->data[to - 1] == '\t')) {
        to -= 1;
    }
    strbuf_append_bytes(out, dict->data + from, to - from);
}

/* Whether the resolved text `t` is one object of `type` (and nothing after it). */
static bool dv_is(const StrBuf *t, DvObjType type) {
    DvObjType got = DVOBJ_OTHER;
    size_t end = 0;
    if (!dvipdfmx_object(t->data, t->length, &got, &end) || got != type) {
        return false;
    }
    for (size_t i = end; i < t->length; ++i) {
        uint8_t c = t->data[i];
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t') {
            return false;
        }
    }
    return true;
}

/* The resources of the page or of the innermost form of pdf:bxobj that pdf:put @resources gave it: a dictionary (NULL: none yet). */
static StrBuf **dv_resources(Ship *sh) {
    if (sh->dv_nforms > 0) {
        return &sh->dv_forms[sh->dv_nforms - 1].res;
    }
    return &sh->dv_res;
}

/* `*dict` with the entry `key` `value` (replacing one of that key). */
static void dv_dict_set(TexState *s, StrBuf *dict, const uint8_t *key, size_t key_len, const uint8_t *value, size_t value_len) {
    StrBuf *add = sb_new(s);
    strbuf_append_text(add, "<< ");
    strbuf_append_bytes(add, key, key_len);
    strbuf_append(add, ' ');
    strbuf_append_bytes(add, value, value_len);
    strbuf_append_text(add, " >>");
    StrBuf *merged = sb_new(s);
    if (!dvipdfmx_dict_merge(dict->data, dict->length, add->data, add->length, true, merged)) {
        tex_fatal(s, "This can't happen (resources of xdvipdfmx)");
    }
    dict->length = 0;
    strbuf_append_bytes(dict, merged->data, merged->length);
    sb_free(s, merged);
    sb_free(s, add);
}

/* pdf:put @resources: xdvipdfmx's safeputresdict, each category of `add` (a resolved dictionary) into the resources. A category given
 * as a reference is taken unless another reference or a dictionary is there already (xdvipdfmx then merges the old one into the object:
 * not implemented); one given as a dictionary adds the entries the category does not have. The categories the writer makes (fonts,
 * forms and images, /ProcSet) are not implemented. */
static bool dv_resources_put(Ship *sh, const StrBuf *add) {
    TexState *s = sh->s;
    if (!dv_is(add, DVOBJ_DICT)) {
        return true;                                /* (xdvipdfmx: "Inconsistent object type", and nothing put) */
    }
    StrBuf **res = dv_resources(sh);
    if (*res == NULL) {
        *res = sb_new(s);
        strbuf_append_text(*res, "<< >>");
    }
    size_t pos = 0;
    size_t key_at = 0;
    size_t key_len = 0;
    size_t val_at = 0;
    size_t val_len = 0;
    while (dvipdfmx_dict_next(add->data, add->length, &pos, &key_at, &key_len, &val_at, &val_len)) {
        const uint8_t *key = add->data + key_at;
        const uint8_t *value = add->data + val_at;
        char name[64];
        if (key_len >= sizeof name) {
            tex_unsupported(s, "a resource category of pdf:put @resources with a long name");
            return false;
        }
        memcpy(name, key, key_len);
        name[key_len] = 0;
        if (strcmp(name, "/Font") == 0 || strcmp(name, "/XObject") == 0 || strcmp(name, "/ProcSet") == 0) {
            tex_unsupported(s, "the category %s in pdf:put @resources", name);
            return false;
        }
        DvObjType type = DVOBJ_OTHER;
        size_t end = 0;
        if (!dvipdfmx_object(value, val_len, &type, &end) || (type != DVOBJ_REF && type != DVOBJ_DICT)) {
            continue;                               /* (xdvipdfmx: "Invalid type (not DICT)", and the category left out) */
        }
        size_t old_at = 0;
        size_t old_len = 0;
        if (!dvipdfmx_dict_get((*res)->data, (*res)->length, name, &old_at, &old_len)) {
            dv_dict_set(s, *res, key, key_len, value, val_len);
            continue;
        }
        DvObjType old_type = DVOBJ_OTHER;
        size_t old_end = 0;
        if (!dvipdfmx_object((*res)->data + old_at, old_len, &old_type, &old_end)) {
            tex_fatal(s, "This can't happen (resources of xdvipdfmx)");
        }
        if (type == DVOBJ_REF && old_type == DVOBJ_REF && old_len == val_len && memcmp((*res)->data + old_at, value, val_len) == 0) {
            continue;                               /* (the same object again) */
        }
        if (type == DVOBJ_REF || old_type == DVOBJ_REF) {
            tex_unsupported(s, "pdf:put @resources of the category %s given twice, once as an object (its entries merged into it)", name);
            return false;
        }
        StrBuf *merged = sb_new(s);
        if (!dvipdfmx_dict_merge((*res)->data + old_at, old_len, value, val_len, false, merged)) {
            tex_fatal(s, "This can't happen (resources of xdvipdfmx)");
        }
        dv_dict_set(s, *res, key, key_len, merged->data, merged->length);
        sb_free(s, merged);
    }
    return true;
}

/* The resources pdf:put @resources gave a page or a form into its item (after those it has). */
static void dv_resources_finish(Ship *sh, PdfItem *it, StrBuf *res) {
    TexState *s = sh->s;
    if (res == NULL) {
        return;
    }
    StrBuf *text = sb_new(s);
    if (it->res_len > 0) {
        strbuf_append_bytes(text, it->text + it->res_off, it->res_len);
        strbuf_append(text, '\n');
    }
    dv_entries(res, text);
    if (text->length > 0) {
        uint32_t off = pdf_item_text(it, text->data, text->length);
        it->res_off = off;
        it->res_len = (uint32_t)text->length;
    }
    sb_free(s, text);
}

/* The content's coordinates (pdf:bcontent): where they begin, the innermost; the DVI origin (TeX's 0, 0) outside every one. */
static void dv_coord(const Ship *sh, int32_t *h, int32_t *v) {
    if (sh->dv_ncoord == 0) {
        *h = 0;
        *v = 0;
        return;
    }
    *h = sh->dv_coord_h[sh->dv_ncoord - 1];
    *v = sh->dv_coord_v[sh->dv_ncoord - 1];
}

/* A literal of the writer's mode `mode` at the point (h, v). */
static void ship_literal_at(Ship *sh, const uint8_t *text, size_t len, int mode, int32_t h, int32_t v) {
    POp *op = pdf_item_op(sh->item);
    uint32_t off = pdf_item_text(sh->item, text, len);
    op = &sh->item->ops[sh->item->nops - 1];
    op->kind = PO_LITERAL;
    op->mode = (uint8_t)mode;
    op->x = h;
    op->y = v;
    op->off = off;
    op->len = (uint32_t)len;
}

static int32_t dv_sp(double bp) {
    return (int32_t)lround(bp * 65536.0 * 72.27 / 72.0);
}

/* pdf:bxobj @name: the contents up to pdf:exobj go into a form (an item of its own: s->ship_item, its frame holds the item it is inside),
 * drawn from the corner of its box (`bbox`, from the current point): the current point is the form's reference point. */
static void dv_form_begin(Ship *sh, const DvSpecial *sp, const StrBuf *name) {
    TexState *s = sh->s;
    if (sh->dv_nforms == DV_FORM_MAX) {
        tex_unsupported(s, "pdf:bxobj nested more than %d deep", DV_FORM_MAX);
        return;
    }
    DvNamed now;
    pdf_dvnamed_get(s, name->data, name->length, &now);
    if (now.kind != DVN_NONE && now.kind != DVN_RESERVED) {
        tex_unsupported(s, "a pdf:bxobj special for a name that is made already (@%.*s)", (int)name->length, (const char *)name->data);
        return;
    }
    long num = pdf_dvnamed_number(s, name->data, name->length);
    int32_t llx = dv_sp(sp->bbox[0]);
    int32_t lly = dv_sp(sp->bbox[1]);
    int32_t urx = dv_sp(sp->bbox[2]);
    int32_t ury = dv_sp(sp->bbox[3]);
    uint8_t corner[8];
    for (int i = 0; i < 4; ++i) {
        corner[i] = (uint8_t)((uint32_t)llx >> (8 * i));
        corner[4 + i] = (uint8_t)((uint32_t)lly >> (8 * i));
    }
    pdf_dvnamed_set(s, name->data, name->length, DVN_FORM, num, corner, sizeof corner, NULL, 0);
    PdfItem *form = pdf_item_new(PI_XFORM);
    form->width = sub32(urx, llx);
    form->height = sub32(ury, lly);
    /* (the writer's x is h_origin + h and y is height - (v_origin + v): the corner of the box at 0, 0) */
    form->h_origin = sub32(0, add32(sh->cur_h, llx));
    form->v_origin = add32(sub32(form->height, sh->cur_v), lly);
    form->compress = (int)int_par(s, INT_PDFCOMPRESSLEVEL);
    form->minor = (int)int_par(s, INT_PDFMINORVERSION);
    form->digits = (int)int_par(s, INT_PDFDECIMALDIGITS);
    form->num = num;
    form->flags = OBJF_IMMEDIATE;
    s->ship_frames = xgrow(s->ship_frames, &s->ship_frames_cap, s->nship_frames + 1, sizeof *s->ship_frames, 4);
    size_t frame = s->nship_frames;
    s->ship_frames[frame].outer = s->ship_item;
    s->ship_frames[frame].saved = NULL;
    s->nship_frames += 1;
    s->ship_item = form;
    DvOpenForm *f = &sh->dv_forms[sh->dv_nforms];
    f->num = num;
    f->frame = frame;
    f->res = NULL;
    f->nsaved = sh->nsaved;
    f->group_val = sh->group_val;
    f->want_sync = sh->want_sync;
    sh->dv_nforms += 1;
    sh->item = form;
    sh->group_val = 0;
    sh->want_sync = false;
    /* (xdvipdfmx begins a form with the current colour, so that it is drawn alike wherever it is used) */
    StrBuf *colour = sb_new(s);
    int mode = 0;
    if (pdf_cstack_special(s, CSA_CURRENT, NULL, 0, colour, &mode)) {
        ship_literal(sh, colour->data, colour->length, mode);
    }
    sb_free(s, colour);
}

/* pdf:exobj [<<dict>>]: the form is made, `dict` (resolved: entries of the form's dictionary) with it. */
static void dv_form_end(Ship *sh, const StrBuf *dict) {
    TexState *s = sh->s;
    if (sh->dv_nforms == 0) {
        return;                                     /* (xdvipdfmx: "Tried to close a nonexistent form XOject.") */
    }
    DvOpenForm *f = &sh->dv_forms[sh->dv_nforms - 1];
    PdfItem *form = sh->item;
    StrBuf *attr = sb_new(s);
    if (dict->length > 0 && dv_is(dict, DVOBJ_DICT)) {
        static const char *const made[] = {"/Type", "/Subtype", "/BBox", "/Matrix", "/Resources", "/FormType", "/Length", "/Filter", NULL};
        for (size_t i = 0; made[i] != NULL; ++i) {
            size_t at = 0;
            size_t len = 0;
            if (dvipdfmx_dict_get(dict->data, dict->length, made[i], &at, &len)) {
                sb_free(s, attr);
                tex_unsupported(s, "a pdf:exobj special that gives the form's %s", made[i]);
                return;
            }
        }
        dv_entries(dict, attr);
    }
    if (attr->length > 0) {
        form->attr_off = pdf_item_text(form, attr->data, attr->length);
        form->attr_len = (uint32_t)attr->length;
    }
    sb_free(s, attr);
    dv_resources_finish(sh, form, f->res);
    if (f->res != NULL) {
        sb_free(s, f->res);
        f->res = NULL;
    }
    form->num2 = sh->group_val;
    ship_images_name(s, form, sh->group_val);
    ship_fonts_check(s, form);
    ship_forms_pending(s, form);
    sh->nsaved = f->nsaved;
    sh->group_val = f->group_val;
    sh->want_sync = f->want_sync;
    size_t frame = f->frame;
    sh->dv_nforms -= 1;
    PdfItem *outer = s->ship_frames[frame].outer;
    s->ship_frames[frame].outer = NULL;
    s->nship_frames -= 1;
    s->ship_item = outer;
    sh->item = outer;
    pdf_ship(s, form);
}

/* pdf:uxobj @name: the form of that name with its reference point at the current point. */
static void dv_form_use(Ship *sh, const StrBuf *name) {
    TexState *s = sh->s;
    DvNamed now;
    pdf_dvnamed_get(s, name->data, name->length, &now);
    if (now.kind == DVN_NONE || now.kind == DVN_RESERVED) {
        tex_unsupported(s, "a pdf:uxobj special for a form not made yet (@%.*s)", (int)name->length, (const char *)name->data);
        return;
    }
    if (now.kind != DVN_FORM || now.length != 8) {
        tex_unsupported(s, "a pdf:uxobj special for a name that is not a form of pdf:bxobj (@%.*s)", (int)name->length,
                        (const char *)name->data);
        return;
    }
    uint32_t llx = 0;
    uint32_t lly = 0;
    for (int i = 0; i < 4; ++i) {
        llx |= (uint32_t)now.text[i] << (8 * i);
        lly |= (uint32_t)now.text[4 + i] << (8 * i);
    }
    POp *op = pdf_item_op(sh->item);
    op->kind = PO_REFXFORM;
    op->font = (int32_t)now.num;
    op->x = add32(sh->cur_h, (int32_t)llx);
    op->y = sub32(sh->cur_v, (int32_t)lly);
}

/* pdf:put @name ⟨objects⟩ */
static void dv_put(Ship *sh, const StrBuf *name, const StrBuf *raw) {
    TexState *s = sh->s;
    StrBuf *add = sb_new(s);
    if (!dv_resolved(sh, raw->data, raw->length, add)) {
        sb_free(s, add);
        return;
    }
    if (name->length == 9 && memcmp(name->data, "resources", 9) == 0) {
        dv_resources_put(sh, add);
        sb_free(s, add);
        return;
    }
    if ((name->length == 7 && memcmp(name->data, "catalog", 7) == 0) || (name->length == 7 && memcmp(name->data, "docinfo", 7) == 0)) {
        if (dv_is(add, DVOBJ_DICT)) {
            StrBuf *entries = sb_new(s);
            dv_entries(add, entries);
            int kind = PI_CATALOG;
            if (name->data[0] == 'd') {
                kind = PI_INFO;
            }
            pdf_dvipdfmx_text_item(s, kind, entries->data, entries->length);
            sb_free(s, entries);
        }
        sb_free(s, add);
        return;
    }
    if (name->length == 8 && memcmp(name->data, "thispage", 8) == 0) {
        PdfItem *page = dv_page_item(sh);
        if (page == NULL) {
            sb_free(s, add);
            tex_unsupported(s, "pdf:put @thispage outside a page");
            return;
        }
        if (!dv_is(add, DVOBJ_DICT)) {
            sb_free(s, add);
            return;
        }
        StrBuf *old = sb_new(s);
        strbuf_append_text(old, "<< ");
        strbuf_append_bytes(old, page->text + page->attr_off, page->attr_len);
        strbuf_append_text(old, " >>");
        StrBuf *merged = sb_new(s);
        if (!dvipdfmx_dict_merge(old->data, old->length, add->data, add->length, true, merged)) {
            sb_free(s, merged);
            sb_free(s, old);
            sb_free(s, add);
            tex_unsupported(s, "pdf:put @thispage on a page whose \\pdfpageattr is not a dictionary's entries");
            return;
        }
        StrBuf *entries = sb_new(s);
        dv_entries(merged, entries);
        page->attr_off = pdf_item_text(page, entries->data, entries->length);
        page->attr_len = (uint32_t)entries->length;
        sb_free(s, entries);
        sb_free(s, merged);
        sb_free(s, old);
        sb_free(s, add);
        return;
    }
    static const char *const document[] = {"pages", "names", "prevpage", "nextpage", "xpos", "ypos", NULL};
    for (size_t i = 0; document[i] != NULL; ++i) {
        if (name->length == strlen(document[i]) && memcmp(name->data, document[i], name->length) == 0) {
            sb_free(s, add);
            tex_unsupported(s, "pdf:put @%s", document[i]);
            return;
        }
    }
    DvNamed now;
    pdf_dvnamed_get(s, name->data, name->length, &now);
    StrBuf *merged = sb_new(s);
    switch (now.kind) {
    case DVN_OBJECT: {
        DvObjType type = DVOBJ_OTHER;
        size_t end = 0;
        if (!dvipdfmx_object(now.text, now.length, &type, &end)) {
            tex_fatal(s, "This can't happen (a named object of xdvipdfmx)");
        }
        bool done = false;
        if (type == DVOBJ_DICT && dv_is(add, DVOBJ_DICT)) {
            done = dvipdfmx_dict_merge(now.text, now.length, add->data, add->length, true, merged);
        } else if (type == DVOBJ_ARRAY) {
            done = dvipdfmx_array_append(now.text, now.length, add->data, add->length, merged);
        }
        if (done) {
            pdf_dvnamed_set(s, name->data, name->length, DVN_OBJECT, now.num, merged->data, merged->length, NULL, 0);
        }
        break;
    }
    case DVN_STREAM: {
        if (dv_is(add, DVOBJ_DICT)) {
            StrBuf *old = sb_new(s);
            strbuf_append_text(old, "<< ");
            strbuf_append_bytes(old, now.text, now.length);
            strbuf_append_text(old, " >>");
            /* (the data is copied before the identity table may grow) */
            StrBuf *data = sb_new(s);
            strbuf_append_bytes(data, now.text2, now.length2);
            long num = now.num;
            if (dvipdfmx_dict_merge(old->data, old->length, add->data, add->length, true, merged)) {
                StrBuf *entries = sb_new(s);
                dv_entries(merged, entries);
                pdf_dvnamed_set(s, name->data, name->length, DVN_STREAM, num, entries->data, entries->length, data->data,
                                data->length);
                sb_free(s, entries);
            }
            sb_free(s, data);
            sb_free(s, old);
        }
        break;
    }
    case DVN_NONE:
    case DVN_RESERVED:
    case DVN_FORM:
    case DVN_IMAGE:
        break;                                      /* (xdvipdfmx: "Specified object not exist", and nothing put) */
    }
    sb_free(s, merged);
    sb_free(s, add);
}

/* pdf:obj @name ⟨object⟩ */
static void dv_obj(Ship *sh, const StrBuf *name, const StrBuf *raw) {
    TexState *s = sh->s;
    DvNamed now;
    pdf_dvnamed_get(s, name->data, name->length, &now);
    if (now.kind != DVN_NONE && now.kind != DVN_RESERVED) {
        return;                                     /* (xdvipdfmx: "Object @name already defined.", and nothing made) */
    }
    StrBuf *object = sb_new(s);
    if (!dv_resolved(sh, raw->data, raw->length, object)) {
        sb_free(s, object);
        return;
    }
    long num = pdf_dvnamed_number(s, name->data, name->length);
    pdf_dvnamed_set(s, name->data, name->length, DVN_OBJECT, num, object->data, object->length, NULL, 0);
    sb_free(s, object);
}

/* pdf:stream @name (data) [<<dict>>], and pdf:fstream with the bytes of its file */
static void dv_stream(Ship *sh, const StrBuf *name, const StrBuf *data, const StrBuf *raw_dict) {
    TexState *s = sh->s;
    DvNamed now;
    pdf_dvnamed_get(s, name->data, name->length, &now);
    if (now.kind != DVN_NONE && now.kind != DVN_RESERVED) {
        return;                                     /* (xdvipdfmx: "Object @name already defined.", and nothing made) */
    }
    StrBuf *entries = sb_new(s);
    if (raw_dict->length > 0) {
        StrBuf *dict = sb_new(s);
        if (!dv_resolved(sh, raw_dict->data, raw_dict->length, dict)) {
            sb_free(s, dict);
            sb_free(s, entries);
            return;
        }
        if (!dv_is(dict, DVOBJ_DICT)) {
            sb_free(s, dict);
            sb_free(s, entries);
            return;                                 /* (xdvipdfmx: "Expecting dictionary type object", and nothing made) */
        }
        /* (xdvipdfmx drops the /Length it is given, else the /Filter: it deflates the data itself) */
        size_t pos = 0;
        size_t key_at = 0;
        size_t key_len = 0;
        size_t val_at = 0;
        size_t val_len = 0;
        size_t at = 0;
        size_t len = 0;
        bool has_length = dvipdfmx_dict_get(dict->data, dict->length, "/Length", &at, &len);
        while (dvipdfmx_dict_next(dict->data, dict->length, &pos, &key_at, &key_len, &val_at, &val_len)) {
            const uint8_t *key = dict->data + key_at;
            if (key_len == 7 && memcmp(key, "/Length", 7) == 0) {
                continue;
            }
            if (key_len == 7 && memcmp(key, "/Filter", 7) == 0) {
                if (!has_length) {
                    continue;
                }
                sb_free(s, dict);
                sb_free(s, entries);
                tex_unsupported(s, "a pdf:stream special with its own /Filter and /Length");
                return;
            }
            if (entries->length > 0) {
                strbuf_append(entries, ' ');
            }
            strbuf_append_bytes(entries, dict->data + key_at, val_at + val_len - key_at);
        }
        sb_free(s, dict);
    }
    long num = pdf_dvnamed_number(s, name->data, name->length);
    pdf_dvnamed_set(s, name->data, name->length, DVN_STREAM, num, entries->data, entries->length, data->data, data->length);
    sb_free(s, entries);
}

/* The colour operators of a colour special: as a colour stack's literal (stack 0 is xdvipdfmx's colour stack). */
static void dv_colour(Ship *sh, int action, const StrBuf *text) {
    TexState *s = sh->s;
    StrBuf *literal = sb_new(s);
    int mode = 0;
    if (pdf_cstack_special(s, action, text->data, text->length, literal, &mode)) {
        ship_literal(sh, literal->data, literal->length, mode);
    }
    sb_free(s, literal);
}

/* pdf:image: the picture placed as xdvipdfmx places it (and named, with @name) */
static void dv_image(Ship *sh, const DvSpecial *sp, const StrBuf *ident, const StrBuf *text, const StrBuf *text2) {
    TexState *s = sh->s;
    if (memchr(text->data, 0, text->length) != NULL) {
        tex_unsupported(s, "a file name with a null byte in a pdf:image special");
        return;
    }
    if (sp->hide) {
        tex_unsupported(s, "a pdf:image special with hide (an image made and not shown)");
        return;
    }
    if (ident->length > 0) {
        DvNamed now;
        pdf_dvnamed_get(s, ident->data, ident->length, &now);
        if (now.kind != DVN_NONE) {
            tex_unsupported(s, "a pdf:image special for a name that is made or referred to already (@%.*s)", (int)ident->length,
                            (const char *)ident->data);
            return;
        }
    }
    char *file = xmalloc(text->length + 1);
    memcpy(file, text->data, text->length);
    file[text->length] = 0;
    StrBuf *attr = NULL;
    if (text2->length > 0) {
        attr = sb_new(s);
        strbuf_append_bytes(attr, text2->data, text2->length);
    }
    double natural_w = 0.0;
    double natural_h = 0.0;
    long num = pdf_special_image(s, file, sp->page, attr, &natural_w, &natural_h);
    free(file);
    if (num == 0 || natural_w <= 0.0 || natural_h <= 0.0) {
        return;                                     /* (the error was given) */
    }
    if (ident->length > 0) {
        pdf_dvnamed_set(s, ident->data, ident->length, DVN_IMAGE, num, NULL, 0, NULL, 0);
    }
    /* dvipdfmx's scale_to_fit_I: the picture's unit square scaled and moved so that the box asked for (its bbox, else the whole
     * picture) is as wide and as high as asked for (one of the two keeps the picture's proportions) */
    double wd0 = natural_w;
    double ht0 = natural_h;
    double xscale = 1.0;
    double yscale = 1.0;
    double d_x = 0.0;
    double d_y = 0.0;
    if (sp->has_bbox) {
        wd0 = sp->bbox[2] - sp->bbox[0];
        ht0 = sp->bbox[3] - sp->bbox[1];
        if (wd0 <= 0.0 || ht0 <= 0.0) {
            tex_unsupported(s, "a pdf:image special with an empty bbox");
            return;
        }
        bool whole = sp->bbox[0] == 0.0 && sp->bbox[1] == 0.0 && fabs(wd0 - natural_w) < 0.01 && fabs(ht0 - natural_h) < 0.01;
        if (sp->clip && !whole) {
            tex_unsupported(s, "a pdf:image special clipped to a part of the picture (viewport or trim of a bitmap)");
            return;
        }
        xscale = natural_w / wd0;
        yscale = natural_h / ht0;
        d_x = -sp->bbox[0] / wd0;
        d_y = -sp->bbox[1] / ht0;
    }
    double s_x = wd0 * xscale;
    double s_y = ht0 * yscale;
    if (sp->has_width && sp->has_height) {
        s_x = sp->width_bp * xscale;
        s_y = sp->height_bp * yscale;
    } else if (sp->has_width) {
        s_x = sp->width_bp * xscale;
        s_y = s_x * natural_h / natural_w;
    } else if (sp->has_height) {
        s_y = sp->height_bp * yscale;
        s_x = s_y * natural_w / natural_h;
    }
    double e = d_x * s_x / xscale;
    double f = d_y * s_y / yscale;
    Node *r = node_new(&s->nodes, N_RULE);
    r->subtype = RULE_IMAGE;
    r->a = (int32_t)num;
    int32_t x = add32(sh->cur_h, dv_sp(e));
    int32_t y_bottom = sub32(sh->cur_v, dv_sp(f));
    out_xobject(sh, r, x, y_bottom, dv_sp(s_x), dv_sp(s_y));
    node_release(r);
}

/* A special of a Unicode document, carried out as xdvipdfmx carries it out (dvipdfmx.c reads it): the colour stack is pdfTeX's stack
 * 0, a transformation is \pdfsave and \pdfsetmatrix, a link is \pdfstartlink of a user annotation, and so on.
 *
 * The content's coordinates: xdvipdfmx draws what the DVI file puts at a point p (a glyph, a rule, a picture) at p - c in the current
 * matrix, where c is the point where the innermost pdf:bcontent began them (TeX's 0, 0 outside every one); pdf:code is written as it
 * is, so that its 0, 0 is c. The writer keeps an origin o, and draws p at p - o (moving o with cm): its matrix is xdvipdfmx's
 * translated by o - c. pdf:code is a literal at c (the writer's origin moves to c: the two matrices are one), pdf:bcontent at p a q
 * there (xdvipdfmx's cm to p is the writer's next move), pdf:econtent a Q after which the origin is the new c (mode 3): whichever q the
 * Q pairs with (pgf ends a pdf:bcontent's with one of its own pdf:code's), the state it gives back had its origin at its c. */
static void ship_dvipdfmx(Ship *sh, const StrBuf *special) {
    TexState *s = sh->s;
    DvSpecial sp;
    StrBuf *name = sb_new(s);
    StrBuf *text = sb_new(s);
    StrBuf *text2 = sb_new(s);
    char why[320];
    if (!dvipdfmx_parse(special->data, special->length, &sp, name, text, text2, why, sizeof why)) {
        sb_free(s, text2);
        sb_free(s, text);
        sb_free(s, name);
        tex_unsupported(s, "%s", why);
        return;
    }
    switch (sp.kind) {
    case DV_EMPTY:
    case DV_BACKGROUND_NONE:
    case DV_ACCEPTED:
    case DV_CLOSE:
        break;
    case DV_COLOR_PUSH:
        dv_colour(sh, CSA_PUSH, text);
        break;
    case DV_COLOR_POP:
        dv_colour(sh, CSA_POP, text);
        break;
    case DV_COLOR_SET:
        dv_colour(sh, CSA_SET, text);
        break;
    case DV_GSAVE:
        ship_save(sh);
        break;
    case DV_GRESTORE:
        ship_restore(sh, false);
        break;
    case DV_BTRANS:
        ship_save(sh);
        if (sp.m[4] == 0.0 && sp.m[5] == 0.0) {
            ship_setmatrix(sh, sp.m);
        } else {
            /* (the matrix with its translation, about the current point: the writer's origin moves there first) */
            StrBuf *cm = sb_new(s);
            for (int i = 0; i < 6; ++i) {
                put_matrix_number(cm, sp.m[i]);
                strbuf_append(cm, ' ');
            }
            strbuf_append_text(cm, "cm");
            ship_literal(sh, cm->data, cm->length, 0);
            sb_free(s, cm);
        }
        break;
    case DV_ETRANS:
        ship_restore(sh, false);
        break;
    case DV_CONCAT:
        ship_setmatrix(sh, sp.m);
        break;
    case DV_LITERAL:
        ship_literal(sh, text->data, text->length, 0);
        break;
    case DV_CODE: {
        int32_t h = 0;
        int32_t v = 0;
        dv_coord(sh, &h, &v);
        if (text->length > 0) {
            ship_literal_at(sh, text->data, text->length, 0, h, v);
        }
        break;
    }
    case DV_CONTENT: {
        if (text->length > 0) {
            StrBuf *wrapped = sb_new(s);
            strbuf_append_text(wrapped, "q ");
            strbuf_append_bytes(wrapped, text->data, text->length);
            strbuf_append_text(wrapped, " Q");
            ship_literal(sh, wrapped->data, wrapped->length, 0);
            sb_free(s, wrapped);
        }
        break;
    }
    case DV_BCONTENT: {
        if (sh->dv_ncoord == DV_COORD_MAX) {
            sb_free(s, text2);
            sb_free(s, text);
            sb_free(s, name);
            tex_unsupported(s, "pdf:bcontent nested more than %d deep", DV_COORD_MAX);
            return;
        }
        int32_t h = 0;
        int32_t v = 0;
        dv_coord(sh, &h, &v);
        ship_literal_at(sh, (const uint8_t *)"q", 1, 0, h, v);
        sh->dv_coord_h[sh->dv_ncoord] = sh->cur_h;
        sh->dv_coord_v[sh->dv_ncoord] = sh->cur_v;
        sh->dv_ncoord += 1;
        break;
    }
    case DV_ECONTENT: {
        if (sh->dv_ncoord == 0) {
            sb_free(s, text2);
            sb_free(s, text);
            sb_free(s, name);
            tex_unsupported(s, "a pdf:econtent special without its pdf:bcontent");
            return;
        }
        sh->dv_ncoord -= 1;
        int32_t h = 0;
        int32_t v = 0;
        dv_coord(sh, &h, &v);
        ship_literal_at(sh, (const uint8_t *)"Q", 1, 3, h, v);
        break;
    }
    case DV_DEST: {
        if (memchr(text->data, 0, text->length) != NULL) {
            sb_free(s, text2);
            sb_free(s, text);
            sb_free(s, name);
            tex_unsupported(s, "a destination name with a null byte in a pdf:dest special");
            return;
        }
        Node *d = node_new(&s->nodes, N_WHATSIT);
        d->subtype = WS_PDF_DEST;
        d->a = -1;
        d->b = sp.dest_kind;
        d->width = (int32_t)NULL_FLAG;
        d->height = (int32_t)NULL_FLAG;
        d->depth = (int32_t)NULL_FLAG;
        d->text = xmalloc(text->length + 1);
        memcpy(d->text, text->data, text->length);
        d->text[text->length] = 0;
        ship_whatsit(sh, d);
        node_release(d);
        break;
    }
    case DV_BANN: {
        if (!sh->box || sh->box->type != N_HLIST) {
            sb_free(s, text2);
            sb_free(s, text);
            sb_free(s, name);
            tex_unsupported(s, "a pdf:bann special in a vertical list");
            return;
        }
        StrBuf *action = sb_new(s);
        if (!dv_resolved(sh, text->data, text->length, action)) {
            sb_free(s, action);
            break;
        }
        Node *w = node_new(&s->nodes, N_WHATSIT);
        w->subtype = WS_PDF_STARTLINK;
        w->width = (int32_t)NULL_FLAG;
        w->height = (int32_t)NULL_FLAG;
        w->depth = (int32_t)NULL_FLAG;
        w->a = 0;
        w->b = 1;                                   /* (a user annotation: the dictionary as it is, with the rectangle) */
        w->text = xmalloc(action->length + 4);      /* name SOH attr SOH display SOH action */
        w->text[0] = 1;
        w->text[1] = 1;
        w->text[2] = 1;
        memcpy(w->text + 3, action->data, action->length);
        w->text[action->length + 3] = 0;
        sb_free(s, action);
        pdf_objects_add(s, 1, 0);                   /* (as \pdfstartlink takes the number of its first piece) */
        ship_whatsit(sh, w);
        node_release(w);
        break;
    }
    case DV_EANN: {
        Node *w = node_new(&s->nodes, N_WHATSIT);
        w->subtype = WS_PDF_ENDLINK;
        ship_whatsit(sh, w);
        node_release(w);
        break;
    }
    case DV_ANN:
        sb_free(s, text2);
        sb_free(s, text);
        sb_free(s, name);
        tex_unsupported(s, "the special pdf:ann (an annotation of a given size)");
        return;
    case DV_OUTLINE: {
        StrBuf *action = sb_new(s);
        if (!dv_resolved(sh, text2->data, text2->length, action)) {
            sb_free(s, action);
            break;
        }
        pdf_dvipdfmx_outline(s, sp.level, sp.closed, text->data, text->length, action->data, action->length);
        sb_free(s, action);
        break;
    }
    case DV_DOCINFO:
    case DV_CATALOG: {
        StrBuf *entries = sb_new(s);
        if (!dv_resolved(sh, text->data, text->length, entries)) {
            sb_free(s, entries);
            break;
        }
        int kind = PI_CATALOG;
        if (sp.kind == DV_DOCINFO) {
            kind = PI_INFO;
        }
        pdf_dvipdfmx_text_item(s, kind, entries->data, entries->length);
        sb_free(s, entries);
        break;
    }
    case DV_IMAGE:
        dv_image(sh, &sp, name, text, text2);
        break;
    case DV_PAGESIZE: {
        PdfItem *page = dv_page_item(sh);
        if (page == NULL) {
            break;
        }
        int32_t dw = sub32(sp.width_sp, page->width);
        int32_t dh = sub32(sp.height_sp, page->height);
        if (dw < -65 || dw > 65 || dh < -65 || dh > 65) {
            sb_free(s, text2);
            sb_free(s, text);
            sb_free(s, name);
            tex_unsupported(s, "a pdf:pagesize special that changes the size of the page");
            return;
        }
        break;
    }
    case DV_OBJ:
        dv_obj(sh, name, text);
        break;
    case DV_PUT:
        dv_put(sh, name, text);
        break;
    case DV_STREAM:
        dv_stream(sh, name, text, text2);
        break;
    case DV_FSTREAM: {
        /* (the file looked up as \input looks it up: xdvipdfmx's kpse_find_pict searches the same trees; one not found is passed
         * over with a warning) */
        if (text->length == 0 || memchr(text->data, 0, text->length) != NULL) {
            break;
        }
        char *file = xmalloc(text->length + 1);
        memcpy(file, text->data, text->length);
        file[text->length] = 0;
        char *found = NULL;
        uint8_t *bytes = NULL;
        size_t length = 0;
        bool ok = find_input_file(s, file, &found, &bytes, &length, false);
        free(file);
        free(found);
        if (!ok) {
            break;
        }
        StrBuf *data = sb_new(s);
        strbuf_append_bytes(data, bytes, length);
        free(bytes);
        dv_stream(sh, name, data, text2);
        sb_free(s, data);
        break;
    }
    case DV_BXOBJ:
        dv_form_begin(sh, &sp, name);
        break;
    case DV_EXOBJ: {
        StrBuf *dict = sb_new(s);
        if (text->length > 0 && !dv_resolved(sh, text->data, text->length, dict)) {
            sb_free(s, dict);
            break;
        }
        dv_form_end(sh, dict);
        sb_free(s, dict);
        break;
    }
    case DV_UXOBJ:
        dv_form_use(sh, name);
        break;
    }
    sb_free(s, text2);
    sb_free(s, text);
    sb_free(s, name);
}

static void ship_whatsit(Ship *sh, Node *p) {
    TexState *s = sh->s;
    switch (p->subtype) {
    case WS_OPEN: case WS_WRITE: case WS_CLOSE:
        if (!sh->doing_leaders) out_what(s, p);
        break;
    case WS_LANGUAGE: break;
    case WS_SPECIAL: {
        if (s->unicode) {
            /* XeTeX writes the text to the .xdv file, and xdvipdfmx carries it out */
            TokList *l = toklist_retain(p->toks);
            if (p->b) {
                toklist_release(l);
                l = shipout_expand(s, p->toks);
            }
            StrBuf *text = sb_new(s);
            StrBuf *saved = s->capture;
            s->capture = text;
            token_show(s, l);
            s->capture = saved;
            toklist_release(l);
            ship_dvipdfmx(sh, text);
            sb_free(s, text);
            break;
        }
        /* pdfTeX in PDF mode (pdf_special): the text of the token list, as \message would print it, is a literal or dropped */
        if ((long)cell_get(s, CELL(REGION_INT, INT_PDFOUTPUT)) <= 0) break;
        TokList *l = p->b ? shipout_expand(s, p->toks) : toklist_retain(p->toks);
        StrBuf *text = sb_new(s);
        StrBuf *saved = s->capture;
        s->capture = text;
        token_show(s, l);
        s->capture = saved;
        special_literal(sh, (const uint8_t *)text->data, text->length, sh->cur_h, sh->cur_v, true);
        sb_free(s, text);
        toklist_release(l);
        break;
    }
    case WS_PDF_LITERAL: case WS_PDF_SETMATRIX: {
        TokList *l = p->subtype == WS_PDF_LITERAL && p->b ? shipout_expand(s, p->toks) : toklist_retain(p->toks);
        POp *op = pdf_item_op(sh->item);
        uint32_t off, len;
        tokens_to_item(sh, l, &off, &len);
        op = &sh->item->ops[sh->item->nops - 1];            /* (the array may have moved) */
        op->kind = p->subtype == WS_PDF_LITERAL ? PO_LITERAL : PO_SETMATRIX;
        op->mode = (uint8_t)(p->subtype == WS_PDF_LITERAL ? p->a : 0);
        op->x = sh->cur_h; op->y = sh->cur_v; op->off = off; op->len = len;
        if (p->subtype == WS_PDF_SETMATRIX) {
            /* four numbers; anything else is a fatal error when the page is shipped */
            char buf[256];
            size_t n = len < sizeof buf - 1 ? len : sizeof buf - 1;
            memcpy(buf, sh->item->text + off, n);
            buf[n] = 0;
            char *end = buf;
            bool ok = true;
            double numbers[4] = {0.0, 0.0, 0.0, 0.0};
            for (int i = 0; i < 4 && ok; ++i) {
                char *e;
                numbers[i] = strtod(end, &e);
                if (e == end) ok = false;
                end = e;
            }
            while (*end == ' ') ++end;
            if (!ok || *end) {
                print_err(s, "pdfTeX error (");
                print_esc_lit(s, "pdfsetmatrix");
                print_str(s, "): Unrecognized format..");
                s->failed = true;
                s->exit_status = 1;
                history_at_least(s, HISTORY_FATAL);
                print_ln(s);
                print_ln(s);
                toklist_release(l);
                longjmp(s->jump, 1);
            }
            if (ship_is_page(sh)) {
                ship_matrix_push(sh, numbers[0], numbers[1], numbers[2], numbers[3]);
            }
        }
        toklist_release(l);
        break;
    }
    case WS_PDF_REFOBJ: {
        pdf_object_referred(s, p->a);
        POp *op = pdf_item_op(sh->item);
        op->kind = PO_REFOBJ; op->font = p->a; op->x = sh->cur_h; op->y = sh->cur_v;
        break;
    }
    case WS_PDF_ANNOT: {
        if (!ship_is_page(sh)) {
            pdf_fatal_error(s, "ext4", "annotations cannot be inside an XForm");
        }
        if (sh->doing_leaders) {
            break;                  /* (pdfTeX's do_annot makes none in leaders) */
        }
        pdf_object_written(s, 1);   /* (its number was taken when it was scanned) */
        ShipRect rect = ship_rect(sh, p->width, p->height, p->depth, 0);
        POp *op = pdf_item_op(sh->item);
        StrBuf *text = sb_new(s);
        StrBuf *saved = s->capture;
        s->capture = text;
        token_show(s, p->toks);
        s->capture = saved;
        op->kind = PO_ANNOT;
        op->mode = 0;
        op->font = p->a;
        op_set_rect(sh, op, rect);
        uint32_t off = pdf_item_text(sh->item, text->data, text->length);
        op = &sh->item->ops[sh->item->nops - 1];
        op->off = off; op->len = (uint32_t)text->length;
        sb_free(s, text);
        break;
    }
    case WS_PDF_STARTLINK: {
        if (sh->item->kind != PI_PAGE) {
            pdf_fatal_error(s, "ext4", "link annotations cannot be inside an XForm");
        }
        if (!sh->box || sh->box->type != N_HLIST) pdf_fatal_error(s, "ext4", "\\pdfstartlink ended up in vlist");
        sh->links = xgrow(sh->links, &sh->link_cap, sh->nlinks + 1, sizeof *sh->links, 4);
        LinkRec *r = &sh->links[sh->nlinks++];
        memset(r, 0, sizeof *r);
        r->level = sh->depth;
        r->obj = p->a;
        if (r->obj == 0) {
            r->obj = -1;                /* (the first piece is the link's own, numbered by the writer) */
        }
        r->dims[0] = p->width; r->dims[1] = p->height; r->dims[2] = p->depth;
        r->user = p->b != 0;
        r->packed = xstrdup(p->text);
        link_piece(sh, r);
        link_store(sh);
        break;
    }
    case WS_PDF_ENDLINK: {
        if (sh->nlinks == 0) pdf_fatal_error(s, "ext4", "pdf_link_stack empty, \\pdfendlink used without \\pdfstartlink?");
        LinkRec *r = &sh->links[sh->nlinks - 1];
        if (r->level != sh->depth) pdf_warn(s, false, "", "\\pdfendlink ended up in different nesting level than \\pdfstartlink", NULL, "");
        link_end(sh, r);
        free(r->packed);
        --sh->nlinks;
        link_store(sh);
        break;
    }
    case WS_PDF_RUNNINGLINK:
        ship_carry_load(sh);
        sh->link_off = p->a == 0;
        break;
    case WS_PDF_DEST: {
        if (!ship_is_page(sh)) {
            pdf_fatal_error(s, "ext4", "destinations cannot be inside an XForm");
        }
        if (sh->doing_leaders) {
            break;                  /* (pdfTeX's do_dest makes none in leaders) */
        }
        if (p->a < 0 && p->text != NULL) {
            pdf_destination_name_used(s, (const uint8_t *)p->text, strlen(p->text));
        }
        if (!pdf_dest_accept(s, p)) {
            break;
        }
        pdf_object_written(s, 1);
        /* pdfTeX's do_dest: the point, or for fitr the rectangle (set_rect_dimens, with \pdfdestmargin); under a matrix every
         * type but fit and fitb takes the rectangle, transformed. For the types other than fitr, pdfTeX's rectangle is made of the
         * words of the node that hold no dimensions for them, which a fresh node has as 0 and a reused one as whatever was there:
         * NuTeX takes 0 (DEVIATIONS.md) */
        int mode = p->b & 0xff;
        int32_t margin = (int32_t)dimen_par(s, DIMEN_PDFDESTMARGIN);
        int32_t x = sh->cur_h;
        int32_t y = sh->cur_v;
        int32_t w = 0;
        int32_t h = 0;
        if (mode > DEST_FITR) {
            confusion(s, "destination type");
        }
        switch (mode) {
        case DEST_XYZ:
        case DEST_FITH:
        case DEST_FITV:
        case DEST_FITBH:
        case DEST_FITBV:
            if (ship_matrix_used(sh)) {
                ShipRect rect = ship_rect(sh, 0, 0, 0, margin);
                x = sub32(rect.left, sh->item->h_origin);
                y = sub32(rect.top, sh->item->v_origin);
            }
            break;
        case DEST_FIT:
        case DEST_FITB:
            break;
        case DEST_FITR: {
            ShipRect rect = ship_rect(sh, p->width, p->height, p->depth, margin);
            x = sub32(rect.left, sh->item->h_origin);
            y = sub32(rect.bottom, sh->item->v_origin);
            w = sub32(rect.right, rect.left);
            h = sub32(rect.bottom, rect.top);
            break;
        }
        }
        POp *op = pdf_item_op(sh->item);
        op->kind = PO_DEST;
        op->mode = (uint8_t)mode;
        op->code = (uint16_t)(p->a >= 0 ? 1 : 0);
        op->font = p->a >= 0 ? p->a : 0;
        op->x = x;
        op->y = y;
        op->w = w;
        op->h = h;
        op->d = 0;
        op->m = (p->b & 0x100) ? p->shift : (int32_t)NULL_FLAG;   /* the zoom of xyz, in thousandths; NULL_FLAG = none */
        const char *name = p->text ? p->text : "";
        uint32_t off = pdf_item_text(sh->item, (const uint8_t *)name, strlen(name));
        op = &sh->item->ops[sh->item->nops - 1];
        op->off = off; op->len = (uint32_t)strlen(name);
        break;
    }
    case WS_PDF_SAVEPOS: {
        long x = (long)add32(sh->cur_h, sh->item->h_origin);
        int32_t height = sh->item->height;
        if (sh->savepos_height != 0) {
            height = sh->savepos_height;
        }
        long y = (long)sub32(height, add32(sh->cur_v, sh->item->v_origin));
        ps_set(s, PS_LASTXPOS, x);
        ps_set(s, PS_LASTYPOS, y);
        break;
    }
    case WS_PDF_COLORSTACK: {
        StrBuf *text = sb_new(s);
        int mode = 0;
        if (pdf_cstack_ship(s, p, text, &mode)) ship_literal(sh, text->data, text->length, mode);
        sb_free(s, text);
        break;
    }
    case WS_PDF_SAVE:
        ship_save(sh);
        break;
    case WS_PDF_RESTORE:
        ship_restore(sh, true);
        break;
    default: tex_unsupported(s, "a whatsit of this kind in a shipped box");
    }
}

/* ---- \showlists: the status of the current page (tex.web 986) ---- */

void show_page_status(TexState *s) {
    NodeList *page = list_cell_get(s, PS_PAGE_LIST);
    if (!page) return;
    print_nl(s, "### current page:");
    if (ps_get(s, PS_OUTPUT_ACTIVE)) print_str(s, " (held over for next output)");
    show_box_list(s, page, int_par(s, INT_SHOWBOXDEPTH), int_par(s, INT_SHOWBOXBREADTH));
    if (ps_get(s, PS_PAGE_CONTENTS) > PC_EMPTY) {
        print_nl(s, "total height ");
        print_totals(s);
        print_nl(s, " goal height ");
        print_scaled(s, page_so_far(s, PAGE_GOAL));
        uint32_t index = (uint32_t)ps_get(s, PS_PAGE_INS);
        if (index) {
            const TokList *l = toktab_get(s, index);
            for (size_t i = 0; i + PAGE_INS_WORDS <= l->length; i += PAGE_INS_WORDS) {
                const Token *t = l->tokens + i;
                long n = (int32_t)t[0], type = (int32_t)t[1], height = (int32_t)t[2], broken_ins = (int32_t)t[6];
                print_ln(s);
                print_esc_lit(s, "insert");
                print_int(s, n);
                print_str(s, " adds ");
                long adds = count_reg(s, n) == 1000 ? height : mul32(x_over_n(s, height, 1000, &s->remainder), (int32_t)count_reg(s, n));
                print_scaled(s, adds);
                if (type == SPLIT_UP) {
                    long k = 0;
                    for (uint32_t q = 0; q < page->count; ++q) {
                        if (page->items[q]->type == N_INS && page->items[q]->subtype == n) ++k;
                        if ((long)q + 1 == broken_ins) break;
                    }
                    print_str(s, ", #");
                    print_int(s, k);
                    print_str(s, " might split");
                }
            }
        }
    }
}

/* ---- the capacity limit ---- */

static long walk_nodes(Node *n, uint32_t epoch);
static long walk_list(NodeList *l, uint32_t epoch) {
    long c = 0;
    for (uint32_t i = 0; l && i < l->count; ++i) c += walk_nodes(l->items[i], epoch);
    return c;
}
static long walk_nodes(Node *n, uint32_t epoch) {
    if (!n) return 0;
    if (n->shared) return 1;            /* (a shared leaf node counts where it stands, as its own node did: 5.78) */
    if (n->epoch == epoch) return 0;
    n->epoch = epoch;
    return 1 + walk_list(n->list, epoch) + walk_list(n->list2, epoch) + walk_nodes(n->leader, epoch);
}

/* What says when the nodes are counted: the live nodes, and the items of the lists being built, where a shared node (a character, a
 * shared leaf, 5.78) is one more item and no more nodes. */
long node_memory_measure(const TexState *s) {
    long measure = s->nodes.live_nodes;
    for (size_t i = 0; i < s->nest_len; ++i) {
        measure += (long)s->nest[i].list.count;
    }
    return measure;
}

/* TeX's main memory holds 5,000,000 words; here the limit is on live nodes, an approximation that stops the same runaway
 * documents. Nodes that only the records of the incremental model hold (the pages of a long document, shipped and gone) are
 * not part of the state and do not count: when the measure (node_memory_measure) passes `limit`, the nodes reachable from the
 * state are counted, and the next count is made when the measure has grown by the margin that is left. */
bool node_memory_exhausted(TexState *s, long limit) {
    long live = node_memory_measure(s);
    if (live <= limit) { s->node_check_floor = limit; return false; }
    uint32_t epoch = ++s->node_epoch;
    if (epoch == 0) epoch = ++s->node_epoch;
    long count = 0;
    const TokTable *t = &s->toktab;
    for (size_t i = 1; i < t->count; ++i)
        if (t->boxes[i] && t->refs[i] > 0) count += walk_nodes(t->boxes[i], epoch);
    for (size_t i = 0; i < s->nest_len; ++i)
        for (size_t k = 0; k < s->nest[i].list.count; ++k) count += walk_nodes(s->nest[i].list.items[k], epoch);
    count += walk_nodes(s->cur_box, epoch) + walk_nodes(s->just_box, epoch);
    if (s->pb && !s->pb->kept) {
        for (size_t k = 0; k < s->pb->page.count; ++k) count += walk_nodes(s->pb->page.items[k], epoch);
        for (size_t k = s->pb->cs; k < s->pb->contrib.count; ++k) count += walk_nodes(s->pb->contrib.items[k], epoch);
    }
    if (count > limit) return true;
    s->node_check_floor = live + (limit - count);
    return false;
}

/* The last lines of the log (tex.web 642): what was written. The size of the file is not known yet, so it is left out. */
void print_pages_written(TexState *s) {
    long total = (long)ps_get(s, PS_TOTAL_PAGES);
    if (ps_get(s, PS_BADFONT) && int_par(s, INT_PDFOUTPUT) > 0 && s->exit_status != 1) {
        const Font *tf = font_of(s, (long)ps_get(s, PS_BADFONT) - 1);
        /* pdfTeX reports the destinations that were never made before it writes the fonts, where the missing one stops it */
        pdf_report_end_of_job(s);
        print_end_statistics_line(s);
        print_ln(s);
        print_str(s, "!pdfTeX error: pdftex (file ");
        print_str(s, tf->name);
        print_str(s, "): Font ");
        print_str(s, tf->name);
        print_str(s, " at ");
        print_int(s, pdf_pk_dpi(s, (long)ps_get(s, PS_BADFONT) - 1));
        print_str(s, " not found");
        print_ln(s);
        s->failed = true;
        s->exit_status = 1;
        s->c_style_fatal = true;
        history_at_least(s, HISTORY_FATAL);
    }
    if (s->exit_status == 1 && int_par(s, INT_PDFOUTPUT) > 0) {
        /* a fatal error while writing PDF: pdfTeX does not finish the file */
        print_nl(s, s->c_style_fatal ? " ==> Fatal error occurred, no output PDF file produced!" : "!  ==> Fatal error occurred, no output PDF file produced!");
        print_ln(s);
        return;
    }
    if (total == 0) {
        print_nl_after_statistics(s, "No pages of output.");
    } else {
        if (int_par(s, INT_PDFOUTPUT) <= 0) prepare_mag(s);                  /* (the DVI postamble holds \mag too) */
        pdf_report_end_of_job(s);
        print_nl(s, "Output written on ");
        print_file_name(s, s->jobname ? s->jobname : "texput");
        print_str(s, ".pdf (");
        print_int(s, total);
        print_str(s, total == 1 ? " page)." : " pages).");
    }
    print_ln(s);
}

/* pdfTeX writes no PDF file after a fatal error (the log says so, print_pages_written). */
bool pdf_output_failed(TexState *s) { return s->exit_status == 1 && int_par(s, INT_PDFOUTPUT) > 0; }

/* A form is shipped (pdfTeX's pdf_ship_out of a form: at \immediate\pdfxform, else when the first page or form that uses it is shipped,
 * pdf_xform_ship): the box becomes a form XObject (a PdfItem of its own, the contents drawn from the lower left corner of the box's
 * bounding rectangle, which is as wide as the box and as high as height plus depth). \tracingoutput shows the box then. The colour
 * stacks start from their initial values inside a form and are as they were afterwards; so are the open links, which a form does not
 * take part in. Its images are written and the forms it uses that are not shipped yet are shipped after it, as for a page. */
PdfItem *ship_xform(TexState *s, Node *p) {
    if (int_par(s, INT_TRACINGOUTPUT) > 0) {
        print_nl(s, "");
        print_ln(s);
        print_str(s, "Completed box being shipped out");
        bool old = begin_diagnostic(s);
        show_box_node(s, p);
        end_diagnostic(s, true, old);
    }
    pdf_check_version(s);
    pdf_objects_add(s, 1, 0);                   /* (its resources) */
    PdfItem *item = pdf_item_new(PI_XFORM);
    item->width = p->width;
    item->height = add32(p->height, p->depth);
    item->h_origin = item->v_origin = 0;
    item->compress = (int)int_par(s, INT_PDFCOMPRESSLEVEL);
    item->minor = (int)int_par(s, INT_PDFMINORVERSION);
    item->digits = (int)int_par(s, INT_PDFDECIMALDIGITS);
    long nstack = pdf_cstack_total(s);
    uint32_t *saved = xmalloc((size_t)nstack * sizeof *saved);
    /* the item shipped from and the saved colour stacks are held by a frame, so that a fatal error inside frees them (nest_reset) */
    s->ship_frames = xgrow(s->ship_frames, &s->ship_frames_cap, s->nship_frames + 1, sizeof *s->ship_frames, 4);
    size_t frame = s->nship_frames;
    s->ship_frames[frame].outer = s->ship_item;
    s->ship_frames[frame].saved = saved;
    s->nship_frames += 1;
    pdf_cstack_enter_form(s, saved);
    Value links = cell_get(s, CELL(REGION_PSEUDO, PS_LINKTOP));
    cell_set(s, CELL(REGION_PSEUDO, PS_LINKTOP), 0, true);
    s->ship_item = item;
    Ship sh = {s, item, 0, p->height, false, 0, -1, NULL, false, NULL, 0, 0, NULL, 0, false, NULL, 0, 0,
               0, SYNC_COL_NONE, 0, SYNC_COL_NONE, 0, 0, false, 0, 0, 0, false, 0, 0, {0, 0, 0, 0}, 0,
               {0}, {0}, 0, {{0}}, 0, NULL, 0};
    if (ps_get(s, PS_PKRES) == 0) {
        ps_set(s, PS_PKRES, pdf_fixed_pk_resolution(s));
    }
    if (p->type == N_VLIST) vlist_out(&sh, p); else hlist_out(&sh, p);
    ship_carry_store(&sh);
    link_free(&sh);
    item->num2 = sh.group_val;          /* (the number of the group object an image it writes may write; a form has no /Group) */
    ship_images_name(s, item, sh.group_val);
    ship_fonts_check(s, item);
    cell_set(s, CELL(REGION_PSEUDO, PS_LINKTOP), links, true);
    pdf_cstack_leave_form(s, saved);
    free(saved);
    s->ship_frames[frame].saved = NULL;
    ship_forms_pending(s, item);                /* (the form stays s->ship_item: an error in a form it uses frees it) */
    s->ship_item = s->ship_frames[frame].outer;
    s->nship_frames -= 1;
    pdf_objects_add(s, 0, pdf_streamed(s, 1));        /* (its resources) */
    return item;
}
