/* Cursor sync (docs/tex-core-roadmap.md 5.90; docs/nutex.md "Cursor sync"): which source line the material of a page came from.
 *
 * While a horizontal list is built, its nest level keeps where the material of each source line begins (NestFrame.sync: the index
 * in the list and the id of the line, record.c rec_sync_id): an entry when the level is pushed, and one whenever a line of a file is
 * read while that level is the innermost list (or the list right under an inline formula). The boxes made from the list (the lines
 * of a paragraph, \hbox, a display) carry those pairs with their indices in the box (Node.sync), and ship_out puts on the page a
 * rectangle per pair (PdfItem.sync) from where the line's material begins to where the next line's does or the box ends. Nothing
 * here changes what TeX does: the tags are output only, and the boxes that carry them are compared with them.
 *
 * A line id names a line of a file, and its LINE cell holds the line's number in the source being built: an edit above moves the
 * number and leaves the id, the tags, the boxes and the pages as they were, and an answer reads the number when it is asked. */
#include "tex.h"
#include "pdfout.h"
#include "font.h"

#include <stdlib.h>
#include <string.h>

/* A pair (at, id) at the end of the level's pairs: indices never decrease (material taken off the end since, by \unskip or \lastbox,
 * takes its pairs with it), and a line that begins where another began replaces it (nothing of that line is in the list). */
static void frame_sync_push(NestFrame *f, uint32_t at, uint32_t id) {
    while (f->nsync > 0 && f->sync[2 * (f->nsync - 1)] >= at) {
        f->nsync -= 1;
    }
    if (f->nsync > 0 && f->sync[2 * (f->nsync - 1) + 1] == id) {
        return;                                 /* (the line before goes on) */
    }
    if (f->nsync == f->csync) {
        uint32_t cap = 8;
        if (f->csync > 0) {
            cap = f->csync * 2;
        }
        f->sync = xrealloc(f->sync, 2 * (size_t)cap * sizeof *f->sync);
        f->csync = cap;
    }
    f->sync[2 * f->nsync] = at;
    f->sync[2 * f->nsync + 1] = id;
    f->nsync += 1;
}

/* True when material made now is tagged: a recorder is running and no output routine is (a box made there, a running head, holds
 * the material of no line: the line being read when the page filled is not where it came from). The test is a read of the cell, so
 * a piece that tags material is replayed only where the output routine is as active as it was. */
static bool sync_tagging(TexState *s) {
    if (s->rec == NULL) {
        return false;
    }
    return cell_get(s, CELL(REGION_PSEUDO, PS_OUTPUT_ACTIVE)) == 0;
}

/* A horizontal list or a display begins (push_nest): its first material comes from the line being read. */
void sync_list_begins(TexState *s, NestFrame *f) {
    if (!sync_tagging(s)) {
        return;
    }
    uint32_t id = rec_sync_id(s);
    if (id == 0) {
        return;
    }
    frame_sync_push(f, (uint32_t)f->list.count, id);
}

/* A line of a file has been read: the material that comes next is the line's, in the innermost horizontal list (or the one under an
 * inline formula, which ends up in it), or in the display being built (whose lines all tag its box). */
void sync_line_read(TexState *s) {
    s->sync_cs_at = SYNC_COL_NONE;              /* (no control sequence of this line read yet: 5.91) */
    if (s->rec == NULL || s->nest_len == 0 || s->input_file == 0) {
        return;
    }
    if (s->input[s->input_file - 1].limit <= 0) {
        return;                                 /* (an empty line, the \par between paragraphs: no material, and no id) */
    }
    NestFrame *f = &s->nest[s->nest_len - 1];
    if (f->mode == -MMODE_ID && s->nest_len >= 2) {
        f = &s->nest[s->nest_len - 2];
    }
    if (abs(f->mode) != HMODE_ID && f->mode != MMODE_ID) {
        return;
    }
    if (!sync_tagging(s)) {
        return;
    }
    uint32_t id = rec_sync_id(s);
    if (id == 0) {
        return;
    }
    frame_sync_push(f, (uint32_t)f->list.count, id);
}

/* ---- columns (roadmap 5.91) ----
 *
 * A character or ligature node made from a character token has a column word: the byte of its source line where the token began
 * (InputLevel.line is the line as read: its trailing spaces gone, the end-of-line character added) when the token was read from that
 * line, or the column of the last control sequence (or active character) read from the line and expanded when it came from a token list (a macro's
 * output: \TeX, the letters of \emph{word} and of an inputenc character), with SYNC_COL_INEXACT, or SYNC_COL_NONE when none was read
 * on the line yet. A ligature has the column of its first character. A box keeps only the columns sync_col_next does not predict:
 * after a node with an exact column c made of n characters, followed by g glue nodes, the next character's column is c + n + g (a
 * word goes on, a single space separates words); after an inexact one, the same column. A line's first character is never
 * predicted. */

/* The column word of the token just read (cur_tok): see above. A token put back keeps the column it had. */
uint32_t sync_token_col(const TexState *s) {
    if (s->rec == NULL || s->input_length == 0 || s->input_file == 0) {
        return SYNC_COL_NONE;
    }
    const InputLevel *top = s->input_top;
    if (top->kind == LV_TOKENS) {
        if (top->token_type == TT_BACKED_UP && top->sync_col != SYNC_COL_NONE && top->index > 0) {
            return top->sync_col;               /* (index 0: the token was put back after cur_tok was made, as \futurelet does) */
        }
        if (s->sync_cs_at >= SYNC_COL_INEXACT) {
            return SYNC_COL_NONE;
        }
        return s->sync_cs_at | SYNC_COL_INEXACT;
    }
    if (top != &s->input[s->input_file - 1]) {
        return SYNC_COL_NONE;
    }
    if (s->input_file != 1 && (!top->on_disk || top->name_code != 20)) {
        return SYNC_COL_NONE;                   /* (a \read line, \scantokens: not a line of a file the requests know) */
    }
    if (s->sync_file_at >= SYNC_COL_INEXACT) {
        return SYNC_COL_NONE;
    }
    return s->sync_file_at;
}

/* A control sequence (or active character) is expanded: when it was read from the line, what its expansion typesets has its column
 * (sync_expansion_begins in tex.h calls this where the token may have one). */
void sync_expansion_from_line(TexState *s) {
    if (s->rec == NULL) {
        return;
    }
    uint32_t col = sync_token_col(s);
    if (col < SYNC_COL_INEXACT) {
        s->sync_cs_at = col;
    }
}

/* Node `at` of the innermost list (just appended) has column word `col`: entries at or after it are gone (their nodes left the list). */
void sync_col_set(TexState *s, uint32_t at, uint32_t col) {
    if (s->rec == NULL || s->nest_len == 0) {
        return;
    }
    NestFrame *f = &s->nest[s->nest_len - 1];
    while (f->ncols > 0 && f->cols[2 * (f->ncols - 1)] >= at) {
        f->ncols -= 1;
    }
    if (col == SYNC_COL_NONE) {
        return;
    }
    if (f->ncols == f->ccols) {
        uint32_t cap = 64;
        if (f->ccols > 0) {
            cap = f->ccols * 2;
        }
        f->cols = xrealloc(f->cols, 2 * (size_t)cap * sizeof *f->cols);
        f->ccols = cap;
    }
    f->cols[2 * f->ncols] = at;
    f->cols[2 * f->ncols + 1] = col;
    f->ncols += 1;
}

/* The nodes from `at` on of the innermost list became one ligature at `at`: it has the column of the first of them that had one. */
void sync_col_ligature(TexState *s, uint32_t at) {
    if (s->rec == NULL || s->nest_len == 0) {
        return;
    }
    NestFrame *f = &s->nest[s->nest_len - 1];
    uint32_t col = SYNC_COL_NONE;
    for (uint32_t k = 0; k < f->ncols; ++k) {
        if (f->cols[2 * k] >= at) {
            col = f->cols[2 * k + 1];
            break;
        }
    }
    sync_col_set(s, at, col);
}

uint32_t sync_node_chars(const Node *p) {
    if (p->type == N_LIGATURE && p->list != NULL && p->list->count > 1) {
        return p->list->count;
    }
    return 1;
}

void sync_col_begin(SyncColCursor *c, const NodeSync *t) {
    c->t = t;
    c->kp = 0;
    c->kc = 0;
    c->has_last = false;
    c->last = SYNC_COL_NONE;
    c->last_n = 0;
    c->glue = 0;
}

static uint32_t col_predicted(const SyncColCursor *c) {
    if (!c->has_last) {
        return SYNC_COL_NONE;
    }
    if (c->last & SYNC_COL_INEXACT) {
        return c->last;
    }
    uint64_t v = (uint64_t)c->last + c->last_n + c->glue;
    if (v >= SYNC_COL_INEXACT) {
        return SYNC_COL_NONE;
    }
    return (uint32_t)v;
}

/* The cursor is at node `index` of the box (called for every index in order, with the node there): a pair there starts a line. */
static void col_at_index(SyncColCursor *c, uint32_t index) {
    if (c->t == NULL) {
        return;
    }
    while (c->kp < c->t->n && c->t->at[2 * c->kp] <= index) {
        c->has_last = false;
        c->kp += 1;
    }
}

static void col_after(SyncColCursor *c, const Node *p, uint32_t col) {
    c->last = col;
    c->has_last = col != SYNC_COL_NONE;
    c->last_n = sync_node_chars(p);
    c->glue = 0;
}

/* The column word of node `index` of the box (p, every index in order): SYNC_COL_NONE for any node but a character or ligature. */
uint32_t sync_col_next(SyncColCursor *c, uint32_t index, const Node *p) {
    col_at_index(c, index);
    if (p->type == N_GLUE) {
        c->glue += 1;
        return SYNC_COL_NONE;
    }
    if (p->type != N_CHAR && p->type != N_LIGATURE) {
        return SYNC_COL_NONE;
    }
    uint32_t col = col_predicted(c);
    if (c->t != NULL) {
        const uint32_t *cols = c->t->at + 2 * (size_t)c->t->n;
        while (c->kc < c->t->ncol && cols[2 * c->kc] < index) {
            c->kc += 1;
        }
        if (c->kc < c->t->ncol && cols[2 * c->kc] == index) {
            col = cols[2 * c->kc + 1];
            c->kc += 1;
        }
    }
    col_after(c, p, col);
    return col;
}

/* The tags of a box that hpack makes from `list` (called before hpack, which takes the list): the n pairs with their indices moved to
 * where the nodes land in the box, and the columns of its characters (ncols entries (index in `list`, column word)) that
 * sync_col_next would not predict. With `adjusting`, hpack takes insertions, marks and adjust material out of the list. */
NodeSync *sync_tags_of_list(const NodeVec *list, const uint32_t *pairs, uint32_t n, const uint32_t *cols, uint32_t ncols, bool adjusting) {
    if (n == 0) {
        return NULL;
    }
    uint32_t *out = xmalloc(2 * (size_t)n * sizeof *out);
    uint32_t nout = 0;
    uint32_t k = 0;
    uint32_t kept = 0;
    for (size_t i = 0; i <= list->count; ++i) {
        while (k < n && pairs[2 * k] <= i) {
            /* (a pair at the same kept index as the one before replaces it: the earlier line's material was taken out) */
            if (nout > 0 && out[2 * (nout - 1)] == kept) {
                nout -= 1;
            }
            if (nout == 0 || out[2 * (nout - 1) + 1] != pairs[2 * k + 1]) {
                out[2 * nout] = kept;
                out[2 * nout + 1] = pairs[2 * k + 1];
                nout += 1;
            }
            k += 1;
        }
        if (i == list->count) {
            break;
        }
        const Node *p = list->items[i];
        bool taken = false;
        if (adjusting && (p->type == N_INS || p->type == N_MARK || p->type == N_ADJUST)) {
            taken = true;
        }
        if (!taken) {
            kept += 1;
        }
    }
    /* (pairs at the end of the box: lines whose material never came) */
    while (nout > 0 && out[2 * (nout - 1)] >= kept) {
        nout -= 1;
    }
    if (nout == 0) {
        free(out);
        return NULL;
    }
    /* the columns, as the box's cursor would read them: an entry where it would predict another */
    SyncColCursor c;
    sync_col_begin(&c, NULL);
    uint32_t *made = NULL;
    uint32_t nmade = 0;
    uint32_t cmade = 0;
    uint32_t kc = 0;
    uint32_t kp = 0;
    kept = 0;
    for (size_t i = 0; i < list->count; ++i) {
        const Node *p = list->items[i];
        if (adjusting && (p->type == N_INS || p->type == N_MARK || p->type == N_ADJUST)) {
            continue;
        }
        while (kp < nout && out[2 * kp] <= kept) {
            c.has_last = false;
            kp += 1;
        }
        uint32_t actual = SYNC_COL_NONE;
        while (kc < ncols && cols[2 * kc] < i) {
            kc += 1;
        }
        if (kc < ncols && cols[2 * kc] == i) {
            actual = cols[2 * kc + 1];
        }
        if (p->type == N_GLUE) {
            c.glue += 1;
        } else if (p->type == N_CHAR || p->type == N_LIGATURE) {
            if (actual != col_predicted(&c)) {
                if (nmade == cmade) {
                    cmade = cmade * 2;
                    if (cmade == 0) {
                        cmade = 16;
                    }
                    made = xrealloc(made, 2 * (size_t)cmade * sizeof *made);
                }
                made[2 * nmade] = kept;
                made[2 * nmade + 1] = actual;
                nmade += 1;
            }
            col_after(&c, p, actual);
        }
        kept += 1;
    }
    NodeSync *t = node_sync_new(out, nout, made, nmade);
    free(out);
    free(made);
    return t;
}

/* The index in the box of the item at `index` of the list the last hpack packed (insertions, marks and adjust material already left
 * out, as the tags count): an item that went into a native word before it lands just after that word, where the material after the
 * word begins. */
static uint32_t merged_index(const TexState *s, uint32_t index) {
    uint64_t shift = 0;
    for (uint32_t k = 0; k < s->pack_nmerges; ++k) {
        uint64_t at = (uint64_t)s->pack_merges[2 * k] + shift;     /* the word's index in the list */
        uint64_t count = s->pack_merges[2 * k + 1];
        if (index <= at) {
            break;
        }
        uint64_t inside = index - at - 1;
        if (inside >= count) {
            shift += count;
            continue;
        }
        shift += inside;
        break;
    }
    return (uint32_t)(index - shift);
}

NodeSync *sync_tags_merged(const TexState *s, NodeSync *tags, uint32_t count) {
    if (tags == NULL || s->pack_nmerges == 0) {
        return tags;
    }
    uint32_t *pairs = xmalloc(2 * (size_t)tags->n * sizeof *pairs);
    uint32_t npairs = 0;
    for (uint32_t k = 0; k < tags->n; ++k) {
        uint32_t at = merged_index(s, tags->at[2 * k]);
        uint32_t id = tags->at[2 * k + 1];
        /* (as in sync_tags_of_list: a pair at the index of the one before replaces it, and a line follows itself once) */
        if (npairs > 0 && pairs[2 * (npairs - 1)] == at) {
            npairs -= 1;
        }
        if (npairs == 0 || pairs[2 * (npairs - 1) + 1] != id) {
            pairs[2 * npairs] = at;
            pairs[2 * npairs + 1] = id;
            npairs += 1;
        }
    }
    while (npairs > 0 && pairs[2 * (npairs - 1)] >= count) {
        npairs -= 1;
    }
    /* (the columns are of characters and ligatures, which no word takes in: they only move) */
    const uint32_t *old_cols = tags->at + 2 * (size_t)tags->n;
    uint32_t *cols = NULL;
    if (tags->ncol > 0) {
        cols = xmalloc(2 * (size_t)tags->ncol * sizeof *cols);
    }
    for (uint32_t k = 0; k < tags->ncol; ++k) {
        cols[2 * k] = merged_index(s, old_cols[2 * k]);
        cols[2 * k + 1] = old_cols[2 * k + 1];
    }
    NodeSync *t = node_sync_new(pairs, npairs, cols, tags->ncol);
    free(pairs);
    free(cols);
    free(tags);
    return t;
}

/* The tags of the box being packed from the innermost level's list (package, \hbox and the cells of an alignment). */
NodeSync *sync_tags_of_frame(const NestFrame *f, bool adjusting) {
    return sync_tags_of_list(&f->list, f->sync, f->nsync, f->cols, f->ncols, adjusting);
}

/* \unhbox or \unhcopy appended the list of `box` to the innermost list from index `base` on, leaving out the nodes `dropped` says
 * (NULL: none): the box's tags go with its material. */
void sync_unpacked(TexState *s, const Node *box, size_t base, bool (*dropped)(const Node *)) {
    if (box->sync == NULL || s->nest_len == 0) {
        return;
    }
    NestFrame *f = &s->nest[s->nest_len - 1];
    if (abs(f->mode) != HMODE_ID) {
        return;
    }
    uint32_t k = 0;
    size_t kept = 0;
    uint32_t count = 0;
    if (box->list != NULL) {
        count = box->list->count;
    }
    SyncColCursor c;
    sync_col_begin(&c, box->sync);
    for (uint32_t i = 0; i < count; ++i) {
        while (k < box->sync->n && box->sync->at[2 * k] <= i) {
            frame_sync_push(f, (uint32_t)(base + kept), box->sync->at[2 * k + 1]);
            k += 1;
        }
        const Node *p = box->list->items[i];
        uint32_t col = sync_col_next(&c, i, p);
        if (dropped == NULL || !dropped(p)) {
            if (col != SYNC_COL_NONE) {
                sync_col_set(s, (uint32_t)(base + kept), col);
            }
            kept += 1;
        }
    }
}

/* The tags of a display's box: every line its math list was read from (the display's own level and, inside \eqno, the one under it),
 * all at the start of the box, so that each names the whole equation. Taken before fin_mlist pops the levels; NULL for none. */
NodeSync *sync_tags_of_display(const TexState *s) {
    uint32_t n = 0;
    for (size_t level = s->nest_len; level > 0 && s->nest_len - level < 2; --level) {
        const NestFrame *f = &s->nest[level - 1];
        if (abs(f->mode) == MMODE_ID) {
            n += f->nsync;
        }
    }
    if (n == 0) {
        return NULL;
    }
    uint32_t *pairs = xmalloc(2 * (size_t)n * sizeof *pairs);
    uint32_t npairs = 0;
    for (size_t level = s->nest_len; level > 0 && s->nest_len - level < 2; --level) {
        const NestFrame *f = &s->nest[level - 1];
        if (abs(f->mode) != MMODE_ID) {
            continue;
        }
        for (uint32_t k = 0; k < f->nsync; ++k) {
            uint32_t id = f->sync[2 * k + 1];
            bool seen = false;
            for (uint32_t q = 0; q < npairs; ++q) {
                if (pairs[2 * q + 1] == id) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                pairs[2 * npairs] = 0;
                pairs[2 * npairs + 1] = id;
                npairs += 1;
            }
        }
    }
    NodeSync *t = node_sync_new(pairs, npairs, NULL, 0);
    free(pairs);
    return t;
}

/* ---- the requests (docs/nutex.md "Cursor sync") ----
 *
 * The pages asked about are the pages the client has: between builds, those of the last build (the state's); while a build is paused or
 * finishing, the pages it has shipped so far and, after them, the pages of the PDF on disk (the last build that wrote it), which is what
 * the client shows there. A rectangle's line is the number its id's LINE cell holds now, so an edit above it moves the answer with it;
 * a line that the edit removed has 0 there and is found nowhere. */

#include "record.h"
#include "record_int.h"

#include <math.h>
#include <stdio.h>

#define SYNC_BP_PER_SP (72.0 / 72.27 / 65536.0)

typedef struct {
    const PdfItem **pages;
    size_t n;
} SyncPages;

static void sync_pages_add(SyncPages *p, size_t *cap, const PdfItem *page) {
    p->pages = xgrow(p->pages, cap, p->n + 1, sizeof *p->pages, 64);
    p->pages[p->n] = page;
    p->n += 1;
}

static SyncPages sync_pages(Rec *R, bool in_build) {
    SyncPages p = {NULL, 0};
    size_t cap = 0;
    size_t count = 0;
    PdfItem *const *items = pdf_items(R->s, &count);
    for (size_t i = 0; i < count; ++i) {
        if (items[i]->kind == PI_PAGE) {
            sync_pages_add(&p, &cap, items[i]);
        }
    }
    if (!in_build) {
        return p;
    }
    size_t ndisk = 0;
    PdfItem *const *disk = pdf_view_disk_items(&ndisk);
    size_t shipped = p.n;
    size_t page = 0;
    for (size_t i = 0; i < ndisk; ++i) {
        if (disk[i]->kind != PI_PAGE) {
            continue;
        }
        page += 1;
        if (page > shipped) {
            sync_pages_add(&p, &cap, disk[i]);
        }
    }
    return p;
}

/* The line a rectangle's id names now (0: gone, or an id this state does not know), and its file. */
static long sync_line_of(const Rec *R, uint32_t id, uint32_t *file) {
    *file = 0;
    if (id == 0 || id > R->nline_ids || id >= R->line_file_cap) {
        return 0;
    }
    Value stored = cell_peek(R->s, CELL(REGION_LINE, id));
    if (stored <= 0) {
        return 0;
    }
    *file = R->line_file[id];
    return (long)stored - 1;
}

/* A file named in a request: an id of Rec.fnames, the names compared as given and without a leading "./"; false when none is it. */
static bool sync_file_find(const Rec *R, const char *name, uint32_t *file) {
    const char *want = name;
    while (strncmp(want, "./", 2) == 0) {
        want += 2;
    }
    for (size_t i = 0; i < R->nfnames; ++i) {
        const char *have = R->fnames[i];
        while (strncmp(have, "./", 2) == 0) {
            have += 2;
        }
        if (strcmp(have, want) == 0) {
            *file = (uint32_t)i;
            return true;
        }
    }
    return false;
}

/* The bounds of rectangle e in PDF points from the page's top left corner, y down (the page's height as the /MediaBox has it). */
static void sync_rect_bp(const PdfItem *page, const PdfSync *e, double *x0, double *y0, double *x1, double *y1) {
    int64_t height_written = pdf_page_box_sp(page, page->height);
    int64_t lift = height_written - (int64_t)page->height;
    *x0 = ((double)page->h_origin + (double)e->x) * SYNC_BP_PER_SP;
    *x1 = ((double)page->h_origin + (double)e->x + (double)e->w) * SYNC_BP_PER_SP;
    *y0 = ((double)page->v_origin + (double)e->y - (double)e->h + (double)lift) * SYNC_BP_PER_SP;
    *y1 = ((double)page->v_origin + (double)e->y + (double)e->d + (double)lift) * SYNC_BP_PER_SP;
    if (*y1 < *y0) {
        double t = *y0;
        *y0 = *y1;
        *y1 = t;
    }
}

/* ---- glyphs (5.91) ---- */

typedef struct {
    POp op;
    uint32_t id, col;
} SyncGlyph;

/* The glyphs of a page with their lines and column words, in the order of its operations (NULL: none has a line, or the page's
 * glyphs could not be read back from the far store). */
static SyncGlyph *sync_page_glyphs(const PdfItem *page, size_t *count) {
    *count = 0;
    if (page->ngcodes == 0) {
        return NULL;
    }
    if (page->far && !pdf_item_need((PdfItem *)page)) {
        return NULL;
    }
    SyncGlyph *out = xmalloc(page->ngcodes * sizeof *out);
    size_t n = 0;
    size_t kx = 0;
    uint32_t id = 0;
    uint32_t col = SYNC_COL_NONE;
    for (size_t k = 0; k < page->nops && n < page->ngcodes; ++k) {
        const POp *op = PDF_OP(page, k);
        if (op->kind != PO_CHAR) {
            continue;
        }
        uint32_t code = (page->gcodes[n / 4] >> (2 * (n % 4))) & 3;
        if (code == GCODE_OTHER) {
            if (kx >= page->ngx) {
                break;
            }
            id = page->gx[2 * kx];
            col = page->gx[2 * kx + 1];
            kx += 1;
        } else {
            col = pdf_gcode_col(code, col);
        }
        out[n].op = *op;
        out[n].id = id;
        out[n].col = col;
        n += 1;
    }
    *count = n;
    return out;
}

/* The box of a glyph in PDF points from the page's top left corner, y down: its advance and its height and depth in its font. */
/* The baseline of glyph `op` (bp from the page's top) and the size of its font (bp), for a viewer's caret. */
static void sync_glyph_line_bp(const Rec *R, const PdfItem *page, const POp *op, double *base, double *size) {
    const TexState *s = R->s;
    int32_t at = 0;
    if (op->font >= 0 && (size_t)op->font < s->nfonts && s->fonts[op->font] != NULL) {
        at = s->fonts[op->font]->size;
    }
    int64_t height_written = pdf_page_box_sp(page, page->height);
    int64_t lift = height_written - (int64_t)page->height;
    *base = ((double)page->v_origin + (double)op->y + (double)lift) * SYNC_BP_PER_SP;
    *size = (double)at * SYNC_BP_PER_SP;
}

static void sync_glyph_bp(const Rec *R, const PdfItem *page, const POp *op, double *x0, double *y0, double *x1, double *y1) {
    int32_t wd = 0;
    int32_t ht = 0;
    int32_t dp = 0;
    const TexState *s = R->s;
    if (op->font >= 0 && (size_t)op->font < s->nfonts && s->fonts[op->font] != NULL) {
        const CharInfo *ci = font_info_of(s->fonts[op->font], op->code);
        if (ci != NULL) {
            wd = ci->wd;
            ht = ci->ht;
            dp = ci->dp;
        }
    }
    int64_t height_written = pdf_page_box_sp(page, page->height);
    int64_t lift = height_written - (int64_t)page->height;
    *x0 = ((double)page->h_origin + (double)op->x) * SYNC_BP_PER_SP;
    *x1 = ((double)page->h_origin + (double)op->x + (double)wd) * SYNC_BP_PER_SP;
    *y0 = ((double)page->v_origin + (double)op->y - (double)ht + (double)lift) * SYNC_BP_PER_SP;
    *y1 = ((double)page->v_origin + (double)op->y + (double)dp + (double)lift) * SYNC_BP_PER_SP;
    if (*x1 < *x0) {
        double t = *x0;
        *x0 = *x1;
        *x1 = t;
    }
    if (*y1 < *y0) {
        double t = *y0;
        *y0 = *y1;
        *y1 = t;
    }
}

static bool sync_page_has(const PdfItem *page, uint32_t id) {
    for (size_t k = 0; k < page->nsync; ++k) {
        if (page->sync[k].id == id) {
            return true;
        }
    }
    return false;
}

/* `sync FILE LINE`: the first page where line LINE of FILE has material, and there the first run of its rectangles (one after another
 * in the order the page was made, none starting above the first's baseline: the lines of a paragraph in one column), as one box. */
/* The id of line `line` of the file named `name` as the state has it now, or 0. */
static uint32_t sync_id_of(const Rec *R, const char *name, long line) {
    uint32_t file = 0;
    uint32_t id = 0;
    if (sync_file_find(R, name, &file)) {
        id = rec_line_id_find(R, file, line);
    }
    uint32_t check_file = 0;
    if (id != 0 && (sync_line_of(R, id, &check_file) != line || check_file != file)) {
        id = 0;
    }
    return id;
}

/* `sync FILE LINE COL` (5.91): among the glyphs of line `id` with a column, on the pages that hold its material (the first run of
 * them), the one whose column is the greatest not above `col` (the first such), else the one with the smallest column; its box. False
 * when no glyph of the line has a column. With it, for a viewer's caret: `caret=` its left edge when its column is `col` or after it,
 * its right edge when the cursor is past it (in the space after a word, or later in a command); `base=` its baseline; `size=` its
 * font's size. */
static bool sync_forward_col(Rec *R, const char *name, uint32_t id, long col, bool in_build) {
    SyncPages pages = sync_pages(R, in_build);
    bool found_page = false;
    bool have_le = false;
    bool have_gt = false;
    uint32_t le_col = 0;
    uint32_t gt_col = 0;
    size_t le_page = 0;
    size_t gt_page = 0;
    SyncGlyph le = {{0}, 0, 0};
    SyncGlyph gt = {{0}, 0, 0};
    for (size_t q = 0; q < pages.n; ++q) {
        if (!sync_page_has(pages.pages[q], id)) {
            if (found_page) {
                break;
            }
            continue;
        }
        found_page = true;
        size_t count = 0;
        SyncGlyph *glyphs = sync_page_glyphs(pages.pages[q], &count);
        for (size_t g = 0; g < count; ++g) {
            if (glyphs[g].id != id || glyphs[g].col == SYNC_COL_NONE) {
                continue;
            }
            uint32_t c = glyphs[g].col & ~SYNC_COL_INEXACT;
            if ((long)c <= col) {
                if (!have_le || c > le_col) {
                    have_le = true;
                    le_col = c;
                    le = glyphs[g];
                    le_page = q;
                }
            } else if (!have_gt || c < gt_col) {
                have_gt = true;
                gt_col = c;
                gt = glyphs[g];
                gt_page = q;
            }
        }
        free(glyphs);
    }
    if (!have_le && !have_gt) {
        free(pages.pages);
        return false;
    }
    SyncGlyph best = le;
    size_t page_index = le_page;
    uint32_t best_col = le_col;
    if (!have_le) {
        best = gt;
        page_index = gt_page;
        best_col = gt_col;
    }
    const PdfItem *page = pages.pages[page_index];
    free(pages.pages);
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
    sync_glyph_bp(R, page, &best.op, &x0, &y0, &x1, &y1);
    double caret = x0;
    if ((long)best_col < col) {
        caret = x1;
    }
    double base = 0.0;
    double size = 0.0;
    sync_glyph_line_bp(R, page, &best.op, &base, &size);
    printf("sync page=%zu x=%.2f y=%.2f w=%.2f h=%.2f col=%u caret=%.2f base=%.2f size=%.2f file=%s\n", page_index + 1, x0, y0,
           x1 - x0, y1 - y0, best_col, caret, base, size, name);
    return true;
}

static void sync_forward(Rec *R, const char *name, long line, long col, bool in_build) {
    uint32_t id = sync_id_of(R, name, line);
    if (id == 0) {
        printf("sync none file=%s\n", name);
        return;
    }
    if (col >= 0 && sync_forward_col(R, name, id, col, in_build)) {
        return;
    }
    SyncPages pages = sync_pages(R, in_build);
    long found = 0;
    for (size_t q = 0; q < pages.n; ++q) {
        if (sync_page_has(pages.pages[q], id)) {
            found = (long)q + 1;
            break;
        }
    }
    if (found == 0) {
        free(pages.pages);
        printf("sync none file=%s\n", name);
        return;
    }
    const PdfItem *page = pages.pages[found - 1];
    free(pages.pages);
    double bx0 = 0.0;
    double by0 = 0.0;
    double bx1 = 0.0;
    double by1 = 0.0;
    bool started = false;
    int32_t first_baseline = 0;
    for (size_t k = 0; k < page->nsync; ++k) {
        const PdfSync *e = &page->sync[k];
        if (e->id != id) {
            if (started) {
                break;
            }
            continue;
        }
        if (started && e->y < first_baseline) {
            break;
        }
        double x0 = 0.0;
        double y0 = 0.0;
        double x1 = 0.0;
        double y1 = 0.0;
        sync_rect_bp(page, e, &x0, &y0, &x1, &y1);
        if (!started) {
            bx0 = x0;
            by0 = y0;
            bx1 = x1;
            by1 = y1;
            first_baseline = e->y;
            started = true;
            continue;
        }
        bx0 = fmin(bx0, x0);
        by0 = fmin(by0, y0);
        bx1 = fmax(bx1, x1);
        by1 = fmax(by1, y1);
    }
    printf("sync page=%ld x=%.2f y=%.2f w=%.2f h=%.2f file=%s\n", found, bx0, by0, bx1 - bx0, by1 - by0, name);
}

/* `sync page N X Y`: the line of the rectangle of page N that holds the point (PDF points from the top left corner, y down): the
 * smallest that holds it, else the nearest. */
static void sync_reverse(Rec *R, long n, double x, double y, bool in_build) {
    SyncPages pages = sync_pages(R, in_build);
    if (n < 1 || (size_t)n > pages.n) {
        free(pages.pages);
        printf("sync none\n");
        return;
    }
    const PdfItem *page = pages.pages[n - 1];
    free(pages.pages);
    long best_line = 0;
    uint32_t best_file = 0;
    uint32_t best_id = 0;
    double best_distance = INFINITY;
    double best_area = INFINITY;
    for (size_t k = 0; k < page->nsync; ++k) {
        const PdfSync *e = &page->sync[k];
        uint32_t file = 0;
        long line = sync_line_of(R, e->id, &file);
        if (line <= 0 || file >= R->nfnames) {
            continue;
        }
        double x0 = 0.0;
        double y0 = 0.0;
        double x1 = 0.0;
        double y1 = 0.0;
        sync_rect_bp(page, e, &x0, &y0, &x1, &y1);
        double dx = 0.0;
        if (x < x0) {
            dx = x0 - x;
        } else if (x > x1) {
            dx = x - x1;
        }
        double dy = 0.0;
        if (y < y0) {
            dy = y0 - y;
        } else if (y > y1) {
            dy = y - y1;
        }
        double distance = sqrt(dx * dx + dy * dy);
        double area = (x1 - x0) * (y1 - y0);
        if (distance < best_distance || (distance == best_distance && area < best_area)) {
            best_distance = distance;
            best_area = area;
            best_line = line;
            best_file = file;
            best_id = e->id;
        }
    }
    if (best_line == 0) {
        printf("sync none\n");
        return;
    }
    /* the column: of the glyph of that line nearest to the point (5.91) */
    size_t count = 0;
    SyncGlyph *glyphs = sync_page_glyphs(page, &count);
    bool have_col = false;
    uint32_t col = 0;
    double col_distance = INFINITY;
    for (size_t g = 0; g < count; ++g) {
        if (glyphs[g].id != best_id || glyphs[g].col == SYNC_COL_NONE) {
            continue;
        }
        double x0 = 0.0;
        double y0 = 0.0;
        double x1 = 0.0;
        double y1 = 0.0;
        sync_glyph_bp(R, page, &glyphs[g].op, &x0, &y0, &x1, &y1);
        double dx = 0.0;
        if (x < x0) {
            dx = x0 - x;
        } else if (x > x1) {
            dx = x - x1;
        }
        double dy = 0.0;
        if (y < y0) {
            dy = y0 - y;
        } else if (y > y1) {
            dy = y - y1;
        }
        double distance = sqrt(dx * dx + dy * dy);
        if (distance < col_distance) {
            col_distance = distance;
            col = glyphs[g].col & ~SYNC_COL_INEXACT;
            have_col = true;
        }
    }
    free(glyphs);
    if (have_col) {
        printf("sync line=%ld col=%u file=%s\n", best_line, col, R->fnames[best_file]);
        return;
    }
    printf("sync line=%ld file=%s\n", best_line, R->fnames[best_file]);
}

/* A number of a request: digits only, below 2^31. */
static bool sync_number(const char *word, long *value) {
    if (*word == 0) {
        return false;
    }
    long v = 0;
    for (const char *p = word; *p != 0; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10 + (*p - '0');
        if (v > 0x7FFFFFFFL) {
            return false;
        }
    }
    *value = v;
    return true;
}

/* `sync FILE LINE COL` (text without its newline): answered and true when the last two words are numbers and the words before them name
 * a file of the document; false otherwise (the request is then read as `sync FILE LINE`). */
static bool sync_request_with_col(Rec *R, const char *text, bool in_build) {
    char copy[256];
    size_t len = strlen(text);
    if (len >= sizeof copy) {
        return false;
    }
    memcpy(copy, text, len + 1);
    char *col_space = strrchr(copy, ' ');
    if (col_space == NULL || col_space <= copy + 4) {
        return false;
    }
    long col = 0;
    if (!sync_number(col_space + 1, &col)) {
        return false;
    }
    *col_space = 0;
    char *line_space = strrchr(copy, ' ');
    if (line_space == NULL || line_space <= copy + 4) {
        return false;
    }
    long line = 0;
    if (!sync_number(line_space + 1, &line) || line < 1) {
        return false;
    }
    *line_space = 0;
    const char *name = copy + 5;
    uint32_t file = 0;
    if (*name == 0 || !sync_file_find(R, name, &file)) {
        return false;
    }
    sync_forward(R, name, line, col, in_build);
    return true;
}

/* A `sync` request (the line as read, with its newline): answered on stdout at once. `in_build`: a build is paused or finishing. */
void session_sync_request(Rec *R, const char *request, bool in_build) {
    char text[256];
    size_t len = strlen(request);
    if (len >= sizeof text) {
        printf("error sync: the request is too long\n");
        return;
    }
    memcpy(text, request, len + 1);
    while (len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r')) {
        len -= 1;
        text[len] = 0;
    }
    long page = 0;
    double x = 0.0;
    double y = 0.0;
    char extra[2];
    if (sscanf(text, "sync page %ld %lf %lf %1s", &page, &x, &y, extra) == 3) {
        if (!isfinite(x) || !isfinite(y)) {
            printf("error sync: expected \"sync FILE LINE\" or \"sync page N X Y\"\n");
            return;
        }
        sync_reverse(R, page, x, y, in_build);
        return;
    }
    /* sync FILE LINE [COL]: the file runs to the last space (or the one before it: LINE COL, when that names a file the document
     * reads and the last two words are numbers), the line is the word after it */
    if (strncmp(text, "sync ", 5) != 0) {
        printf("error sync: expected \"sync FILE LINE [COL]\" or \"sync page N X Y\"\n");
        return;
    }
    if (sync_request_with_col(R, text, in_build)) {
        return;
    }
    char *last_space = strrchr(text, ' ');
    if (last_space == NULL || last_space <= text + 4) {
        printf("error sync: expected \"sync FILE LINE\" or \"sync page N X Y\"\n");
        return;
    }
    char *end = NULL;
    long line = strtol(last_space + 1, &end, 10);
    if (end == last_space + 1 || *end != 0 || line < 1) {
        printf("error sync: expected \"sync FILE LINE\" or \"sync page N X Y\"\n");
        return;
    }
    *last_space = 0;
    const char *name = text + 5;
    if (*name == 0) {
        printf("error sync: expected \"sync FILE LINE\" or \"sync page N X Y\"\n");
        return;
    }
    sync_forward(R, name, line, -1, in_build);
}
