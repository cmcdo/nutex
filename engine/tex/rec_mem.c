/* The memory census (docs/tex-core-roadmap.md 5.78): what the recorder, the node lists and the cells of a session hold, by structure,
 * after a build. NUTEX_MEMSTATS=1 with --stats prints it to stderr as one line "memory {json}" after each build's statistics. It
 * walks the structures and changes nothing; with the variable unset it costs nothing. The bytes are what the structures ask of
 * malloc (counts times element sizes, the capacities of growing arrays where they are known), without malloc's own overhead; the
 * allocation profiler (tools/memprof.c) measures that, and what this census cannot reach (the PDF writer's caches). */
#include "record_int.h"

#include <stdlib.h>
#include <string.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

/* A set of pointers seen (open addressing, power-of-two capacity, grown at half full). */
typedef struct { const void **k; size_t cap, count; } PtrSet;


/* Adds p; whether it was not there before. */
static bool ptrset_add(PtrSet *set, const void *p) {
    if (2 * (set->count + 1) > set->cap) {
        size_t cap = 1024;
        if (set->cap > 0) {
            cap = set->cap * 2;
        }
        const void **k = xcalloc(cap, sizeof *k);
        for (size_t i = 0; i < set->cap; ++i) {
            if (set->k[i] == NULL) {
                continue;
            }
            size_t j = (size_t)ptr_mix(set->k[i]) & (cap - 1);
            while (k[j] != NULL) {
                j = (j + 1) & (cap - 1);
            }
            k[j] = set->k[i];
        }
        free(set->k);
        set->k = k;
        set->cap = cap;
    }
    size_t j = (size_t)ptr_mix(p) & (set->cap - 1);
    while (set->k[j] != NULL) {
        if (set->k[j] == p) {
            return false;
        }
        j = (j + 1) & (set->cap - 1);
    }
    set->k[j] = p;
    set->count += 1;
    return true;
}

/* Arrays seen by content (open addressing on a hash of the bytes; equal content is compared in full): how many bytes of the arrays
 * added were the same as an array added before. */
typedef struct { const uint8_t *bytes; size_t n; uint64_t hash; } ContentKey;
typedef struct { ContentKey *k; size_t cap, count; size_t dup_bytes, dup_arrays; } ContentSet;

static void content_add(ContentSet *set, const void *p, size_t n) {
    if (n == 0) {
        return;
    }
    if (2 * (set->count + 1) > set->cap) {
        size_t cap = 1024;
        if (set->cap > 0) {
            cap = set->cap * 2;
        }
        ContentKey *k = xcalloc(cap, sizeof *k);
        for (size_t i = 0; i < set->cap; ++i) {
            if (set->k[i].bytes == NULL) {
                continue;
            }
            size_t j = (size_t)set->k[i].hash & (cap - 1);
            while (k[j].bytes != NULL) {
                j = (j + 1) & (cap - 1);
            }
            k[j] = set->k[i];
        }
        free(set->k);
        set->k = k;
        set->cap = cap;
    }
    uint64_t h = fnv1a64(FNV1A64_START, p, n);
    size_t j = (size_t)h & (set->cap - 1);
    while (set->k[j].bytes != NULL) {
        if (set->k[j].hash == h && set->k[j].n == n && memcmp(set->k[j].bytes, p, n) == 0) {
            set->dup_bytes += n;
            set->dup_arrays += 1;
            return;
        }
        j = (j + 1) & (set->cap - 1);
    }
    set->k[j].bytes = p;
    set->k[j].n = n;
    set->k[j].hash = h;
    set->count += 1;
}

static size_t varint_len(uint64_t v) {
    size_t n = 1;
    while (v >= 128) {
        v >>= 7;
        n += 1;
    }
    return n;
}

/* The totals, by structure. */
typedef struct {
    size_t units, unit_bytes, piece_bytes, ov_bytes, nv_bytes, sl_bytes;
    size_t bodies, bodies_g, body_struct;
    size_t body_arrays;                  /* arrays a body owns that are not empty: each is one allocation */
    size_t reads, reads_bytes, reads_g_bytes, reads_varint_bytes, reads_arrays, reads_array_bytes;
    size_t writes, writes_bytes, writes_g_bytes;
    size_t save_entries_bytes, tr_bytes, vops_bytes, vop_payload_bytes, script_bytes, cslot_bytes;
    size_t made_bytes, cmps_bytes, projs_bytes, ptok_bytes, dreport_bytes, cfilter_bytes;
    size_t l1_spans, l1_bytes;           /* level-1 spans of the kept timeline */
    size_t l2_spans, l2_units, l2_bytes;  /* level-2 spans standing as units of the kept timeline, and the units they stand for */
    size_t boxsets, box_memos, box_bytes;
    size_t frames, frame_bytes;
    size_t nodes, node_bytes, nodes_by_type[16];
    size_t lists, list_bytes, list_items;
    size_t region_cells, region_bytes;
    size_t toktab_entries, toktab_bytes, toklist_bytes;
    ContentSet reads_seen, writes_seen, send_seen;
    PtrSet bodies_seen, sets_seen, frames_seen, reads_ptrs;
} Census;

static void census_body(Census *c, const Body *b) {
    if (!ptrset_add(&c->bodies_seen, b)) {
        return;
    }
    c->bodies += 1;
    bool g = (b->flags & F_PAGE) != 0;
    if (g) {
        c->bodies_g += 1;
    }
    c->body_struct += sizeof *b;
    const void *arrays[] = {b->reads, b->writes, b->sstart, b->send, b->tr, b->vops, b->script, b->sline, b->cslot, b->made,
                            b->cmps, b->projs, b->ptok, b->dreport, b->cfilter};
    for (size_t i = 0; i < sizeof arrays / sizeof arrays[0]; ++i) {
        if (arrays[i] != NULL && arrays[i] != (const void *)rec_no_elements) {
            c->body_arrays += 1;
        }
    }
    c->reads += b->nreads;
    c->reads_bytes += (size_t)b->nreads * sizeof *b->reads;
    if (g) {
        c->reads_g_bytes += (size_t)b->nreads * sizeof *b->reads;
    }
    uint64_t prev = 0;
    for (uint32_t i = 0; i < b->nreads; ++i) {
        c->reads_varint_bytes += varint_len(b->reads[i] - prev);
        prev = b->reads[i];
    }
    /* the arrays themselves: bodies with the same reads share one (rec_reads_pool); repeats by content counted among distinct arrays */
    if (b->reads != NULL && ptrset_add(&c->reads_ptrs, b->reads)) {
        c->reads_arrays += 1;
        c->reads_array_bytes += sizeof(ReadArr) + ((size_t)b->nreads + 1) * sizeof *b->reads;
        content_add(&c->reads_seen, b->reads, (size_t)b->nreads * sizeof *b->reads);
    }
    c->writes += b->nwrites;
    c->writes_bytes += (size_t)b->nwrites * sizeof *b->writes;
    if (g) {
        c->writes_g_bytes += (size_t)b->nwrites * sizeof *b->writes;
    }
    content_add(&c->writes_seen, b->writes, (size_t)b->nwrites * sizeof *b->writes);
    c->save_entries_bytes += ((size_t)b->nstart + b->nend) * sizeof(SaveEntry);
    content_add(&c->send_seen, b->send, (size_t)b->nend * sizeof(SaveEntry));
    c->tr_bytes += b->ntr;
    c->vops_bytes += (size_t)b->nvops * sizeof *b->vops;
    for (uint32_t i = 0; i < b->nvops; ++i) {
        c->vop_payload_bytes += b->vops[i].n;
        if (b->vops[i].name != NULL) {
            c->vop_payload_bytes += strlen(b->vops[i].name) + 1;
        }
    }
    c->script_bytes += (size_t)b->nscript * (sizeof *b->script + sizeof *b->sline);
    if (b->cslot != NULL) {
        c->cslot_bytes += (size_t)b->nscript * sizeof *b->cslot;
    }
    c->made_bytes += (size_t)b->nmade * sizeof *b->made;
    c->cmps_bytes += (size_t)b->ncmp * sizeof *b->cmps;
    c->projs_bytes += (size_t)b->nproj * sizeof *b->projs;
    c->ptok_bytes += (size_t)b->nptok * sizeof *b->ptok;
    c->dreport_bytes += b->ndreport;
    if (b->cfilter != NULL) {
        c->cfilter_bytes += sizeof *b->cfilter + (size_t)b->cfilter->nwords * sizeof *b->cfilter->words;
    }
}

static void census_frame(Census *c, const Frame *f) {
    if (f == NULL || !ptrset_add(&c->frames_seen, f)) {
        return;
    }
    c->frames += 1;
    c->frame_bytes += sizeof *f + (size_t)f->nplaces * sizeof *f->places;
    if (f->depth > 1) {
        c->frame_bytes += (f->depth - 1) * sizeof *f->lv;
    }
}

static void census_units(Census *c, const Unit *units, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        c->units += 1;
        c->piece_bytes += (size_t)u->pcap * sizeof *u->pc;
        for (uint32_t p = 0; p < u->np; ++p) {
            const Piece *pc = &u->pc[p];
            c->ov_bytes += (size_t)pc->nov * sizeof *pc->ov;
            c->nv_bytes += (size_t)pc->nnv * sizeof *pc->ov;
            if (pc->sl != NULL) {
                c->sl_bytes += (size_t)pc->body->nstart * sizeof *pc->sl;
            }
            census_body(c, pc->body);
        }
        census_frame(c, u->frame);
        if (u->boxes != NULL && ptrset_add(&c->sets_seen, u->boxes)) {
            c->boxsets += 1;
            c->box_memos += u->boxes->n;
            c->box_bytes += sizeof *u->boxes + (size_t)u->boxes->cap * sizeof *u->boxes->m;
            for (uint32_t m = 0; m < u->boxes->n; ++m) {
                const BoxMemo *bm = &u->boxes->m[m];
                c->box_bytes += ((size_t)bm->npieces + 1) * sizeof *bm->raw_start;
                if (bm->npieces > 0) {
                    c->box_bytes += (size_t)bm->raw_start[bm->npieces] * sizeof *bm->raw;
                }
                c->box_bytes += (bm->above + bm->nleft) * sizeof(BoxLevel);
                c->box_bytes += bm->bf.nrest + (bm->bf.end_position - bm->bf.position);
            }
        }
    }
}

static void census_span(Census *c, const Span *sp) {
    if (sp == NULL || !ptrset_add(&c->sets_seen, sp)) {
        return;
    }
    c->l1_spans += 1;
    c->l1_bytes += span_bytes(sp);
}

static void census_state(Census *c, const TexState *s) {
    for (const NodeSlab *slab = s->nodes.slabs; slab; slab = slab->next) {
        c->node_bytes += sizeof *slab;
        for (uint64_t bits = slab->used; bits; bits &= bits - 1) {
            const Node *n = &slab->slots[__builtin_ctzll(bits)];
            ++c->nodes;
            size_t type = n->type;
            if (type == N_CHAR) {
                type = 15;
            }
            if (type > 15) {
                type = 14;
            }
            ++c->nodes_by_type[type];
            if (n->noad) {
                c->node_bytes += sizeof *n->noad;
            }
        }
    }
    for (const NodeList *l = s->nodes.all_lists; l != NULL; l = l->next) {
        c->lists += 1;
        c->list_items += l->count;
        size_t slots = 0;
        if (!l->prefix) {
            slots = l->count;
            if (l->page_block) {
                slots += PAGE_LIST_ROOM;
            }
        }
        c->list_bytes += sizeof *l + slots * sizeof l->items[0];
    }
    for (int r = 0; r < REGION_COUNT_; ++r) {
        c->region_cells += s->regions[r].size;
        c->region_bytes += s->regions[r].size * (sizeof(Value) + 5 * sizeof(uint32_t));
    }
    const TokTable *t = &s->toktab;
    c->toktab_entries = t->count;
    c->toktab_bytes = t->capacity * (2 * sizeof(void *) + 2 * sizeof(uint32_t)) + t->slot_capacity * sizeof(uint32_t);
    for (size_t i = 0; i < t->count; ++i) {
        if (t->lists[i] != NULL) {
            c->toklist_bytes += sizeof(TokList) + (size_t)t->lists[i]->length * sizeof(Token);
        }
    }
}

static void census_free(Census *c) {
    free(c->reads_seen.k);
    free(c->writes_seen.k);
    free(c->send_seen.k);
    free(c->bodies_seen.k);
    free(c->sets_seen.k);
    free(c->frames_seen.k);
    free(c->reads_ptrs.k);
}

void rec_memory_census(const Rec *R, FILE *out, const char *tag) {
    Census *c = xcalloc(1, sizeof *c);
    census_units(c, R->units, R->nunits);
    c->unit_bytes = R->ucap * sizeof(Unit);
    census_units(c, R->replaced, R->nreplaced);
    c->unit_bytes += R->replaced_cap * sizeof(Unit);
    for (size_t i = 0; i < R->nspans; ++i) {
        census_span(c, R->spans[i].sp);
    }
    for (size_t i = 0; i < R->nunits; ++i) {
        const Span *sp = R->units[i].span;
        if (sp != NULL) {
            c->l2_spans += 1;
            c->l2_units += sp->nunits;
            c->l2_bytes += span_bytes(sp);
        }
    }
    census_state(c, R->s);
    size_t body_total = c->body_struct + c->reads_array_bytes + c->writes_bytes + c->save_entries_bytes + c->tr_bytes + c->vops_bytes +
                        c->vop_payload_bytes + c->script_bytes + c->cslot_bytes + c->made_bytes + c->cmps_bytes + c->projs_bytes +
                        c->ptok_bytes + c->dreport_bytes + c->cfilter_bytes;
    fprintf(out,
            "%s {\"units\":%zu,\"replaced_units\":%zu,\"unit_bytes\":%zu,\"piece_bytes\":%zu,\"ov_bytes\":%zu,\"nv_bytes\":%zu,"
            "\"sl_bytes\":%zu,\"bodies\":%zu,\"bodies_page\":%zu,\"body_total\":%zu,\"body_struct\":%zu,\"body_arrays\":%zu,"
            "\"reads\":%zu,\"reads_bytes\":%zu,\"reads_page_bytes\":%zu,\"reads_varint_bytes\":%zu,\"reads_dup_bytes\":%zu,"
            "\"reads_arrays\":%zu,\"reads_array_bytes\":%zu,"
            "\"writes\":%zu,\"writes_bytes\":%zu,\"writes_page_bytes\":%zu,\"writes_dup_bytes\":%zu,"
            "\"save_entries_bytes\":%zu,\"send_dup_bytes\":%zu,\"tr_bytes\":%zu,\"vops_bytes\":%zu,\"vop_payload_bytes\":%zu,"
            "\"script_bytes\":%zu,\"cslot_bytes\":%zu,\"made_bytes\":%zu,\"cmps_bytes\":%zu,\"projs_bytes\":%zu,\"ptok_bytes\":%zu,"
            "\"dreport_bytes\":%zu,\"cfilter_bytes\":%zu,\"l1_spans\":%zu,\"l1_bytes\":%zu,\"l2_spans\":%zu,\"l2_units\":%zu,"
            "\"l2_bytes\":%zu,\"boxsets\":%zu,\"box_memos\":%zu,"
            "\"box_bytes\":%zu,\"frames\":%zu,\"frame_bytes\":%zu,\"nodes\":%zu,\"node_bytes\":%zu,\"nodes_by_type\":[",
            tag, R->nunits, R->nreplaced, c->unit_bytes, c->piece_bytes, c->ov_bytes, c->nv_bytes, c->sl_bytes, c->bodies, c->bodies_g,
            body_total, c->body_struct, c->body_arrays, c->reads, c->reads_bytes, c->reads_g_bytes, c->reads_varint_bytes,
            c->reads_seen.dup_bytes, c->reads_arrays, c->reads_array_bytes, c->writes, c->writes_bytes, c->writes_g_bytes, c->writes_seen.dup_bytes,
            c->save_entries_bytes, c->send_seen.dup_bytes, c->tr_bytes, c->vops_bytes, c->vop_payload_bytes, c->script_bytes,
            c->cslot_bytes, c->made_bytes, c->cmps_bytes, c->projs_bytes, c->ptok_bytes, c->dreport_bytes, c->cfilter_bytes,
            c->l1_spans, c->l1_bytes, c->l2_spans, c->l2_units, c->l2_bytes, c->boxsets, c->box_memos, c->box_bytes, c->frames, c->frame_bytes, c->nodes, c->node_bytes);
    for (int t = 0; t < 16; ++t) {
        if (t > 0) {
            fputc(',', out);
        }
        fprintf(out, "%zu", c->nodes_by_type[t]);
    }
    fprintf(out,
            "],\"lists\":%zu,\"list_items\":%zu,\"list_bytes\":%zu,\"region_cells\":%zu,\"region_bytes\":%zu,"
            "\"toktab_entries\":%zu,\"toktab_bytes\":%zu,\"toklist_bytes\":%zu,",
            c->lists, c->list_items, c->list_bytes, c->region_cells, c->region_bytes, c->toktab_entries, c->toktab_bytes,
            c->toklist_bytes);
    /* malloc's own count (glibc): what is allocated, and what it holds free inside its heaps (the gap between the resident set and the
     * live structures above, roadmap 5.85) */
    size_t heap_used = 0;
    size_t heap_free = 0;
    size_t heap_mapped = 0;
    size_t heap_arena = 0;
#ifdef __GLIBC__
    struct mallinfo2 mi = mallinfo2();
    heap_used = mi.uordblks + mi.hblkhd;
    heap_free = mi.fordblks;
    heap_mapped = mi.hblkhd;
    heap_arena = mi.arena;
#endif
    RheapStats rh = rheap_stats();
    fprintf(out, "\"heap_used\":%zu,\"heap_free\":%zu,\"heap_mmapped\":%zu,\"heap_arena\":%zu,", heap_used, heap_free, heap_mapped,
            heap_arena);
    fprintf(out, "\"rheap_used\":%zu,\"rheap_chunks\":%zu,\"rheap_chunks_empty\":%zu,\"rheap_chunks_given\":%zu}\n", rh.bytes_used,
            rh.chunks_used, rh.chunks_empty, rh.chunks_given);
    fflush(out);
    census_free(c);
    free(c);
}
