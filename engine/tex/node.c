/* Nodes, node lists and node vectors: allocation, reference counts, structural hashing and equality. */
#include "node.h"

#include <stdlib.h>
#include <string.h>

#include "xalloc.h"

void node_note_unwind(NodeRegistry *reg) { reg->unwound = true; }
bool node_unwound(const NodeRegistry *reg) { return reg->unwound; }

static void partial_add(NodeRegistry *reg, NodeSlab *s) {
    s->partial_prev = NULL;
    s->partial_next = reg->partial;
    if (reg->partial) {
        reg->partial->partial_prev = s;
    }
    reg->partial = s;
}

static void partial_drop(NodeRegistry *reg, NodeSlab *s) {
    if (s->partial_prev) {
        s->partial_prev->partial_next = s->partial_next;
    } else {
        reg->partial = s->partial_next;
    }
    if (s->partial_next) {
        s->partial_next->partial_prev = s->partial_prev;
    }
}

static void node_unlink(Node *n) {
    NodeRegistry *reg = n->reg;
    NodeSlab *s = (NodeSlab *)((char *)(n - n->slot) - offsetof(NodeSlab, slots));
    if (s->used == UINT64_MAX) {
        partial_add(reg, s);
    }
    s->used &= ~(UINT64_C(1) << n->slot);
    --reg->live_nodes;
    if (!s->used) {
        partial_drop(reg, s);
        if (s->prev) {
            s->prev->next = s->next;
        } else {
            reg->slabs = s->next;
        }
        if (s->next) {
            s->next->prev = s->prev;
        }
        free(s);
    }
}

static void list_link(NodeRegistry *reg, NodeList *l) {
    l->reg = reg;
    l->prev = NULL;
    l->next = reg->all_lists;
    if (reg->all_lists) reg->all_lists->prev = l;
    reg->all_lists = l;
}

static void list_unlink(NodeList *l) {
    if (l->prev) l->prev->next = l->next; else l->reg->all_lists = l->next;
    if (l->next) l->next->prev = l->prev;
}

long node_sweep(NodeRegistry *reg) {
    long count = reg->live_nodes;
    while (reg->slabs) {
        NodeSlab *s = reg->slabs;
        reg->slabs = s->next;
        for (uint64_t bits = s->used; bits; bits &= bits - 1) {
            Node *n = &s->slots[__builtin_ctzll(bits)];
            if (n->toks) {
                toklist_release(n->toks);
            }
            free(n->text);
            free(n->sync);
            if (n->noad) {
                free(n->noad->hl.items);
                free(n->noad);
            }
        }
        free(s);
    }
    reg->partial = NULL;
    while (reg->all_lists) {
        NodeList *l = reg->all_lists;
        reg->all_lists = l->next;
        free(l);
    }
    reg->live_nodes = 0;
    reg->unwound = false;
    return count;
}


Node *node_new(NodeRegistry *reg, int type) {
    NodeSlab *s = reg->partial;
    if (!s) {
        s = xmalloc(sizeof *s);
        s->prev = NULL;
        s->next = reg->slabs;
        if (s->next) {
            s->next->prev = s;
        }
        reg->slabs = s;
        partial_add(reg, s);
        s->used = 0;
    }
    unsigned slot = (unsigned)__builtin_ctzll(~s->used);
    s->used |= UINT64_C(1) << slot;
    if (s->used == UINT64_MAX) {
        partial_drop(reg, s);
    }
    Node *n = &s->slots[slot];
    memset(n, 0, sizeof *n);
    n->slot = (uint16_t)slot;
    n->reg = reg;
    n->refs = 1;
    n->type = (uint8_t)type;
    ++reg->live_nodes;
    return n;
}

Node *node_retain(Node *n) {
    if (n) ++n->refs;
    return n;
}

NodeList *nodelist_retain(NodeList *l) {
    if (l) ++l->refs;
    return l;
}

void nodelist_release(NodeList *l) {
    if (!l || --l->refs != 0) return;
    uint32_t start = 0;
    if (l->prefix) {
        start = l->prefix->count;
    }
    for (uint32_t i = start; i < l->count; ++i) {
        node_release(l->items[i]);
    }
    nodelist_release(l->prefix);
    list_unlink(l);
    free(l);
}

/* ---- noads (math, M6) ---- */

void noad_field_free(NoadField *f) {
    nodelist_release(f->list);
    node_release(f->box);
    f->list = NULL;
    f->box = NULL;
}

static void noad_free(Noad *d) {
    noad_field_free(&d->nucleus); noad_field_free(&d->supscr); noad_field_free(&d->subscr); noad_field_free(&d->accent);
    for (int i = 0; i < 4; ++i) nodelist_release(d->choice[i]);
    nv_free(&d->hl);
    free(d);
}

Node *new_noad_node(NodeRegistry *reg, int type) {
    Node *n = node_new(reg, type);
    n->noad = xcalloc(1, sizeof *n->noad);
    n->noad->col = SYNC_COL_NONE;
    return n;
}

static void field_copy(NoadField *f) {
    nodelist_retain(f->list);
    node_retain(f->box);
}

void node_release(Node *n) {
    if (!n || --n->refs != 0) return;
    nodelist_release(n->list);
    nodelist_release(n->list2);
    node_release(n->leader);
    if (n->toks) toklist_release(n->toks);
    free(n->text);
    free(n->sync);
    if (n->noad) noad_free(n->noad);
    node_unlink(n);
}

NodeSync *node_sync_new(const uint32_t *pairs, uint32_t n, const uint32_t *cols, uint32_t ncol) {
    if (n == 0) {
        return NULL;
    }
    NodeSync *t = xmalloc(sizeof *t + (2 * (size_t)n + 2 * (size_t)ncol) * sizeof t->at[0]);
    t->n = n;
    t->ncol = ncol;
    memcpy(t->at, pairs, 2 * (size_t)n * sizeof t->at[0]);
    if (ncol > 0) {
        memcpy(t->at + 2 * (size_t)n, cols, 2 * (size_t)ncol * sizeof t->at[0]);
    }
    return t;
}

Node *node_clone(const Node *n) {
    Node *c = node_new(n->reg, n->type);
    uint16_t slot = c->slot;
    *c = *n;
    c->slot = slot;
    c->refs = 1;
    c->hashed = false;
    c->shared = false;
    nodelist_retain(c->list);
    nodelist_retain(c->list2);
    node_retain(c->leader);
    if (c->toks) toklist_retain(c->toks);
    if (n->text) {
        c->text = xstrdup(n->text);
    }
    if (n->sync) {
        c->sync = node_sync_new(n->sync->at, n->sync->n, n->sync->at + 2 * (size_t)n->sync->n, n->sync->ncol);
    }
    if (n->noad) {
        c->noad = xmalloc(sizeof *c->noad);
        *c->noad = *n->noad;
        field_copy(&c->noad->nucleus); field_copy(&c->noad->supscr); field_copy(&c->noad->subscr); field_copy(&c->noad->accent);
        for (int i = 0; i < 4; ++i) nodelist_retain(c->noad->choice[i]);
        memset(&c->noad->hl, 0, sizeof c->noad->hl);
        for (size_t i = 0; i < n->noad->hl.count; ++i) nv_push(&c->noad->hl, node_retain(n->noad->hl.items[i]));
    }
    return c;
}

static uint32_t mix(uint32_t h, uint32_t v) {
    h ^= v + 0x9e3779b9u + (h << 6) + (h >> 2);
    return h * 16777619u;
}

static uint32_t list_hash(const NodeList *l) { return l ? l->hash : 0x1234567u; }

uint32_t node_hash(Node *n) {
    if (n->hashed) return n->hash;
    uint32_t h = 2166136261u;
    h = mix(h, n->type); h = mix(h, n->subtype); h = mix(h, n->glue_sign); h = mix(h, n->glue_order);
    h = mix(h, n->font); h = mix(h, n->chr);
    h = mix(h, (uint32_t)n->width); h = mix(h, (uint32_t)n->height); h = mix(h, (uint32_t)n->depth);
    h = mix(h, (uint32_t)n->shift); h = mix(h, (uint32_t)n->a); h = mix(h, (uint32_t)n->b);
    uint64_t bits;
    memcpy(&bits, &n->glue_set, sizeof bits);
    h = mix(h, (uint32_t)bits); h = mix(h, (uint32_t)(bits >> 32));
    h = mix(h, list_hash(n->list)); h = mix(h, list_hash(n->list2));
    if (n->leader) h = mix(h, node_hash(n->leader));
    if (n->toks) h = mix(h, toklist_hash(n->toks));
    if (n->text) for (const char *p = n->text; *p; ++p) h = mix(h, (uint8_t)*p);
    if (n->sync) {
        h = mix(h, n->sync->ncol);
        size_t words = node_sync_words(n->sync);
        for (size_t i = 0; i < words; ++i) {
            h = mix(h, n->sync->at[i]);
        }
    }
    n->hash = h;
    n->hashed = true;
    return h;
}

bool nodelist_equal(const NodeList *a, const NodeList *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->count != b->count || a->hash != b->hash) return false;
    for (uint32_t i = 0; i < a->count; ++i)
        if (!node_equal(a->items[i], b->items[i])) return false;
    return true;
}

bool node_equal(const Node *a, const Node *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->type != b->type || a->subtype != b->subtype || a->glue_sign != b->glue_sign || a->glue_order != b->glue_order ||
        a->font != b->font || a->chr != b->chr || a->width != b->width || a->height != b->height ||
        a->depth != b->depth || a->shift != b->shift || a->a != b->a || a->b != b->b)
        return false;
    if (memcmp(&a->glue_set, &b->glue_set, sizeof a->glue_set) != 0) return false;
    if (!nodelist_equal(a->list, b->list) || !nodelist_equal(a->list2, b->list2)) return false;
    if (!node_equal(a->leader, b->leader)) return false;
    if ((a->toks != NULL) != (b->toks != NULL)) return false;
    if (a->toks && !toklist_equal(a->toks, b->toks)) return false;
    if ((a->text != NULL) != (b->text != NULL)) return false;
    if (a->text && strcmp(a->text, b->text) != 0) return false;
    if ((a->sync != NULL) != (b->sync != NULL)) {
        return false;
    }
    if (a->sync != NULL) {
        if (a->sync->n != b->sync->n || a->sync->ncol != b->sync->ncol) {
            return false;
        }
        if (memcmp(a->sync->at, b->sync->at, node_sync_words(a->sync) * sizeof a->sync->at[0]) != 0) {
            return false;
        }
    }
    return true;
}

/* ---- vectors ---- */

void nv_push(NodeVec *v, Node *n) {
    v->items = xgrow(v->items, &v->cap, v->count + 1, sizeof *v->items, 16);
    v->items[v->count++] = n;
}

void nv_clear(NodeVec *v) {
    for (size_t i = 0; i < v->count; ++i) node_release(v->items[i]);
    v->count = 0;
}

void nv_free(NodeVec *v) {
    nv_clear(v);
    free(v->items);
    v->items = NULL;
    v->cap = 0;
}

NodeList *nodelist_from_nodes(Node **items, size_t count) {
    if (count == 0) return NULL;
    return nodelist_extend(NULL, items, count, 0);
}

NodeList *nodelist_extend(NodeList *prefix, Node **suffix, size_t n, uint32_t room) {
    size_t slots = 0;
    if (!prefix) {
        slots = n + room;
    }
    NodeList *l = xmalloc(sizeof *l + slots * sizeof *l->items);
    l->refs = 1;
    l->prefix = nodelist_retain(prefix);
    l->page_block = !prefix && room > 0;
    size_t start = 0;
    uint32_t h = 0x9747b28cu;
    if (prefix) {
        start = prefix->count;
        h = prefix->hash;
        l->items = prefix->items;
        l->room = prefix->room - (uint32_t)n;
        prefix->room = 0;  /* a second branch must start its own block */
    } else {
        l->items = l->storage;
        l->room = room;
    }
    l->count = (uint32_t)(start + n);
    memcpy(l->items + start, suffix, n * sizeof *suffix);
    for (size_t i = 0; i < n; ++i) {
        h = mix(h, node_hash(suffix[i]));
    }
    l->hash = h;
    list_link(suffix[0]->reg, l);
    return l;
}

NodeList *nv_freeze_range(NodeVec *v, size_t from) {
    if (from >= v->count) return NULL;
    NodeList *l = nodelist_from_nodes(v->items + from, v->count - from);
    v->count = from;
    return l;
}

NodeList *nv_freeze(NodeVec *v) { return nv_freeze_range(v, 0); }

void nv_append_list(NodeVec *v, const NodeList *l) {
    if (!l) return;
    for (uint32_t i = 0; i < l->count; ++i) nv_push(v, node_retain(l->items[i]));
}
