/* Building lists: the semantic nest, boxes and their contexts, glue, kerns, penalties, rules, leaders,
 * marks, inserts, and the commands that take material back off a list. */
#include "tex.h"
#include "font.h"

#include <stdlib.h>
#include <string.h>

#define IGNORE_DEPTH (-65536000L)
#define NEST_SIZE 500

static long int_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_INT, which)); }
static long dimen_par(TexState *s, int which) { return (long)cell_get(s, CELL(REGION_DIMEN, which)); }
static int32_t add32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a + (uint32_t)b); }
static int32_t sub32(int32_t a, int32_t b) { return (int32_t)((uint32_t)a - (uint32_t)b); }

/* ---- the nest ---- */

void nest_init(TexState *s) {
    s->nest_cap = 8;
    s->nest = xcalloc(s->nest_cap, sizeof *s->nest);
    s->nest_len = 1;
    s->nest[0].mode = VMODE_ID;
    s->mode = VMODE_ID;
}

/* The forms a fatal error left half shipped: the items they were shipped from and the colour stacks they saved. */
static void ship_frames_release(TexState *s) {
    while (s->nship_frames > 0) {
        s->nship_frames -= 1;
        struct ShipFrame *f = &s->ship_frames[s->nship_frames];
        if (f->outer != NULL) {
            pdf_item_release(f->outer);
        }
        free(f->saved);
    }
}

void nest_reset(TexState *s) {
    lb_free(s);
    page_builder_free(s);
    if (s->ship_item) { pdf_item_release(s->ship_item); s->ship_item = NULL; }
    ship_frames_release(s);
    align_free_all(s);
    s->pack_begin_line = 0;
    while (s->nest_len > 1) { --s->nest_len; nv_free(&s->nest[s->nest_len].list); node_release(s->nest[s->nest_len].incompleat); free(s->nest[s->nest_len].traps); free(s->nest[s->nest_len].sync); free(s->nest[s->nest_len].cols); }
    nv_clear(&s->nest[0].list);
    nv_clear(&s->oscript);
    s->g_pb_depth = 0;
    if (s->just_box) { node_release(s->just_box); s->just_box = NULL; }
    s->mode = VMODE_ID;
    if (s->cur_box) { node_release(s->cur_box); s->cur_box = NULL; }
    s->set_box_allowed = true;
}

void nest_free(TexState *s) {
    lb_free(s);
    page_builder_free(s);
    if (s->ship_item) { pdf_item_release(s->ship_item); s->ship_item = NULL; }
    ship_frames_release(s);
    free(s->ship_frames);
    s->ship_frames = NULL;
    s->ship_frames_cap = 0;
    align_free_all(s);
    for (size_t i = 0; i < s->nest_len; ++i) { nv_free(&s->nest[i].list); node_release(s->nest[i].incompleat); free(s->nest[i].traps); free(s->nest[i].sync); free(s->nest[i].cols); }
    if (s->just_box) { node_release(s->just_box); s->just_box = NULL; }
    nv_free(&s->oscript);
    free(s->nest);
    s->nest = NULL;
    s->nest_len = 0;
    if (s->cur_box) { node_release(s->cur_box); s->cur_box = NULL; }
}

void push_nest(TexState *s, int mode) {
    if (s->nest_len - 1 >= NEST_SIZE) overflow(s, "semantic nest size", NEST_SIZE);
    if (s->nest_len == s->nest_cap) {
        s->nest_cap *= 2;
        s->nest = xrealloc(s->nest, s->nest_cap * sizeof *s->nest);
    }
    NestFrame *f = &s->nest[s->nest_len++];
    memset(f, 0, sizeof *f);
    f->mode = mode;
    f->mode_line = current_line_raw(s);
    if (s->input_file != 0) {
        f->mode_serial = s->input[s->input_file - 1].serial;
    }
    s->mode = mode;
    if (abs(mode) == HMODE_ID) {
        sync_list_begins(s, f);
    }
}

void pop_nest(TexState *s) {
    --s->nest_len;
    nv_free(&s->nest[s->nest_len].list);
    node_release(s->nest[s->nest_len].incompleat);
    free(s->nest[s->nest_len].traps);
    free(s->nest[s->nest_len].sync);
    free(s->nest[s->nest_len].cols);
    s->mode = CURF(s)->mode;
}

/* tex.web's fin_align wraps a \noalign rule that ends a display alignment in an hbox of its own (to shift it by
 * \displayindent) but leaves `tail` pointing at the rule, which is now inside the box: everything appended to the
 * list afterwards (the penalty and the glue after the display, the rest of the paragraph) is linked into the box too.
 * The nest keeps the index of such a box; before the list is packaged the nodes after the box move into it. */
void nest_add_trap(TexState *s) {
    NestFrame *f = CURF(s);
    f->traps = xgrow(f->traps, &f->ctraps, f->ntraps + 1, sizeof *f->traps, 4);
    f->traps[f->ntraps++] = f->list.count - 1;
}

/* moves the nodes after the boxes at traps[0..n) into them, last box first */
static void fold_traps(NodeVec *list, const size_t *traps, size_t n) {
    while (n) {
        size_t at = traps[--n];
        if (at >= list->count || list->items[at]->type != N_HLIST) continue;
        Node *w = list->items[at];
        NodeVec v = {0};
        nv_append_list(&v, w->list);
        for (size_t i = at + 1; i < list->count; ++i) nv_push(&v, list->items[i]);
        list->count = at + 1;
        Node *c = node_clone(w);
        nodelist_release(c->list);
        c->list = nv_freeze(&v);
        nv_free(&v);
        node_release(w);
        list->items[at] = c;
    }
}

void nest_settle_traps(TexState *s) {
    NestFrame *f = CURF(s);
    fold_traps(&f->list, f->traps, f->ntraps);
    f->ntraps = 0;
}

/* \showlists shows the list as TeX's links make it, without settling it for good */
static void show_frame_list(TexState *s, NestFrame *f) {
    if (!f->ntraps) { show_box_vec(s, &f->list); return; }
    NodeVec copy = {0};
    for (size_t i = 0; i < f->list.count; ++i) nv_push(&copy, node_retain(f->list.items[i]));
    fold_traps(&copy, f->traps, f->ntraps);
    show_box_vec(s, &copy);
    nv_free(&copy);
}

long get_prev_depth(TexState *s) {
    return s->nest_len == 1 ? (long)cell_get(s, CELL(REGION_PSEUDO, PS_PREVDEPTH)) : CURF(s)->prev_depth;
}

void set_prev_depth(TexState *s, long v) {
    if (s->nest_len == 1) cell_set(s, CELL(REGION_PSEUDO, PS_PREVDEPTH), v, true);
    else CURF(s)->prev_depth = v;
}

/* \prevgraf belongs to the innermost enclosing vertical list. */
static NestFrame *graf_frame(TexState *s) {
    size_t p = s->nest_len - 1;
    while (p > 0 && abs(s->nest[p].mode) != VMODE_ID) --p;
    return &s->nest[p];
}

long get_prev_graf(TexState *s) {
    NestFrame *f = graf_frame(s);
    return f == &s->nest[0] ? (long)cell_get(s, CELL(REGION_PSEUDO, PS_PREVGRAF)) : f->pg;
}

void set_prev_graf(TexState *s, long v) {
    NestFrame *f = graf_frame(s);
    if (f == &s->nest[0]) cell_set(s, CELL(REGION_PSEUDO, PS_PREVGRAF), v, true);
    else f->pg = v;
}

/* ---- the outer vertical list ----
 *
 * In outer vertical mode TeX keeps appended nodes on the contribution list until something calls
 * build_page (page.c). That list is semantic state that crosses checkpoints, so it is the PSEUDO cell
 * PS_CONTRIB: an entry of the box table holding a vlist whose contents are the pending nodes
 * (immutable, interned, counted like any box). */
static NodeList *contrib_get(TexState *s) {
    uint32_t index = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, PS_CONTRIB));
    return index ? s->toktab.boxes[index]->list : NULL;
}

static void contrib_set(TexState *s, NodeVec *v) {
    uint32_t index = 0;
    if (v->count) {
        Node *b = node_new(&s->nodes, N_VLIST);
        b->list = nv_freeze(v);
        index = box_intern(s, b);
    }
    cell_set(s, CELL(REGION_PSEUDO, PS_CONTRIB), index, true);
    toktab_drop_unheld(s, index);
}


/* Calls `fn` on the pending nodes of the outer list, for \showlists. */
const NodeList *contributions(TexState *s) { return contrib_get(s); }

static void outer_append(TexState *s, Node *n) {
    NodeVec v = {0};
    nv_append_list(&v, contrib_get(s));
    nv_push(&v, n);
    contrib_set(s, &v);
    nv_free(&v);
}

void outer_append_nodes(TexState *s, Node *const *nodes, size_t count) {
    if (!count) return;
    NodeVec v = {0};
    nv_append_list(&v, contrib_get(s));
    for (size_t i = 0; i < count; ++i) nv_push(&v, node_retain(nodes[i]));
    contrib_set(s, &v);
    nv_free(&v);
}

/* M9: the nodes a unit appends to the outer vertical list wait in s->oscript until the page builder is called (the unit's
 * page phase starts then, record.c). The outer list as the commands see it is the cell followed by the script. */
void outer_script_flush(TexState *s) {
    if (!s->oscript.count) return;
    outer_append_nodes(s, s->oscript.items, s->oscript.count);
    nv_clear(&s->oscript);
}

void tail_append(TexState *s, Node *n) {
    if (s->nest_len == 1) {
        if (rec_script_mode(s)) nv_push(&s->oscript, n);
        else outer_append(s, n);
    } else nv_push(&CURF(s)->list, n);
}

/* TeX appends a whatsit to the list and then scans what goes into it. The outer list is interned by structure, so a node
 * that changes after it was appended would leave a stale entry; this puts the finished node in. (Nodes on any other list
 * are not interned until the list is finished.) */
void tail_refresh(TexState *s) {
    if (s->nest_len != 1) return;
    if (s->oscript.count) return;               /* a node in the script is not interned yet */
    NodeList *l = contrib_get(s);
    if (!l) return;
    NodeVec v = {0};
    nv_append_list(&v, l);
    v.items[v.count - 1]->hashed = false;
    contrib_set(s, &v);
    nv_free(&v);
}

Node *tail_node(TexState *s) {
    if (s->nest_len == 1) {
        if (s->oscript.count) return s->oscript.items[s->oscript.count - 1];
        NodeList *l = contrib_get(s);
        return l ? l->items[l->count - 1] : NULL;
    }
    NodeVec *v = &CURF(s)->list;
    return v->count ? v->items[v->count - 1] : NULL;
}

/* ---- node constructors ---- */

Node *new_glue_node(TexState *s, long spec, int subtype) {
    Node *n = node_new(&s->nodes, N_GLUE);
    n->b = (int32_t)spec;
    n->subtype = (uint8_t)subtype;
    return n;
}

static size_t leaf_slot(const SharedLeaf *k, size_t cap) {
    uint64_t h = (uint64_t)k->b * 0x9E3779B97F4A7C15ull;
    h ^= ((uint64_t)k->type << 8 | k->subtype) * 0xC2B2AE3D27D4EB4Full;
    h ^= (uint64_t)(uint32_t)k->width * 0x165667B19E3779F9ull;
    h ^= (uint64_t)(uint32_t)k->a;
    h ^= h >> 29;
    return (size_t)h & (cap - 1);
}

static bool leaf_same(const SharedLeaf *x, const SharedLeaf *y) {
    return x->type == y->type && x->subtype == y->subtype && x->width == y->width && x->a == y->a && x->b == y->b;
}

/* The shared node of a leaf (5.78): a glue node (spec b, subtype, a), a kern (width, subtype) or a penalty (a), one node held by
 * s->leaves and shared by every list that has such a leaf, as a character's node is (char_node). A long document has a glue node
 * for every space between words, a kern between many pairs of letters and a glue and a penalty between lines, and keeps them all for
 * replay: they were most of its nodes, and shared they are a few hundred. Only the places that append a leaf and never touch it
 * again take one: a node in a list is never changed in place where another holds it (it is copied first: writable() in
 * linebreak.c, pack.c, build.c), and node_memory_exhausted counts a shared leaf where it stands, as the node of its own it was. */
Node *shared_leaf(TexState *s, int type, int subtype, int32_t width, int32_t a, long b) {
    SharedLeaf key = {(uint8_t)type, (uint8_t)subtype, width, a, b, NULL};
    if (2 * (s->leaves_count + 1) > s->leaves_cap) {
        size_t cap = 64;
        if (s->leaves_cap > 0) {
            cap = 2 * s->leaves_cap;
        }
        SharedLeaf *fresh = xcalloc(cap, sizeof *fresh);
        for (size_t i = 0; i < s->leaves_cap; ++i) {
            const SharedLeaf *e = &s->leaves[i];
            if (e->node == NULL) {
                continue;
            }
            size_t j = leaf_slot(e, cap);
            while (fresh[j].node != NULL) {
                j = (j + 1) & (cap - 1);
            }
            fresh[j] = *e;
        }
        free(s->leaves);
        s->leaves = fresh;
        s->leaves_cap = cap;
    }
    size_t j = leaf_slot(&key, s->leaves_cap);
    while (s->leaves[j].node != NULL) {
        if (leaf_same(&s->leaves[j], &key)) {
            return node_retain(s->leaves[j].node);
        }
        j = (j + 1) & (s->leaves_cap - 1);
    }
    Node *n = node_new(&s->nodes, type);
    n->subtype = (uint8_t)subtype;
    n->width = width;
    n->a = a;
    n->b = (int32_t)b;
    n->shared = true;
    key.node = n;
    s->leaves[j] = key;
    s->leaves_count += 1;
    return node_retain(n);
}

Node *new_param_glue(TexState *s, int param) {
    return new_glue_node(s, (long)cell_get(s, CELL(REGION_GLUE, param)), param + 1);
}

Node *new_kern_node(TexState *s, long w, int subtype) {
    Node *n = node_new(&s->nodes, N_KERN);
    n->width = (int32_t)w;
    n->subtype = (uint8_t)subtype;
    return n;
}

Node *new_penalty_node(TexState *s, long p) {
    Node *n = node_new(&s->nodes, N_PENALTY);
    n->a = (int32_t)p;
    return n;
}

/* ---- box registers ---- */

Node *box_fetch(TexState *s, long n) {
    uint32_t index = (uint32_t)cell_get(s, CELL(REGION_BOX, n));
    return index ? s->toktab.boxes[index] : NULL;
}

void box_define(TexState *s, long n, Node *box, bool global) {
    uint32_t index = box ? box_intern(s, box) : 0;
    cell_assign_ex(s, CELL(REGION_BOX, n), index, global, index != 0);
    toktab_drop_unheld(s, index);
}

/* ---- \hbox, \vbox, \vtop, \box, \copy, \lastbox ---- */

void scan_spec(TexState *s, int group, long *spec_code, long *dimen) {
    if (scan_keyword(s, "to")) {
        *spec_code = EXACTLY;
        scan_normal_dimen(s);
        *dimen = s->cur_val;
    } else if (scan_keyword(s, "spread")) {
        *spec_code = ADDITIONAL;
        scan_normal_dimen(s);
        *dimen = s->cur_val;
    } else {
        *spec_code = ADDITIONAL;
        *dimen = 0;
    }
    new_save_level(s, group);
    scan_left_brace(s);
}

void you_cant(TexState *s) {
    print_err(s, "You can't use `");
    print_cmd_chr(s, s->cur_cmd, s->cur_chr);
    print_str(s, "' in ");
    print_mode(s, s->mode);
}

void report_illegal_case(TexState *s) {
    you_cant(s);
    error_end(s);
}

void insert_dollar_sign(TexState *s) {
    back_input(s);
    s->cur_tok = TOK_CHAR(CAT_MATH_SHIFT, '$');
    print_err(s, "Missing $ inserted");
    ins_error_end(s);
}

void begin_box(TexState *s, long ctx) {
    Node *box = NULL;
    switch (s->cur_chr) {
    case BC_BOX: {
        long n = scan_register_num(s);
        Node *p = box_fetch(s, n);
        if (p) {
            box = node_retain(p);
            cell_set_keep_level(s, CELL(REGION_BOX, n), 0);        /* the box becomes void, at the same level */
        }
        break;
    }
    case BC_COPY: {
        long n = scan_register_num(s);
        box = node_retain(box_fetch(s, n));
        break;
    }
    case BC_LASTBOX:
        if (abs(s->mode) == MMODE_ID) {
            you_cant(s);
            error_end(s);
        } else if (s->mode == VMODE_ID && s->nest_len == 1) {
            NodeList *l = contrib_get(s);
            if (s->oscript.count) {
                Node *tn = s->oscript.items[s->oscript.count - 1];
                if (tn->type == N_HLIST || tn->type == N_VLIST) {
                    box = s->oscript.items[--s->oscript.count];
                    if (box->shift != 0) {
                        Node *c = node_clone(box);
                        c->shift = 0;
                        node_release(box);
                        box = c;
                    }
                }
            } else if (!l) {
                you_cant(s);
                error_end(s);
            } else if (l->items[l->count - 1]->type == N_HLIST || l->items[l->count - 1]->type == N_VLIST) {
                /* a box on the contribution list (\unvbox puts them there; page_build has not been called since) */
                NodeVec v = {0};
                nv_append_list(&v, l);
                box = v.items[--v.count];
                contrib_set(s, &v);
                nv_free(&v);
                if (box->shift != 0) {
                    Node *c = node_clone(box);
                    c->shift = 0;
                    node_release(box);
                    box = c;
                }
            }
        } else {
            NodeVec *L = &CURF(s)->list;
            if (L->count) {
                Node *tx = L->items[L->count - 1];
                if (tx->type == N_HLIST || tx->type == N_VLIST) {
                    /* unless it is the last node of a discretionary's replacement text */
                    bool blocked = false;
                    long tail_i = (long)L->count - 1, p = -1, q = -1;
                    for (;;) {
                        p = q;
                        if (q >= 0 && L->items[q]->type == N_DISC) {
                            for (int m = 1; m <= L->items[q]->subtype; ++m) ++p;
                            if (p == tail_i) { blocked = true; break; }
                            if (p > tail_i) { blocked = true; break; }
                        }
                        q = p + 1;
                        if (q >= tail_i) break;
                    }
                    if (!blocked) {
                        --L->count;
                        box = tx;                                   /* the reference moves */
                        if (box->shift != 0) {
                            if (box->refs == 1) { box->shift = 0; box->hashed = false; }
                            else { Node *c = node_clone(box); c->shift = 0; node_release(box); box = c; }
                        }
                    }
                }
            }
        }
        break;
    case BC_VSPLIT: {
        long n = scan_register_num(s);
        if (!scan_keyword(s, "to")) {
            print_err(s, "Missing `to' inserted");
            error_end(s);
        }
        scan_normal_dimen(s);
        box = vsplit(s, n, s->cur_val);
        break;
    }
    default: {
        long k = s->cur_chr - BC_VTOP;
        int group;
        long spec_code, dimen;
        if (k == HMODE_ID) group = (ctx < BOX_FLAG && abs(s->mode) == VMODE_ID) ? ADJUSTED_HBOX_GROUP : HBOX_GROUP;
        else if (k == VMODE_ID) group = VBOX_GROUP;
        else { group = VTOP_GROUP; k = VMODE_ID; }
        scan_spec(s, group, &spec_code, &dimen);
        if (k == VMODE_ID) normal_paragraph(s);
        if (s->rec != NULL && rec_box_begin(s, group, spec_code, dimen)) {
            box_end(s, ctx, NULL);          /* the box of the last build, whose record applies here (rec_box.c, 5.41) */
            return;
        }
        push_nest(s, (int)-k);
        NestFrame *f = CURF(s);
        f->box_context = ctx; f->spec_code = spec_code; f->spec_dimen = dimen; f->group = group;
        if (k == VMODE_ID) {
            f->prev_depth = IGNORE_DEPTH;
            uint32_t l = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYVBOX));
            if (l) begin_token_list(s, toklist_retain(toktab_get(s, l)), TT_EVERY_VBOX);
        } else {
            f->space_factor = 1000;
            uint32_t l = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYHBOX));
            if (l) begin_token_list(s, toklist_retain(toktab_get(s, l)), TT_EVERY_HBOX);
        }
        return;
    }
    }
    s->cur_box = box;
    box_end(s, ctx, NULL);               /* in simple cases, we use the box immediately */
}

void scan_box(TexState *s, long ctx) {
    do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
    if (s->cur_cmd == CMD_MAKE_BOX) begin_box(s, ctx);
    else if (ctx >= LEADER_FLAG && (s->cur_cmd == CMD_HRULE || s->cur_cmd == CMD_VRULE)) {
        s->cur_box = scan_rule_spec(s);
        box_end(s, ctx, NULL);
    } else {
        print_err(s, "A <box> was supposed to be here");
        back_error_end(s);
    }
}

void append_to_vlist(TexState *s, Node *b) {
    long pd = get_prev_depth(s);
    if (pd > IGNORE_DEPTH) {
        GlueSpec bs = glue_get(s, (long)cell_get(s, CELL(REGION_GLUE, GLUE_BASELINESKIP)));
        int32_t d = sub32(sub32(bs.width, (int32_t)pd), b->height);
        Node *p = NULL;
        if (d < dimen_par(s, DIMEN_LINESKIPLIMIT)) {
            p = shared_leaf(s, N_GLUE, GLUE_LINESKIP + 1, 0, 0, (long)cell_get(s, CELL(REGION_GLUE, GLUE_LINESKIP)));
        } else {
            bs.width = d;
            long spec = glue_new(s, bs);
            int32_t a = 0;
            if (spec == 0) {
                a = 1;
            }
            p = shared_leaf(s, N_GLUE, GLUE_BASELINESKIP + 1, 0, a, spec);
        }
        tail_append(s, p);
    }
    tail_append(s, b);
    set_prev_depth(s, b->depth);
}

/* A box we may change: the node itself when only we hold it, else a copy. */
static Node *writable(Node *n) {
    if (n->refs == 1) { n->hashed = false; return n; }
    Node *c = node_clone(n);
    node_release(n);
    return c;
}

static Node *scan_glue_node(TexState *s);

void box_end(TexState *s, long ctx, AdjustLists *adjust) {
    Node *box = s->cur_box;
    s->cur_box = NULL;
    if (ctx < BOX_FLAG) {
        if (!box) return;
        if (box->shift != ctx) { box = writable(box); box->shift = (int32_t)ctx; }
        if (abs(s->mode) == VMODE_ID) {
            if (adjust) adjust_append(s, adjust, true);
            append_to_vlist(s, box);
            if (adjust) adjust_append(s, adjust, false);
            if (s->mode > 0) page_build(s);
        } else if (abs(s->mode) == HMODE_ID) {
            CURF(s)->space_factor = 1000;
            tail_append(s, box);
        } else {
            /* in math mode the box becomes the nucleus of an ord noad */
            Node *p = new_noad_node(&s->nodes, N_ORD);
            p->noad->nucleus.type = MF_SUB_BOX;
            p->noad->nucleus.box = box;
            tail_append(s, p);
        }
    } else if (ctx < SHIP_OUT_FLAG) {
        long n;
        bool global;
        if (ctx < GLOBAL_BOX_FLAG) { n = ctx - BOX_FLAG; global = false; }
        else { n = ctx - GLOBAL_BOX_FLAG; global = true; }
        box_define(s, n, box, global);
    } else if (box) {
        if (ctx > SHIP_OUT_FLAG) {
            do get_x_token(s); while (s->cur_cmd == CAT_SPACER || s->cur_cmd == CMD_RELAX);
            if ((s->cur_cmd == CMD_HSKIP && abs(s->mode) != VMODE_ID) || (s->cur_cmd == CMD_VSKIP && abs(s->mode) == VMODE_ID)) {
                Node *g = scan_glue_node(s);
                g->subtype = (uint8_t)(ctx - (LEADER_FLAG - SUB_A_LEADERS));
                g->leader = box;
                tail_append(s, g);
            } else {
                print_err(s, "Leaders not followed by proper glue");
                back_error_end(s);
                node_release(box);
            }
        } else ship_out(s, box);
    }
}

void package(TexState *s, int c) {
    NestFrame *f = CURF(s);
    long d = dimen_par(s, DIMEN_BOXMAXDEPTH);
    bool adjusted = f->group == ADJUSTED_HBOX_GROUP;
    long ctx = f->box_context, spec_code = f->spec_code, dimen = f->spec_dimen;
    unsave(s);
    f = CURF(s);
    AdjustLists adj = {{0}, {0}};
    Node *box;
    if (s->mode == -HMODE_ID) {
        NodeSync *tags = sync_tags_of_frame(f, adjusted);
        box = hpack(s, &f->list, dimen, (int)spec_code, adjusted ? &adj : NULL);
        box->sync = sync_tags_merged(s, tags, box_list_count(box));
        box->hashed = false;
    } else {
        box = vpackage(s, &f->list, dimen, (int)spec_code, d);
        if (c == BC_VTOP) {
            /* Readjust the height and depth of cur_box, for \vtop */
            long h = 0;
            if (box->list && box->list->items[0]->type <= N_RULE) h = box->list->items[0]->height;
            box->depth = (int32_t)(box->depth - h + box->height);
            box->height = (int32_t)h;
        }
    }
    pop_nest(s);
    s->cur_box = box;
    if (s->rec != NULL) {
        bool adjust_material = adj.post.count > 0 || adj.pre.count > 0;
        rec_box_end(s, adjust_material);
    }
    box_end(s, ctx, adjusted ? &adj : NULL);
    adjust_free(&adj);
}

/* ---- glue, kerns, penalties, rules ---- */

/* The glue node for the glue command being executed (TeX's append_glue, without the append). */
static Node *scan_glue_node(TexState *s) {
    int sc = (int)s->cur_chr;
    long spec;
    switch (sc) {
    case FIL_CODE: spec = glue_new(s, (GlueSpec){0, UNITY, 0, 1, 0, 0}); break;
    case FILL_CODE: spec = glue_new(s, (GlueSpec){0, UNITY, 0, 2, 0, 0}); break;
    case SS_CODE: spec = glue_new(s, (GlueSpec){0, UNITY, UNITY, 1, 1, 0}); break;
    case FIL_NEG_CODE: spec = glue_new(s, (GlueSpec){0, -UNITY, 0, 1, 0, 0}); break;
    case SKIP_CODE: scan_glue(s, GLUE_VAL); spec = s->cur_val; break;
    default: scan_glue(s, MU_VAL); spec = s->cur_val; break;
    }
    Node *g = new_glue_node(s, spec, sc > SKIP_CODE ? SUB_MU_GLUE : SUB_NORMAL);
    if (spec == 0 && sc >= SKIP_CODE && s->glue_fresh) g->a = 1;
    return g;
}

void append_glue(TexState *s) {
    tail_append(s, scan_glue_node(s));
}

void append_kern(TexState *s) {
    int sc = (int)s->cur_chr;
    scan_dimen(s, sc == SUB_MU_GLUE, false, false);
    tail_append(s, new_kern_node(s, s->cur_val, sc));
}

void append_penalty(TexState *s) {
    scan_int(s);
    tail_append(s, new_penalty_node(s, s->cur_val));
    if (s->mode == VMODE_ID) page_build(s);
}

#define DEFAULT_RULE 26214

Node *scan_rule_spec(TexState *s) {
    Node *q = node_new(&s->nodes, N_RULE);
    q->width = q->height = q->depth = (int32_t)NULL_FLAG;
    if (s->cur_cmd == CMD_VRULE) q->width = DEFAULT_RULE;
    else { q->height = DEFAULT_RULE; q->depth = 0; }
    for (;;) {
        if (scan_keyword(s, "width")) { scan_normal_dimen(s); q->width = (int32_t)s->cur_val; continue; }
        if (scan_keyword(s, "height")) { scan_normal_dimen(s); q->height = (int32_t)s->cur_val; continue; }
        if (scan_keyword(s, "depth")) { scan_normal_dimen(s); q->depth = (int32_t)s->cur_val; continue; }
        break;
    }
    return q;
}

/* ---- taking material back ---- */

void delete_last(TexState *s) {
    if (s->mode == VMODE_ID && s->nest_len == 1) {
        NodeList *l = contrib_get(s);
        if (s->oscript.count) {
            if (s->oscript.items[s->oscript.count - 1]->type == s->cur_chr) node_release(s->oscript.items[--s->oscript.count]);
            return;
        }
        if (!l) {
            if (s->cur_chr != N_GLUE || cell_get(s, CELL(REGION_PSEUDO, PS_LAST_GLUE)) != 0) {
                you_cant(s);
                error_end(s);
            }
            return;
        }
        if (l->items[l->count - 1]->type != s->cur_chr) return;
        NodeVec v = {0};
        nv_append_list(&v, l);
        node_release(v.items[--v.count]);
        contrib_set(s, &v);
        nv_free(&v);
        return;
    }
    NodeVec *L = &CURF(s)->list;
    if (L->count == 0) return;
    Node *tx = L->items[L->count - 1];
    if (tx->type == N_CHAR || tx->type != s->cur_chr) return;
    long tail_i = (long)L->count - 1, p = -1, q = -1;
    for (;;) {
        p = q;
        if (q >= 0 && L->items[q]->type == N_DISC) {
            for (int m = 1; m <= L->items[q]->subtype; ++m) ++p;
            if (p >= tail_i) return;
        }
        q = p + 1;
        if (q >= tail_i) break;
    }
    --L->count;
    node_release(tx);
}

/* (unpackage: the nodes of an unpacked line that are left out) */
static bool margin_kern_node(const Node *x) {
    return x->type == N_KERN && x->subtype == SUB_MARGIN;
}

void unpackage(TexState *s) {
    long c = s->cur_chr;
    if (c > BC_COPY) {
        /* e-TeX's \pagediscards and \splitdiscards: the items saved by \savingvdiscards go back on the list */
        uint32_t which = c == BC_LASTBOX ? PS_PAGE_DISC : PS_SPLIT_DISC;
        uint32_t index = (uint32_t)cell_get(s, CELL(REGION_PSEUDO, which));
        if (!index) return;
        Node *keep = node_retain(s->toktab.boxes[index]);
        cell_set(s, CELL(REGION_PSEUDO, which), 0, true);
        for (uint32_t i = 0; keep->list && i < keep->list->count; ++i) tail_append(s, node_retain(keep->list->items[i]));
        node_release(keep);
        return;
    }
    long n = scan_register_num(s);
    Node *p = box_fetch(s, n);
    if (!p) return;
    int am = abs(s->mode);
    if (am == MMODE_ID || (am == VMODE_ID && p->type != N_VLIST) || (am == HMODE_ID && p->type != N_HLIST)) {
        print_err(s, "Incompatible list can't be unboxed");
        error_end(s);
        return;
    }
    Node *keep = node_retain(p);
    if (c != BC_COPY) cell_set_keep_level(s, CELL(REGION_BOX, n), 0);
    if (keep->list) {
        /* pdfTeX drops the margin kerns of a line that is unpacked (they belong to the line it was) */
        bool margin = false;
        for (uint32_t i = 0; i < keep->list->count; ++i) {
            const Node *x = keep->list->items[i];
            if (x->type == N_KERN && x->subtype == SUB_MARGIN) {
                margin = true;
                break;
            }
        }
        size_t base = CURF(s)->list.count;
        if (s->nest_len == 1 || margin) {
            for (uint32_t i = 0; i < keep->list->count; ++i) {
                Node *x = keep->list->items[i];
                if (x->type == N_KERN && x->subtype == SUB_MARGIN) {
                    continue;
                }
                tail_append(s, node_retain(x));
            }
            sync_unpacked(s, keep, base, margin_kern_node);
        } else {
            nv_append_list(&CURF(s)->list, keep->list);
            sync_unpacked(s, keep, base, NULL);
        }
    }
    node_release(keep);
}

void make_mark(TexState *s) {
    long c = 0;
    if (s->cur_chr != 0) c = scan_register_num(s);
    TokList *l = scan_toks(s, false, true);
    Node *n = node_new(&s->nodes, N_MARK);
    n->a = (int32_t)c;
    n->toks = l;
    tail_append(s, n);
}

/* ---- \insert and \vadjust ---- */

void begin_insert_or_adjust(TexState *s) {
    long number;
    bool is_adjust = s->cur_cmd == CMD_VADJUST, pre = false;
    if (is_adjust) number = 255;
    else {
        number = scan_eight_bit_int(s);
        if (number == 255) {
            print_err(s, "You can't ");
            print_esc_lit(s, "insert");
            print_int(s, 255);
            error_end(s);
            number = 0;
        }
    }
    if (is_adjust) {
        /* pdfTeX looks for the keyword "pre" after the insertion number has been put on the save stack but before
         * the stack pointer is moved past it, so a save-stack entry pushed while the keyword is being scanned (a
         * \csname that defines a new name does) overwrites the number: it reads back as 0, and the \vadjust becomes
         * an \insert0. Reproduced. */
        size_t before = s->save_length;
        pre = scan_keyword(s, "pre");
        if (s->save_length != before) number = 0;
    }
    new_save_level(s, INSERT_GROUP);
    scan_left_brace(s);
    normal_paragraph(s);
    push_nest(s, -VMODE_ID);
    NestFrame *f = CURF(s);
    f->prev_depth = IGNORE_DEPTH;
    f->saved_num = number;
    f->saved_pre = pre;
    f->group = INSERT_GROUP;
}

static void finish_insert_group(TexState *s) {
    end_graf(s);
    long q = (long)cell_get(s, CELL(REGION_GLUE, GLUE_SPLITTOPSKIP));
    long d = dimen_par(s, DIMEN_SPLITMAXDEPTH), f = int_par(s, INT_FLOATINGPENALTY);
    long number = CURF(s)->saved_num, pre = CURF(s)->saved_pre;
    unsave(s);
    Node *p = vpackage(s, &CURF(s)->list, 0, ADDITIONAL, MAX_DIMEN);
    pop_nest(s);
    Node *n;
    if (number < 255) {
        n = node_new(&s->nodes, N_INS);
        n->subtype = (uint8_t)number;
        n->height = add32(p->height, p->depth);
        n->list = nodelist_retain(p->list);
        n->b = (int32_t)q;
        n->depth = (int32_t)d;
        n->a = (int32_t)f;
    } else {
        n = node_new(&s->nodes, N_ADJUST);
        n->subtype = (uint8_t)pre;
        n->list = nodelist_retain(p->list);
    }
    node_release(p);
    tail_append(s, n);
    if (s->nest_len == 1) page_build(s);
}

/* ---- the right brace of the groups that have a list ---- */

void handle_box_group_end(TexState *s) {
    switch (s->cur_group) {
    case HBOX_GROUP: case ADJUSTED_HBOX_GROUP: package(s, 0); break;
    case VBOX_GROUP: end_graf(s); package(s, 0); break;
    case VTOP_GROUP: end_graf(s); package(s, BC_VTOP); break;
    case INSERT_GROUP: finish_insert_group(s); break;
    case DISC_GROUP: build_discretionary(s); break;
    default: tex_fatal(s, "This can't happen (rightbrace)");
    }
}

void end_graf(TexState *s) {
    if (s->mode == HMODE_ID) {
        bool null_par = CURF(s)->list.count == 0;
        if (null_par) pop_nest(s);              /* null paragraphs are ignored */
        else line_break(s, false);
        normal_paragraph(s);
        s->error_count = 0;
        s->unit_resets_errors = true;
        if (s->rec != NULL && s->nest_len == 1 && s->loop_par_tokens && !null_par) {
            s->loop_pars += 1;                  /* (main_control may take a loop checkpoint: roadmap 5.93) */
        }
        s->loop_par_tokens = false;
    }
}

void new_graf(TexState *s, bool indented) {
    /* (5.93) a paragraph of the outer vertical list begun by tokens of a macro, not by the text of a file: the kind a loop typesets
     * (the token that begins it was put back first: the level below says where it came from) */
    s->loop_par_tokens = false;
    if (s->rec != NULL && s->nest_len == 1) {
        size_t i = s->input_length;
        while (i > 0 && s->input[i - 1].kind != LV_FILE && s->input[i - 1].token_type == TT_BACKED_UP) {
            i -= 1;
        }
        if (i > 0 && s->input[i - 1].kind != LV_FILE) {
            s->loop_par_tokens = true;
        }
    }
    set_prev_graf(s, 0);
    if (s->mode == VMODE_ID || (s->nest_len > 1 && CURF(s)->list.count > 0)) tail_append(s, new_param_glue(s, GLUE_PARSKIP));
    push_nest(s, HMODE_ID);
    NestFrame *f = CURF(s);
    f->space_factor = 1000;
    f->clang = f->lang0 = cur_lang_value(s);
    f->l_hyf = norm_min(int_par(s, INT_LEFTHYPHENMIN));
    f->r_hyf = norm_min(int_par(s, INT_RIGHTHYPHENMIN));
    if (indented) {
        Node *p = node_new(&s->nodes, N_HLIST);
        p->width = (int32_t)dimen_par(s, DIMEN_PARINDENT);
        nv_push(&f->list, p);
    }
    uint32_t l = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYPAR));
    if (l) begin_token_list(s, toklist_retain(toktab_get(s, l)), TT_EVERY_PAR);
    if (s->nest_len == 2) page_build(s);                        /* put \parskip glue on the current page */
}

void indent_in_hmode(TexState *s) {
    if (s->cur_chr > 0) {
        Node *p = node_new(&s->nodes, N_HLIST);
        p->width = (int32_t)dimen_par(s, DIMEN_PARINDENT);
        if (abs(s->mode) == HMODE_ID) CURF(s)->space_factor = 1000;
        else {
            Node *q = new_noad_node(&s->nodes, N_ORD);
            q->noad->nucleus.type = MF_SUB_BOX;
            q->noad->nucleus.box = p;
            p = q;
        }
        tail_append(s, p);
    }
}

void back_to_paragraph(TexState *s) {
    back_input(s);
    new_graf(s, true);
}

void head_for_vmode(TexState *s) {
    if (s->mode < 0) {
        if (s->cur_cmd != CMD_HRULE) off_save(s);
        else {
            print_err(s, "You can't use `");
            print_esc_lit(s, "hrule");
            print_str(s, "' here except with leaders");
            error_end(s);
        }
    } else {
        back_input(s);
        s->cur_tok = TOK_CS(s->par_id);
        back_input(s);
        s->input[s->input_length - 1].token_type = TT_INSERTED;
    }
}

/* ---- \showlists ---- */

void show_activities(TexState *s) {
    print_nl(s, "");
    print_ln(s);
    for (size_t p = s->nest_len; p-- > 0;) {
        NestFrame *f = &s->nest[p];
        int m = f->mode;
        print_nl(s, "### ");
        print_mode(s, m);
        print_str(s, " entered at line ");
        s->unit_uses_line = true;
        print_int(s, labs(f->mode_line));
        if (m == HMODE_ID && !(f->lang0 == 0 && f->l_hyf == 2 && f->r_hyf == 3)) {
            print_str(s, " (language");
            print_int(s, f->lang0);
            print_str(s, ":hyphenmin");
            print_int(s, f->l_hyf);
            print_char(s, ',');
            print_int(s, f->r_hyf);
            print_char(s, ')');
        }
        if (f->mode_line < 0) {
            print_str(s, " (\\output routine)");
        }
        if (p == 0) {
            show_page_status(s);
            if (contrib_get(s) || s->oscript.count) print_nl(s, "### recent contributions:");
            const NodeList *c = contrib_get(s);
            NodeList *all = NULL;
            if (s->oscript.count) {
                NodeVec v = {0};
                nv_append_list(&v, c);
                for (size_t q = 0; q < s->oscript.count; ++q) nv_push(&v, node_retain(s->oscript.items[q]));
                all = nv_freeze(&v);
                nv_free(&v);
                c = all;
            }
            show_box_list(s, c, (long)cell_get(s, CELL(REGION_INT, INT_SHOWBOXDEPTH)),
                          (long)cell_get(s, CELL(REGION_INT, INT_SHOWBOXBREADTH)));
            if (all) nodelist_release(all);
        } else show_frame_list(s, f);
        switch (abs(m)) {
        case VMODE_ID: {
            print_nl(s, "prevdepth ");
            long pd = p == 0 ? (long)cell_get(s, CELL(REGION_PSEUDO, PS_PREVDEPTH)) : f->prev_depth;
            if (pd <= IGNORE_DEPTH) print_str(s, "ignored");
            else print_scaled(s, pd);
            long pg = p == 0 ? (long)cell_get(s, CELL(REGION_PSEUDO, PS_PREVGRAF)) : f->pg;
            if (pg != 0) {
                print_str(s, ", prevgraf ");
                print_int(s, pg);
                print_str(s, " line");
                if (pg != 1) print_char(s, 's');
            }
            break;
        }
        case HMODE_ID:
            print_nl(s, "spacefactor ");
            print_int(s, f->space_factor);
            if (m > 0 && f->clang > 0) {
                print_str(s, ", current language ");
                print_int(s, f->clang);
            }
            break;
        case MMODE_ID:
            if (f->incompleat) {
                print_str(s, "this will begin denominator of:");
                show_box_node(s, f->incompleat);
            }
            break;
        default: break;
        }
    }
}

/* \wd, \ht, \dp as assignments: the box in the register is replaced by a copy with the new
 * dimension (boxes are shared, so none is changed in place), at the same group level. */
void alter_box_dimen(TexState *s) {
    int c = (int)s->cur_chr;
    long n = scan_register_num(s);
    Node *b = node_retain(box_fetch(s, n));
    scan_optional_equals(s);
    scan_normal_dimen(s);
    if (b) {
        Node *copy = node_clone(b);
        if (c == 0) copy->width = (int32_t)s->cur_val;
        else if (c == 1) copy->height = (int32_t)s->cur_val;
        else copy->depth = (int32_t)s->cur_val;
        uint32_t index = box_intern(s, copy);
        cell_set_keep_level(s, CELL(REGION_BOX, n), index);
        toktab_drop_unheld(s, index);
        node_release(b);
    }
}
