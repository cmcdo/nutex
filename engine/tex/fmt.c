/* The format snapshot (docs/tex-core-roadmap.md 5.8): `\dump` writes the complete semantic state of the interpreter,
 * a later run starts from it. Rule 7 says that everything semantic is a cell, derived data, identity data or
 * explicitly recorded, so the snapshot is exactly: the cells of every region (levels are all zero, because \dump is
 * refused inside a group), the identity tables that cells index (names, token lists and boxes, glue specifications,
 * hyphenation chains, the decoded fonts with the identifier texts and the hidden names that stand for them), and the
 * \pdfglyphtounicode map. Not in it: FILE and STREAM cells and the virtual output files (a run's own business),
 * stamps (all zero in a fresh run), and the derived caches (hyphenation tries, PDF caches), which are rebuilt on use.
 *
 * Layout: magic, version, a manifest of the files the load read (path, content hash) for the cache key (fmtcache in
 * core.c), then the sections below. Integers are LEB128; cell arrays are run-length coded for zeros. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "font.h"
#include "pdfout.h"
#include "codec.h"

#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define FMT_MAGIC "NUFMT"
#define FMT_VERSION 11

static const char *fmt_err;

/* Names that nothing refers to are left out of the snapshot (\ifcsname enters the names it probes, so a long run leaves many).
 * g_remap maps an id of this run to its id in the snapshot; ids below NAME_FIRST_MULTI and the names state_new makes are kept. */
static uint32_t *g_remap;
static size_t g_remap_n;
static inline uint32_t rm(uint32_t id) { return id < g_remap_n ? g_remap[id] : id; }
static inline Token rm_tok(Token t) { return TOK_IS_CS(t) ? TOK_CS(rm(TOK_CS_ID(t))) : t; }
static uint8_t *g_used;

/* A line mark (docs/tex-core-roadmap.md 5.27) names a line of a session's source; marks are made only in a session, which cannot
 * \dump, so one here is a fault. */
static void mark_tok(Token t) {
    if (TOK_IS_LINE_MARK(t)) {
        fmt_err = "internal error: a line mark in the state to be dumped";
        return;
    }
    if (TOK_IS_CS(t)) {
        uint32_t id = TOK_CS_ID(t);
        if (id < g_remap_n) {
            g_used[id] = 1;
        }
    }
}
static void mark_node(const Node *n);
static void mark_list(const NodeList *l) { if (l) for (uint32_t i = 0; i < l->count; ++i) mark_node(l->items[i]); }
static void mark_node(const Node *n) {
    if (n->toks) for (uint32_t i = 0; i < n->toks->length; ++i) mark_tok(n->toks->tokens[i]);
    mark_list(n->list); mark_list(n->list2);
    if (n->leader) mark_node(n->leader);
}

/* A string: its length and its bytes (codec.h's w_blob). */
static void w_text(W *w, const char *s) {
    w_blob(w, s, strlen(s));
}

/* A string written by w_text, as a new C string; NULL (and r->bad) when it does not fit in the file. */
static char *r_text(Rd *r) {
    size_t n = 0;
    return (char *)r_blob_copy(r, &n);
}

/* ---- nodes ---- */

static void w_node(W *w, const Node *n);
static void w_list(W *w, const NodeList *l) {
    w_var(w, l ? l->count : 0);
    if (l) for (uint32_t i = 0; i < l->count; ++i) w_node(w, l->items[i]);
}
static void w_toks(W *w, const TokList *t) {
    w_var(w, t ? t->length + 1 : 0);
    if (t) for (uint32_t i = 0; i < t->length; ++i) w_var(w, rm_tok(t->tokens[i]));
}
static void w_node(W *w, const Node *n) {
    if (n->noad) { fmt_err = "the format snapshot cannot hold a math noad"; return; }
    if (n->sync) {
        fmt_err = "the format snapshot cannot hold a box tagged with source lines";      /* (tags are made only with a recorder, 5.90) */
        return;
    }
    w_byte(w, n->type); w_byte(w, n->subtype); w_byte(w, n->glue_sign); w_byte(w, n->glue_order);
    w_var(w, n->font); w_var(w, n->chr);
    w_sig(w, n->width); w_sig(w, n->height); w_sig(w, n->depth); w_sig(w, n->shift);
    w_sig(w, n->a); w_sig(w, n->b);
    w_bytes(w, &n->glue_set, sizeof n->glue_set);
    w_list(w, n->list); w_list(w, n->list2);
    w_byte(w, n->leader != NULL);
    if (n->leader) w_node(w, n->leader);
    w_toks(w, n->toks);
    w_byte(w, n->text != NULL);
    if (n->text) w_text(w, n->text);
}

static Node *r_node(TexState *s, Rd *r);
static NodeList *r_list(TexState *s, Rd *r) {
    size_t count = r_var(r);
    if (!count || r->bad) return NULL;
    if (count > r->n) { r->bad = true; return NULL; }
    Node **items = xmalloc(count * sizeof *items);
    for (size_t i = 0; i < count; ++i) items[i] = r_node(s, r);
    NodeList *l = r->bad ? NULL : nodelist_from_nodes(items, count);
    free(items);
    return l;
}
static TokList *r_toks(Rd *r) {
    size_t n = r_var(r);
    if (!n || r->bad) return NULL;
    --n;
    if (n > r->n) { r->bad = true; return NULL; }
    TokBuf b = {0};
    for (size_t i = 0; i < n; ++i) {
        Token t = (Token)r_var(r);
        if (TOK_IS_LINE_MARK(t)) {
            r->bad = true;              /* a format never holds a line mark (the writer refuses one, 5.27) */
        }
        tokbuf_push(&b, t);
    }
    TokList *l = toklist_new(b.data, b.length);
    l->marks = MARKS_NONE;
    tokbuf_free(&b);
    if (r->bad) {
        toklist_release(l);
        return NULL;
    }
    return l;
}
static Node *r_node(TexState *s, Rd *r) {
    uint8_t type = r_byte(r), subtype = r_byte(r), gsign = r_byte(r), gorder = r_byte(r);
    Node *n = node_new(&s->nodes, type);
    n->subtype = subtype; n->glue_sign = gsign; n->glue_order = gorder;
    n->font = (uint16_t)r_var(r); n->chr = (uint16_t)r_var(r);
    n->width = (int32_t)r_sig(r); n->height = (int32_t)r_sig(r); n->depth = (int32_t)r_sig(r); n->shift = (int32_t)r_sig(r);
    n->a = (int32_t)r_sig(r); n->b = (int32_t)r_sig(r);
    const uint8_t *g = r_bytes(r, sizeof n->glue_set);
    if (g) memcpy(&n->glue_set, g, sizeof n->glue_set);
    n->list = r_list(s, r); n->list2 = r_list(s, r);
    if (r_byte(r)) n->leader = r_node(s, r);
    n->toks = r_toks(r);
    if (r_byte(r)) n->text = r_text(r);
    return n;
}

/* ---- cell arrays ---- */

/* An identity table of nodes (hyph.c) in the snapshot. The format of a full TeX tree has 441,000 nodes of hyphenation patterns, of
 * which a document uses the chain of its language, if any (roadmap 5.26): a loaded table decodes a node the first time it is asked
 * for (hyph_node, fmt_node_decode), and its bytes are compressed in chunks, each inflated the first time one of its nodes is.
 *
 * A node is (the distance back to its parent, kind, lang, length, the bytes), the numbers in LEB128; its hash is not kept, being
 * a function of the rest (hyph_node_hash). Nodes 1 to count-1 are cut into chunks of NODE_CHUNK and groups of NODE_GROUP. The
 * table is: the number of nodes; then, when there are any besides node 0, the number of chunks, per chunk where its deflated bytes
 * start and how long they are deflated and inflated (4 bytes each), per group where it starts in its chunk's inflated bytes (4
 * bytes), and the length and the bytes of the deflated chunks one after the other. */
enum {
    NODE_GROUP = 16,                    /* nodes per group: a node is found by decoding the ones before it in its group */
    NODE_CHUNK = 64 * NODE_GROUP,       /* nodes per chunk: what is inflated at once */
    NODE_CHUNK_MAX = 64 * 1024 * 1024   /* the most a chunk may inflate to */
};

static void put_le32(W *w, uint32_t value) {
    uint8_t le[4] = {(uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24)};
    w_bytes(w, le, sizeof le);
}

static uint32_t get_le32(const uint8_t *le) {
    return (uint32_t)le[0] | ((uint32_t)le[1] << 8) | ((uint32_t)le[2] << 16) | ((uint32_t)le[3] << 24);
}

/* Deflates the chunk `plain` onto `area`, its place and lengths onto `chunks`. */
static void put_chunk(W *chunks, W *area, const W *plain) {
    uLongf bound = compressBound((uLong)plain->n);
    uint8_t *deflated = xmalloc(bound);
    uLongf length = bound;
    int z = compress2(deflated, &length, plain->d, (uLong)plain->n, Z_BEST_COMPRESSION);
    if (z != Z_OK) {
        fmt_err = "the hyphenation patterns cannot be compressed (zlib)";
        free(deflated);
        return;
    }
    if (area->n + length > UINT32_MAX || plain->n > NODE_CHUNK_MAX) {
        fmt_err = "the hyphenation patterns do not fit in a format";
    }
    put_le32(chunks, (uint32_t)area->n);
    put_le32(chunks, (uint32_t)length);
    put_le32(chunks, (uint32_t)plain->n);
    w_bytes(area, deflated, length);
    free(deflated);
}

static void w_node_table(TexState *s, W *w, HyphTable *t) {
    w_var(w, t->count);
    if (t->count <= 1) {
        return;
    }
    W chunks = {0};
    W groups = {0};
    W area = {0};
    W plain = {0};
    size_t nchunks = 0;
    for (size_t i = 1; i < t->count; ++i) {
        size_t place = i - 1;
        if (place % NODE_CHUNK == 0 && place > 0) {
            put_chunk(&chunks, &area, &plain);
            nchunks += 1;
            plain.n = 0;
        }
        if (place % NODE_GROUP == 0) {
            put_le32(&groups, (uint32_t)plain.n);
        }
        const HyphNode *n = hyph_node(s, t, (uint32_t)i);
        if (n->parent >= i) {
            fmt_err = "internal error: a hyphenation or identity node before its parent";
        }
        w_var(&plain, i - n->parent);
        w_byte(&plain, n->kind);
        w_byte(&plain, n->lang);
        w_var(&plain, n->length);
        w_bytes(&plain, n->data, n->length);
    }
    put_chunk(&chunks, &area, &plain);
    nchunks += 1;
    w_var(w, nchunks);
    w_bytes(w, chunks.d, chunks.n);
    w_bytes(w, groups.d, groups.n);
    w_var(w, area.n);
    w_bytes(w, area.d, area.n);
    free(chunks.d);
    free(groups.d);
    free(area.d);
    free(plain.d);
}

static void w_values(W *w, const Value *v, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t z = i;
        while (z < n && v[z] == 0) ++z;
        w_var(w, z - i);
        i = z;
        size_t e = i;
        while (e < n && v[e] != 0) ++e;
        w_var(w, e - i);
        for (; i < e; ++i) w_sig(w, v[i]);
    }
}
/* `v[zeroed_from..n)` is known to be zero already: a run of zeros there is not written, so its pages are not touched. */
static void r_values(Rd *r, Value *v, size_t n, size_t zeroed_from) {
    size_t i = 0;
    while (i < n && !r->bad) {
        size_t z = r_var(r);
        if (z > n - i) { r->bad = true; return; }
        if (i < zeroed_from) {
            size_t written = z;
            if (zeroed_from - i < written) {
                written = zeroed_from - i;
            }
            memset(v + i, 0, written * sizeof *v);
        }
        i += z;
        size_t e = r_var(r);
        if (e > n - i) { r->bad = true; return; }
        for (size_t k = 0; k < e; ++k) v[i + k] = r_sig(r);
        i += e;
    }
}

/* ---- save ---- */

typedef struct { const char *path; uint64_t hash; } ManifestEntry;

const char *fmt_save(TexState *s, const char *path, const uint8_t *manifest, size_t manifest_len, const char *build_id) {
    for (size_t i = 0; i < s->nfonts; ++i) {
        if (s->fonts[i]->ot != NULL) {
            return "a native font (XeTeX's) in a format";
        }
    }
    W w = {0};
    fmt_err = NULL;
    w_bytes(&w, FMT_MAGIC, 5);
    w_var(&w, FMT_VERSION);
    w_text(&w, build_id);
    w_var(&w, manifest_len);
    w_bytes(&w, manifest, manifest_len);
    size_t payload_start = w.n;
    w_byte(&w, (uint8_t)((int)s->etex_mode + 2 * (int)s->unicode));

    /* names: mark what is referred to, then number the survivors */
    size_t nnames = s->names.count;
    g_remap_n = NAME_FIRST_MULTI + nnames;
    g_remap = xmalloc(g_remap_n * sizeof *g_remap);
    g_used = xcalloc(g_remap_n, 1);
    for (size_t i = 0; i < g_remap_n; ++i) g_used[i] = i < NAME_FIRST_MULTI || i <= s->frozen_last;
    {
        const Region *mr = &s->regions[REGION_MEANING];
        for (size_t i = NAME_FIRST_MULTI; i < mr->size && i < g_remap_n; ++i)
            if (MEANING_CMD(mr->data[i]) != CMD_UNDEFINED) g_used[i] = 1;
        for (size_t i = 1; i < s->toktab.count; ++i) {
            const TokList *list = s->toktab.lists[i];
            if (list != NULL) {
                /* (a list of values holds numbers, not tokens: no name is used by it) */
                if (list->kind == TOKLIST_TOKENS) {
                    for (uint32_t k = 0; k < list->length; ++k) {
                        mark_tok(list->tokens[k]);
                    }
                }
            } else if (s->toktab.boxes[i]) {
                mark_node(s->toktab.boxes[i]);
            }
        }
        for (size_t i = 0; i < s->nfonts; ++i) if (s->fonts[i]->cs != NAME_NONE && s->fonts[i]->cs < g_remap_n) g_used[s->fonts[i]->cs] = 1;
        for (size_t i = 0; i < s->nfcs; ++i) if (s->fcs[i].id < g_remap_n) g_used[s->fcs[i].id] = 1;
    }
    size_t kept = 0;
    for (size_t i = 0; i < g_remap_n; ++i) {
        if (i < NAME_FIRST_MULTI) { g_remap[i] = (uint32_t)i; continue; }
        g_remap[i] = g_used[i] ? (uint32_t)(NAME_FIRST_MULTI + kept++) : 0xFFFFFFFFu;
    }
    w_var(&w, kept);
    for (size_t i = 0; i < nnames; ++i) {
        NameId id = (NameId)(NAME_FIRST_MULTI + i);
        if (!g_used[id]) continue;
        size_t len;
        const uint8_t *text = name_text(&s->names, id, &len);
        bool hidden = name_find(&s->names, text, len) != id;
        w_var(&w, (uint64_t)len * 2 + hidden);
        w_bytes(&w, text, len);
    }
    if (getenv("NUTEX_FMT_STATS")) fprintf(stderr, "fmt: names %zu kept %zu end at %zu\n", nnames, kept, w.n);
    /* cells */
    for (int r = 0; r < REGION_COUNT_; ++r) {
        Region *reg = &s->regions[r];
        size_t size = reg->size;
        if (r == REGION_FILE || r == REGION_STREAM || r == REGION_VFILE || r == REGION_LINE) size = 0;
        Value *remapped = NULL;
        if (r == REGION_MEANING && size) {
            size_t nsize = NAME_FIRST_MULTI + kept;
            remapped = xcalloc(nsize, sizeof *remapped);
            for (size_t i = 0; i < size && i < g_remap_n; ++i)
                if (g_remap[i] != 0xFFFFFFFFu) remapped[g_remap[i]] = reg->data[i];
            size = nsize;
        }
        w_var(&w, size);
        if (remapped) { w_values(&w, remapped, size); free(remapped); }
        else if (size) {
            for (size_t i = 0; i < size; ++i) if (reg->level[i]) fmt_err = "a cell is not at group level zero";
            if (reg->deflt != 0) {
                Value *tmp = xmalloc(size * sizeof *tmp);
                for (size_t i = 0; i < size; ++i) tmp[i] = reg->data[i] - reg->deflt;
                w_values(&w, tmp, size);
                free(tmp);
            } else w_values(&w, reg->data, size);
        }
    }

    if (getenv("NUTEX_FMT_STATS")) fprintf(stderr, "fmt: cells end at %zu\n", w.n);
    /* token lists and boxes */
    TokTable *t = &s->toktab;
    w_var(&w, t->count);
    for (size_t i = 1; i < t->count; ++i) {
        /* 0 a free entry, 1 a token list, 2 a box, 3 a list of values (written as they are: no name is renumbered in it) */
        uint8_t kind = 0;
        const TokList *list = t->lists[i];
        if (list != NULL) {
            if (list->kind == TOKLIST_VALUES) {
                kind = 3;
            } else {
                kind = 1;
            }
        } else if (t->boxes[i] != NULL) {
            kind = 2;
        }
        w_byte(&w, kind);
        if (kind == 0) {
            continue;
        }
        w_var(&w, t->refs[i]);
        if (kind == 1) {
            w_var(&w, list->length);
            for (uint32_t k = 0; k < list->length; ++k) {
                w_var(&w, rm_tok(list->tokens[k]));
            }
        } else if (kind == 3) {
            w_var(&w, list->length);
            for (uint32_t k = 0; k < list->length; ++k) {
                w_var(&w, list->tokens[k]);
            }
        } else {
            w_node(&w, t->boxes[i]);
        }
    }

    if (getenv("NUTEX_FMT_STATS")) fprintf(stderr, "fmt: tokens end at %zu\n", w.n);
    /* glue */
    w_var(&w, s->gluetab.count);
    for (size_t i = 1; i < s->gluetab.count; ++i) {
        const GlueSpec *g = &s->gluetab.specs[i];
        w_sig(&w, g->width); w_sig(&w, g->stretch); w_sig(&w, g->shrink);
        w_byte(&w, g->stretch_order); w_byte(&w, g->shrink_order); w_byte(&w, g->fresh);
    }

    if (getenv("NUTEX_FMT_STATS")) fprintf(stderr, "fmt: glue end at %zu\n", w.n);
    /* fonts */
    w_var(&w, s->nfonts);
    for (size_t i = 0; i < s->nfonts; ++i) {
        const Font *f = s->fonts[i];
        w_text(&w, f->name); w_text(&w, f->area);
        w_sig(&w, f->size); w_sig(&w, f->dsize);
        w_sig(&w, f->bc); w_sig(&w, f->ec); w_var(&w, (uint64_t)f->np);
        w_sig(&w, f->base1); w_sig(&w, f->ratio); w_sig(&w, f->src1); w_sig(&w, f->copy_key); w_sig(&w, f->letterspace); w_sig(&w, f->ls_extra); w_sig(&w, f->is_ls);
        w_sig(&w, f->vf1); w_sig(&w, f->vf_local);
        for (int k = 0; k < f->np; ++k) w_sig(&w, f->param[k]);
        int nchars = f->ec >= f->bc ? f->ec - f->bc + 1 : 0;
        for (int k = 0; k < nchars; ++k) {
            const CharInfo *c = &f->info[k];
            w_sig(&w, c->wd); w_sig(&w, c->ht); w_sig(&w, c->dp); w_sig(&w, c->ic);
            w_byte(&w, c->tag); w_byte(&w, c->rem); w_byte(&w, c->exists);
        }
        w_var(&w, (uint64_t)f->nl);
        for (int k = 0; k < f->nl; ++k) { w_byte(&w, f->lk[k].skip); w_byte(&w, f->lk[k].next); w_byte(&w, f->lk[k].op); w_byte(&w, f->lk[k].rem); }
        w_var(&w, (uint64_t)f->nk);
        for (int k = 0; k < f->nk; ++k) w_sig(&w, f->kerns[k]);
        w_var(&w, (uint64_t)f->ne);
        for (int k = 0; k < f->ne; ++k) { w_byte(&w, f->ext[k].top); w_byte(&w, f->ext[k].mid); w_byte(&w, f->ext[k].bot); w_byte(&w, f->ext[k].rep); }
        w_sig(&w, f->bchar_label); w_var(&w, (uint64_t)f->bchar); w_var(&w, (uint64_t)f->false_bchar);
        w_var(&w, f->cs == NAME_NONE ? 0 : (uint64_t)rm(f->cs) + 1);
        const Blob *b = f->blob ? blob_get(s, f->blob) : NULL;
        w_var(&w, b ? b->length + 1 : 0);
        if (b) w_bytes(&w, b->data, b->length);
    }
    w_var(&w, s->nfid);
    for (size_t i = 0; i < s->nfid; ++i) w_text(&w, s->fid_text[i]);
    w_var(&w, s->nfcs);
    for (size_t i = 0; i < s->nfcs; ++i) { w_var(&w, rm(s->fcs[i].id)); w_var(&w, (uint64_t)s->fcs[i].font); }

    if (getenv("NUTEX_FMT_STATS")) fprintf(stderr, "fmt: fonts end at %zu\n", w.n);
    /* hyphenation chains, then the other identity nodes (colour stacks, links) */
    w_node_table(s, &w, &s->hyph);
    w_node_table(s, &w, &s->ident);

    free(g_remap); free(g_used); g_remap = NULL; g_used = NULL; g_remap_n = 0;
    StrBuf glyph_table = {0};
    pdf_glyph_table_fold(s, &glyph_table);
    w_var(&w, glyph_table.length);
    w_bytes(&w, glyph_table.data, glyph_table.length);
    strbuf_free(&glyph_table);
    (void)payload_start;

    if (fmt_err) { free(w.d); return fmt_err; }
    /* written to a file of its own and renamed over `path`: a process that has the old format mapped (file_map_readonly) keeps its
     * bytes, where writing in place would pull them from under it */
    bool ok = file_write_or_say(path, w.d, w.n);
    free(w.d);
    if (!ok) {
        return "cannot write the format file";
    }
    return NULL;
}

/* ---- load ---- */

/* Reads the header: the build id and the manifest. Returns the offset of the payload or 0. */
size_t fmt_read_header(const uint8_t *data, size_t length, char **build_id, const uint8_t **manifest, size_t *manifest_len) {
    Rd r = {data, length, 0, false};
    const uint8_t *m = r_bytes(&r, 5);
    if (!m || memcmp(m, FMT_MAGIC, 5)) return 0;
    if (r_var(&r) != FMT_VERSION) return 0;
    *build_id = r_text(&r);
    *manifest_len = r_var(&r);
    *manifest = r_bytes(&r, *manifest_len);
    return r.bad ? 0 : r.pos;
}

/* Reads a node table (w_node_table) over a fresh table. The nodes are left to be decoded on first use; the chunk and group tables
 * are checked here, so that every chunk is a range of the deflated bytes and every group a range of its chunk. */
static bool r_node_table(Rd *r, HyphTable *t) {
    size_t count = r_var(r);
    if (r->bad || count > ((size_t)1 << 26)) {
        return false;
    }
    if (count <= 1) {
        return true;
    }
    size_t nodes = count - 1;
    size_t nchunks = r_var(r);
    size_t ngroups = (nodes + NODE_GROUP - 1) / NODE_GROUP;
    if (r->bad || nchunks != (nodes + NODE_CHUNK - 1) / NODE_CHUNK) {
        return false;
    }
    const uint8_t *chunks = r_bytes(r, 12 * nchunks);
    const uint8_t *groups = r_bytes(r, 4 * ngroups);
    size_t area_length = r_var(r);
    const uint8_t *area = r_bytes(r, area_length);
    if (r->bad || chunks == NULL || groups == NULL || area == NULL) {
        return false;
    }
    for (size_t c = 0; c < nchunks; ++c) {
        uint64_t at = get_le32(chunks + 12 * c);
        uint64_t deflated = get_le32(chunks + 12 * c + 4);
        uint64_t inflated = get_le32(chunks + 12 * c + 8);
        if (at + deflated > area_length || inflated > NODE_CHUNK_MAX) {
            return false;
        }
    }
    size_t groups_per_chunk = NODE_CHUNK / NODE_GROUP;
    for (size_t g = 0; g < ngroups; ++g) {
        size_t c = g / groups_per_chunk;
        uint32_t at = get_le32(groups + 4 * g);
        uint32_t inflated = get_le32(chunks + 12 * c + 8);
        bool first_of_chunk = g % groups_per_chunk == 0;
        if ((first_of_chunk && at != 0) || at >= inflated) {
            return false;
        }
        if (!first_of_chunk && at <= get_le32(groups + 4 * (g - 1))) {
            return false;
        }
    }
    t->fmt_chunk_table = chunks;
    t->fmt_group_table = groups;
    t->fmt_area = area;
    t->fmt_area_length = area_length;
    t->fmt_nchunks = nchunks;
    t->fmt_chunks = xcalloc(nchunks, sizeof *t->fmt_chunks);
    t->cap = count + 16;
    t->items = zeroed_lazy(t->cap, sizeof *t->items);   /* (zeroed pages: only the nodes decoded are touched) */
    t->decoded = zeroed_lazy((count + 7) / 8, 1);
    t->count = count;
    t->borrowed = count;
    /* (the hash slots over the nodes are made when a node is first looked for by content: hyph.c, table_intern) */
    return true;
}

/* Decodes node i of a loaded table into *out; its data points into its chunk, inflated now if it was not yet (and kept with the
 * table). False when the chunk does not inflate to its length or the bytes of the group are not whole nodes each after its parent. */
bool fmt_node_decode(HyphTable *t, size_t i, HyphNode *out) {
    size_t place = i - 1;
    size_t c = place / NODE_CHUNK;
    size_t g = place / NODE_GROUP;
    if (i == 0 || c >= t->fmt_nchunks) {
        return false;
    }
    const uint8_t *chunk = t->fmt_chunk_table + 12 * c;
    size_t inflated_length = get_le32(chunk + 8);
    if (t->fmt_chunks[c] == NULL) {
        uint8_t *inflated = xmalloc(inflated_length + 1);
        uLongf length = (uLongf)inflated_length;
        int z = uncompress(inflated, &length, t->fmt_area + get_le32(chunk), (uLong)get_le32(chunk + 4));
        if (z != Z_OK || length != inflated_length) {
            free(inflated);
            return false;
        }
        t->fmt_chunks[c] = inflated;
    }
    size_t start = get_le32(t->fmt_group_table + 4 * g);
    size_t end = inflated_length;
    size_t groups_per_chunk = NODE_CHUNK / NODE_GROUP;
    size_t ngroups = (t->borrowed - 1 + NODE_GROUP - 1) / NODE_GROUP;
    if (g + 1 < ngroups && (g + 1) % groups_per_chunk != 0) {
        end = get_le32(t->fmt_group_table + 4 * (g + 1));
    }
    Rd r = {t->fmt_chunks[c], end, start, false};
    size_t skip = place % NODE_GROUP;
    for (size_t k = 0; k <= skip; ++k) {
        size_t node = i - skip + k;
        uint64_t back = r_var(&r);
        out->kind = r_byte(&r);
        out->lang = r_byte(&r);
        out->length = (uint32_t)r_var(&r);
        const uint8_t *d = r_bytes(&r, out->length);
        if (r.bad || d == NULL || back == 0 || back > node) {
            return false;
        }
        out->parent = (uint32_t)(node - back);
        out->data = (uint8_t *)(uintptr_t)d;
    }
    out->hash = hyph_node_hash(out->parent, out->kind, out->lang, out->data, out->length);
    return true;
}

bool fmt_unicode(const uint8_t *data, size_t length, size_t payload) {
    if (payload >= length) {
        return false;
    }
    return (data[payload] & 2) != 0;
}

/* Loads a snapshot over a fresh state. The state keeps pointers into `data` (the hyphenation patterns and exceptions), so the
 * bytes must stay as they are until the state has been freed. */
bool fmt_load(TexState *s, const uint8_t *data, size_t length, size_t payload) {
    Rd r = {data, length, payload, false};
    int engine = r_byte(&r);
    if (engine != (int)s->etex_mode + 2 * (int)s->unicode) return false;

    /* names: rebuild the table with the same ids */
    {
        size_t n = r_var(&r);
        bool utf8 = s->names.utf8;
        names_free(&s->names);
        names_init(&s->names);
        s->names.utf8 = utf8;
        for (size_t i = 0; i < n && !r.bad; ++i) {
            uint64_t lh = r_var(&r);
            size_t len = (size_t)(lh >> 1);
            const uint8_t *text = r_bytes(&r, len);
            if (!text) break;
            NameId id = (lh & 1) ? name_add_hidden(&s->names, text, len) : name_lookup(&s->names, text, len);
            if (id != (NameId)(NAME_FIRST_MULTI + i)) return false;
        }
    }

    for (int reg_i = 0; reg_i < REGION_COUNT_ && !r.bad; ++reg_i) {
        Region *reg = &s->regions[reg_i];
        size_t size = r_var(&r);
        if (size > ((size_t)1 << 28)) return false;
        if (!size) continue;
        /* Cells below `before` may hold what state_new put there; the cells region_grow adds are zero, or the default (state.c). */
        size_t before = reg->size;
        region_grow(reg, size);
        size_t zeroed_from = before;
        if (reg->deflt != 0) {
            zeroed_from = size;         /* (the new cells hold the default, not zero) */
        }
        r_values(&r, reg->data, size, zeroed_from);
        if (reg->deflt != 0) for (size_t i = 0; i < size; ++i) reg->data[i] += reg->deflt;
        for (size_t i = size; i < before; ++i) {
            reg->data[i] = reg->deflt;
        }
    }
    /* a fresh run: nothing is open, no virtual file exists */
    s->regions[REGION_PSEUDO].data[PS_VFILE_DIR] = 0;

    /* token lists and boxes */
    TokTable *t = &s->toktab;
    {
        size_t count = r_var(&r);
        if (count > ((size_t)1 << 27)) return false;
        for (size_t i = 1; i < t->count; ++i) { if (t->lists[i]) toklist_release(t->lists[i]); if (t->boxes[i]) node_release(t->boxes[i]); }
        t->count = 1;
        t->tokens = 0;
        t->free_count = 0;
        while (t->capacity < count + 1) {
            t->capacity *= 2;
            t->lists = xrealloc(t->lists, t->capacity * sizeof *t->lists);
            t->boxes = xrealloc(t->boxes, t->capacity * sizeof *t->boxes);
            t->refs = xrealloc(t->refs, t->capacity * sizeof *t->refs);
            t->rrefs = xrealloc(t->rrefs, t->capacity * sizeof *t->rrefs);
        }
        for (size_t i = 1; i < count && !r.bad; ++i) {
            uint8_t kind = r_byte(&r);
            t->lists[i] = NULL; t->boxes[i] = NULL; t->refs[i] = 0; t->rrefs[i] = 0;
            t->count = i + 1;
            if (!kind) {
                t->free_list = xgrow(t->free_list, &t->free_capacity, t->free_count + 1, sizeof *t->free_list, 64);
                t->free_list[t->free_count++] = (uint32_t)i;
                continue;
            }
            t->refs[i] = (uint32_t)r_var(&r);
            if (kind == 3) {
                size_t len = r_var(&r);
                if (len == 0 || len > r.n) {
                    return false;
                }
                TokList *values = toklist_alloc(len);
                values->kind = TOKLIST_VALUES;
                values->marks = MARKS_NONE;
                for (size_t k = 0; k < len; ++k) {
                    values->tokens[k] = (Token)r_var(&r);
                }
                t->lists[i] = values;
                t->tokens += len;
                continue;
            }
            if (kind == 1) {
                size_t len = r_var(&r);
                if (len > r.n) return false;
                TokBuf b = {0};
                bool has_mark = false;
                for (size_t k = 0; k < len; ++k) {
                    Token token = (Token)r_var(&r);
                    if (TOK_IS_LINE_MARK(token)) {
                        has_mark = true;
                    }
                    tokbuf_push(&b, token);
                }
                if (has_mark) {
                    tokbuf_free(&b);
                    return false;       /* a format never holds a line mark (the writer refuses one, 5.27) */
                }
                t->lists[i] = toklist_new(b.data, b.length);
                t->lists[i]->marks = MARKS_NONE;
                tokbuf_free(&b);
                t->tokens += len;
            } else if (kind == 2) {
                t->boxes[i] = r_node(s, &r);
            } else {
                return false;           /* an entry of no kind */
            }
        }
        if (count == 0) t->count = 1;
    }

    /* glue */
    {
        size_t count = r_var(&r);
        if (count > ((size_t)1 << 27)) return false;
        GlueTable *g = &s->gluetab;
        while (g->capacity < count + 1) { g->capacity *= 2; g->specs = xrealloc(g->specs, g->capacity * sizeof *g->specs); }
        for (size_t i = 1; i < count && !r.bad; ++i) {
            GlueSpec *sp = &g->specs[i];
            sp->width = (int32_t)r_sig(&r); sp->stretch = (int32_t)r_sig(&r); sp->shrink = (int32_t)r_sig(&r);
            sp->stretch_order = r_byte(&r); sp->shrink_order = r_byte(&r); sp->fresh = r_byte(&r);
        }
        g->count = count ? count : 1;
    }
    if (r.bad) return false;
    tables_rehash_after_load(s);

    /* fonts */
    {
        fonts_free(s);
        s->fonts = NULL; s->fid_text = NULL; s->fcs = NULL;
        size_t nf = r_var(&r);
        if (nf > MAX_FONTS) return false;
        s->fonts_cap = nf + 16;
        s->fonts = xcalloc(s->fonts_cap, sizeof *s->fonts);
        s->nfonts = nf;
        for (size_t i = 0; i < nf && !r.bad; ++i) {
            Font *f = xcalloc(1, sizeof *f);
            s->fonts[i] = f;
            f->name = r_text(&r); f->area = r_text(&r);
            f->size = (int32_t)r_sig(&r); f->dsize = (int32_t)r_sig(&r);
            f->bc = (int)r_sig(&r); f->ec = (int)r_sig(&r); f->np = (int)r_var(&r);
            f->base1 = (int32_t)r_sig(&r); f->ratio = (int32_t)r_sig(&r); f->src1 = (int32_t)r_sig(&r); f->copy_key = (int32_t)r_sig(&r);
            f->letterspace = (int32_t)r_sig(&r); f->ls_extra = (int32_t)r_sig(&r); f->is_ls = (int32_t)r_sig(&r);
            f->vf1 = (int32_t)r_sig(&r);
            f->vf_local = (int32_t)r_sig(&r);
            if (f->vf1 < 0 || (size_t)f->vf1 > nf || f->vf_local < 0) return false;
            if (r.bad || f->np < 0 || f->np > 100000) return false;
            f->param = xcalloc((size_t)f->np + 1, sizeof *f->param);
            for (int k = 0; k < f->np; ++k) f->param[k] = (int32_t)r_sig(&r);
            int nchars = f->ec >= f->bc ? f->ec - f->bc + 1 : 0;
            f->info = xcalloc((size_t)nchars + 1, sizeof *f->info);
            for (int k = 0; k < nchars; ++k) {
                CharInfo *c = &f->info[k];
                c->wd = (int32_t)r_sig(&r); c->ht = (int32_t)r_sig(&r); c->dp = (int32_t)r_sig(&r); c->ic = (int32_t)r_sig(&r);
                c->tag = r_byte(&r); c->rem = r_byte(&r); c->exists = r_byte(&r);
            }
            f->nl = (int)r_var(&r);
            if (r.bad || f->nl < 0 || f->nl > 1000000) return false;
            f->lk = xcalloc((size_t)f->nl + 1, sizeof *f->lk);
            for (int k = 0; k < f->nl; ++k) { f->lk[k].skip = r_byte(&r); f->lk[k].next = r_byte(&r); f->lk[k].op = r_byte(&r); f->lk[k].rem = r_byte(&r); }
            f->nk = (int)r_var(&r);
            if (r.bad || f->nk < 0 || f->nk > 1000000) return false;
            f->kerns = xcalloc((size_t)f->nk + 1, sizeof *f->kerns);
            for (int k = 0; k < f->nk; ++k) f->kerns[k] = (int32_t)r_sig(&r);
            f->ne = (int)r_var(&r);
            if (r.bad || f->ne < 0 || f->ne > 1000000) return false;
            f->ext = xcalloc((size_t)f->ne + 1, sizeof *f->ext);
            for (int k = 0; k < f->ne; ++k) { f->ext[k].top = r_byte(&r); f->ext[k].mid = r_byte(&r); f->ext[k].bot = r_byte(&r); f->ext[k].rep = r_byte(&r); }
            f->bchar_label = (long)r_sig(&r); f->bchar = (int)r_var(&r); f->false_bchar = (int)r_var(&r);
            uint64_t cs = r_var(&r);
            f->cs = cs ? (NameId)(cs - 1) : NAME_NONE;
            uint64_t bl = r_var(&r);
            if (bl) {
                const uint8_t *bd = r_bytes(&r, bl - 1);
                if (bd) f->blob = blob_intern(s, bd, bl - 1);
            }
        }
        size_t nfid = r_var(&r);
        if (nfid > r.n) return false;
        s->fid_cap = nfid + 8;
        s->fid_text = xcalloc(s->fid_cap, sizeof *s->fid_text);
        for (size_t i = 0; i < nfid && !r.bad; ++i) { s->fid_text[i] = r_text(&r); s->nfid = i + 1; }
        size_t nfcs = r_var(&r);
        if (nfcs > r.n) return false;
        s->fcs = xcalloc(nfcs + 1, sizeof *s->fcs);
        for (size_t i = 0; i < nfcs && !r.bad; ++i) { s->fcs[i].id = (NameId)r_var(&r); s->fcs[i].font = (long)r_var(&r); s->nfcs = i + 1; }
    }

    /* hyphenation chains, then the other identity nodes */
    if (!r_node_table(&r, &s->hyph)) {
        return false;
    }
    if (!r_node_table(&r, &s->ident)) {
        return false;
    }

    {
        size_t n = r_var(&r);
        const uint8_t *g = r_bytes(&r, n);
        if (g) for (size_t i = 0; i < n; ++i) strbuf_append(&s->glyph_map, g[i]);
    }
    if (r.bad) return false;
    init_date_and_time(s);
    /* the command line of a document run: -interaction=nonstopmode (a document never waits for a terminal) */
    s->regions[REGION_PSEUDO].data[PS_INTERACTION] = NONSTOP_MODE;
    s->from_format = true;
    return true;
}

/* The manifest of a build as bytes: entries of (kind, name, hash). */
uint8_t *fmt_manifest_bytes(const TexState *s, size_t *length) {
    W w = {0};
    w_var(&w, s->nman);
    for (size_t i = 0; i < s->nman; ++i) {
        w_byte(&w, s->man[i].missing);
        w_text(&w, s->man[i].name);
        w_bytes(&w, &s->man[i].hash, sizeof s->man[i].hash);
        w_bytes(&w, &s->man[i].size, sizeof s->man[i].size);
        w_bytes(&w, &s->man[i].mtime, sizeof s->man[i].mtime);
    }
    *length = w.n;
    return w.d;
}

/* Walks a manifest: calls check(context, missing, name, hash) for each entry; false as soon as one returns false. */
bool fmt_manifest_walk(const uint8_t *data, size_t length, bool (*check)(void *context, bool missing, const char *name, uint64_t hash, uint64_t size, int64_t mtime), void *context) {
    Rd r = {data, length, 0, false};
    size_t n = r_var(&r);
    for (size_t i = 0; i < n && !r.bad; ++i) {
        bool missing = r_byte(&r);
        char *name = r_text(&r);
        const uint8_t *h = r_bytes(&r, 8), *sz = r_bytes(&r, 8), *mt = r_bytes(&r, 8);
        if (r.bad) { free(name); return false; }
        uint64_t hash, size;
        int64_t mtime;
        memcpy(&hash, h, 8); memcpy(&size, sz, 8); memcpy(&mtime, mt, 8);
        bool ok = check(context, missing, name, hash, size, mtime);
        free(name);
        if (!ok) return false;
    }
    return !r.bad;
}
