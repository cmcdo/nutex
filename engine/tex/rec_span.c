/* Record and replay: spans (docs/tex-core-roadmap.md 5.54, 5.56, 5.60, 5.68, 5.85, 5.86, 5.92), runs of units undone and replayed in
 * one step. One type (record_int.h, Span) at two levels: a level-1 span summarises up to NUTEX_SPAN_UNITS hot units of the root file,
 * made by the rewind that first passes over them (5.54: the tiles); a level-2 span summarises the units of at least a few pages far
 * from where the author works, made between builds by the idle pass (rec_freeze.c), and stands in the timeline as one unit (5.85: the
 * frozen segments). Both are made by one composition (span_compose_run), tried by one test (span_fits: the guards, then D against
 * the input set, borrowed from the bodies or owned), replayed by one apply (span_forward_apply), undone by one undo (span_back), and
 * checked by the same paranoid comparisons. Split from record.c (5.70); the state it keeps is listed there.
 *
 * In a build:
 *   - the rewind undoes a level-1 span in one step where the whole run lies after the unit it goes back to, building it the first
 *     time (span_build, from the state the run ended in), and a unit standing for a level-2 span in one step (span_unit_undo), after
 *     checking that the state is the one the span ends in;
 *   - the old timeline moves past a level-2 span in one step (span_skip), its writes going into D;
 *   - where a build reaches a span's first byte with the same text after it, the span is replayed in one step where every unit of
 *     the run would have been replayed one by one with the same result: every read of a cell of D before the run's first write of it
 *     holds there (its value, level, kind or file length is the old timeline's, d_cell_holds; where D is empty nothing is looked up),
 *     no piece reads a virtual file's content that is in D, and no name in the body of a macro a piece reads whole is in D (the body
 *     there is where no piece wrote it before, Span.pmacros; the body a piece before left, Span.pcells); the cells of D the run writes
 *     are left where its units would leave them (the old timeline's value after the run, a virtual file the run's appends to what it
 *     holds here), and leave D or (a file the appends leave other than the old timeline's) take its new old value, span_dw_apply; the
 *     input is the file the units began in at the run's first byte (the root file alone,
 *     or a file read by \input over levels its frame fits, 5.86), moved through a block that did not change; the scalars, columns,
 *     history and failed are the run's own; the save stack above the run's lowest depth is entry for entry the one the run began on but
 *     for the lines of group boundaries; and the line marks its pieces made name the lines they name now. The bytes and lines of the
 *     run may have moved (5.56). Otherwise a level-1 span's units are replayed one by one, and a level-2 span's units are executed
 *     again from its first byte (promotion);
 *   - the copies of a level-1 span's units join the timeline being built sharing their pieces with the old units, or with placements
 *     of their own where their pieces find the group boundaries on other lines or write cells of D (span_copies, placements_adjust); the
 *     span goes with them (Rec.tail_spans) when the stack it began on is its own, lines and all, and they wrote no cell of D. A level-2
 *     span's copy is one unit holding the span, and the cells it begins or ends at other values than the span's own (Unit.span_adj),
 *     which its undo, its skip and its units read back take from it.
 *     An abandoned build drops the copies and leaves the kept timeline's units and spans as they were.
 *
 * Paranoid mode never reuses a span: it executes the units in its place (a level-2 span: compared where they end with what the span
 * leaves, span_paranoid_point), and checks every level-1 span undone against its units undone and applied one piece at a time
 * (span_back_checked). NUTEX_CHECK_SPANS replays the units of every level-1 span one by one before it is replayed, takes that back,
 * and compares. A level-2 span composed from level-1 spans is compared in paranoid mode with the same span composed from its units. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "record.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "record_int.h"
#include "pdfout.h"

/* The save stack above a depth made the entries given one after another (a span undone or applied puts its start or end entries
 * there): the entries already there that are the same in every field stay (a span inside a group finds most of the group's entries
 * as it leaves them), and from the first that differs on, the stack is cut and the rest pushed. The stack is the same as when it is
 * cut at the depth and every entry pushed. */
typedef struct {
    size_t at;                          /* the depth of the next entry */
    bool cut;                           /* the stack was cut at an entry that differs: the rest are pushed */
} SaveStep;

static void save_step_begin(const TexState *s, size_t low, SaveStep *step) {
    if (low > s->save_length) {
        tex_fatal((TexState *)s, "internal error: a span's entries begin above the save stack");
    }
    step->at = low;
    step->cut = false;
}

static void save_step(TexState *s, SaveStep *step, const SaveEntry *e) {
    if (!step->cut) {
        if (step->at < s->save_length && entry_same(&s->save[step->at], e)) {
            step->at += 1;
            return;
        }
        save_truncate(s, step->at);
        step->cut = true;
    }
    save_push_raw(s, e);
    step->at += 1;
}

static void save_step_end(TexState *s, SaveStep *step) {
    if (!step->cut) {
        save_truncate(s, step->at);     /* (the entries above the last one given, which the span does not leave) */
    }
}

/* ---- a span's life ---- */

static Span *span_new(uint8_t level, uint32_t nunits) {
    Span *sp = xcalloc(1, sizeof *sp);
    sp->refs = 1;
    sp->level = level;
    sp->nunits = nunits;
    if (level == 1) {
        sp->kids = SPAN_HOT;
    } else {
        sp->kids = SPAN_NONE;
    }
    return sp;
}

Span *span_retain(Span *sp) {
    sp->refs += 1;
    return sp;
}

/* The arrays of a span that is not packed, each an allocation of its own (an owned span's output operations own their names and
 * bytes); the structure stays. */
static void span_free_loose(Span *sp) {
    if (sp->owned) {
        for (uint32_t i = 0; i < sp->nvops; ++i) {
            free(sp->vops[i].name);
            free(sp->vops[i].bytes);
        }
    }
    free(sp->w);
    free(sp->s_in);
    free(sp->s_out);
    free(sp->vops);
    free(sp->marks);
    free(sp->tr);
    free(sp->pmacros);
    free(sp->pcells);
    free(sp->cells);
    free(sp->cmask);
    sp->w = NULL;
    sp->s_in = NULL;
    sp->s_out = NULL;
    sp->vops = NULL;
    sp->marks = NULL;
    sp->tr = NULL;
    sp->pmacros = NULL;
    sp->pcells = NULL;
    sp->cells = NULL;
    sp->cmask = NULL;
    sp->nw = 0;
    sp->n_in = 0;
    sp->n_out = 0;
    sp->n_in_bounds = 0;
    sp->nvops = 0;
    sp->nmarks = 0;
    sp->npmacros = 0;
    sp->npcells = 0;
    sp->npcells_bytes = 0;
    sp->ntr = 0;
    sp->ncells = 0;
    sp->ncells_bytes = 0;
    sp->d_blind = false;
}

/* The holders an owned span's values, entries and items own. */
static void span_holders_release(Rec *R, Span *sp) {
    TexState *s = R->s;
    for (uint32_t i = 0; i < sp->nw; ++i) {
        toktab_rec_release(s, val_tok(s, sp->w[i].cell, sp->w[i].old_v));
        toktab_rec_release(s, val_tok(s, sp->w[i].cell, sp->w[i].new_v));
    }
    for (uint32_t i = 0; i < sp->n_in; ++i) {
        rec_release_entry(s, &sp->s_in[i]);
    }
    for (uint32_t i = 0; i < sp->n_out; ++i) {
        rec_release_entry(s, &sp->s_out[i]);
    }
    for (uint32_t i = 0; i < sp->nvops; ++i) {
        pdf_item_release(sp->vops[i].item);
    }
}

void span_release(Rec *R, Span *sp) {
    if (sp == NULL) {
        return;
    }
    sp->refs -= 1;
    if (sp->refs > 0) {
        return;
    }
    if (sp->owned) {
        span_holders_release(R, sp);
    }
    for (uint32_t i = 0; i < sp->ntoks; ++i) {
        toktab_rec_release(R->s, sp->toks[i]);
    }
    free(sp->toks);
    if (sp->far.file != 0) {
        store_forget(&sp->far);
    }
    if (!sp->packed) {
        span_free_loose(sp);
    }
    free(sp);
}

static void spans_at_release(Rec *R, SpanAt *at, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        span_release(R, at[i].sp);
    }
}

static void span_at_push(SpanAt **at, size_t *n, size_t *cap, size_t first, Span *sp) {
    *at = xgrow(*at, cap, *n + 1, sizeof **at, 16);
    (*at)[*n].first = first;
    (*at)[*n].sp = sp;
    *n += 1;
}

size_t span_bytes(const Span *sp) {
    size_t n = sizeof *sp;
    n += (size_t)sp->nw * sizeof *sp->w;
    n += ((size_t)sp->n_in + sp->n_out) * sizeof(SaveEntry);
    n += (size_t)sp->nvops * sizeof *sp->vops;
    if (sp->owned) {
        for (uint32_t i = 0; i < sp->nvops; ++i) {
            n += sp->vops[i].n;
            if (sp->vops[i].name != NULL) {
                n += strlen(sp->vops[i].name) + 1;
            }
        }
    }
    n += (size_t)sp->nmarks * sizeof *sp->marks;
    n += sp->ntr;
    n += (size_t)sp->npmacros * sizeof *sp->pmacros;
    n += sp->npcells_bytes;
    n += sp->ncells_bytes;
    if (sp->cmask != NULL) {
        n += sp->ncells;
    }
    n += (size_t)sp->ntoks * sizeof *sp->toks;
    return n;
}

/* ---- a span packed into one allocation (5.86) ----
 *
 * Between builds a level-2 span is a single block: the structure, then its arrays and bytes in order, each at its alignment, so that
 * a span takes no more than its contents (the arrays of the composition are sized for every write of every piece before the cells
 * written more than once are merged) and the many small arrays of thousands of spans do not hold scattered pages of the heap. */
static size_t pack_at(size_t *size, size_t count, size_t element, size_t align) {
    size_t at = (*size + align - 1) & ~(align - 1);
    *size = at + count * element;
    return at;
}

/* A packed copy of loose owned span `sp`, which is freed: the holders its values, entries and items own pass to the copy. */
Span *span_pack(Span *sp) {
    size_t size = sizeof *sp;
    size_t at_w = pack_at(&size, sp->nw, sizeof *sp->w, _Alignof(WriteRec));
    size_t at_in = pack_at(&size, sp->n_in, sizeof *sp->s_in, _Alignof(SaveEntry));
    size_t at_out = pack_at(&size, sp->n_out, sizeof *sp->s_out, _Alignof(SaveEntry));
    size_t at_vops = pack_at(&size, sp->nvops, sizeof *sp->vops, _Alignof(VOp));
    size_t at_marks = pack_at(&size, sp->nmarks, sizeof *sp->marks, _Alignof(SpanMark));
    size_t at_pmacros = pack_at(&size, sp->npmacros, sizeof *sp->pmacros, _Alignof(Cell));
    size_t at_pcells = pack_at(&size, sp->npcells_bytes, 1, 1);
    size_t at_cells = pack_at(&size, sp->ncells_bytes, 1, 1);
    size_t ncmask = 0;
    if (sp->cmask != NULL) {
        ncmask = sp->ncells;
    }
    size_t at_cmask = pack_at(&size, ncmask, 1, 1);
    size_t at_tr = pack_at(&size, sp->ntr, 1, 1);
    size_t *at_name = xmalloc(((size_t)sp->nvops + 1) * sizeof *at_name);
    size_t *at_bytes = xmalloc(((size_t)sp->nvops + 1) * sizeof *at_bytes);
    for (uint32_t i = 0; i < sp->nvops; ++i) {
        at_name[i] = 0;
        if (sp->vops[i].name != NULL) {
            at_name[i] = pack_at(&size, strlen(sp->vops[i].name) + 1, 1, 1);
        }
        at_bytes[i] = 0;
        if (sp->vops[i].bytes != NULL) {
            at_bytes[i] = pack_at(&size, sp->vops[i].n, 1, 1);
        }
    }
    uint8_t *block = xmalloc(size);
    Span *p = (Span *)block;
    *p = *sp;
    p->packed = true;
    p->w = (WriteRec *)(block + at_w);
    p->s_in = (SaveEntry *)(block + at_in);
    p->s_out = (SaveEntry *)(block + at_out);
    p->vops = (VOp *)(block + at_vops);
    p->marks = (SpanMark *)(block + at_marks);
    p->pmacros = (Cell *)(block + at_pmacros);
    p->pcells = NULL;
    if (sp->npcells_bytes > 0) {
        p->pcells = block + at_pcells;
    }
    p->cells = block + at_cells;
    p->cmask = NULL;
    if (sp->cmask != NULL) {
        p->cmask = block + at_cmask;
    }
    p->tr = block + at_tr;
    if (sp->nw > 0) {
        memcpy(p->w, sp->w, sp->nw * sizeof *sp->w);
    }
    if (sp->n_in > 0) {
        memcpy(p->s_in, sp->s_in, sp->n_in * sizeof *sp->s_in);
    }
    if (sp->n_out > 0) {
        memcpy(p->s_out, sp->s_out, sp->n_out * sizeof *sp->s_out);
    }
    if (sp->nmarks > 0) {
        memcpy(p->marks, sp->marks, sp->nmarks * sizeof *sp->marks);
    }
    if (sp->npmacros > 0) {
        memcpy(p->pmacros, sp->pmacros, sp->npmacros * sizeof *sp->pmacros);
    }
    if (sp->npcells_bytes > 0) {
        memcpy(p->pcells, sp->pcells, sp->npcells_bytes);
    }
    if (sp->ncells_bytes > 0) {
        memcpy(p->cells, sp->cells, sp->ncells_bytes);
    }
    if (ncmask > 0) {
        memcpy(p->cmask, sp->cmask, ncmask);
    }
    if (sp->ntr > 0) {
        memcpy(p->tr, sp->tr, sp->ntr);
    }
    for (uint32_t i = 0; i < sp->nvops; ++i) {
        VOp *v = &p->vops[i];
        *v = sp->vops[i];
        if (sp->vops[i].name != NULL) {
            v->name = (char *)(block + at_name[i]);
            memcpy(v->name, sp->vops[i].name, strlen(sp->vops[i].name) + 1);
        }
        if (sp->vops[i].bytes != NULL) {
            v->bytes = block + at_bytes[i];
            if (sp->vops[i].n > 0) {
                memcpy(v->bytes, sp->vops[i].bytes, sp->vops[i].n);
            }
        }
    }
    free(at_name);
    free(at_bytes);
    span_free_loose(sp);
    free(sp);
    return p;
}

static void span_count_holders(Rec *R, Span *sp, uint32_t *seen, uint32_t tick) {
    if (sp->mark == tick || !sp->owned) {
        return;
    }
    sp->mark = tick;
    TexState *s = R->s;
    for (uint32_t i = 0; i < sp->nw; ++i) {
        ++seen[val_tok(s, sp->w[i].cell, sp->w[i].old_v)];
        ++seen[val_tok(s, sp->w[i].cell, sp->w[i].new_v)];
    }
    for (uint32_t i = 0; i < sp->n_in; ++i) {
        ++seen[entry_tok(s, &sp->s_in[i])];
    }
    for (uint32_t i = 0; i < sp->n_out; ++i) {
        ++seen[entry_tok(s, &sp->s_out[i])];
    }
    for (uint32_t i = 0; i < sp->ntoks; ++i) {
        ++seen[sp->toks[i]];
    }
}

/* Every holder the level-2 spans of the kept timeline, the timeline being built and the replaced units own (NUTEX_CHECK_REFS). */
void span_count_all(Rec *R, uint32_t *seen, uint32_t tick) {
    for (size_t i = 0; i < R->nunits; ++i) {
        if (R->units[i].span != NULL) {
            span_count_holders(R, R->units[i].span, seen, tick);
        }
    }
    for (size_t i = 0; i < R->nn; ++i) {
        if (R->ntail[i].span != NULL) {
            span_count_holders(R, R->ntail[i].span, seen, tick);
        }
    }
    for (size_t i = 0; i < R->nreplaced; ++i) {
        if (R->replaced[i].span != NULL) {
            span_count_holders(R, R->replaced[i].span, seen, tick);
        }
    }
}

/* ---- plain units ---- */

/* Whether a transcript prints a line mark (or is not one transcript_lay reads: then it is not plain either). */
bool span_tr_has_mark(const uint8_t *tr, size_t n) {
    size_t i = 0;
    while (i < n) {
        if (tr[i] != TR_ESC) {
            i += 1;
            continue;
        }
        if (i + 1 >= n) {
            return true;
        }
        uint8_t op = tr[i + 1];
        i += 2;
        if (op == TR_ESC || op == TR_LN) {
            continue;
        }
        if (op == TR_DEST || op == TR_NL || op == TR_UNCOUNTED) {
            i += 1;
            continue;
        }
        if (op == TR_GAP) {
            i += 5;
            continue;
        }
        return true;                        /* TR_MARK, or a code that is not one */
    }
    return false;
}

bool span_body_plain(const Body *b) {
    if ((b->flags & (F_FINAL | F_TAINT | F_ERRORS)) != 0) {
        return false;
    }
    if (b->has_dreport) {
        return false;
    }
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        int region = CELL_REGION(b->writes[i].cell);
        if (region == REGION_LINE || region == REGION_FILE) {
            return false;
        }
    }
    if (span_tr_has_mark(b->tr, b->ntr)) {
        return false;
    }
    return true;
}

/* A unit a span of `level` may hold: one that begins and ends in the same file, on a line already read, and is not a span already. A
 * level-1 span holds units of the root file alone (frame NULL), and its pieces are looked at when it is built; they may begin or end
 * on loop stacks and look at the conditionals open where they begin (5.93: Span.loop_keep, cond_in, cond_out), but not show the
 * context of an error on one (loop_ctx). A level-2 span holds units that open no file either (5.86: a file read by \input over its
 * frame), with plain pieces, that begin and end at line ends and never look at the conditionals. */
bool span_unit_plain(const Unit *u, int level) {
    if (u->span != NULL || u->np == 0) {
        return false;
    }
    if (u->moves || u->closer || u->fresh) {
        return false;
    }
    if (u->loop_ctx) {
        return false;                       /* (replayed only on the same loop stack in full: 5.93) */
    }
    if (level == 2 && (u->loop != NULL || u->loop_end || u->cond_reads)) {
        return false;                       /* (a level-2 span begins and ends at a line end, on the conditionals of its frame) */
    }
    if (level == 1) {
        return u->frame == NULL;
    }
    if (u->opens) {
        return false;
    }
    for (uint32_t k = 0; k < u->np; ++k) {
        if (!span_body_plain(u->pc[k].body)) {
            return false;
        }
    }
    return true;
}


/* Two frames a unit can begin on that it cannot tell apart, nor the order of units against a build (unit_order): the same file on top,
 * the same file levels below it at the same places, and the same capacities (depth, macro parameters and tokens below, frame_fits).
 * Both NULL: the root file alone. */
static bool frame_same(const Frame *a, const Frame *b) {
    if (a == b) {
        return true;
    }
    if (a == NULL || b == NULL) {
        return false;
    }
    if (a->anchor != b->anchor || a->depth != b->depth || a->params != b->params || a->tokens != b->tokens) {
        return false;
    }
    if (a->nplaces != b->nplaces) {
        return false;
    }
    for (uint32_t i = 0; i < a->nplaces; ++i) {
        if (a->places[i].name != b->places[i].name || a->places[i].pos != b->places[i].pos) {
            return false;
        }
    }
    return true;
}

/* The input stack where a build has reached is the one units that began on `frame` began on: the root file alone for NULL; for a file
 * read by \input, that file on top (unit_order found the same file at the same place) over levels with the capacities the frame
 * recorded, which is all a unit that stays in its file can observe of them (frame_fits, rec_build.c). At a loop checkpoint (5.93)
 * the token levels of the loop stack the build is on (Rec.live_loop) stand above that file, and span_loop_fits compares them. */
static bool input_fits(const Rec *R, const Frame *frame) {
    const TexState *s = R->s;
    const Frame *nf = R->live;
    size_t above = 0;
    if (R->live_loop != NULL) {
        above = R->live_loop->nlv;
    }
    if (s->input_length < above + 1) {
        return false;
    }
    size_t depth = s->input_length - above;
    if (s->input[depth - 1].kind != LV_FILE) {
        return false;
    }
    if (frame == NULL) {
        return nf == NULL && depth == 1;
    }
    if (nf == NULL) {
        return false;
    }
    if (frame->anchor != nf->anchor || frame->depth != nf->depth || frame->params != nf->params || frame->tokens != nf->tokens) {
        return false;
    }
    if (depth != frame->depth) {
        return false;
    }
    return true;
}

/* The level of the innermost file, where a checkpoint's place is (at a loop checkpoint, under the loop stack's token levels). */
static const InputLevel *span_file_level(const TexState *s) {
    size_t base = loop_file_base(s);
    if (base == SIZE_MAX) {
        tex_fatal((TexState *)s, "internal error: a span is tried with no file on the input stack");
    }
    return &s->input[base];
}

/* ---- the input set: sorted cells as varint differences ---- */

uint8_t *cells_encode(const Cell *cells, size_t n, size_t *bytes) {
    uint8_t *out = xmalloc(n * 5 + 1);
    size_t at = 0;
    Cell previous = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t delta = cells[i] - previous;
        previous = cells[i];
        while (delta >= 0x80) {
            out[at] = (uint8_t)(delta | 0x80);
            at += 1;
            delta >>= 7;
        }
        out[at] = (uint8_t)delta;
        at += 1;
    }
    *bytes = at;
    uint8_t *fit = xrealloc(out, at + 1);
    return fit;
}

/* The next cell of an encoded set: *cell holds the one before (0 before the first). False at the end, or for bytes that are not a set
 * (a varint longer than five bytes, or one cut off). */
bool cells_decode_next(const uint8_t *p, size_t n, size_t *at, Cell *cell) {
    uint32_t delta = 0;
    int shift = 0;
    for (;;) {
        if (*at >= n || shift > 28) {
            return false;
        }
        uint8_t byte = p[*at];
        *at += 1;
        delta |= (uint32_t)(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0) {
            break;
        }
        shift += 7;
    }
    *cell += delta;
    return true;
}

bool span_reads_cell(const Span *sp, Cell cell) {
    size_t at = 0;
    Cell c = 0;
    while (cells_decode_next(sp->cells, sp->ncells_bytes, &at, &c)) {
        if (c == cell) {
            return true;
        }
        if (c > cell) {
            return false;
        }
    }
    return false;
}

/* Calls `each` for every cell of the input set in `region`; false when there is none. */
bool span_reads_region(const Span *sp, CellRegion region, void (*each)(void *context, Cell cell), void *context) {
    size_t at = 0;
    Cell c = 0;
    bool any = false;
    while (cells_decode_next(sp->cells, sp->ncells_bytes, &at, &c)) {
        CellRegion r = CELL_REGION(c);
        if (r < region) {
            continue;
        }
        if (r > region) {
            break;
        }
        any = true;
        if (each != NULL) {
            each(context, c);
        }
    }
    return any;
}

/* ---- composing a span from units [a, b) of the kept timeline ---- */

/* The value and level write `w_index` of piece p's body found in p's timeline: the placement's override, else the body's own. */
static void placement_old(const Piece *p, uint32_t w_index, Value *value, uint32_t *level) {
    for (uint32_t i = 0; i < p->nov; ++i) {
        if (p->ov[i].index == w_index) {
            *value = p->ov[i].value;
            *level = p->ov[i].level;
            return;
        }
    }
    *value = p->body->writes[w_index].old_v;
    *level = p->body->writes[w_index].old_l;
}

/* Every field of two save entries (entry_equal leaves out what a test of reuse does not look at). */
bool entry_same(const SaveEntry *x, const SaveEntry *y) {
    if (x->kind != y->kind || x->group != y->group || x->level != y->level) {
        return false;
    }
    return x->cell == y->cell && x->value == y->value;
}

/* The scratch map of a composition: a cell to its place in the span's writes. Only the part of the arrays in use is cleared and
 * probed. */
static size_t span_map_place(const Rec *R, Cell cell) {
    size_t mask = R->span_map_used - 1;
    uint64_t key = (uint64_t)cell + 1;
    size_t h = (size_t)((key * 0x9E3779B97F4A7C15ull) >> 32) & mask;
    while (R->span_key[h] != 0 && R->span_key[h] != key) {
        h = (h + 1) & mask;
    }
    return h;
}

/* The map cleared for `entries` cells. */
static void span_map_reset(Rec *R, size_t entries) {
    size_t cap = 64;
    while (cap < entries * 2) {
        cap = cap * 2;
    }
    if (cap > R->span_map_cap) {
        free(R->span_key);
        free(R->span_slot);
        R->span_key = xmalloc(cap * sizeof *R->span_key);
        R->span_slot = xmalloc(cap * sizeof *R->span_slot);
        R->span_map_cap = cap;
    }
    R->span_map_used = cap;
    memset(R->span_key, 0, cap * sizeof *R->span_key);
}

typedef struct { SaveEntry *e; size_t n, cap; } EntryVec;

static void entry_vec_push(EntryVec *v, const SaveEntry *e) {
    v->e = xgrow(v->e, &v->cap, v->n + 1, sizeof *v->e, 32);
    v->e[v->n] = *e;
    v->n += 1;
}

/* A start entry of piece p's body as p's placement has it: a group boundary holds the line the placement gives it. `*sl` walks the
 * placement's lines in order. */
static SaveEntry placed_start(const Piece *p, uint32_t i, const long **sl) {
    SaveEntry e = p->body->sstart[i];
    if (e.kind == SAVE_BOUNDARY) {
        e.value = **sl;
        *sl += 1;
    }
    return e;
}

/* An end entry of a span whose first unit is `shift` lines below where the span was made: a group boundary its units opened in the
 * file they began in moves with them, as relocate moves it for one unit (every end entry was pushed by one of the span's pieces). */
static SaveEntry span_entry_moved(const SaveEntry *e, long shift) {
    SaveEntry moved = *e;
    if (e->kind == SAVE_BOUNDARY && e->level == SAVE_LINE_UNIT) {
        moved.value = e->value + shift;
    }
    return moved;
}

/* The scalars, history and failed of the `n` units and the unit after them (`next`) follow from the state the first one began in,
 * piece by piece as body_apply sets them, and each piece found what it recorded (what reusable_why tests). */
static bool units_scalars(const Unit *units, size_t n, const Unit *next, const char **why) {
    Scal cur = units[0].start;
    int hist = units[0].history;
    bool failed = units[0].failed;
    for (size_t i = 0; i <= n; ++i) {
        const Unit *u = next;
        if (i < n) {
            u = &units[i];
        }
        const Scal *at = &u->start;
        if (at->parens != cur.parens || at->depth != cur.depth || at->group != cur.group || at->align != cur.align) {
            *why = "a unit does not begin on the scalars the units before it left";
            return false;
        }
        if (at->errors != cur.errors || u->history != hist || u->failed != failed) {
            *why = "a unit does not begin on the errors and history the units before it left";
            return false;
        }
        if (i == n) {
            break;
        }
        for (uint32_t k = 0; k < u->np; ++k) {
            const Body *bd = u->pc[k].body;
            if (bd->in.parens != cur.parens || bd->in.align != cur.align || bd->in.depth != cur.depth || bd->in.group != cur.group) {
                *why = "a piece does not find the scalars it recorded";
                return false;
            }
            if ((bd->flags & F_HISTORY) != 0 && bd->in_history != hist) {
                *why = "a piece that reads the history does not find it";
                return false;
            }
            if (bd->hist_floor > hist) {
                hist = bd->hist_floor;
            }
            if ((bd->flags & F_RESETS_ERRORS) != 0) {
                cur.errors = 0;
            }
            cur.parens = bd->out.parens;
            cur.align = bd->out.align;
            cur.depth = bd->out.depth;
            cur.group = bd->out.group;
        }
    }
    return true;
}

/* The composition of a run, one step at a time: a piece (its placement in its unit) or a level-1 span of the run. Each step finds the
 * save stack it recorded above its lowest depth and leaves its end entries there; the run's lowest depth so far is `low`, `in` holds
 * the entries above it where the run began and `cur` those above it now. A step that goes below `low` found the entries between its
 * depth and `low` as the run began (nothing before it went below `low`). */
typedef struct {
    Rec *R;
    Span *sp;
    size_t wcap, vcap, mcap;
    bool started;
    EntryVec in, cur, tmp;
    long first_line;
    bool from_spans;                    /* a level-1 span was a step (span_compose compares with the units' steps) */
    bool drop_one;                      /* the fault spancompose: the first write of the first level-1 span is left out */
} Composer;

static bool stack_step(Composer *C, size_t low, const SaveEntry *start, uint32_t nstart, const char **why) {
    if (!C->started) {
        C->started = true;
        C->sp->low = low;
        C->in.n = 0;
        for (uint32_t e = 0; e < nstart; ++e) {
            entry_vec_push(&C->in, &start[e]);
        }
        C->cur.n = 0;
        return true;
    }
    size_t run_low = C->sp->low;
    if (low >= run_low) {
        if (C->cur.n != low - run_low + nstart) {
            *why = "a piece does not find the depth of the save stack it recorded";
            return false;
        }
        for (uint32_t e = 0; e < nstart; ++e) {
            if (!entry_same(&C->cur.e[low - run_low + e], &start[e])) {
                *why = "a piece does not find the save entries its placement recorded";
                return false;
            }
        }
        C->cur.n = low - run_low;
        return true;
    }
    size_t below = run_low - low;
    if (C->cur.n + below != nstart) {
        *why = "a piece does not find the depth of the save stack it recorded";
        return false;
    }
    for (size_t e = 0; e < C->cur.n; ++e) {
        if (!entry_same(&start[below + e], &C->cur.e[e])) {
            *why = "a piece does not find the save entries its placement recorded";
            return false;
        }
    }
    /* the entries between its depth and the run's lowest so far were there when the run began */
    EntryVec grown = {NULL, 0, 0};
    for (size_t e = 0; e < below; ++e) {
        entry_vec_push(&grown, &start[e]);
    }
    for (size_t e = 0; e < C->in.n; ++e) {
        entry_vec_push(&grown, &C->in.e[e]);
    }
    free(C->in.e);
    C->in = grown;
    C->sp->low = low;
    C->cur.n = 0;
    return true;
}

/* A write of the run: the cell's first old value is kept, its new value is the last. */
static void compose_write(Composer *C, Cell cell, Value old_v, uint32_t old_l, Value new_v, uint32_t new_l) {
    Rec *R = C->R;
    Span *sp = C->sp;
    size_t h = span_map_place(R, cell);
    if (R->span_key[h] == 0) {
        R->span_key[h] = (uint64_t)cell + 1;
        R->span_slot[h] = sp->nw;
        sp->w = xgrow(sp->w, &C->wcap, sp->nw + 1, sizeof *sp->w, 64);
        WriteRec *nw = &sp->w[sp->nw];
        nw->cell = cell;
        nw->old_v = old_v;
        nw->old_l = old_l;
        sp->nw += 1;
    }
    WriteRec *w = &sp->w[R->span_slot[h]];
    w->new_v = new_v;
    w->new_l = new_l;
}

static void compose_vop(Composer *C, const VOp *v) {
    Span *sp = C->sp;
    sp->vops = xgrow(sp->vops, &C->vcap, sp->nvops + 1, sizeof *sp->vops, 16);
    sp->vops[sp->nvops] = *v;           /* (borrowed: an owned span copies them when it is finished) */
    sp->nvops += 1;
}

static void compose_mark(Composer *C, uint32_t id, Value value, bool absolute) {
    Span *sp = C->sp;
    sp->marks = xgrow(sp->marks, &C->mcap, sp->nmarks + 1, sizeof *sp->marks, 8);
    sp->marks[sp->nmarks].id = id;
    sp->marks[sp->nmarks].value = value;
    sp->marks[sp->nmarks].absolute = absolute;
    sp->nmarks += 1;
}

/* Piece p of a unit on line `unit_line`. */
static bool compose_piece(Composer *C, const Piece *p, long unit_line, const char **why) {
    Span *sp = C->sp;
    const Body *bd = p->body;
    for (uint32_t x = 0; x < bd->nwrites; ++x) {
        Value old_v = 0;
        uint32_t old_l = 0;
        placement_old(p, x, &old_v, &old_l);
        compose_write(C, bd->writes[x].cell, old_v, old_l, placement_new(p, x), bd->writes[x].new_l);
    }
    C->tmp.n = 0;
    const long *sl = p->sl;
    for (uint32_t e = 0; e < bd->nstart; ++e) {
        SaveEntry placed = placed_start(p, e, &sl);
        if ((bd->flags & F_SAVE_LINE) != 0 && placed.value != bd->sstart[e].value) {
            *why = "a piece that reads the lines of the save stack was placed on other lines";
            return false;
        }
        entry_vec_push(&C->tmp, &placed);
    }
    if (!stack_step(C, bd->low, C->tmp.e, (uint32_t)C->tmp.n, why)) {
        return false;
    }
    for (uint32_t e = 0; e < bd->nend; ++e) {
        SaveEntry moved = relocate(bd, &bd->send[e], unit_line);
        entry_vec_push(&C->cur, &moved);
    }
    for (uint32_t x = 0; x < bd->nvops; ++x) {
        compose_vop(C, &bd->vops[x]);
    }
    for (uint32_t x = 0; x < bd->nmade; ++x) {
        Value value = (Value)bd->made[x].offset + 1;
        if (!bd->made[x].absolute) {
            value = (Value)(unit_line - C->first_line + bd->made[x].offset) + 1;     /* (from the span's first line) */
        }
        compose_mark(C, bd->made[x].id, value, bd->made[x].absolute);
    }
    if ((bd->flags & F_USES_LINE) != 0) {
        sp->uses_line = true;
    }
    if ((bd->flags & F_SAVE_LINE) != 0) {
        sp->save_line = true;
    }
    sp->npieces += 1;
    return true;
}

/* Level-1 span t, whose first unit is on line `unit_line` (its end entries and marks move with it from t->line). */
static bool compose_span(Composer *C, const Span *t, long unit_line, const char **why) {
    Span *sp = C->sp;
    long shift = unit_line - t->line;
    for (uint32_t x = 0; x < t->nw; ++x) {
        if (C->drop_one) {
            C->drop_one = false;
            continue;                       /* fault spancompose: a write of the level-1 span is lost */
        }
        const WriteRec *w = &t->w[x];
        compose_write(C, w->cell, w->old_v, w->old_l, w->new_v, w->new_l);
    }
    if (!stack_step(C, t->low, t->s_in, t->n_in, why)) {
        return false;
    }
    for (uint32_t e = 0; e < t->n_out; ++e) {
        SaveEntry moved = span_entry_moved(&t->s_out[e], shift);
        entry_vec_push(&C->cur, &moved);
    }
    for (uint32_t x = 0; x < t->nvops; ++x) {
        compose_vop(C, &t->vops[x]);
    }
    for (uint32_t x = 0; x < t->nmarks; ++x) {
        Value value = t->marks[x].value;
        if (!t->marks[x].absolute) {
            value = t->marks[x].value + (Value)(unit_line - C->first_line);
        }
        compose_mark(C, t->marks[x].id, value, t->marks[x].absolute);
    }
    if (t->uses_line) {
        sp->uses_line = true;
    }
    if (t->save_line) {
        sp->save_line = true;
    }
    sp->npieces += t->npieces;
    C->from_spans = true;
    return true;
}

static int cell_order(const void *x, const void *y) {
    Cell a = *(const Cell *)x;
    Cell b = *(const Cell *)y;
    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

/* The value a piece of a run finds in a cell the pieces before it wrote (compose_pmacros): the last write's, kept in a list of the
 * macros read whole. */
typedef struct {
    Cell cell;
    Value value;
    bool written;
} PMacroAt;

/* The macros the pieces of the `n` units read whole (5.60), and the bodies they read. A macro a piece reads whole before any piece of
 * the run writes it is read with the body it has where the run begins: it goes into Span.pmacros, each once, and its control
 * sequences are looked up where the span is tried. One a piece before writes is read with the body that piece left, whatever the
 * span finds: its control sequences go into Span.pcells (and where that value is no macro, the span is d_blind). Every piece is looked
 * at in order, those inside a level-1 span that is a step too. */
static void compose_pmacros(Composer *C, const Unit *units, size_t n) {
    Span *sp = C->sp;
    TexState *s = C->R->s;
    size_t nproj = 0;
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            nproj += u->pc[k].body->nproj;
        }
    }
    if (nproj == 0) {
        return;
    }
    PMacroAt *at = xmalloc((nproj + 1) * sizeof *at);
    size_t nat = 0;
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            const Body *bd = u->pc[k].body;
            for (uint32_t x = 0; x < bd->nproj; ++x) {
                bool listed = false;
                for (size_t m = 0; m < nat && !listed; ++m) {
                    listed = at[m].cell == bd->projs[x].cell;
                }
                if (!listed) {
                    at[nat].cell = bd->projs[x].cell;
                    at[nat].value = 0;
                    at[nat].written = false;
                    nat += 1;
                }
            }
        }
    }
    sp->pmacros = xmalloc((nat + 1) * sizeof *sp->pmacros);
    Cell *pcells = NULL;
    size_t npcells = 0;
    size_t pcap = 0;
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            const Piece *pc = &u->pc[k];
            const Body *bd = pc->body;
            for (uint32_t x = 0; x < bd->nproj; ++x) {
                const PMacroAt *m = NULL;
                for (size_t y = 0; y < nat && m == NULL; ++y) {
                    if (at[y].cell == bd->projs[x].cell) {
                        m = &at[y];
                    }
                }
                if (!m->written) {
                    bool listed = false;
                    for (uint32_t y = 0; y < sp->npmacros && !listed; ++y) {
                        listed = sp->pmacros[y] == m->cell;
                    }
                    if (!listed) {
                        sp->pmacros[sp->npmacros] = m->cell;
                        sp->npmacros += 1;
                    }
                    continue;
                }
                if (MEANING_CMD(m->value) < CMD_CALL || MEANING_CMD(m->value) > CMD_LONG_OUTER_CALL) {
                    sp->d_blind = true;
                    continue;
                }
                const TokList *list = toktab_get(s, (uint32_t)MEANING_OPERAND(m->value));
                for (uint32_t t = 0; t < list->length; ++t) {
                    Token tok = list->tokens[t];
                    if (!TOK_IS_CS(tok)) {
                        continue;
                    }
                    pcells = xgrow(pcells, &pcap, npcells + 1, sizeof *pcells, 64);
                    pcells[npcells] = CELL(REGION_MEANING, TOK_CS_ID(tok));
                    npcells += 1;
                }
            }
            for (uint32_t x = 0; x < bd->nwrites; ++x) {
                for (size_t y = 0; y < nat; ++y) {
                    if (at[y].cell == bd->writes[x].cell) {
                        at[y].value = placement_new(pc, x);
                        at[y].written = true;
                    }
                }
            }
        }
    }
    free(at);
    if (npcells > 1) {
        qsort(pcells, npcells, sizeof *pcells, cell_order);
    }
    size_t unique = 0;
    for (size_t x = 0; x < npcells; ++x) {
        if (unique > 0 && pcells[unique - 1] == pcells[x]) {
            continue;
        }
        pcells[unique] = pcells[x];
        unique += 1;
    }
    if (unique > 0) {
        sp->pcells = cells_encode(pcells, unique, &sp->npcells_bytes);
        sp->npcells = (uint32_t)unique;
    }
    free(pcells);
}

/* Whether no control sequence of the bodies of macros span sp's pieces wrote and then read whole (Span.pcells) is in D.
 *
 * The span's reads (Span.cmask, or the hot pieces' keys) are not enough for these names, and this lookup is the only test that
 * stands for them. A piece's keys are those of the run that made its body, and a READ_PROJ record lets the piece be placed where the
 * macro has another body than the one it was made with: projs_hold works the record out again on the body there is, and keeps the
 * piece where the arguments and the \ifx outcomes come out the same. A piece made with the body it reads holds keys on its names
 * (the matching's reads of their kinds, the \ifx's reads of the tokens it compares), which the span's reads test; a piece placed so
 * holds none on the names of the body it now sits after. So in the timeline a span is composed from, a piece may read whole a body
 * that a piece before it wrote and whose names it never read: made with `\def\pl{a w}` before it, the reader `\expandafter\pq\pl`
 * (whose \ifx looks at the body's first token) was placed after `\def\pl{\ko w}` where \ko meant a, and the piece that writes \pl
 * reads \ko for its kind alone. When \ko then means another macro, no read of the span looks at what the reader's \ifx depends on,
 * and only these names refuse the span; the reader replayed alone is refused by proj_needs_test, which looks up the names of the
 * body there is (as macros_clear_of_d does for a body no piece before writes). test_core_incremental's
 * test_a_span_looks_up_the_names_of_a_body_its_reader_was_not_made_with builds that case, and the --dwrites fuzz parts make it
 * (pl_swap, then ko_after_swap); without the lookup (fault spanpcells) the warm log differs from the cold one. */
static bool pcells_clear_of_d(Rec *R, const Span *sp, const char **why) {
    DSet *d = &R->d;
    size_t at = 0;
    Cell cell = 0;
    while (cells_decode_next(sp->pcells, sp->npcells_bytes, &at, &cell)) {
        if (d->bucket[d_bucket(cell)] == 0) {
            continue;
        }
        if (d_find(d, cell) != NULL) {
            *why = "a control sequence of a macro written and then read whole is in D";
            return false;
        }
    }
    return true;
}

/* Both hot and frozen spans observe reads before the first write. Relative writes do not
 * hide later reads: any read of such a cell refuses reuse when the cell is in D. */
static uint8_t span_reads(uint8_t mask, uint8_t reads, bool relative) {
    if (relative && reads != 0) {
        return mask | CM_REFUSE;
    }
    if ((mask & CM_WRITE) == 0) {
        return mask | reads;
    }
    return mask;
}

/* Collect each cell's accesses in execution order, a piece's reads before its writes.
 * A stable sort by cell preserves that order without encoding piece numbers or read kinds. */
static void compose_input_set(Composer *C, const Unit *units, size_t n) {
    Span *sp = C->sp;
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            count += (size_t)u->pc[k].body->nreads + u->pc[k].body->nwrites;
        }
    }
    uint64_t *keys = xmalloc((count + 1) * sizeof *keys);
    size_t m = 0;
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            const Body *bd = u->pc[k].body;
            for (uint32_t x = 0; x < bd->nreads; ++x) {
                Cell cell = (Cell)((bd->reads[x] & ~READ_FLAGS) >> 1);
                keys[m] = ((uint64_t)cell << 32) | read_key_mask(bd->reads[x]);
                m += 1;
            }
            for (uint32_t x = 0; x < bd->nwrites; ++x) {
                keys[m] = ((uint64_t)bd->writes[x].cell << 32) | CM_WRITE;
                m += 1;
            }
        }
    }
    sort_cell_accesses(keys, m);
    Cell *cells = xmalloc((m + 1) * sizeof *cells);
    uint8_t *cmask = xmalloc(m + 1);
    size_t unique = 0;
    size_t x = 0;
    while (x < m) {
        Cell cell = (Cell)(keys[x] >> 32);
        uint8_t mask = 0;
        bool relative = cell_relative(cell);
        while (x < m && (Cell)(keys[x] >> 32) == cell) {
            uint8_t access = (uint8_t)keys[x];
            if (access == CM_WRITE) {
                mask |= CM_WRITE;
            } else {
                mask = span_reads(mask, access, relative);
            }
            x += 1;
        }
        cells[unique] = cell;
        cmask[unique] = mask;
        unique += 1;
        CellRegion region = CELL_REGION(cell);
        if (region == REGION_FILE || region == REGION_LINE) {
            sp->reads_files = true;
        }
    }
    sp->cells = cells_encode(cells, unique, &sp->ncells_bytes);
    sp->ncells = (uint32_t)unique;
    sp->cmask = xrealloc(cmask, unique + 1);
    free(keys);
    free(cells);
}

static void composer_free(Composer *C) {
    free(C->in.e);
    free(C->cur.e);
    free(C->tmp.e);
}

/* The level-1 span of the kept timeline that begins at old unit j, or NULL. */
static Span *span_starting(const Rec *R, size_t j) {
    size_t lo = 0;
    size_t hi = R->nspans;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (R->spans[mid].first < j) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < R->nspans && R->spans[lo].first == j) {
        return R->spans[lo].sp;
    }
    return NULL;
}

/* What a composition does besides the effect: the steps a level-1 span of the kept timeline that lies inside the run (its effect
 * instead of its pieces), the input set (owned), and (a rewind's level-1 span) the check that every cell written is what the last
 * write left, the state standing where the units end. */
enum { COMPOSE_WITH_SPANS = 1, COMPOSE_INPUT_SET = 2, COMPOSE_STATE = 4 };

/* Composes the `n` units (followed by `next`) into span sp (empty, its level set): the steps, then what the whole run gives.
 * `first_index`: the place of the first unit in the kept timeline (COMPOSE_WITH_SPANS: where its level-1 spans are found). The units
 * are looked at first (plain, following one another in one file over one frame), then the scalars (units_scalars). False (with why)
 * when they cannot be summarised. A level-2 span keeps the transcript of the pieces (a level-1 span's units keep theirs). */
static bool span_compose_units(Rec *R, const Unit *units, size_t n, const Unit *next, size_t first_index, Span *sp, unsigned what,
                               const char **why) {
    TexState *s = R->s;
    const Unit *first = &units[0];
    const Unit *last = &units[n - 1];
    if (first->src_start > last->src_end) {
        *why = "its bytes are not in order";
        return false;
    }
    size_t nwrites = 0;
    size_t ntr = 0;
    uint32_t loop_keep = 0;
    if (first->loop != NULL) {
        loop_keep = first->loop->nlv;
    }
    Conds *cond_in = NULL;
    Conds *cond_out = NULL;
    for (size_t i = 0; i < n; ++i) {
        const Unit *u = &units[i];
        if (!span_unit_plain(u, sp->level)) {
            *why = "a unit that is not plain";
            return false;
        }
        uint32_t keep = 0;
        if (u->loop != NULL) {
            keep = u->loop_keep;
        }
        if (keep < loop_keep) {
            loop_keep = keep;               /* (the levels of the first unit's stack still there where unit i ends: 5.93) */
        }
        if (u->cond_reads) {
            /* the conditionals open: those the first unit that looks at them begins on (the units before it end on the stack they
             * begin on), each such unit beginning on those the one before left, and those the last leaves (5.49) */
            if (cond_out != NULL && !conds_same(cond_out, u->cond_in)) {
                *why = "conditional stacks that do not follow one another";
                return false;
            }
            if (cond_in == NULL) {
                cond_in = u->cond_in;
            }
            cond_out = u->cond_out;
        }
        const Unit *after = next;
        if (i + 1 < n) {
            after = &units[i + 1];
        }
        if (i + 1 < n && (after->src_start != u->src_end || after->line < u->line)) {
            *why = "units that do not follow one another";
            return false;
        }
        if (sp->level == 2 && !frame_same(u->frame, next->frame)) {
            *why = "units that do not begin in the same file over the same levels";       /* (a span ends with its file) */
            return false;
        }
        for (uint32_t k = 0; k < u->np; ++k) {
            const Body *bd = u->pc[k].body;
            if (!span_body_plain(bd)) {
                *why = "a piece that is not plain";
                return false;
            }
            nwrites += bd->nwrites;
            ntr += bd->ntr;
            for (uint32_t x = 0; x < bd->nvops; ++x) {
                if (bd->vops[x].item != NULL && bd->vops[x].item->kind == PI_PAGE) {
                    sp->pages += 1;
                }
            }
        }
    }
    if (!units_scalars(units, n, next, why)) {
        return false;
    }
    Composer C;
    memset(&C, 0, sizeof C);
    C.R = R;
    C.sp = sp;
    C.first_line = first->line;
    C.drop_one = (what & COMPOSE_WITH_SPANS) != 0 && FAULT2(FAULT2_SPANCOMPOSE);
    span_map_reset(R, nwrites);
    bool ok = true;
    size_t i = 0;
    while (ok && i < n) {
        Span *t = NULL;
        if ((what & COMPOSE_WITH_SPANS) != 0) {
            t = span_starting(R, first_index + i);
        }
        if (t != NULL && t->built && t->ok && i + t->nunits <= n) {
            ok = compose_span(&C, t, units[i].line, why);
            i += t->nunits;
            continue;
        }
        const Unit *u = &units[i];
        for (uint32_t k = 0; ok && k < u->np; ++k) {
            ok = compose_piece(&C, &u->pc[k], u->line, why);
        }
        i += 1;
    }
    if (!ok) {
        composer_free(&C);
        return false;
    }
    /* the cells that came back to where they began are left out; with COMPOSE_STATE (a rewind has undone the units after the run)
     * every cell is where the run left it */
    uint32_t kept = 0;
    for (uint32_t x = 0; x < sp->nw; ++x) {
        WriteRec w = sp->w[x];
        if ((what & COMPOSE_STATE) != 0 && (cell_peek(s, w.cell) != w.new_v || level_peek(s, w.cell) != w.new_l)) {
            *why = "a cell is not what its last write left";
            composer_free(&C);
            return false;
        }
        if (w.old_v == w.new_v && w.old_l == w.new_l) {
            continue;
        }
        sp->w[kept] = w;
        kept += 1;
    }
    sp->nw = kept;
    sp->n_in = (uint32_t)C.in.n;
    sp->s_in = xmalloc((C.in.n + 1) * sizeof *sp->s_in);
    if (C.in.n > 0) {
        memcpy(sp->s_in, C.in.e, C.in.n * sizeof *C.in.e);
    }
    sp->n_out = (uint32_t)C.cur.n;
    sp->s_out = xmalloc((C.cur.n + 1) * sizeof *sp->s_out);
    if (C.cur.n > 0) {
        memcpy(sp->s_out, C.cur.e, C.cur.n * sizeof *C.cur.e);
    }
    for (uint32_t x = 0; x < sp->n_in; ++x) {
        if (sp->s_in[x].kind == SAVE_BOUNDARY) {
            sp->n_in_bounds += 1;
        }
    }
    compose_pmacros(&C, units, n);
    if ((what & COMPOSE_INPUT_SET) != 0) {
        compose_input_set(&C, units, n);
    }
    if (sp->level == 2) {
        sp->tr = xmalloc(ntr + 1);
        for (size_t i = 0; i < n; ++i) {
            for (uint32_t k = 0; k < units[i].np; ++k) {
                const Body *bd = units[i].pc[k].body;
                if (bd->ntr > 0) {
                    memcpy(sp->tr + sp->ntr, bd->tr, bd->ntr);
                }
                sp->ntr += bd->ntr;
            }
        }
    }
    sp->in = first->start;
    sp->out = next->start;
    sp->hist_in = first->history;
    sp->hist_out = next->history;
    sp->failed_in = first->failed;
    sp->failed_out = next->failed;
    sp->line = first->line;
    sp->end_lines = next->line - first->line;
    sp->loop_keep = loop_keep;
    sp->cond_in = cond_in;
    sp->cond_out = cond_out;
    sp->max_print_line = s->max_print_line;
    if (C.from_spans) {
        sp->built = true;               /* (a mark for span_compose: composed from level-1 spans) */
    }
    composer_free(&C);
    return true;
}

/* Units [a, b) of the kept timeline composed into span sp (span_compose_units). */
static bool span_compose_run(Rec *R, size_t a, size_t b, Span *sp, unsigned what, const char **why) {
    if (b >= R->nunits) {
        *why = "no unit after it";
        return false;
    }
    return span_compose_units(R, R->units + a, b - a, &R->units[b], a, sp, what, why);
}

/* ---- level 2: composed by the idle pass ---- */

static int write_order(const void *x, const void *y) {
    const WriteRec *a = x;
    const WriteRec *b = y;
    if (a->cell < b->cell) {
        return -1;
    }
    if (a->cell > b->cell) {
        return 1;
    }
    return 0;
}

/* Two compositions of one run are the same span (5.92): from its level-1 spans and from its units (paranoid mode), or from its units
 * read back from the far store and the span (span_descend); `input_set`: their input sets too. */
static const char *spans_differ(const Span *x, const Span *y, bool input_set) {
    if (x->nw != y->nw) {
        return "the number of cells written";
    }
    WriteRec *wx = xmalloc(((size_t)x->nw + 1) * sizeof *wx);
    WriteRec *wy = xmalloc(((size_t)y->nw + 1) * sizeof *wy);
    if (x->nw > 0) {
        memcpy(wx, x->w, x->nw * sizeof *wx);
        memcpy(wy, y->w, y->nw * sizeof *wy);
    }
    qsort(wx, x->nw, sizeof *wx, write_order);
    qsort(wy, y->nw, sizeof *wy, write_order);
    bool same = true;
    for (uint32_t i = 0; i < x->nw && same; ++i) {
        same = wx[i].cell == wy[i].cell && wx[i].old_v == wy[i].old_v && wx[i].new_v == wy[i].new_v;
        if (same) {
            same = wx[i].old_l == wy[i].old_l && wx[i].new_l == wy[i].new_l;
        }
    }
    free(wx);
    free(wy);
    if (!same) {
        return "a cell written";
    }
    if (x->low != y->low || x->n_in != y->n_in || x->n_out != y->n_out) {
        return "the save stack";
    }
    for (uint32_t i = 0; i < x->n_in; ++i) {
        if (!entry_same(&x->s_in[i], &y->s_in[i])) {
            return "an entry of the save stack where it begins";
        }
    }
    for (uint32_t i = 0; i < x->n_out; ++i) {
        if (!entry_same(&x->s_out[i], &y->s_out[i])) {
            return "an entry of the save stack where it ends";
        }
    }
    if (x->nvops != y->nvops) {
        return "the output operations";
    }
    for (uint32_t i = 0; i < x->nvops; ++i) {
        const VOp *a = &x->vops[i];
        const VOp *b = &y->vops[i];
        if (a->item != b->item || a->is_new != b->is_new || a->vfile != b->vfile || a->n != b->n) {
            return "an output operation";
        }
        if (a->n > 0 && memcmp(a->bytes, b->bytes, a->n) != 0) {
            return "an output operation's bytes";
        }
    }
    if (x->nmarks != y->nmarks) {
        return "the line marks";
    }
    for (uint32_t i = 0; i < x->nmarks; ++i) {
        if (x->marks[i].id != y->marks[i].id || x->marks[i].value != y->marks[i].value || x->marks[i].absolute != y->marks[i].absolute) {
            return "a line mark";
        }
    }
    if (x->uses_line != y->uses_line || x->save_line != y->save_line || x->d_blind != y->d_blind || x->npieces != y->npieces) {
        return "what its pieces look at";
    }
    if (x->npmacros != y->npmacros) {
        return "the macros its pieces read whole";
    }
    if (x->npcells != y->npcells || x->npcells_bytes != y->npcells_bytes) {
        return "the bodies its pieces wrote and read whole";
    }
    if (x->npcells_bytes > 0 && memcmp(x->pcells, y->pcells, x->npcells_bytes) != 0) {
        return "the bodies its pieces wrote and read whole";
    }
    if (x->ntr != y->ntr || (x->ntr > 0 && memcmp(x->tr, y->tr, x->ntr) != 0)) {
        return "the transcript";
    }
    if (!input_set) {
        return NULL;
    }
    if (x->ncells != y->ncells || x->ncells_bytes != y->ncells_bytes) {
        return "the input set";
    }
    if (x->ncells_bytes > 0 && memcmp(x->cells, y->cells, x->ncells_bytes) != 0) {
        return "the input set";
    }
    if ((x->cmask == NULL) != (y->cmask == NULL)) {
        return "how its pieces read the cells of the input set";
    }
    if (x->cmask != NULL && x->ncells > 0 && memcmp(x->cmask, y->cmask, x->ncells) != 0) {
        return "how its pieces read the cells of the input set";
    }
    return NULL;
}

/* The output operations of an owned span copied (name and bytes its own, the item held), and the holders of its values and entries
 * taken. */
static void span_own(Rec *R, Span *sp) {
    TexState *s = R->s;
    for (uint32_t x = 0; x < sp->nvops; ++x) {
        VOp *c = &sp->vops[x];
        const VOp v = *c;
        c->name = NULL;
        c->bytes = NULL;
        if (v.name != NULL) {
            size_t length = strlen(v.name);
            c->name = xmalloc(length + 1);
            memcpy(c->name, v.name, length + 1);
        }
        if (v.n > 0) {
            c->bytes = xmalloc(v.n);
            memcpy(c->bytes, v.bytes, v.n);
        }
        if (v.item != NULL) {
            c->item = pdf_item_retain(v.item);
        }
    }
    for (uint32_t x = 0; x < sp->nw; ++x) {
        toktab_rec_retain(s, val_tok(s, sp->w[x].cell, sp->w[x].old_v));
        toktab_rec_retain(s, val_tok(s, sp->w[x].cell, sp->w[x].new_v));
    }
    for (uint32_t x = 0; x < sp->n_in; ++x) {
        rec_retain_entry(s, &sp->s_in[x]);
    }
    for (uint32_t x = 0; x < sp->n_out; ++x) {
        rec_retain_entry(s, &sp->s_out[x]);
    }
    sp->owned = true;
}

/* A level-2 span of units [a, b) of the kept timeline (5.85), composed from its level-1 spans where they lie inside it (5.92), packed.
 * The state stands at the timeline's end (not positioned): the transcript holds the units' text. NULL, with the reason, when the
 * units cannot be summarised. Paranoid mode and NUTEX_CHECK_SPANS compose it again from the units' pieces alone and stop where the
 * two differ (paranoid mode seldom keeps a level-1 span to compose with: it executes the units after an edit). */
Span *span_compose(Rec *R, size_t a, size_t b, const char **why) {
    Span *sp = span_new(2, (uint32_t)(b - a));
    if (!span_compose_run(R, a, b, sp, COMPOSE_WITH_SPANS | COMPOSE_INPUT_SET, why)) {
        span_free_loose(sp);
        free(sp);
        return NULL;
    }
    bool from_spans = sp->built;
    sp->built = false;
    if (from_spans) {
        R->fz.from_l1 += 1;
    }
    if ((R->paranoid || R->check_spans) && from_spans) {
        Span *units = span_new(2, (uint32_t)(b - a));
        const char *why_units = NULL;
        if (!span_compose_run(R, a, b, units, COMPOSE_INPUT_SET, &why_units)) {
            fprintf(stderr, "NuTeX: PARANOID MISMATCH: units [%zu,%zu) compose from their level-1 spans and not from their pieces (%s)\n",
                    a, b, why_units);
            fflush(stderr);
            exit(99);
        }
        const char *diff = spans_differ(sp, units, true);
        if (diff != NULL) {
            fprintf(stderr, "NuTeX: PARANOID MISMATCH: units [%zu,%zu) composed from their level-1 spans differ from their pieces composed "
                    "(%s)\n", a, b, diff);
            fflush(stderr);
            exit(99);
        }
        span_free_loose(units);
        free(units);
    }
    span_own(R, sp);
    return span_pack(sp);
}

/* ---- level 1: made by a rewind ---- */

/* Builds level-1 span sp of units [a, a + sp->nunits) of the kept timeline, which the rewind has undone down to the end of the units:
 * the state is the one they end in, against which the composition is checked (every cell written holds the value its last write
 * left, and the save stack is the one the units end on). */
static void span_build(Rec *R, size_t a, Span *sp) {
    TexState *s = R->s;
    const char *why = NULL;
    size_t b = a + sp->nunits;
    sp->built = true;
    R->st.l1_built += 1;
    bool ok = span_compose_run(R, a, b, sp, COMPOSE_STATE, &why);
    if (ok && sp->low + sp->n_out != s->save_length) {
        why = "the units do not end on the save stack there is";
        ok = false;
    }
    for (uint32_t e = 0; ok && e < sp->n_out; ++e) {
        if (!entry_same(&sp->s_out[e], &s->save[sp->low + e])) {
            why = "the units do not end on the save stack there is";
            ok = false;
        }
    }
    if (ok) {
        sp->ok = true;
        if (trace_on) {
            fprintf(stderr, "span   old [%zu,%zu): %u pieces, %u cells, %u entries in, %u out\n", a, b, sp->npieces, sp->nw, sp->n_in,
                    sp->n_out);
        }
        return;
    }
    span_free_loose(sp);
    sp->ok = false;
    R->st.l1_refused += 1;
    if (trace_on) {
        fprintf(stderr, "span   old [%zu,%zu) refused: %s\n", a, b, why);
    }
}

/* ---- the cells a placement of a level-2 span keeps (Unit.span_adj) ---- */

static const SpanAdj *adj_of(const SpanAdj *adj, uint32_t nadj, Cell cell) {
    for (uint32_t i = 0; i < nadj; ++i) {
        if (adj[i].cell == cell) {
            return &adj[i];
        }
    }
    return NULL;
}

/* The holders of the token lists the values of `adj` name, taken or given back (a unit holds its cells' values). */
static void span_adj_retain(TexState *s, const SpanAdj *adj, uint32_t nadj) {
    for (uint32_t i = 0; i < nadj; ++i) {
        toktab_rec_retain(s, val_tok(s, adj[i].cell, adj[i].start_v));
        toktab_rec_retain(s, val_tok(s, adj[i].cell, adj[i].end_v));
    }
}

void span_adj_release(TexState *s, const SpanAdj *adj, uint32_t nadj) {
    for (uint32_t i = 0; i < nadj; ++i) {
        toktab_rec_release(s, val_tok(s, adj[i].cell, adj[i].start_v));
        toktab_rec_release(s, val_tok(s, adj[i].cell, adj[i].end_v));
    }
}

void span_adj_count(TexState *s, const SpanAdj *adj, uint32_t nadj, uint32_t *seen) {
    for (uint32_t i = 0; i < nadj; ++i) {
        ++seen[val_tok(s, adj[i].cell, adj[i].start_v)];
        ++seen[val_tok(s, adj[i].cell, adj[i].end_v)];
    }
}

/* The cells a placement keeps, at the values it leaves them (after the span's own writes). */
static void adj_forward(TexState *s, const SpanAdj *adj, uint32_t nadj) {
    for (uint32_t i = 0; i < nadj; ++i) {
        cell_raw_set(s, adj[i].cell, adj[i].end_v, adj[i].end_l);
    }
}

/* ---- applying and undoing ---- */

/* One output operation undone, or done (as part_undo and body_apply do them): an item of the PDF, a new virtual file, or bytes
 * appended to one. */
void vop_back(TexState *s, const VOp *v) {
    if (v->item) {
        pdf_pop(s);
    } else if (v->is_new) {
        vfile_pop(s);
    } else {
        s->vfiles[v->vfile].data.length -= v->n;
    }
}

void vop_forward(TexState *s, const VOp *v) {
    if (v->item) {
        pdf_push(s, pdf_item_retain(v->item));
    } else if (v->is_new) {
        s->vfiles = xrealloc(s->vfiles, (s->vfile_count + 1) * sizeof *s->vfiles);
        VFile *f = &s->vfiles[s->vfile_count];
        s->vfile_count += 1;
        memset(f, 0, sizeof *f);
        f->name = xstrdup(v->name);
    } else {
        strbuf_append_bytes(&s->vfiles[v->vfile].data, v->bytes, v->n);
    }
}

static void span_vops_back(TexState *s, const Span *sp) {
    for (uint32_t i = sp->nvops; i-- > 0;) {
        vop_back(s, &sp->vops[i]);
    }
}

static void span_vops_forward(TexState *s, const Span *sp) {
    uint32_t n = sp->nvops;
    if (FAULT(FAULT_SPANITEM) && n > 0) {
        n -= 1;
    }
    for (uint32_t i = 0; i < n; ++i) {
        vop_forward(s, &sp->vops[i]);
    }
}

/* Start entry i of span sp as a placement found it: `sl`, the lines of its group boundaries (NULL: the span's own). `*bound` counts
 * the group boundaries passed. */
static SaveEntry span_in_entry(const Span *sp, const long *sl, uint32_t i, uint32_t *bound) {
    SaveEntry e = sp->s_in[i];
    if (e.kind == SAVE_BOUNDARY) {
        if (sl != NULL) {
            e.value = sl[*bound];
        }
        *bound += 1;
    }
    return e;
}

static void span_inconsistent(const char *what, size_t src_start, size_t src_end) {
    fprintf(stderr, "NuTeX: SPAN MISMATCH (source bytes %zu..%zu): %s\n", src_start, src_end, what);
    fflush(stderr);
    exit(99);
}

/* Undoes span sp whose first unit is on line `line`, placed on the start-entry lines `sl` (NULL: its own) with the cells `adj` at
 * the placement's own values: the state, which must be the one the placement ends in (its cells, the save stack above its low depth),
 * goes back to where it begins. The transcript and the scalars are the caller's, as for body_undo. */
static void span_back(Rec *R, const Span *sp, long line, const long *sl, const SpanAdj *adj, uint32_t nadj, size_t src_start,
                      size_t src_end) {
    TexState *s = R->s;
    for (uint32_t i = 0; i < sp->nw; ++i) {
        const WriteRec *w = &sp->w[i];
        Value end_v = w->new_v;
        uint32_t end_l = w->new_l;
        const SpanAdj *a = adj_of(adj, nadj, w->cell);
        if (a != NULL) {
            end_v = a->end_v;
            end_l = a->end_l;
        }
        if (cell_peek(s, w->cell) != end_v || level_peek(s, w->cell) != end_l) {
            span_inconsistent("a cell is not what the span left", src_start, src_end);
        }
    }
    for (uint32_t i = 0; i < nadj; ++i) {
        if (cell_peek(s, adj[i].cell) != adj[i].end_v || level_peek(s, adj[i].cell) != adj[i].end_l) {
            span_inconsistent("a cell is not what the span left", src_start, src_end);
        }
    }
    if (s->save_length != sp->low + sp->n_out) {
        span_inconsistent("the save stack does not end where the span ends", src_start, src_end);
    }
    long shift = line - sp->line;
    for (uint32_t i = 0; i < sp->n_out; ++i) {
        SaveEntry e = span_entry_moved(&sp->s_out[i], shift);
        if (!entry_same(&s->save[sp->low + i], &e)) {
            span_inconsistent("an entry of the save stack is not the one the span left", src_start, src_end);
        }
    }
    span_vops_back(s, sp);
    for (uint32_t i = 0; i < sp->nw; ++i) {
        const WriteRec *w = &sp->w[i];
        if (FAULT(FAULT_SPANOLD) && i + 1 == sp->nw) {
            continue;                       /* fault: one cell keeps the value of the span's end */
        }
        uint32_t level = w->old_l;
        if (FAULT(FAULT_SPANLEVEL)) {
            level = w->new_l;
        }
        cell_raw_set(s, w->cell, w->old_v, level);
    }
    for (uint32_t i = 0; i < nadj; ++i) {
        cell_raw_set(s, adj[i].cell, adj[i].start_v, adj[i].start_l);
    }
    uint32_t n = sp->n_in;
    if (FAULT(FAULT_SPANSAVE) && n > 0) {
        n -= 1;
    }
    SaveStep step;
    save_step_begin(s, sp->low, &step);
    uint32_t bound = 0;
    for (uint32_t i = 0; i < n; ++i) {
        SaveEntry e = span_in_entry(sp, sl, i, &bound);
        save_step(s, &step, &e);
    }
    save_step_end(s, &step);
}

/* Transcript `tr` laid out onto the state's from the columns there, which move to where it ends (as body_transcript_apply lays out a
 * body's). */
static void span_lay(TexState *s, const uint8_t *tr, size_t n) {
    int file_off = s->file_offset;
    int term_off = s->term_offset;
    if (!rec_transcript_lay(s, &s->logbuf, &file_off, &term_off, tr, n)) {
        tex_fatal(s, "internal error: a damaged transcript in a span");
    }
    s->file_offset = file_off;
    s->term_offset = term_off;
}

/* The scalars span sp leaves, but for the columns, which are where its transcript laid out from the columns found ends. */
static void span_scal_out(TexState *s, const Span *sp) {
    int file_off = s->file_offset;
    int term_off = s->term_offset;
    scal_set(s, &sp->out);
    s->file_offset = file_off;
    s->term_offset = term_off;
}

/* Applies span sp to the state (cells, save stack, output), from where its first unit begins on line `line`. */
static void span_state_forward(Rec *R, const Span *sp, long line) {
    TexState *s = R->s;
    long shift = line - sp->line;
    for (uint32_t i = 0; i < sp->nw; ++i) {
        const WriteRec *w = &sp->w[i];
        cell_raw_set(s, w->cell, w->new_v, w->new_l);
    }
    SaveStep step;
    save_step_begin(s, sp->low, &step);
    for (uint32_t i = 0; i < sp->n_out; ++i) {
        SaveEntry e = span_entry_moved(&sp->s_out[i], shift);
        save_step(s, &step, &e);
    }
    save_step_end(s, &step);
    span_vops_forward(s, sp);
}

/* Undoes unit u, which stands for a level-2 span (the rewind, an abandoned build). */
void span_unit_undo(Rec *R, const Unit *u) {
    span_back(R, u->span, u->line, u->span_sl, u->span_adj, u->nadj, u->src_start, u->src_end);
    R->st.l2_undone += 1;
}

/* Applies unit u of the kept timeline, which stands for a level-2 span (state_forward: an abandoned build left the state before it):
 * cells, save stack, output, transcript, scalars, history, as the span leaves them. */
void span_unit_apply(Rec *R, const Unit *u) {
    TexState *s = R->s;
    const Span *sp = u->span;
    span_state_forward(R, sp, u->line);
    adj_forward(s, u->span_adj, u->nadj);
    span_lay(s, sp->tr, sp->ntr);
    span_scal_out(s, sp);
    s->history = sp->hist_out;
    s->failed = sp->failed_out;
}

/* The old timeline moves past unit j, which stands for a level-2 span, without running it (skip_old): D takes the values the span
 * leaves there, the shadow of the old save stack the entries it ends with. */
void span_skip(Rec *R, size_t j) {
    const Unit *u = &R->units[j];
    const Span *sp = u->span;
    long shift = u->line - sp->line;
    for (uint32_t i = 0; i < sp->nw && !FAULT(FAULT_DSKIP); ++i) {
        const SpanAdj *a = adj_of(u->span_adj, u->nadj, sp->w[i].cell);
        if (a != NULL) {
            continue;                       /* (below: the placement's own value) */
        }
        d_skip_write(R, sp->w[i].cell, sp->w[i].new_v, sp->w[i].new_l);
    }
    for (uint32_t i = 0; i < u->nadj && !FAULT(FAULT_DSKIP); ++i) {
        d_skip_write(R, u->span_adj[i].cell, u->span_adj[i].end_v, u->span_adj[i].end_l);
    }
    shadow_truncate(R, sp->low);
    for (uint32_t i = 0; i < sp->n_out; ++i) {
        SaveEntry e = span_entry_moved(&sp->s_out[i], shift);
        shadow_push(R, &e);
    }
    eq_extend(R, sp->low);
    R->st.l2_skipped += 1;
    if (trace_on) {
        fprintf(stderr, "skip   span %zu [%zu,%zu) %u units D %zu\n", j, u->src_start, u->src_end, sp->nunits, R->d.count);
    }
}

/* ---- the test against D (5.60, 5.68) ----
 *
 * A span is replayed with D non-empty where its units replayed one by one would each be replayed (replay_unit: no piece reads a cell
 * D holds there), and it then leaves what they would leave. Replayed one by one, a piece that writes a cell of D takes it out of D:
 * it sets the cell to the old timeline's value (a virtual file's content cell excepted: an append is relative, and the cell stays in
 * D with the old timeline's new value, rec_fold). So a cell of D that no piece reads before a piece writes it (and a virtual
 * file's that no piece reads at all) does not refuse the span: the span is replayed, each such cell left where its units would leave
 * it (the old timeline's value after them, or for a virtual file the chain of the span's appends from the value found), and D takes
 * the change. The placement that results begins and ends at other values of those cells than the span's own, which it keeps:
 * the copies of a level-1 span's units get the overrides a piece replayed alone gets (placements_adjust), the unit copy of a level-2
 * span the cells (Unit.span_adj). Conservative otherwise: a read in D refuses the span whatever the read's kind (a comparison, a
 * kind, a level), as does a cell D exempts. */

/* Where a span is replayed: `delta` bytes and `dline` lines from where its units are in the kept timeline, `shift` lines from where it
 * was made (its end entries and line marks are relative to that); `lines_same`: the save stack it begins on is its placement's, lines
 * and all; `lines`: for a level-2 span, the lines of the group boundaries among its start entries as found here, or NULL when they are
 * its own (its copy keeps them: its undo pushes them back). `dw`: the cells of D its pieces write before they read them, with the
 * values the span leaves them at here; `adj` (a level-2 span): the cells its copy begins or ends at other values than the span's own,
 * at most SPAN_ADJ_MAX, holding nothing until the copy takes them. */
typedef struct {
    Cell cell;
    Value start_v, end_v, old_v;        /* here before the span, here after it, and in the old timeline after it */
    uint32_t start_l, end_l, old_l;
    bool relative;                      /* a relative cell (cell_relative): it stays in D unless the two ends are the same */
} SpanDWrite;

typedef struct {
    long delta, dline, shift;
    bool lines_same;
    long *lines;
    SpanDWrite dw[SPAN_ADJ_MAX];
    uint32_t ndw;
    SpanAdj *adj;
    uint32_t nadj;
} SpanFit;

static void fit_free(SpanFit *fit) {
    free(fit->lines);
    fit->lines = NULL;
    free(fit->adj);
    fit->adj = NULL;
    fit->nadj = 0;
}

/* A cell of D the span's pieces have, put once into fit->dw (only the cell yet); false when there are more than SPAN_ADJ_MAX. */
static bool dw_note(SpanFit *fit, Cell cell) {
    for (uint32_t i = 0; i < fit->ndw; ++i) {
        if (fit->dw[i].cell == cell) {
            return true;
        }
    }
    if (fit->ndw == SPAN_ADJ_MAX) {
        return false;
    }
    memset(&fit->dw[fit->ndw], 0, sizeof fit->dw[fit->ndw]);
    fit->dw[fit->ndw].cell = cell;
    fit->ndw += 1;
    return true;
}

/* The cells of D body bd reads (with any flag) or writes, noted in fit->dw, looking at every key. `values`: false leaves its reads of
 * values out (the fault spandread). False when there are too many. */
static bool body_d_cells_by_keys(Rec *R, const Body *bd, bool values, SpanFit *fit) {
    DSet *d = &R->d;
    const uint32_t *bucket = d->bucket;
    for (uint32_t x = 0; x < bd->nreads; ++x) {
        uint64_t key = bd->reads[x];
        if (!values && (key & READ_FLAGS) == 0) {
            continue;
        }
        Cell cell = (Cell)((key & ~READ_FLAGS) >> 1);
        if (bucket[d_bucket(cell)] == 0) {
            continue;
        }
        if (d_find(d, cell) != NULL && !dw_note(fit, cell)) {
            return false;
        }
    }
    for (uint32_t x = 0; x < bd->nwrites; ++x) {
        Cell cell = bd->writes[x].cell;
        if (bucket[d_bucket(cell)] == 0) {
            continue;
        }
        if (d_find(d, cell) != NULL && !dw_note(fit, cell)) {
            return false;
        }
    }
    return true;
}

/* The same cells from the filter of the body's cells (5.68): each of the `ndcells` cells of D is looked up in it, and a cell it lets
 * through is searched for in the reads and writes. The scan of every key read about 50 MB of bodies in the second pass of a reflow of
 * 4,096 paragraphs, from memory nothing had touched since the pass before (7 ms of 21). A body without a filter, or with fewer keys
 * than D has cells, is looked at key by key; so is every body where values are left out (the fault spandread). Paranoid mode looks
 * both ways and stops where they differ. */
static bool body_d_cells(Rec *R, Body *bd, bool values, const Cell *dcells, size_t ndcells, SpanFit *fit) {
    size_t keys = (size_t)bd->nreads + bd->nwrites;
    if (values && ndcells && keys >= ndcells && bd->cfilter == NULL) {
        body_filter_make(bd);
    }
    if (!values || !body_filter_valid(bd) || keys < ndcells) {
        return body_d_cells_by_keys(R, bd, values, fit);
    }
    uint32_t before = fit->ndw;
    bool room = true;
    for (size_t i = 0; i < ndcells && room; ++i) {
        Cell cell = dcells[i];
        if (!body_filter_passes(bd, cell)) {
            continue;
        }
        if (body_holds_cell(bd, cell)) {
            room = dw_note(fit, cell);
        }
    }
    if (R->paranoid && room) {
        /* (the cells found through the filter, against those found key by key) */
        SpanFit *keyed = xmalloc(sizeof *keyed);
        keyed->ndw = 0;
        bool keyed_room = body_d_cells_by_keys(R, bd, values, keyed);
        bool same = keyed_room;
        for (uint32_t i = 0; i < keyed->ndw && same; ++i) {
            bool found = false;
            for (uint32_t k = 0; k < fit->ndw && !found; ++k) {
                found = fit->dw[k].cell == keyed->dw[i].cell;
            }
            same = found;
        }
        for (uint32_t k = before; k < fit->ndw && same; ++k) {
            bool found = false;
            for (uint32_t i = 0; i < keyed->ndw && !found; ++i) {
                found = keyed->dw[i].cell == fit->dw[k].cell;
            }
            same = found;
        }
        free(keyed);
        if (!same) {
            paranoid_internal("a body's filter of cells and its keys find different cells of D");
        }
    }
    return room;
}

/* The cells of D, in R->dcells; returns how many. */
static size_t d_cells(Rec *R) {
    DSet *d = &R->d;
    if (d->count > R->dcells_cap) {
        R->dcells_cap = d->count + 64;
        R->dcells = xrealloc(R->dcells, R->dcells_cap * sizeof *R->dcells);
    }
    size_t n = 0;
    for (size_t i = 0; i < d->cap; ++i) {
        if (d->e[i].used != 1) {
            continue;
        }
        R->dcells[n] = d->e[i].cell;
        n += 1;
    }
    return n;
}

/* Whether no control sequence of the macros `pmacros` (read whole by a span's pieces) is in D. The body of each is the one there is
 * now, which no piece of the run changes before it is read and which is the old timeline's, its cell not being in D: its control
 * sequences are those proj_needs_test looks up. */
static bool macros_clear_of_d(Rec *R, const Cell *pmacros, uint32_t npmacros, const char **why) {
    TexState *s = R->s;
    DSet *d = &R->d;
    for (uint32_t i = 0; i < npmacros; ++i) {
        Value meaning = cell_peek(s, pmacros[i]);
        if (MEANING_CMD(meaning) < CMD_CALL || MEANING_CMD(meaning) > CMD_LONG_OUTER_CALL) {
            *why = "a macro read whole is not a macro";
            return false;
        }
        const TokList *list = toktab_get(s, (uint32_t)MEANING_OPERAND(meaning));
        for (uint32_t x = 0; x < list->length; ++x) {
            Token tok = list->tokens[x];
            if (!TOK_IS_CS(tok)) {
                continue;
            }
            Cell cell = CELL(REGION_MEANING, TOK_CS_ID(tok));
            if (d->bucket[d_bucket(cell)] == 0) {
                continue;
            }
            if (d_find(d, cell) != NULL) {
                *why = "a control sequence of a macro read whole is in D";
                return false;
            }
        }
    }
    return true;
}

/* Whether a cell of D the pieces of a span do `mask` with (CM_ bits) holds there for each of them replayed alone (read_fails, before
 * the first write: until then the cell and its entry in D are as the span finds them): its value, level, kind or file length is the one
 * each read accepts. A cell D exempts refuses, as does a read CM_REFUSE names. */
static bool d_cell_holds(Rec *R, Cell cell, uint8_t mask) {
    TexState *s = R->s;
    const DEnt *e = d_find(&R->d, cell);
    if (e == NULL) {
        return true;
    }
    if ((mask & ~CM_WRITE) == 0) {
        return true;
    }
    if (R->d_exempt != NULL && cset_has(R->d_exempt, cell)) {
        return false;
    }
    if (mask & CM_REFUSE) {
        return false;
    }
    Value now = cell_peek(s, cell);
    if ((mask & CM_VALUE) && now != e->ov && !FAULT2(FAULT2_SPANDHELD)) {
        return false;
    }
    if ((mask & CM_LEVEL) && level_peek(s, cell) != e->ol) {
        return false;
    }
    if ((mask & CM_KIND) && !meaning_kind_plain(now)) {
        return false;
    }
    if ((mask & CM_SKIP) && !meaning_kind_skip(now)) {
        return false;
    }
    if ((mask & CM_FSIZE) && file_size_of(s, now) != file_size_of(s, e->ov)) {
        return false;
    }
    return true;
}

/* What the pieces of hot span sp (at old unit j) do with `cell` (CM_ bits), looking at each piece in order. */
static uint8_t hot_cell_mask(Rec *R, size_t j, const Span *sp, Cell cell) {
    size_t b = j + sp->nunits;
    bool relative = cell_relative(cell);
    uint8_t mask = 0;
    for (size_t i = j; i < b; ++i) {
        const Unit *u = &R->units[i];
        bool values = !(FAULT(FAULT_SPANDREAD) && i + 1 == b);      /* fault: the reads of values of the last unit are left out */
        for (uint32_t k = 0; k < u->np; ++k) {
            const Body *bd = u->pc[k].body;
            if (body_filter_valid(bd) && !body_filter_passes(bd, cell)) {
                continue;                   /* (the piece neither reads nor writes it) */
            }
            uint8_t reads = body_cell_mask(bd, cell, values);
            mask = span_reads(mask, reads, relative);
            if (body_writes_cell(bd, cell)) {
                mask |= CM_WRITE;
            }
        }
    }
    return mask;
}

/* The cells of D hot span sp (at old unit j) reads or writes, each tested as soon as a piece is found to have it, so that a span with
 * a read of D that does not hold is refused there, as a span with any cell of D was before reads were tested (a newpage edit tries
 * many): each must hold here, and fit->dw keeps those the pieces write. */
static bool hot_d_cells(Rec *R, size_t j, const Span *sp, SpanFit *fit, const char **why) {
    size_t ndcells = d_cells(R);
    size_t b = j + sp->nunits;
    bool written[SPAN_ADJ_MAX];
    uint32_t tested = 0;
    for (size_t i = j; i < b; ++i) {
        const Unit *u = &R->units[i];
        bool values = !(FAULT(FAULT_SPANDREAD) && i + 1 == b);      /* fault: the reads of values of the last unit are left out */
        for (uint32_t k = 0; k < u->np; ++k) {
            if (!body_d_cells(R, u->pc[k].body, values, R->dcells, ndcells, fit)) {
                *why = "too many cells of D it reads or writes";
                return false;
            }
            while (tested < fit->ndw) {
                Cell cell = fit->dw[tested].cell;
                uint8_t mask = hot_cell_mask(R, j, sp, cell);
                if (!d_cell_holds(R, cell, mask)) {
                    if (trace_on) {
                        trace_cell(R->s, "  span: the read of", cell, " is in D");
                    }
                    *why = "a cell it reads is in D";
                    return false;
                }
                written[tested] = (mask & CM_WRITE) != 0;
                tested += 1;
            }
        }
    }
    uint32_t kept = 0;
    for (uint32_t c = 0; c < fit->ndw; ++c) {
        if (written[c]) {
            fit->dw[kept] = fit->dw[c];
            kept += 1;
        }
    }
    fit->ndw = kept;
    return true;
}

/* The cells of D that owned span sp's input set holds: each must hold here (d_cell_holds, from Span.cmask); fit->dw notes those its
 * pieces write. */
static bool owned_d_cells(Rec *R, const Span *sp, SpanFit *fit, const char **why) {
    DSet *d = &R->d;
    size_t at = 0;
    Cell cell = 0;
    uint32_t index = 0;
    while (cells_decode_next(sp->cells, sp->ncells_bytes, &at, &cell)) {
        uint32_t here = index;
        index += 1;
        if (d->bucket[d_bucket(cell)] == 0) {
            continue;
        }
        if (d_find(d, cell) == NULL) {
            continue;
        }
        uint8_t mask = CM_REFUSE;
        if (sp->cmask != NULL && here < sp->ncells) {
            mask = sp->cmask[here];
        }
        if (!d_cell_holds(R, cell, mask)) {
            if (trace_on) {
                trace_cell(R->s, "  span: the read of", cell, " is in D");
            }
            *why = "a cell of its input set is in D";
            return false;
        }
        if ((mask & CM_WRITE) && !dw_note(fit, cell)) {
            *why = "too many cells of D it writes";
            return false;
        }
    }
    return true;
}

static const WriteRec *span_write_of(const Span *sp, Cell cell) {
    for (uint32_t x = 0; x < sp->nw; ++x) {
        if (sp->w[x].cell == cell) {
            return &sp->w[x];
        }
    }
    return NULL;
}

/* A relative cell (cell_relative) after span sp, from `from`, as rec_fold gives each piece's. The content of a virtual file: one link of
 * the chain per append of the span, in order. A count: what the span added (its write `w`, from where the span began). */
static Value span_fold(TexState *s, const Span *sp, const WriteRec *w, Value from) {
    if (CELL_REGION(w->cell) != REGION_VFILE) {
        return from + (w->new_v - w->old_v);
    }
    uint32_t file = CELL_INDEX(w->cell);
    Value value = from;
    for (uint32_t i = 0; i < sp->nvops; ++i) {
        const VOp *v = &sp->vops[i];
        if (v->item != NULL || v->is_new || v->vfile != file) {
            continue;
        }
        value = (Value)vchain_intern(s, (uint32_t)value, v->bytes, v->n);
    }
    return value;
}

/* For the cells of D in fit->dw, which span sp at old unit j writes before it reads them: the values here before and after it, and the
 * old timeline's after it (the old unit's placement: its own values where it has them, else the span's last write, else, a cell that
 * came back to where it began, the old timeline's value here, which D holds). For a level-2 span, the cells its copy keeps (fit->adj):
 * those of fit->dw it begins or ends at other values than the span's own, and those the old unit kept that are not in D (found here at
 * the value the old unit began at). False (with why) for an append that left its file as it was, or too many cells. */
static bool span_dw_plan(Rec *R, size_t j, const Span *sp, SpanFit *fit, const char **why) {
    TexState *s = R->s;
    const Unit *u = &R->units[j];
    const SpanAdj *old_adj = NULL;
    uint32_t old_nadj = 0;
    if (sp->kids != SPAN_HOT) {
        old_adj = u->span_adj;
        old_nadj = u->nadj;
    }
    for (uint32_t c = 0; c < fit->ndw; ++c) {
        SpanDWrite *x = &fit->dw[c];
        const WriteRec *w = span_write_of(sp, x->cell);
        const SpanAdj *oa = adj_of(old_adj, old_nadj, x->cell);
        const DEnt *e = d_find(&R->d, x->cell);
        if (e == NULL) {
            tex_fatal(s, "internal error: a cell of D a span writes is not in D");
        }
        x->relative = cell_relative(x->cell);
        x->start_v = cell_peek(s, x->cell);
        x->start_l = level_peek(s, x->cell);
        if (oa != NULL) {
            x->old_v = oa->end_v;
            x->old_l = oa->end_l;
        } else if (w != NULL) {
            x->old_v = w->new_v;
            x->old_l = w->new_l;
        } else {
            x->old_v = e->ov;
            x->old_l = e->ol;
        }
        x->end_v = x->old_v;
        x->end_l = x->old_l;
        if (x->relative) {
            if (w == NULL) {
                *why = "an append to a file of D that leaves it as it was";
                return false;
            }
            x->end_v = span_fold(s, sp, w, x->start_v);
            x->end_l = w->new_l;
            if (FAULT2(FAULT2_SPANDFOLD)) {
                x->end_v = w->new_v;            /* fault: the appends taken for absolute */
            }
        }
    }
    if (sp->kids == SPAN_HOT) {
        return true;
    }
    SpanAdj *adj = xmalloc((SPAN_ADJ_MAX + 1) * sizeof *adj);
    uint32_t nadj = 0;
    for (uint32_t c = 0; c < fit->ndw; ++c) {
        const SpanDWrite *x = &fit->dw[c];
        const WriteRec *w = span_write_of(sp, x->cell);
        bool own = x->start_v == x->end_v && x->start_l == x->end_l;
        if (w != NULL) {
            own = x->start_v == w->old_v && x->start_l == w->old_l && x->end_v == w->new_v && x->end_l == w->new_l;
        }
        if (own) {
            continue;
        }
        adj[nadj].cell = x->cell;
        adj[nadj].start_v = x->start_v;
        adj[nadj].start_l = x->start_l;
        adj[nadj].end_v = x->end_v;
        adj[nadj].end_l = x->end_l;
        nadj += 1;
    }
    for (uint32_t i = 0; i < old_nadj; ++i) {
        const SpanAdj *oa = &old_adj[i];
        bool in_d = false;
        for (uint32_t c = 0; c < fit->ndw && !in_d; ++c) {
            in_d = fit->dw[c].cell == oa->cell;
        }
        if (in_d) {
            continue;
        }
        if (cell_peek(s, oa->cell) != oa->start_v || level_peek(s, oa->cell) != oa->start_l) {
            tex_fatal(s, "internal error: a cell a span's placement kept is not in D and not at its value");
        }
        if (nadj == SPAN_ADJ_MAX) {
            free(adj);
            *why = "too many cells of D it writes";
            return false;
        }
        adj[nadj] = *oa;
        nadj += 1;
    }
    if (nadj == 0) {
        free(adj);
        return true;
    }
    fit->adj = adj;
    fit->nadj = nadj;
    return true;
}

/* Whether span sp (at old unit j) is replayed with D, which is not empty: its pieces read no cell of D, but those they write before
 * they read them (above), and the names of the macros they read whole are not in D; the cells of D they write go into fit->dw (and
 * fit->adj) with the values the span leaves them at here. The input set is the bodies' reads and writes while the units are hot
 * (looked at where the span is tried, one by one: a union made once per span cost more than this, for a span tried once with D
 * non-empty), else the span's own, checked cell by cell. */
static bool span_d_test(Rec *R, size_t j, const Span *sp, SpanFit *fit, const char **why) {
    if (sp->d_blind) {
        *why = "D is not empty and a piece reads whole a macro a piece before it made no macro";
        return false;
    }
    if (sp->kids == SPAN_HOT) {
        if (!hot_d_cells(R, j, sp, fit, why)) {
            return false;
        }
    } else if (!FAULT(FAULT_SPANINPUT)) {
        if (!owned_d_cells(R, sp, fit, why)) {
            return false;
        }
    }
    if (!macros_clear_of_d(R, sp->pmacros, sp->npmacros, why)) {
        return false;
    }
    if (!FAULT2(FAULT2_SPANPCELLS) && !pcells_clear_of_d(R, sp, why)) {      /* fault: the names are not looked up */
        return false;
    }
    return span_dw_plan(R, j, sp, fit, why);
}

/* The cells of D span sp wrote, now that it is applied (fit): each at the value it leaves here; D loses each, or for a virtual file
 * takes the old timeline's value where the two differ. */
static void span_dw_apply(Rec *R, const SpanFit *fit) {
    TexState *s = R->s;
    for (uint32_t c = 0; c < fit->ndw; ++c) {
        const SpanDWrite *x = &fit->dw[c];
        cell_raw_set(s, x->cell, x->end_v, x->end_l);
        if (x->relative && (x->end_v != x->old_v || x->end_l != x->old_l)) {
            d_put(R, x->cell, x->old_v, x->old_l);
        } else {
            d_del(R, x->cell);
        }
    }
}

/* ---- the test of reuse ---- */


/* The span at old unit j: the one unit j stands for, or the level-1 span that begins there (built and summarised); NULL: none. */
static Span *span_here(const Rec *R, size_t j) {
    if (R->units[j].span != NULL) {
        return R->units[j].span;
    }
    Span *sp = span_starting(R, j);
    if (sp == NULL || !sp->built || !sp->ok) {
        return NULL;
    }
    return sp;
}

/* The units of the timeline a span at old unit j covers: its units while they are hot, else the one unit standing for it. */
static size_t span_covers(const Span *sp) {
    if (sp->kids == SPAN_HOT) {
        return sp->nunits;
    }
    return 1;
}

/* The lowest token levels of the loop stack old unit j began on that the units of span sp at j keep throughout (Span.loop_keep; the
 * unit standing for a level-2 span holds its own, 5.93). */
static uint32_t span_loop_keep(const Rec *R, size_t j, const Span *sp) {
    if (sp->kids == SPAN_HOT) {
        return sp->loop_keep;
    }
    return R->units[j].loop_keep;
}

/* Span sp at old unit j begins on the loop stack the build is on (5.93), as its first unit would be replayed (loop_fits, record.c):
 * both at a line end, or on loop stacks where all its units together read what they read: of each level they kept throughout, the
 * tokens from the first unit's place to the place where the last ended; of each level above, all the rest; and where they kept
 * none, the file's line. A unit that showed the context of an error on its stack is in no span (span_unit_plain). */
static bool span_loop_fits(Rec *R, size_t j, const Span *sp) {
    const Unit *u = &R->units[j];
    if (u->loop == NULL || R->live_loop == NULL) {
        return u->loop == NULL && R->live_loop == NULL;
    }
    size_t b = j + span_covers(sp);
    if (FAULT2(FAULT2_LOOPSPAN)) {
        return loop_fits_old(R->s, u->loop, u->loop_keep, loop_next_old(R, j), R->live_loop);    /* fault: the first unit's reads */
    }
    return loop_fits_old(R->s, u->loop, span_loop_keep(R, j, sp), loop_next_old(R, b - 1), R->live_loop);
}

/* Whether span sp, at old unit j at the place the build has reached (unit_order: the same, in block `blk` of the map of the file its
 * units began in), would leave what its units would leave replayed or executed here (the guards at the top of this file). */
static bool span_fits(Rec *R, size_t j, const Span *sp, BlockMap map, const SrcBlock *blk, SpanFit *fit, const char **why) {
    TexState *s = R->s;
    const Unit *u = &R->units[j];
    size_t b = j + span_covers(sp);
    fit->lines = NULL;
    fit->ndw = 0;
    fit->adj = NULL;
    fit->nadj = 0;
    if (b >= R->nunits) {
        *why = "no unit after it";
        return false;
    }
    if (R->nshadow != s->save_length) {
        /* (the save stack and the old timeline's agree but for the lines of group boundaries, when not in sync: a group opened on
         * a line that moved, by a unit that ran again; each unit replayed alone then compares its start entries, as below) */
        *why = "the old timeline's save stack has another depth";
        return false;
    }
    if (!input_fits(R, u->frame) || fresh_now(s)) {
        *why = "not the file and the levels below it that its units began on";
        return false;
    }
    if (!span_loop_fits(R, j, sp)) {
        *why = "not the loop stack its first unit began on, or not what its units read of it";
        return false;
    }
    if (sp->cond_in != NULL && !FAULT(FAULT_CONDFRAME) && !conds_match(sp->cond_in, s)) {
        *why = "the conditionals open where it begins are not as they were";
        return false;
    }
    if (!back_fits(R, j)) {
        *why = "its first line was given back in one timeline and not in the other";
        return false;
    }
    const InputLevel *l = span_file_level(s);
    long dline = l->line_number - u->line;
    long shift = l->line_number - sp->line;
    if (dline != 0 && sp->uses_line) {
        *why = "line numbers moved";
        return false;
    }
    if ((dline != 0 || shift != 0) && sp->save_line) {
        *why = "the lines of the save stack it reads moved";
        return false;
    }
    if (!unit_in_block(R, j, map, blk) || !unit_in_block(R, b - 1, map, blk)) {
        *why = "its bytes changed";
        return false;
    }
    long moved = (long)blk->new_start - (long)blk->old_start;
    if ((long)l->position != (long)u->src_start + moved) {
        *why = "not at its first byte";
        return false;
    }
    Scal now = scal_now(s);
    if (now.parens != sp->in.parens || now.depth != sp->in.depth || now.group != sp->in.group || now.align != sp->in.align) {
        *why = "other scalars";
        return false;
    }
    if (now.errors != sp->in.errors || s->history != sp->hist_in || s->failed != sp->failed_in) {
        *why = "other errors or history";
        return false;
    }
    if (s->max_print_line != sp->max_print_line) {
        *why = "another line length of the transcript";
        return false;
    }
    if (s->save_length != sp->low + sp->n_in) {
        *why = "another depth of the save stack";
        return false;
    }
    bool lines_same = true;
    uint32_t bound = 0;
    for (uint32_t i = 0; i < sp->n_in; ++i) {
        const SaveEntry *e = &s->save[sp->low + i];
        SaveEntry mine = span_in_entry(sp, u->span_sl, i, &bound);
        if (!entry_equal(e, &mine, false)) {
            *why = "other entries of the save stack";
            return false;
        }
        if (!entry_same(e, &mine)) {
            lines_same = false;             /* (a group opened before the span, on a line that moved, or another kind of line) */
        }
    }
    if (!lines_same && sp->save_line) {
        *why = "the lines of the save stack it reads moved";
        return false;
    }
    for (uint32_t i = 0; i < sp->nmarks; ++i) {
        Value expected = sp->marks[i].value;
        if (!sp->marks[i].absolute) {
            expected = sp->marks[i].value + (Value)l->line_number;
        }
        if (cell_peek(s, CELL(REGION_LINE, sp->marks[i].id)) != expected) {
            *why = "a line mark would name another line";
            return false;
        }
    }
    if (R->d.count != 0 && !span_d_test(R, j, sp, fit, why)) {
        fit_free(fit);
        return false;                       /* (last: it looks at every read of the span's pieces) */
    }
    if (R->d.count == 0 && !span_dw_plan(R, j, sp, fit, why)) {
        fit_free(fit);                      /* (the cells the old placement kept, which the copy keeps) */
        return false;
    }
    fit->delta = moved;
    fit->dline = dline;
    fit->shift = shift;
    fit->lines_same = lines_same;
    if (sp->kids != SPAN_HOT && (!lines_same || u->span_sl != NULL)) {
        fit->lines = xmalloc(((size_t)sp->n_in_bounds + 1) * sizeof *fit->lines);
        uint32_t k = 0;
        for (uint32_t i = 0; i < sp->n_in; ++i) {
            const SaveEntry *e = &s->save[sp->low + i];
            if (e->kind == SAVE_BOUNDARY) {
                fit->lines[k] = (long)e->value;
                k += 1;
            }
        }
        bool own = true;
        k = 0;
        for (uint32_t i = 0; i < sp->n_in && own; ++i) {
            if (sp->s_in[i].kind == SAVE_BOUNDARY) {
                own = (long)sp->s_in[i].value == fit->lines[k];
                k += 1;
            }
        }
        if (own) {
            free(fit->lines);
            fit->lines = NULL;
        }
    }
    return true;
}

/* ---- the copies of a level-1 span's units ---- */

/* Old unit u as a unit of the timeline being built, where a level-1 span replayed it: the same placements (the pieces are shared until
 * one of the two timelines is dropped, PieceShare), its own place in the transcript and the source. */
static void unit_share(Unit *u, Unit *nu) {
    if (u->share == NULL) {
        u->share = xcalloc(1, sizeof *u->share);
        u->share->refs = 1;
    }
    u->share->refs += 1;
    *nu = *u;
    nu->frame = frame_retain(u->frame);
    nu->cond_in = conds_retain(u->cond_in);
    nu->cond_out = conds_retain(u->cond_out);
    nu->boxes = boxset_retain(u->boxes);
}

/* Copy both parts together. The caller takes any required holders. */
static Ov *overrides_copy(const Piece *p) {
    size_t n = (size_t)p->nov + p->nnv;
    if (n == 0) {
        return NULL;
    }
    Ov *copy = xmalloc(n * sizeof *copy);
    memcpy(copy, p->ov, n * sizeof *copy);
    return copy;
}

/* A copy of old unit u for the timeline being built, with placements of its own: the same bodies, overrides and appends, and `lines`
 * (one array per piece, taken over, NULL where a piece has no group boundary among its start entries) for the lines of the group
 * boundaries its pieces find. The copy holds what a unit replayed alone holds. */
static void unit_placed(Rec *R, const Unit *u, long **lines, Unit *out) {
    TexState *s = R->s;
    *out = *u;
    Unit *nu = out;
    nu->share = NULL;
    nu->frame = frame_retain(u->frame);
    nu->cond_in = conds_retain(u->cond_in);
    nu->cond_out = conds_retain(u->cond_out);
    nu->boxes = boxset_retain(u->boxes);
    nu->pcap = u->np + 1;
    nu->pc = xcalloc(nu->pcap, sizeof *nu->pc);
    for (uint32_t k = 0; k < u->np; ++k) {
        const Piece *p = &u->pc[k];
        Piece *q = &nu->pc[k];
        *q = *p;
        q->body->refs += 1;
        q->ov = overrides_copy(p);
        for (uint32_t x = 0; x < p->nov; ++x) {
            Cell cell = p->body->writes[p->ov[x].index].cell;
            toktab_rec_retain(s, val_tok(s, cell, p->ov[x].value));
        }
        q->sl = lines[k];
        lines[k] = NULL;
    }
    nu->np = u->np;
}

/* The lines of the save stack above a span's low depth while its units are replayed (span_copies). */
typedef struct {
    long *v;
    size_t n, cap;
} LineVec;

static void line_vec_push(LineVec *x, long value) {
    x->v = xgrow(x->v, &x->cap, x->n + 1, sizeof *x->v, 16);
    x->v[x->n] = value;
    x->n += 1;
}

/* The placements of units `units` (those that write a cell of `adj` shared with no other unit) for a run whose cells `adj` begin at their start
 * values instead of the ones the placements found: each piece that writes one gets the overrides a piece replayed alone would get
 * there (piece_apply): the value it finds where that is not its body's old value, and for an append to a virtual file the value it
 * leaves where that is not its body's new value (rec_fold); its overrides of other cells are kept. False when a cell does not
 * end at its end value. */
static bool placements_adjust(Rec *R, Unit *units, size_t n, const SpanAdj *adj, uint32_t nadj) {
    TexState *s = R->s;
    if (FAULT2(FAULT2_SPANDADJ)) {
        return true;                        /* fault: the placements are kept */
    }
    Value cur_v[SPAN_ADJ_MAX];
    uint32_t cur_l[SPAN_ADJ_MAX];
    for (uint32_t a = 0; a < nadj; ++a) {
        cur_v[a] = adj[a].start_v;
        cur_l[a] = adj[a].start_l;
    }
    for (size_t i = 0; i < n; ++i) {
        Unit *u = &units[i];
        for (uint32_t k = 0; k < u->np; ++k) {
            Piece *pc = &u->pc[k];
            const Body *bd = pc->body;
            bool touches = false;
            for (uint32_t x = 0; x < bd->nwrites && !touches; ++x) {
                touches = adj_of(adj, nadj, bd->writes[x].cell) != NULL;
            }
            if (!touches) {
                continue;
            }
            if (u->share != NULL) {
                tex_fatal(s, "internal error: placements adjusted that are shared");
            }
            /* Build each part in write order, then close the gap once both counts are known. */
            Ov *ov = xmalloc(2 * (size_t)bd->nwrites * sizeof *ov);
            Ov *nv = ov + bd->nwrites;
            uint32_t nov = 0;
            uint32_t nnv = 0;
            for (uint32_t x = 0; x < bd->nwrites; ++x) {
                const WriteRec *w = &bd->writes[x];
                const SpanAdj *a = adj_of(adj, nadj, w->cell);
                if (a == NULL) {
                    for (uint32_t y = 0; y < pc->nov; ++y) {
                        if (pc->ov[y].index == x) {
                            ov[nov] = pc->ov[y];
                            nov += 1;
                        }
                    }
                    for (uint32_t y = 0; y < pc->nnv; ++y) {
                        const Ov *o = &pc->ov[(size_t)pc->nov + y];
                        if (o->index == x) {
                            nv[nnv] = *o;
                            nnv += 1;
                        }
                    }
                    continue;
                }
                size_t at = (size_t)(a - adj);
                if (cur_v[at] != w->old_v || cur_l[at] != w->old_l) {
                    ov[nov].index = x;
                    ov[nov].level = cur_l[at];
                    ov[nov].value = cur_v[at];
                    nov += 1;
                }
                Value next = w->new_v;
                if (cell_relative(w->cell)) {
                    next = rec_fold(R, bd, x, cur_v[at]);
                    if (next != w->new_v) {
                        nv[nnv].index = x;
                        nv[nnv].level = w->new_l;
                        nv[nnv].value = next;
                        nnv += 1;
                    }
                }
                cur_v[at] = next;
                cur_l[at] = w->new_l;
            }
            for (uint32_t y = 0; y < nov; ++y) {
                toktab_rec_retain(s, val_tok(s, bd->writes[ov[y].index].cell, ov[y].value));
            }
            for (uint32_t y = 0; y < pc->nov; ++y) {
                toktab_rec_release(s, val_tok(s, bd->writes[pc->ov[y].index].cell, pc->ov[y].value));
            }
            free(pc->ov);
            pc->nov = nov;
            pc->nnv = nnv;
            pc->ov = NULL;
            if (nov > 0 || nnv > 0) {
                memmove(ov + nov, nv, nnv * sizeof *nv);
                pc->ov = xrealloc(ov, ((size_t)nov + nnv) * sizeof *ov);
            } else {
                free(ov);
            }
        }
    }
    for (uint32_t a = 0; a < nadj; ++a) {
        if (cur_v[a] != adj[a].end_v || cur_l[a] != adj[a].end_l) {
            return false;
        }
    }
    return true;
}

/* Copies of level-1 span sp's units, beginning at old unit j, pushed onto the timeline being built; called before the span changes the
 * save stack. A unit whose pieces find the group boundaries on the lines their placements hold shares its pieces with the old unit
 * (unit_share); one whose pieces find them on other lines (the units moved, or a group opened before the span did) gets placements of
 * its own, with the lines worked forward from the stack now as each piece replayed alone would record them (piece_apply, body_apply). */
static void span_copies(Rec *R, size_t j, const Span *sp, const SpanFit *fit, long dline) {
    TexState *s = R->s;
    size_t b = j + sp->nunits;
    if (FAULT(FAULT_SPANCOLS)) {
        s->file_offset = R->units[j].start.file_off;   /* fault: the transcript laid out from the columns the units began at */
        s->term_offset = R->units[j].start.term_off;
    }
    bool all_same = dline == 0 && fit->lines_same && fit->ndw == 0;
    size_t nn0 = R->nn;
    LineVec sim = {NULL, 0, 0};
    LineVec found = {NULL, 0, 0};           /* the lines the pieces of one unit find, piece after piece */
    for (uint32_t i = 0; i < sp->n_in; ++i) {
        line_vec_push(&sim, (long)s->save[sp->low + i].value);
    }
    Loop *at = loop_retain(R->live_loop);  /* (the loop stack the next copy begins on in this timeline, 5.93) */
    ntail_reserve(R, b - j);                /* (each copy is made in its place) */
    for (size_t i = j; i < b; ++i) {
        Unit *u = &R->units[i];
        long unit_line = u->line + dline;
        bool same = true;
        found.n = 0;
        for (uint32_t k = 0; k < u->np && !all_same; ++k) {
            const Piece *p = &u->pc[k];
            const Body *bd = p->body;
            if (bd->low < sp->low || bd->low - sp->low + bd->nstart > sim.n) {
                tex_fatal(s, "internal error: a piece of a span replayed does not find its depth of the save stack");
            }
            size_t base = bd->low - sp->low;
            size_t nb = 0;
            for (uint32_t e = 0; e < bd->nstart; ++e) {
                if (bd->sstart[e].kind != SAVE_BOUNDARY) {
                    continue;
                }
                long value = sim.v[base + e];
                if (value != p->sl[nb]) {
                    same = false;
                }
                line_vec_push(&found, value);
                nb += 1;
            }
            sim.n = base;
            for (uint32_t e = 0; e < bd->nend; ++e) {
                SaveEntry moved = relocate(bd, &bd->send[e], unit_line);
                line_vec_push(&sim, (long)moved.value);
            }
        }
        bool writes_dw = false;
        for (uint32_t k = 0; k < u->np && !writes_dw; ++k) {
            for (uint32_t c = 0; c < fit->ndw && !writes_dw; ++c) {
                writes_dw = body_writes_cell(u->pc[k].body, fit->dw[c].cell);
            }
        }
        Unit *nu = &R->ntail[R->nn];
        if (same && !writes_dw) {
            unit_share(u, nu);
        } else {
            long **lines = xcalloc(u->np + 1, sizeof *lines);
            size_t at = 0;
            for (uint32_t k = 0; k < u->np; ++k) {
                const Body *bd = u->pc[k].body;
                size_t nb = 0;
                for (uint32_t e = 0; e < bd->nstart; ++e) {
                    if (bd->sstart[e].kind == SAVE_BOUNDARY) {
                        nb += 1;
                    }
                }
                if (nb > 0) {
                    lines[k] = xmalloc(nb * sizeof *lines[k]);
                    memcpy(lines[k], found.v + at, nb * sizeof *lines[k]);
                    at += nb;
                }
            }
            unit_placed(R, u, lines, nu);
            for (uint32_t k = 0; k < u->np; ++k) {
                free(lines[k]);             /* (NULL: unit_placed took them) */
            }
            free(lines);
        }
        nu->line = unit_line;
        nu->log_start = s->logbuf.length;  /* (its transcript, laid out from the columns found, as a unit replayed alone lays it out) */
        nu->start.file_off = s->file_offset;
        nu->start.term_off = s->term_offset;
        for (uint32_t k = 0; k < u->np; ++k) {
            const Body *bd = u->pc[k].body;
            if (bd->ntr > 0) {
                span_lay(s, bd->tr, bd->ntr);
            }
        }
        nu->src_start = (size_t)((long)nu->src_start + fit->delta);
        nu->src_end = (size_t)((long)nu->src_end + fit->delta);
        if (nu->ahead_end != 0) {
            nu->ahead_end = (size_t)((long)nu->ahead_end + fit->delta);   /* (the line it read ahead moved with it) */
        }
        /* the stack it begins on as it is in this timeline, as a replay alone keeps it (replay_unit), and the one the next begins on
         * (the last's is the span's: span_forward_apply) */
        nu->loop = at;
        at = NULL;
        const Loop *old_end = loop_next_old(R, i);
        if (i + 1 < b && (u->loop != NULL || old_end != NULL)) {
            at = loop_compose(R, nu->loop, u->loop, u->loop_keep, old_end);
        }
        R->nn += 1;
    }
    free(sim.v);
    free(found.v);
    if (fit->ndw == 0) {
        return;
    }
    /* the cells of D the units write before they read them: the overrides each piece replayed alone would get from them */
    SpanAdj adj[SPAN_ADJ_MAX];
    for (uint32_t c = 0; c < fit->ndw; ++c) {
        adj[c].cell = fit->dw[c].cell;
        adj[c].start_v = fit->dw[c].start_v;
        adj[c].start_l = fit->dw[c].start_l;
        adj[c].end_v = fit->dw[c].end_v;
        adj[c].end_l = fit->dw[c].end_l;
    }
    if (!placements_adjust(R, R->ntail + nn0, R->nn - nn0, adj, fit->ndw)) {
        tex_fatal(s, "internal error: the copies of a level-1 span's units do not leave a cell of D where the span does");
    }
}

/* A copy of unit u, which stands for a level-2 span, for the timeline being built where it is reused: the span held, and the place
 * the build has reached. */
static Unit span_unit_copy(Rec *R, const Unit *u, SpanFit *fit, long line) {
    TexState *s = R->s;
    Unit nu;
    memset(&nu, 0, sizeof nu);
    nu.span = span_retain(u->span);
    nu.frame = frame_retain(R->live);           /* (the frame of the build here: input_fits found it to fit) */
    nu.span_sl = fit->lines;
    fit->lines = NULL;
    nu.span_adj = fit->adj;
    nu.nadj = fit->nadj;
    fit->adj = NULL;
    fit->nadj = 0;
    span_adj_retain(s, nu.span_adj, nu.nadj);
    nu.src_start = (size_t)((long)u->src_start + fit->delta);
    nu.src_end = (size_t)((long)u->src_end + fit->delta);
    if (u->ahead_end != 0) {
        nu.ahead_end = (size_t)((long)u->ahead_end + fit->delta);
    }
    nu.gives_back = u->gives_back;
    nu.ahead_tok = u->ahead_tok;
    nu.line = line;
    nu.log_start = s->logbuf.length;
    nu.start = scal_now(s);
    nu.history = s->history;
    nu.failed = s->failed;
    return nu;
}

/* Span sp replayed at old unit j: copies of its units, or of the unit standing for it, join the timeline being built, and the state,
 * the shadow of the old timeline's stack, the transcript and the input go where its last unit left them, moved to the lines its units
 * are now on. A level-1 span goes with the copies when they begin on the save stack it was made on, lines and all (its undo pushes
 * those entries back). */
static void span_forward_apply(Rec *R, size_t j, Span *sp, SpanFit *fit) {
    TexState *s = R->s;
    const InputLevel *l = span_file_level(s);
    size_t b = j + span_covers(sp);
    long dline = fit->dline;
    long line = l->line_number;
    if (FAULT(FAULT_SPANSHIFT)) {
        dline = 0;
        line = R->units[j].line;
    }
    if (sp->kids == SPAN_HOT) {
        if (fit->lines_same && fit->ndw == 0) {
            /* (where it wrote cells of D, the copies' placements are not the span's: their old values) */
            span_at_push(&R->tail_spans, &R->ntail_spans, &R->tail_spans_cap, R->nn, span_retain(sp));
        }
        span_copies(R, j, sp, fit, dline);
    } else {
        Unit nu = span_unit_copy(R, &R->units[j], fit, line);
        ntail_push(R, nu);
        if (FAULT(FAULT_SPANCOLS)) {
            s->file_offset = sp->in.file_off;   /* fault: the transcript laid out from the columns the span began at */
            s->term_offset = sp->in.term_off;
        }
        span_lay(s, sp->tr, sp->ntr);
    }
    long end_line = line + sp->end_lines;
    size_t end_pos = (size_t)((long)R->units[b - 1].src_end + fit->delta);
    span_state_forward(R, sp, line);
    if (sp->kids != SPAN_HOT) {
        const Unit *copy = &R->ntail[R->nn - 1];
        adj_forward(s, copy->span_adj, copy->nadj);
    }
    span_dw_apply(R, fit);
    long shift = line - sp->line;
    size_t same = 0;                        /* (the entries of the shadow already as the span leaves them stay, as on the save stack) */
    while (same < sp->n_out && sp->low + same < R->nshadow) {
        SaveEntry e = span_entry_moved(&sp->s_out[same], shift);
        if (!entry_same(&R->shadow[sp->low + same], &e)) {
            break;
        }
        same += 1;
    }
    shadow_truncate(R, sp->low + same);
    for (uint32_t i = (uint32_t)same; i < sp->n_out; ++i) {
        SaveEntry e = span_entry_moved(&sp->s_out[i], shift);
        shadow_push(R, &e);
    }
    eq_extend(R, sp->low);
    span_scal_out(s, sp);
    s->history = sp->hist_out;
    s->failed = sp->failed_out;
    if (sp->cond_out != NULL) {
        conds_set(s, sp->cond_out);         /* (the conditionals its last unit that looked at them left, 5.49) */
    }
    /* the input: at the line end its last unit ended at, or on the loop stack it left (5.93), as its units replayed one by one land */
    const Unit *first = &R->units[j];
    const Loop *old_end = loop_next_old(R, b - 1);
    if (first->loop == NULL && old_end == NULL) {
        mouth_seek(s, end_pos, end_line);
    } else {
        uint32_t keep = span_loop_keep(R, j, sp);
        loop_land(R, first->loop, keep, old_end, end_pos, end_line);
        loop_live_set(R, loop_compose(R, R->live_loop, first->loop, keep, old_end));
    }
    R->j = b;
}

/* ---- NUTEX_CHECK_SPANS and paranoid mode: what they compare ---- */

typedef struct {
    Value *v;
    uint32_t *l;
    size_t ncells;
    SaveEntry *save;
    size_t nsave;
    PdfItem **items;
    size_t nitems;
    size_t nvf;
    size_t *vlen;
    char **vname;
    uint32_t *refs, *rrefs;
    size_t ntok, rec_only, tokens, free_count;
} SpanSnap;

static void snap_take(TexState *s, const Cell *cells, size_t ncells, SpanSnap *o) {
    memset(o, 0, sizeof *o);
    o->ncells = ncells;
    o->v = xmalloc((ncells + 1) * sizeof *o->v);
    o->l = xmalloc((ncells + 1) * sizeof *o->l);
    for (size_t i = 0; i < ncells; ++i) {
        o->v[i] = cell_peek(s, cells[i]);
        o->l[i] = level_peek(s, cells[i]);
    }
    o->nsave = s->save_length;
    o->save = xmalloc((o->nsave + 1) * sizeof *o->save);
    if (o->nsave > 0) {
        memcpy(o->save, s->save, o->nsave * sizeof *o->save);
    }
    PdfItem *const *items = pdf_items(s, &o->nitems);
    o->items = xmalloc((o->nitems + 1) * sizeof *o->items);
    for (size_t i = 0; i < o->nitems; ++i) {
        o->items[i] = items[i];
    }
    o->nvf = s->vfile_count;
    o->vlen = xmalloc((o->nvf + 1) * sizeof *o->vlen);
    o->vname = xmalloc((o->nvf + 1) * sizeof *o->vname);
    for (size_t i = 0; i < o->nvf; ++i) {
        o->vlen[i] = s->vfiles[i].data.length;
        o->vname[i] = xstrdup(s->vfiles[i].name);
    }
    const TokTable *tt = &s->toktab;
    o->ntok = tt->count;
    o->refs = xmalloc((o->ntok + 1) * sizeof *o->refs);
    o->rrefs = xmalloc((o->ntok + 1) * sizeof *o->rrefs);
    if (o->ntok > 0) {
        memcpy(o->refs, tt->refs, o->ntok * sizeof *o->refs);
        memcpy(o->rrefs, tt->rrefs, o->ntok * sizeof *o->rrefs);
    }
    o->rec_only = tt->rec_only;
    o->tokens = tt->tokens;
    o->free_count = tt->free_count;
}

static void snap_free(SpanSnap *o) {
    free(o->v);
    free(o->l);
    free(o->save);
    free(o->items);
    for (size_t i = 0; i < o->nvf; ++i) {
        free(o->vname[i]);
    }
    free(o->vname);
    free(o->vlen);
    free(o->refs);
    free(o->rrefs);
    memset(o, 0, sizeof *o);
}

/* NULL when the two are the same, else what differs. `records`: the holders that are records are compared too (the copies of the
 * units of a level-1 span replayed share their pieces, and so hold fewer than units replayed one by one: NUTEX_CHECK_REFS counts
 * them). */
static const char *snap_diff(const SpanSnap *x, const SpanSnap *y, bool records) {
    for (size_t i = 0; i < x->ncells; ++i) {
        if (x->v[i] != y->v[i]) {
            return "the value of a cell";
        }
        if (x->l[i] != y->l[i]) {
            return "the level of a cell";
        }
    }
    if (x->nsave != y->nsave) {
        return "the depth of the save stack";
    }
    for (size_t i = 0; i < x->nsave; ++i) {
        if (!entry_same(&x->save[i], &y->save[i])) {
            return "an entry of the save stack";
        }
    }
    if (x->nitems != y->nitems) {
        return "the number of output items";
    }
    for (size_t i = 0; i < x->nitems; ++i) {
        if (x->items[i] != y->items[i]) {
            return "an output item";
        }
    }
    if (x->nvf != y->nvf) {
        return "the number of files written";
    }
    for (size_t i = 0; i < x->nvf; ++i) {
        if (x->vlen[i] != y->vlen[i] || strcmp(x->vname[i], y->vname[i]) != 0) {
            return "a file written";
        }
    }
    if (x->ntok != y->ntok || x->tokens != y->tokens || x->free_count != y->free_count) {
        return "the table of token lists";
    }
    if (records && x->rec_only != y->rec_only) {
        return "the tokens only records hold";
    }
    for (size_t i = 0; i < x->ntok; ++i) {
        if (x->refs[i] != y->refs[i]) {
            return "the holders of a token list";
        }
        if (records && x->rrefs[i] != y->rrefs[i]) {
            return "the records holding a token list";
        }
    }
    return NULL;
}

/* Every cell the pieces of units [a, b) write, in the order they write them (a cell may be there more than once). */
static Cell *units_cells(const Rec *R, size_t a, size_t b, size_t *n) {
    size_t count = 0;
    for (size_t i = a; i < b; ++i) {
        for (uint32_t k = 0; k < R->units[i].np; ++k) {
            count += R->units[i].pc[k].body->nwrites;
        }
    }
    Cell *cells = xmalloc((count + 1) * sizeof *cells);
    size_t m = 0;
    for (size_t i = a; i < b; ++i) {
        for (uint32_t k = 0; k < R->units[i].np; ++k) {
            const Body *bd = R->units[i].pc[k].body;
            for (uint32_t x = 0; x < bd->nwrites; ++x) {
                cells[m] = bd->writes[x].cell;
                m += 1;
            }
        }
    }
    *n = m;
    return cells;
}

static void span_check_fail(Rec *R, size_t a, const char *what, const char *detail) {
    char text[256];
    snprintf(text, sizeof text, "%s (%s)", what, detail);
    paranoid_fail(R, a, text);
}

/* Paranoid mode: level-1 span sp of units [a, b) undone, checked against its units undone and applied one piece at a time. The state
 * is left as the units undone one by one leave it. */
static void span_back_checked(Rec *R, size_t a, const Span *sp) {
    TexState *s = R->s;
    size_t b = a + sp->nunits;
    size_t ncells = 0;
    Cell *cells = units_cells(R, a, b, &ncells);
    SpanSnap at_end;
    SpanSnap by_span;
    SpanSnap forward;
    SpanSnap by_pieces;
    SpanSnap again;
    snap_take(s, cells, ncells, &at_end);
    span_back(R, sp, R->units[a].line, NULL, NULL, 0, R->units[a].src_start, R->units[b - 1].src_end);
    snap_take(s, cells, ncells, &by_span);
    span_state_forward(R, sp, R->units[a].line);
    snap_take(s, cells, ncells, &forward);
    const char *diff = snap_diff(&forward, &at_end, true);
    if (diff != NULL) {
        span_check_fail(R, a, "a span applied after it was undone does not give the state it was undone from", diff);
    }
    for (size_t i = b; i-- > a;) {
        body_undo(R, &R->units[i]);
    }
    snap_take(s, cells, ncells, &by_pieces);
    diff = snap_diff(&by_pieces, &by_span, true);
    if (diff != NULL) {
        span_check_fail(R, a, "a span undone is not its units undone one by one", diff);
    }
    /* its units applied again one piece at a time, as an abandoned build does, from the columns the span begins at: the state they
     * leave is the one the span was undone from */
    size_t log0 = s->logbuf.length;
    Scal scal0 = scal_now(s);
    int hist0 = s->history;
    bool failed0 = s->failed;
    scal_set(s, &sp->in);
    s->history = sp->hist_in;
    s->failed = sp->failed_in;
    for (size_t i = a; i < b; ++i) {
        for (uint32_t k = 0; k < R->units[i].np; ++k) {
            body_apply(R, R->units[i].pc[k].body, R->units[i].line, NULL);
        }
    }
    bool ends_same = s->file_offset == sp->out.file_off && s->term_offset == sp->out.term_off && s->history == sp->hist_out;
    if (s->error_count != sp->out.errors || s->open_parens != sp->out.parens || s->group_depth != sp->out.depth) {
        ends_same = false;
    }
    if (s->cur_group != sp->out.group || s->align_state != sp->out.align || s->failed != sp->failed_out) {
        ends_same = false;
    }
    s->logbuf.length = log0;
    scal_set(s, &scal0);
    s->history = hist0;
    s->failed = failed0;
    if (!ends_same) {
        paranoid_fail(R, a, "a span's units do not end on the scalars, columns and history it keeps");
    }
    snap_take(s, cells, ncells, &again);
    diff = snap_diff(&again, &at_end, true);
    if (diff != NULL) {
        span_check_fail(R, a, "a span's units applied again do not give the state it was undone from", diff);
    }
    for (size_t i = b; i-- > a;) {
        body_undo(R, &R->units[i]);
    }
    snap_free(&at_end);
    snap_free(&by_span);
    snap_free(&forward);
    snap_free(&by_pieces);
    snap_free(&again);
    free(cells);
}

/* NUTEX_CHECK_SPANS: the units of level-1 span sp replayed one by one first, as the fast finish would; what they did is kept, taken
 * back, and compared with the span replayed (the state, the shadow, the transcript, the input, the copies of the units). */
typedef struct {
    SpanSnap snap;
    SaveEntry *shadow;
    size_t nshadow, eqp;
    uint8_t *log;
    size_t nlog;
    Scal scal;
    int history;
    bool failed;
    size_t position, j;
    long line;
    size_t depth;                       /* the input stack's (5.93: a loop stack's levels above the file) */
    Loop *loop;                         /* the loop stack the build is on (Rec.live_loop), held */
    Loop *stack;                        /* the token levels above the innermost file as a loop stack (loop_take), or NULL */
    Conds *conds;                       /* the conditional stack (5.49: level-1 spans of units that look at it), held */
} SpanView;

static void view_take(Rec *R, const Cell *cells, size_t ncells, size_t log0, SpanView *v) {
    TexState *s = R->s;
    snap_take(s, cells, ncells, &v->snap);
    v->nshadow = R->nshadow;
    v->shadow = xmalloc((R->nshadow + 1) * sizeof *v->shadow);
    if (R->nshadow > 0) {
        memcpy(v->shadow, R->shadow, R->nshadow * sizeof *v->shadow);
    }
    v->eqp = R->eqp;
    v->nlog = s->logbuf.length - log0;
    v->log = xmalloc(v->nlog + 1);
    if (v->nlog > 0) {
        memcpy(v->log, s->logbuf.data + log0, v->nlog);
    }
    v->scal = scal_now(s);
    v->history = s->history;
    v->failed = s->failed;
    loop_file_place(s, &v->position, &v->line);
    v->depth = s->input_length;
    v->loop = loop_retain(R->live_loop);
    v->conds = conds_now(R);
    v->stack = NULL;
    size_t base = loop_file_base(s);
    if (base != SIZE_MAX && s->input_length > base + 1) {
        v->stack = loop_take(R, base);      /* (NULL where it holds too many tokens: then the depths alone are compared) */
    }
    v->j = R->j;
}

static void view_free(TexState *s, SpanView *v) {
    loop_release(s, v->loop);
    v->loop = NULL;
    loop_release(s, v->stack);
    v->stack = NULL;
    conds_release(v->conds);
    v->conds = NULL;
    snap_free(&v->snap);
    free(v->shadow);
    free(v->log);
}

static const char *view_diff(TexState *s, const SpanView *x, const SpanView *y) {
    const char *diff = snap_diff(&x->snap, &y->snap, false);
    if (diff != NULL) {
        return diff;
    }
    if (x->nshadow != y->nshadow || x->eqp != y->eqp) {
        return "the shadow of the old stack";
    }
    for (size_t i = 0; i < x->nshadow; ++i) {
        if (!entry_same(&x->shadow[i], &y->shadow[i])) {
            return "an entry of the shadow of the old stack";
        }
    }
    if (x->nlog != y->nlog || (x->nlog > 0 && memcmp(x->log, y->log, x->nlog) != 0)) {
        return "the transcript";
    }
    if (!scal_equal(&x->scal, &y->scal) || x->scal.errors != y->scal.errors || x->history != y->history || x->failed != y->failed) {
        return "the scalars";
    }
    if (x->position != y->position || x->line != y->line || x->j != y->j || x->depth != y->depth) {
        return "the input";
    }
    if ((x->loop == NULL) != (y->loop == NULL) || (x->loop != NULL && !loop_same(s, x->loop, y->loop))) {
        return "the loop stack";
    }
    if ((x->stack == NULL) != (y->stack == NULL) || (x->stack != NULL && !loop_same(s, x->stack, y->stack))) {
        return "the token levels on the input stack";
    }
    if (!conds_same(x->conds, y->conds)) {
        return "the conditionals open";
    }
    return NULL;
}

static bool piece_same(const Piece *x, const Piece *y) {
    if (x->body != y->body || x->nov != y->nov || x->nnv != y->nnv) {
        return false;
    }
    size_t n = (size_t)x->nov + x->nnv;
    if (n > 0 && memcmp(x->ov, y->ov, n * sizeof *x->ov) != 0) {
        return false;
    }
    size_t nb = 0;
    for (uint32_t i = 0; i < x->body->nstart; ++i) {
        if (x->body->sstart[i].kind == SAVE_BOUNDARY) {
            nb += 1;
        }
    }
    return nb == 0 || memcmp(x->sl, y->sl, nb * sizeof *x->sl) == 0;
}

static bool unit_same(TexState *s, const Unit *x, const Unit *y) {
    if (x->np != y->np || x->src_start != y->src_start || x->src_end != y->src_end || x->line != y->line) {
        return false;
    }
    if (x->loop_keep != y->loop_keep || x->loop_end != y->loop_end || x->loop_ctx != y->loop_ctx) {
        return false;
    }
    if ((x->loop == NULL) != (y->loop == NULL) || (x->loop != NULL && !loop_same(s, x->loop, y->loop))) {
        return false;                       /* (the stack it began on in this timeline: 5.93) */
    }
    if (x->log_start != y->log_start || !scal_equal(&x->start, &y->start) || x->start.errors != y->start.errors) {
        return false;
    }
    if (x->history != y->history || x->failed != y->failed || x->boxes != y->boxes || x->refused != y->refused) {
        return false;
    }
    for (uint32_t k = 0; k < x->np; ++k) {
        if (!piece_same(&x->pc[k], &y->pc[k])) {
            return false;
        }
    }
    return true;
}

/* The placements of a unit copied for a comparison (unit_same): the arrays of its pieces, holding nothing. */
Unit unit_plain_copy(const Unit *u) {
    Unit c = *u;
    c.pc = xcalloc(u->np + 1, sizeof *c.pc);
    for (uint32_t k = 0; k < u->np; ++k) {
        const Piece *p = &u->pc[k];
        Piece *q = &c.pc[k];
        *q = *p;
        q->ov = overrides_copy(p);
        q->sl = NULL;
        size_t nb = 0;
        for (uint32_t i = 0; i < p->body->nstart; ++i) {
            if (p->body->sstart[i].kind == SAVE_BOUNDARY) {
                nb += 1;
            }
        }
        if (nb > 0) {
            q->sl = xmalloc(nb * sizeof *q->sl);
            memcpy(q->sl, p->sl, nb * sizeof *q->sl);
        }
    }
    return c;
}

void unit_plain_free(Unit *u) {
    for (uint32_t k = 0; k < u->np; ++k) {
        free(u->pc[k].ov);
        free(u->pc[k].sl);
    }
    free(u->pc);
    u->pc = NULL;
}

static int dent_order(const void *a, const void *b) {
    const DEnt *x = a;
    const DEnt *y = b;
    if (x->cell < y->cell) {
        return -1;
    }
    if (x->cell > y->cell) {
        return 1;
    }
    return 0;
}

/* The live entries of D, sorted by cell (NUTEX_CHECK_SPANS compares D before and after a span's units). */
DEnt *d_snapshot(const Rec *R, size_t *n) {
    const DSet *d = &R->d;
    DEnt *out = xmalloc((d->count + 1) * sizeof *out);
    size_t m = 0;
    for (size_t i = 0; i < d->cap; ++i) {
        if (d->e[i].used != 1) {
            continue;
        }
        out[m] = d->e[i];
        m += 1;
    }
    if (m > 1) {
        qsort(out, m, sizeof *out, dent_order);
    }
    *n = m;
    return out;
}

bool d_snapshot_same(const DEnt *x, size_t nx, const DEnt *y, size_t ny) {
    if (nx != ny) {
        return false;
    }
    for (size_t i = 0; i < nx; ++i) {
        if (x[i].cell != y[i].cell || x[i].ov != y[i].ov || x[i].ol != y[i].ol) {
            return false;
        }
    }
    return true;
}

static void span_forward_checked(Rec *R, size_t j, Span *sp, SpanFit *fit) {
    TexState *s = R->s;
    size_t b = j + sp->nunits;
    size_t ncells = 0;
    Cell *cells = units_cells(R, j, b, &ncells);
    size_t log0 = s->logbuf.length;
    size_t nn0 = R->nn;
    Stats st0 = R->st;
    SpanView before;
    view_take(R, cells, ncells, log0, &before);
    size_t nd_before = 0;
    DEnt *d_before = d_snapshot(R, &nd_before);
    bool in_sync = stack_in_sync(R);
    for (size_t i = j; i < b; ++i) {
        long live0 = R->st.units_g_live;
        bool fast = R->d.count == 0 && stack_in_sync(R);        /* (as the fast finish or the build's own replays would) */
        if (!reusable(R, R->j, fast) || !replay(R, R->j, fast)) {
            span_check_fail(R, j, "a span was replayed where its units would not be", "replay refused");
        }
        R->j += 1;
        if (R->st.units_g_live != live0) {
            span_check_fail(R, j, "a span was replayed where its units would not be", "a page piece ran");
        }
        if (in_sync && !stack_in_sync(R)) {
            span_check_fail(R, j, "a span was replayed where its units would not be", "the save stacks came apart");
        }
    }
    SpanView by_units;
    view_take(R, cells, ncells, log0, &by_units);
    size_t nd_units = 0;
    DEnt *d_units = d_snapshot(R, &nd_units);
    /* take the units back: undone and dropped (a copy of their placements kept), the shadow, the transcript, the scalars and the input
     * as they were */
    size_t ncopies = R->nn - nn0;
    Unit *replayed = xmalloc((ncopies + 1) * sizeof *replayed);
    for (size_t i = 0; i < ncopies; ++i) {
        replayed[i] = unit_plain_copy(&R->ntail[nn0 + i]);
        loop_retain(replayed[i].loop);      /* (the stack it began on, compared below: 5.93) */
    }
    for (size_t i = R->nn; i-- > nn0;) {
        body_undo(R, &R->ntail[i]);
    }
    units_free(R, R->ntail + nn0, ncopies);
    R->nn = nn0;
    shadow_truncate(R, sp->low);
    for (size_t i = sp->low; i < before.nshadow; ++i) {
        shadow_push(R, &before.shadow[i]);
    }
    R->eqp = before.eqp;
    s->logbuf.length = log0;
    scal_set(s, &before.scal);
    s->history = before.history;
    s->failed = before.failed;
    loop_put(R, before.loop, before.position, before.line);
    loop_live_set(R, loop_retain(before.loop));
    conds_set(s, before.conds);
    R->j = j;
    R->st = st0;
    d_reset_to(R, d_before, nd_before);
    SpanView back;
    view_take(R, cells, ncells, log0, &back);
    const char *diff = view_diff(s, &back, &before);
    if (diff != NULL) {
        span_check_fail(R, j, "units replayed and taken back for a check of a span do not give the state back", diff);
    }
    span_forward_apply(R, j, sp, fit);
    SpanView by_span;
    view_take(R, cells, ncells, log0, &by_span);
    diff = view_diff(s, &by_span, &by_units);
    if (diff != NULL) {
        span_check_fail(R, j, "a span replayed is not its units replayed one by one", diff);
    }
    size_t nd_after = 0;
    DEnt *d_after = d_snapshot(R, &nd_after);
    if (!d_snapshot_same(d_after, nd_after, d_units, nd_units)) {
        span_check_fail(R, j, "a span replayed is not its units replayed one by one", "D");
    }
    free(d_after);
    free(d_units);
    free(d_before);
    if (R->nn - nn0 != ncopies) {
        span_check_fail(R, j, "a span replayed is not its units replayed one by one", "the number of units");
    }
    for (size_t i = 0; i < ncopies; ++i) {
        if (!unit_same(s, &R->ntail[nn0 + i], &replayed[i])) {
            span_check_fail(R, j, "a span replayed is not its units replayed one by one", "a unit's placement");
        }
    }
    for (size_t i = 0; i < ncopies; ++i) {
        loop_release(s, replayed[i].loop);
        unit_plain_free(&replayed[i]);
    }
    free(replayed);
    view_free(s, &before);
    view_free(s, &by_units);
    view_free(s, &back);
    view_free(s, &by_span);
    free(cells);
}

/* ---- spans in a build ---- */

/* The fast finish or a replay at old unit R->j: the span there replayed in one step, when it fits. */
bool span_forward(Rec *R, BlockMap map, const SrcBlock *blk) {
    TexState *s = R->s;
    size_t j = R->j;
    Span *sp = span_here(R, j);
    if (sp == NULL) {
        return false;
    }
    SpanFit fit;
    memset(&fit, 0, sizeof fit);
    const char *why = NULL;
    if (!span_fits(R, j, sp, map, blk, &fit, &why)) {
        if (sp->kids != SPAN_HOT) {
            R->st.l2_refused += 1;
        }
        if (trace_on) {
            fprintf(stderr, "span   old %zu [%zu,%zu) level %u not replayed: %s\n", j, R->units[j].src_start, R->units[j].src_end,
                    sp->level, why);
        }
        return false;
    }
    size_t b = j + span_covers(sp);
    bool in_file = R->units[j].frame != NULL;
    bool dwritten = fit.ndw > 0;
    bool on_loops = R->units[j].loop != NULL || R->units[b - 1].loop_end;
    if (R->check_spans && sp->kids == SPAN_HOT) {
        span_forward_checked(R, j, sp, &fit);
    } else {
        span_forward_apply(R, j, sp, &fit);
    }
    fit_free(&fit);
    /* a line given back before the span was read again by its first unit; the next unit begins with the line its last unit gave
     * back, if it did (as replay leaves it: 5.57, 5.58) */
    s->ahead_back = R->units[b - 1].gives_back;
    if (s->ahead_back) {
        s->ahead_back_birth = s->input_top->birth;
        s->ahead_back_tok = R->units[b - 1].ahead_tok;
    }
    R->st.units_replayed += sp->nunits;
    R->st.pieces_replayed += sp->npieces;
    if (sp->kids == SPAN_HOT) {
        R->st.l1_units_replayed += sp->nunits;
        if (dwritten) {
            R->st.l1_dwritten += 1;
        }
        if (on_loops) {
            R->st.l1_loops += 1;
        }
    } else {
        R->st.l2_reused += 1;
        if (in_file) {
            R->st.l2_reused_in_files += 1;
        }
        if (dwritten) {
            R->st.l2_dwritten += 1;
        }
    }
    if (trace_on) {
        fprintf(stderr, "span   old %zu level %u replayed: %u units, D %zu\n", j, sp->level, sp->nunits, R->d.count);
    }
    if (trace_on && dwritten) {
        fprintf(stderr, "  (it wrote cells of D)\n");
    }
    return true;
}

static void span_paranoid_begin(Rec *R, size_t j, const SpanFit *fit);

bool span_paranoid_try(Rec *R, BlockMap map, const SrcBlock *blk) {
    SpanFit fit;
    memset(&fit, 0, sizeof fit);
    const char *why = NULL;
    bool fits = span_fits(R, R->j, R->units[R->j].span, map, blk, &fit, &why);
    if (fits) {
        span_paranoid_begin(R, R->j, &fit);
    }
    fit_free(&fit);
    return fits;
}

/* A planned level-1 span that begins at unit i can hold unit j: a plain unit that does not end before i began (the last iteration of a
 * loop run from a line read ahead ends where that line began when it gives it back, 5.93: span_compose_units refuses such a run). */
static bool span_run_goes_on(const Rec *R, size_t i, size_t j) {
    if (!span_unit_plain(&R->units[j], 1)) {
        return false;
    }
    return R->units[j].src_end >= R->units[i].src_start;
}

/* Before a rewind to unit R->k: the level-1 spans of the kept timeline that hold unit k and units before it go (the build replaces the
 * units after k; such a span can be neither undone nor replayed whole); the runs of plain units of the root file after k that no span
 * holds get planned spans of up to R->span_units units, made when the rewind reaches them. The last unit is never in a span. */
static void spans_plan_gap(Rec *R, SpanAt **out, size_t *n, size_t *cap, size_t from, size_t to) {
    size_t i = from;
    while (i < to) {
        if (!span_unit_plain(&R->units[i], 1)) {
            i += 1;
            continue;
        }
        size_t j = i + 1;
        while (j < to && j - i < R->span_units && span_run_goes_on(R, i, j)) {
            j += 1;
        }
        if (j - i >= 2) {
            span_at_push(out, n, cap, i, span_new(1, (uint32_t)(j - i)));
        }
        i = j;
    }
}

static void spans_plan(Rec *R) {
    size_t k = R->k;
    if (R->nunits < 3) {
        return;
    }
    size_t end = R->nunits - 1;
    SpanAt *out = NULL;
    size_t n = 0;
    size_t cap = 0;
    size_t pos = k + 1;
    for (size_t i = 0; i < R->nspans; ++i) {
        size_t first = R->spans[i].first;
        Span *sp = R->spans[i].sp;
        size_t past = first + sp->nunits;
        if (past <= k) {
            span_at_push(&out, &n, &cap, first, sp);
            continue;
        }
        if (first < k || past > end) {
            span_release(R, sp);            /* (it holds unit k and units before it, or the last unit) */
            continue;
        }
        if (first > pos) {
            spans_plan_gap(R, &out, &n, &cap, pos, first);
        }
        span_at_push(&out, &n, &cap, first, sp);
        if (past > pos) {
            pos = past;
        }
    }
    if (pos < end) {
        spans_plan_gap(R, &out, &n, &cap, pos, end);
    }
    free(R->spans);
    R->spans = out;
    R->nspans = n;
}

/* The rewind of a warm build (5.4 step 2): every unit from the last back to R->k undone, a level-1 span at a time where one ends there,
 * and a unit standing for a level-2 span in one step (body_undo). */
void rewind_units(Rec *R) {
    spans_plan(R);
    size_t i = R->nunits;
    if (R->positioned) {
        i = R->at_k;                    /* (an abandoned build left the state there; the build went forward to R->k already) */
        R->positioned = false;
    }
    size_t ti = R->nspans;
    while (i > R->k) {
        while (ti > 0 && R->spans[ti - 1].first >= i) {
            ti -= 1;
        }
        if (ti > 0) {
            const SpanAt *at = &R->spans[ti - 1];
            Span *sp = at->sp;
            if (at->first >= R->k && at->first + sp->nunits == i) {
                if (!sp->built) {
                    span_build(R, at->first, sp);
                }
                if (sp->ok) {
                    if (R->paranoid) {
                        span_back_checked(R, at->first, sp);
                    } else {
                        span_back(R, sp, R->units[at->first].line, NULL, NULL, 0, R->units[at->first].src_start,
                                  R->units[i - 1].src_end);
                    }
                    R->st.units_undone += sp->nunits;
                    R->st.l1_units_undone += sp->nunits;
                    i = at->first;
                    continue;
                }
            }
        }
        body_undo(R, &R->units[i - 1]);
        R->st.units_undone += 1;
        i -= 1;
    }
}

/* A build kept: the level-1 spans of the units before R->k stay, those the build replayed take their place in the new timeline. */
void spans_commit(Rec *R) {
    SpanAt *out = NULL;
    size_t n = 0;
    size_t cap = 0;
    for (size_t i = 0; i < R->nspans; ++i) {
        const SpanAt *at = &R->spans[i];
        if (at->first + at->sp->nunits <= R->k) {
            span_at_push(&out, &n, &cap, at->first, at->sp);
        } else {
            span_release(R, at->sp);
        }
    }
    for (size_t i = 0; i < R->ntail_spans; ++i) {
        span_at_push(&out, &n, &cap, R->k + R->tail_spans[i].first, R->tail_spans[i].sp);
    }
    free(R->spans);
    R->spans = out;
    R->nspans = n;
    R->ntail_spans = 0;
}

/* A build abandoned (or a first build): the level-1 spans it replayed are dropped; the kept timeline's stay with its units. */
void spans_abandon(Rec *R) {
    spans_at_release(R, R->tail_spans, R->ntail_spans);
    R->ntail_spans = 0;
}

void spans_free(Rec *R) {
    spans_at_release(R, R->spans, R->nspans);
    spans_at_release(R, R->tail_spans, R->ntail_spans);
    free(R->spans);
    free(R->tail_spans);
    R->spans = NULL;
    R->tail_spans = NULL;
    R->nspans = 0;
    R->ntail_spans = 0;
    R->tail_spans_cap = 0;
    free(R->span_key);
    free(R->span_slot);
    R->span_key = NULL;
    R->span_slot = NULL;
    R->span_map_cap = 0;
    R->span_map_used = 0;
}

/* Units [a, b) of the kept timeline become one unit standing for level-2 span sp (5.85, between builds): the level-1 spans that hold
 * any of them go (they borrow the units' values), those after them move down; the units' records are freed. */
void span_install(Rec *R, size_t a, size_t b, Span *sp) {
    const Unit *first = &R->units[a];
    const Unit *last = &R->units[b - 1];
    Unit nu;
    memset(&nu, 0, sizeof nu);
    nu.span = sp;
    nu.frame = frame_retain(first->frame);      /* (NULL in the root file; units_free below releases the units' own) */
    if (FAULT(FAULT_SPANFRAME)) {
        frame_release(nu.frame);
        nu.frame = NULL;                        /* fault: the span stands in the timeline as units of the root file */
    }
    nu.src_start = first->src_start;
    nu.src_end = last->src_end;
    nu.line = first->line;
    nu.log_start = first->log_start;
    nu.start = first->start;
    nu.history = first->history;
    nu.failed = first->failed;
    nu.ahead_end = last->ahead_end;
    nu.gives_back = last->gives_back;
    nu.ahead_tok = last->ahead_tok;
    size_t removed = b - a - 1;
    size_t n = 0;
    for (size_t i = 0; i < R->nspans; ++i) {
        SpanAt at = R->spans[i];
        size_t past = at.first + at.sp->nunits;
        if (past <= a) {
            R->spans[n] = at;
            n += 1;
            continue;
        }
        if (at.first < b) {
            span_release(R, at.sp);
            continue;
        }
        at.first -= removed;
        R->spans[n] = at;
        n += 1;
    }
    R->nspans = n;
    units_free(R, R->units + a, b - a);
    R->units[a] = nu;
    if (removed > 0) {
        memmove(R->units + a + 1, R->units + b, (R->nunits - b) * sizeof *R->units);
        R->nunits -= removed;
    }
}

/* ---- a level-2 span's units in the far store (5.92) ---- */

static int u32_order(const void *x, const void *y) {
    uint32_t a = *(const uint32_t *)x;
    uint32_t b = *(const uint32_t *)y;
    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

/* The token lists of the table the units' values and entries name (their bodies' writes and save entries, their pieces' overrides),
 * sorted and unique, without the empty index. */
static uint32_t *units_toks(const Rec *R, const Unit *units, size_t n, uint32_t *count) {
    TexState *s = R->s;
    size_t total = 0;
    for (size_t i = 0; i < n; ++i) {
        for (uint32_t k = 0; k < units[i].np; ++k) {
            const Piece *pc = &units[i].pc[k];
            const Body *bd = pc->body;
            total += 2 * (size_t)bd->nwrites + bd->nstart + bd->nend + pc->nov;
        }
    }
    uint32_t *toks = xmalloc((total + 1) * sizeof *toks);
    size_t m = 0;
    for (size_t i = 0; i < n; ++i) {
        for (uint32_t k = 0; k < units[i].np; ++k) {
            const Piece *pc = &units[i].pc[k];
            const Body *bd = pc->body;
            for (uint32_t x = 0; x < bd->nwrites; ++x) {
                toks[m] = val_tok(s, bd->writes[x].cell, bd->writes[x].old_v);
                toks[m + 1] = val_tok(s, bd->writes[x].cell, bd->writes[x].new_v);
                m += 2;
            }
            for (uint32_t x = 0; x < bd->nstart; ++x) {
                toks[m] = entry_tok(s, &bd->sstart[x]);
                m += 1;
            }
            for (uint32_t x = 0; x < bd->nend; ++x) {
                toks[m] = entry_tok(s, &bd->send[x]);
                m += 1;
            }
            for (uint32_t x = 0; x < pc->nov; ++x) {
                toks[m] = val_tok(s, bd->writes[pc->ov[x].index].cell, pc->ov[x].value);
                m += 1;
            }
        }
    }
    qsort(toks, m, sizeof *toks, u32_order);
    size_t unique = 0;
    for (size_t x = 0; x < m; ++x) {
        if (toks[x] == 0) {
            continue;
        }
        if (unique > 0 && toks[unique - 1] == toks[x]) {
            continue;
        }
        toks[unique] = toks[x];
        unique += 1;
    }
    *count = (uint32_t)unique;
    return toks;
}

bool span_put_children(Rec *R, size_t a, size_t b, Span *sp) {
    const char *why = NULL;
    size_t length = 0;
    /* fault spanchild: the record says a write of the last unit's last piece leaves another level */
    WriteRec *faulty = NULL;
    if (FAULT2(FAULT2_SPANCHILD)) {
        const Unit *last = &R->units[b - 1];
        for (uint32_t k = last->np; k-- > 0 && faulty == NULL;) {
            Body *bd = last->pc[k].body;
            if (bd->nwrites > 0) {
                faulty = &bd->writes[bd->nwrites - 1];
            }
        }
        if (faulty != NULL) {
            faulty->new_l += 1;
        }
    }
    /* the boxes the units name go into the record; the token lists stay in the table, held by the span */
    uint32_t ntoks = 0;
    uint32_t *toks = units_toks(R, R->units + a, b - a, &ntoks);
    uint32_t *boxes = xmalloc(((size_t)ntoks + 1) * sizeof *boxes);
    uint32_t nboxes = 0;
    uint32_t nlists = 0;
    for (uint32_t i = 0; i < ntoks; ++i) {
        if (R->s->toktab.boxes[toks[i]] != NULL) {
            boxes[nboxes] = toks[i];
            nboxes += 1;
        } else {
            toks[nlists] = toks[i];
            nlists += 1;
        }
    }
    uint8_t *data = span_children_encode(R, R->units + a, b - a, sp, boxes, nboxes, &length, &why);
    free(boxes);
    if (faulty != NULL) {
        faulty->new_l -= 1;
    }
    if (data == NULL) {
        free(toks);
        if (trace_on) {
            fprintf(stderr, "freeze [%zu,%zu): its units stay out of the far store: %s\n", a, b, why);
        }
        return false;
    }
    StoreRef ref;
    bool put = store_put(data, length, &ref);
    free(data);
    if (!put) {
        free(toks);
        return false;
    }
    if (FAULT2(FAULT2_SPANFAR) && R->fz.last_far.file != 0) {
        store_forget(&ref);
        ref = R->fz.last_far;               /* fault: the record of the span made before (intact, of other units) */
        store_live(&ref);
    }
    R->fz.last_far = ref;
    sp->toks = toks;
    sp->ntoks = nlists;
    for (uint32_t i = 0; i < sp->ntoks; ++i) {
        toktab_rec_retain(R->s, sp->toks[i]);
    }
    sp->far = ref;
    sp->kids = SPAN_FAR;
    R->fz.far_written += 1;
    R->fz.far_bytes += length;
    return true;
}

/* The unit after span sp's units as composing them must find it: where the span ends (span_compose_units checks the scalars against
 * it). */
static Unit span_next_unit(const Span *sp, const Unit *kids, size_t n, Frame *frame) {
    Unit next;
    memset(&next, 0, sizeof next);
    next.start = sp->out;
    next.history = sp->hist_out;
    next.failed = sp->failed_out;
    next.line = sp->line + sp->end_lines;
    next.frame = frame;
    next.src_start = kids[n - 1].src_end;
    return next;
}

/* Whether units `kids`, read back where span sp was made, compose into sp: the same writes, save stacks, output operations, line
 * marks and guards (NULL), or what differs. Paranoid mode and NUTEX_CHECK_SPANS compare their input set with the span's too (it
 * sorts every read of every piece: four times the rest); otherwise the units' reads are their own, tested piece by piece as any old
 * unit's where they are replayed. */
static const char *kids_differ(Rec *R, const Span *sp, const Unit *kids, size_t n, Frame *frame) {
    if (n != sp->nunits || kids[0].line != sp->line) {
        return "its units do not begin where it does";
    }
    Unit next = span_next_unit(sp, kids, n, frame);
    Span *c = span_new(2, (uint32_t)n);
    const char *why = NULL;
    bool full = R->paranoid || R->check_spans;
    unsigned what = 0;
    if (full) {
        what = COMPOSE_INPUT_SET;
    }
    if (!span_compose_units(R, kids, n, &next, 0, c, what, &why)) {
        span_free_loose(c);
        free(c);
        return why;
    }
    const char *diff = spans_differ(c, sp, full);
    if (diff == NULL && (c->pages != sp->pages || c->low != sp->low)) {
        diff = "the pages or the depth of the save stack";
    }
    span_free_loose(c);
    free(c);
    return diff;
}

/* Units `kids`, read back where the span that unit u stands for was made, moved to where u stands in the kept timeline (followed by
 * unit `next`): their bytes and lines; their transcript, laid out from the columns u began at, as each unit replayed alone lays out
 * its own, ending where `next` begins; and the lines of the group boundaries their pieces find, worked forward from those u's span
 * found where it was last replayed (Unit.span_sl) as each piece replayed alone records them (span_copies). False (with why) when a
 * piece does not find its depth of the save stack, or the transcript does not end where `next` begins. */
static bool kids_place(const Rec *R, const Unit *u, const Unit *next, const Span *sp, Unit *kids, size_t n, size_t src0,
                       const char **why) {
    long delta = (long)u->src_start - (long)src0;
    long dline = u->line - kids[0].line;
    if ((long)kids[n - 1].src_end + delta != (long)u->src_end) {
        *why = "its units do not end where it does";
        return false;
    }
    StrBuf laid = {0};
    int file_off = u->start.file_off;
    int term_off = u->start.term_off;
    bool laid_ok = true;
    for (size_t i = 0; i < n; ++i) {
        Unit *k = &kids[i];
        k->src_start = (size_t)((long)k->src_start + delta);
        k->src_end = (size_t)((long)k->src_end + delta);
        if (k->ahead_end != 0) {
            k->ahead_end = (size_t)((long)k->ahead_end + delta);
        }
        k->line += dline;
        k->log_start = u->log_start + laid.length;
        k->start.file_off = file_off;
        k->start.term_off = term_off;
        for (uint32_t x = 0; x < k->np && laid_ok; ++x) {
            laid_ok = rec_transcript_lay(R->s, &laid, &file_off, &term_off, k->pc[x].body->tr, k->pc[x].body->ntr);
        }
    }
    size_t laid_length = laid.length;
    strbuf_free(&laid);
    if (!laid_ok || u->log_start + laid_length != next->log_start || file_off != next->start.file_off ||
        term_off != next->start.term_off) {
        *why = "its units' transcript does not end where the unit after it begins";
        return false;
    }
    if (dline == 0 && u->span_sl == NULL) {
        return true;
    }
    LineVec sim = {NULL, 0, 0};
    uint32_t bound = 0;
    for (uint32_t i = 0; i < sp->n_in; ++i) {
        SaveEntry e = span_in_entry(sp, u->span_sl, i, &bound);
        line_vec_push(&sim, (long)e.value);
    }
    for (size_t i = 0; i < n; ++i) {
        Unit *k = &kids[i];
        for (uint32_t x = 0; x < k->np; ++x) {
            Piece *pc = &k->pc[x];
            const Body *bd = pc->body;
            if (bd->low < sp->low || bd->low - sp->low + bd->nstart > sim.n) {
                free(sim.v);
                *why = "a piece of its units does not find its depth of the save stack";
                return false;
            }
            size_t base = bd->low - sp->low;
            size_t nb = 0;
            for (uint32_t e = 0; e < bd->nstart; ++e) {
                if (bd->sstart[e].kind != SAVE_BOUNDARY) {
                    continue;
                }
                pc->sl[nb] = sim.v[base + e];
                nb += 1;
            }
            sim.n = base;
            for (uint32_t e = 0; e < bd->nend; ++e) {
                SaveEntry moved = relocate(bd, &bd->send[e], k->line);
                line_vec_push(&sim, (long)moved.value);
            }
        }
    }
    free(sim.v);
    return true;
}

/* The `n` units take the place of old unit j in the kept timeline; what refers to the old units after j moves with them. */
static void kids_install(Rec *R, size_t j, Unit *kids, size_t n) {
    size_t extra = n - 1;
    if (R->nunits + extra + 1 > R->ucap) {
        size_t cap = R->nunits + extra + 1;
        if (cap < R->ucap * 2) {
            cap = R->ucap * 2;
        }
        R->units = xrealloc(R->units, cap * sizeof *R->units);
        R->ucap = cap;
    }
    Unit old = R->units[j];
    memmove(R->units + j + n, R->units + j + 1, (R->nunits - j - 1) * sizeof *R->units);
    memcpy(R->units + j, kids, n * sizeof *kids);
    R->nunits += extra;
    units_free(R, &old, 1);                 /* (the span: the units took their own holders) */
    for (size_t i = 0; i < R->nspans; ++i) {
        if (R->spans[i].first > j) {
            R->spans[i].first += extra;
        }
    }
    for (size_t i = 0; i < R->nfexp; ++i) {
        if (R->fexp[i].until >= j) {
            R->fexp[i].until += extra;      /* (the span read the file: its last unit does, or one before it) */
        }
    }
    if (R->para_span > (long)j) {
        R->para_span += (long)extra;
    }
    if (R->positioned && R->at_k > j) {
        R->at_k += extra;
    }
    R->timeline_serial += 1;
}

/* Level-1 spans over units [j, j + n) of the kept timeline, which a level-2 span's units read back just took the place of (5.92): runs
 * of up to Rec.span_units units of the root file, composed from the units, so that a build that cannot reuse the level-2 span whole
 * replays them a level-1 span at a time where one fits. Their units were checked to compose into it (kids_differ); a level-1 span
 * replayed is compared with its units replayed one by one under NUTEX_CHECK_SPANS, as a rewind's are. */
static void kids_spans(Rec *R, size_t j, size_t n) {
    SpanAt *made = NULL;
    size_t nmade = 0;
    size_t cap = 0;
    size_t i = j;
    size_t end = j + n;
    while (i < end) {
        if (!span_unit_plain(&R->units[i], 1)) {
            i += 1;
            continue;
        }
        size_t b = i + 1;
        while (b < end && b - i < R->span_units && span_run_goes_on(R, i, b)) {
            b += 1;
        }
        if (b - i >= 2 && b < R->nunits) {
            Span *t = span_new(1, (uint32_t)(b - i));
            const char *why = NULL;
            t->built = true;
            R->st.l1_built += 1;
            if (span_compose_units(R, R->units + i, b - i, &R->units[b], i, t, 0, &why)) {
                t->ok = true;
            } else {
                span_free_loose(t);
                R->st.l1_refused += 1;
            }
            span_at_push(&made, &nmade, &cap, i, t);
        }
        i = b;
    }
    if (nmade == 0) {
        return;
    }
    /* (none of the timeline's level-1 spans holds a unit of [j, j + n): the unit that stood there was a level-2 span's) */
    size_t at = 0;
    while (at < R->nspans && R->spans[at].first < j) {
        at += 1;
    }
    R->spans = xrealloc(R->spans, (R->nspans + nmade + 1) * sizeof *R->spans);
    memmove(R->spans + at + nmade, R->spans + at, (R->nspans - at) * sizeof *R->spans);
    memcpy(R->spans + at, made, nmade * sizeof *made);
    R->nspans += nmade;
    free(made);
}

/* A record of span units that cannot be read back, or is not the span's: said once. One the store gave back intact that is not the
 * span's units is a mismatch for paranoid mode and NUTEX_CHECK_SPANS; otherwise the store is broken, so that the build goes on
 * executing the units and the session is dropped after it (5.87). */
static void descend_refuse(Rec *R, size_t j, const char *why, bool intact) {
    R->st.l2_far_refused += 1;
    if (intact && (R->paranoid || R->check_spans)) {
        fprintf(stderr, "NuTeX: PARANOID MISMATCH: the units of the level-2 span at old unit %zu read back are not its units (%s)\n",
                j, why);
        fflush(stderr);
        exit(99);
    }
    static bool said = false;
    if (!said) {
        fprintf(stderr, "NuTeX: the far store is damaged: the units of a level-2 span (%s); the session is dropped and the document "
                "built again from its start\n", why);
        said = true;
    }
    store_refuse();
}

bool span_descend(Rec *R, size_t j) {
    if (j >= R->nunits) {
        return false;
    }
    Unit *u = &R->units[j];
    Span *sp = u->span;
    if (sp == NULL || sp->kids != SPAN_FAR || store_broken()) {
        return false;
    }
    double t0 = now_ms();
    char swhy[256];
    uint8_t *data = store_get(&sp->far, swhy, sizeof swhy);
    if (data == NULL) {
        descend_refuse(R, j, swhy, false);
        return false;
    }
    size_t n = 0;
    size_t src0 = 0;
    const char *why = NULL;
    double t_got = now_ms();
    Unit *kids = span_children_decode(R, sp, u->frame, data, sp->far.len, &n, &src0, &why);
    free(data);
    if (kids == NULL) {
        descend_refuse(R, j, why, true);
        return false;
    }
    double t_decoded = now_ms();
    why = kids_differ(R, sp, kids, n, u->frame);
    if (why == NULL && j + 1 >= R->nunits) {
        why = "no unit after it";
    }
    if (why == NULL) {
        (void)kids_place(R, u, &R->units[j + 1], sp, kids, n, src0, &why);
    }
    if (why == NULL && u->nadj > 0 && !placements_adjust(R, kids, n, u->span_adj, u->nadj)) {
        why = "its units do not leave a cell its placement keeps where the placement does";
    }
    if (why != NULL) {
        units_free(R, kids, n);
        free(kids);
        descend_refuse(R, j, why, true);
        return false;
    }
    double t_checked = now_ms();
    uint32_t far_len = sp->far.len;
    kids_install(R, j, kids, n);            /* (the unit standing for the span goes, and may take the span with it) */
    free(kids);
    double t_installed = now_ms();
    kids_spans(R, j, n);
    if (trace_on) {
        fprintf(stderr, "descend old %zu: %zu units read back (%u bytes) in %.2f ms: read %.2f, decoded %.2f, checked %.2f, installed "
                "%.2f, level-1 spans %.2f\n", j, n, far_len, now_ms() - t0, t_got - t0, t_decoded - t_got, t_checked - t_decoded,
                t_installed - t_checked, now_ms() - t_installed);
    }
    R->st.l2_descended += 1;
    R->st.l2_descended_units += (long)n;
    R->st.t_descend += now_ms() - t0;
    return true;
}

static bool span_far_move(Span *sp) {
    if (sp == NULL || sp->far.file == 0) {
        return true;
    }
    return store_move(&sp->far);
}

bool spans_far_move(Rec *R) {
    for (size_t i = 0; i < R->nunits; ++i) {
        if (!span_far_move(R->units[i].span)) {
            return false;
        }
    }
    for (size_t i = 0; i < R->nn; ++i) {
        if (!span_far_move(R->ntail[i].span)) {
            return false;
        }
    }
    for (size_t i = 0; i < R->nreplaced; ++i) {
        if (!span_far_move(R->replaced[i].span)) {
            return false;
        }
    }
    return true;
}

/* ---- paranoid mode: a level-2 span that would be reused is executed instead, and compared where its units end ---- */

typedef struct SpanCheck {
    DEnt *d;                            /* D where it began */
    size_t nd;
    size_t log0;                        /* the transcript's length there, and its columns */
    int file_off, term_off;
    size_t items0;                      /* the items shipped so far */
    long line;                          /* the line it began on */
    SpanDWrite dw[SPAN_ADJ_MAX];        /* the cells of D it would write, and where it would leave them (SpanFit.dw) */
    uint32_t ndw;
} SpanCheck;

void span_paranoid_drop(Rec *R) {
    if (R->span_check != NULL) {
        free(R->span_check->d);
        free(R->span_check);
        R->span_check = NULL;
    }
    R->para_span = -1;
}

static void span_paranoid_begin(Rec *R, size_t j, const SpanFit *fit) {
    span_paranoid_drop(R);
    SpanCheck *c = xcalloc(1, sizeof *c);
    c->ndw = fit->ndw;
    memcpy(c->dw, fit->dw, fit->ndw * sizeof *c->dw);
    c->d = d_snapshot(R, &c->nd);
    c->log0 = R->s->logbuf.length;
    c->file_off = R->s->file_offset;
    c->term_off = R->s->term_offset;
    pdf_items(R->s, &c->items0);
    c->line = R->s->input_top->line_number;
    R->span_check = c;
    R->para_span = (long)j;
}

static void span_paranoid_fail(Rec *R, const char *what) {
    size_t j = (size_t)R->para_span;
    fprintf(stderr, "NuTeX: PARANOID MISMATCH in span old unit %zu (source bytes %zu..%zu): %s\n", j, R->units[j].src_start,
            R->units[j].src_end, what);
    fflush(stderr);
    exit(99);
}

/* A checkpoint of the build after the old timeline moved past span unit R->para_span: where the units executed in its place have
 * reached its end (the old unit after it is at the place of the build), the state must be the one it would have left; past it, they
 * did not end where it ends. */
void span_paranoid_point(Rec *R) {
    if (R->para_span < 0 || R->j <= (size_t)R->para_span) {
        return;
    }
    TexState *s = R->s;
    size_t j = (size_t)R->para_span;
    bool in_loop = R->live_loop != NULL;    /* (a loop checkpoint: inside a line, 5.93) */
    if (R->j > j + 1 || (!in_loop && !input_fits(R, R->units[j].frame))) {
        span_paranoid_fail(R, "the units executed in its place do not end where it ends");
    }
    size_t end = R->units[j].src_end;
    size_t pos = 0;
    long pos_line = 0;
    loop_file_place(s, &pos, &pos_line);
    uint32_t anchor = 0;
    if (R->units[j].frame != NULL) {
        anchor = R->units[j].frame->anchor;
    }
    BlockMap m = file_map(R, anchor);
    const SrcBlock *b = block_at(m, pos);
    if (b == NULL) {
        span_paranoid_fail(R, "the units executed in its place left the text it was found in");
    }
    long mapped = (long)end + ((long)b->new_start - (long)b->old_start);
    if ((long)pos < mapped || (in_loop && (long)pos == mapped)) {
        return;                         /* (not there yet; a loop checkpoint is inside the line that ends there) */
    }
    if ((long)pos > mapped || in_loop) {
        span_paranoid_fail(R, "the units executed in its place do not end where it ends");
    }
    const Unit *u = &R->units[j];
    const Span *sp = u->span;
    SpanCheck *c = R->span_check;
    R->st.l2_checked += 1;
    /* the cells of D it would write: at the values it would leave them, and out of D (a virtual file's: in D with the old timeline's
     * value after it, unless that is the one it would leave) */
    for (uint32_t i = 0; i < c->ndw; ++i) {
        const SpanDWrite *x = &c->dw[i];
        if (cell_peek(s, x->cell) != x->end_v || level_peek(s, x->cell) != x->end_l) {
            span_paranoid_fail(R, "a cell of D it writes is not where it would leave it");
        }
        for (size_t k = 0; k < c->nd; ++k) {
            if (c->d[k].cell != x->cell) {
                continue;
            }
            if (x->relative && (x->end_v != x->old_v || x->end_l != x->old_l)) {
                c->d[k].ov = x->old_v;
                c->d[k].ol = x->old_l;
            } else {
                memmove(&c->d[k], &c->d[k + 1], (c->nd - k - 1) * sizeof *c->d);
                c->nd -= 1;
            }
            break;
        }
    }
    /* D: as it was where the span began, but for those cells and the files whose last reader has passed */
    size_t nd = 0;
    DEnt *now = d_snapshot(R, &nd);
    size_t x = 0;
    size_t y = 0;
    while (x < c->nd || y < nd) {
        if (y < nd && (x >= c->nd || now[y].cell < c->d[x].cell)) {
            trace_cell(s, "  span paranoid: D holds", now[y].cell, " which it did not");
            free(now);
            span_paranoid_fail(R, "a cell differs from the old timeline where the units executed in its place end");
        }
        if (x < c->nd && (y >= nd || c->d[x].cell < now[y].cell)) {
            CellRegion region = CELL_REGION(c->d[x].cell);
            if (region != REGION_FILE && region != REGION_LINE) {
                free(now);
                span_paranoid_fail(R, "a cell of D where it began is no longer in D");
            }
            x += 1;
            continue;
        }
        if (now[y].ov != c->d[x].ov || now[y].ol != c->d[x].ol) {
            free(now);
            span_paranoid_fail(R, "a cell of D has another old value where the units executed in its place end");
        }
        x += 1;
        y += 1;
    }
    free(now);
    /* the save stack above its low depth, as it leaves it on the lines it is on */
    long shift = c->line - sp->line;
    if (s->save_length != sp->low + sp->n_out) {
        span_paranoid_fail(R, "the save stack has another depth where its units end");
    }
    for (uint32_t i = 0; i < sp->n_out; ++i) {
        SaveEntry e = span_entry_moved(&sp->s_out[i], shift);
        if (!entry_same(&s->save[sp->low + i], &e)) {
            span_paranoid_fail(R, "an entry of the save stack differs where its units end");
        }
    }
    Scal sc = scal_now(s);
    sc.file_off = sp->out.file_off;         /* (the columns: where its transcript laid out from those it began at ends, below) */
    sc.term_off = sp->out.term_off;
    if (!scal_equal(&sc, &sp->out) || sc.errors != sp->out.errors || s->history != sp->hist_out || s->failed != sp->failed_out) {
        span_paranoid_fail(R, "the scalars, errors or history differ where its units end");
    }
    /* the transcript: the span's laid out from the columns where it began */
    StrBuf laid = {0};
    int file_off = c->file_off;
    int term_off = c->term_off;
    if (!rec_transcript_lay(s, &laid, &file_off, &term_off, sp->tr, sp->ntr)) {
        span_paranoid_fail(R, "its transcript is damaged");
    }
    bool log_same = s->logbuf.length - c->log0 == laid.length;
    if (log_same && laid.length > 0) {
        log_same = memcmp(s->logbuf.data + c->log0, laid.data, laid.length) == 0;
    }
    strbuf_free(&laid);
    if (!log_same || file_off != s->file_offset || term_off != s->term_offset) {
        span_paranoid_fail(R, "the transcript differs");
    }
    size_t nitems = 0;
    PdfItem *const *items = pdf_items(s, &nitems);
    size_t k = c->items0;
    for (uint32_t i = 0; i < sp->nvops; ++i) {
        if (sp->vops[i].item == NULL) {
            continue;
        }
        if (k >= nitems || !pdf_item_equal(items[k], sp->vops[i].item)) {
            span_paranoid_fail(R, "a shipped item differs");
        }
        k += 1;
    }
    if (k != nitems) {
        span_paranoid_fail(R, "the units executed in its place shipped more items");
    }
    span_paranoid_drop(R);
}
