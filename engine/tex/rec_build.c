/* Record and replay: the build (docs/tex-core-roadmap.md 5.4, 5.21): the blocks of the root file the edit left alone, checkpoints
 * inside included files (5.31), the outputs, the session's life, the readers of a file that changed (5.65), line marks across an
 * edit (5.27) and the build itself (session_build, session_build_settled). Split from record.c (5.70); the state it keeps is listed
 * there. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "record.h"
#include "buffers.h"
#include "stage.h"

#include <errno.h>
#include <limits.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <poll.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "record_int.h"

/* ---- the blocks of the root file that did not change ---- */

enum { DIFF_EDITS_MAX = 64 };          /* lines inserted or deleted: beyond this the middle of the file is taken as changed */

/* The starts of the lines of text[from, to), and `to` after the last: *count lines. */
static size_t *line_starts(const uint8_t *text, size_t from, size_t to, size_t *count) {
    size_t n = 0;
    size_t cap = 64;
    size_t *starts = xmalloc(cap * sizeof *starts);
    size_t at = from;
    while (at < to) {
        if (n + 2 > cap) {
            cap *= 2;
            starts = xrealloc(starts, cap * sizeof *starts);
        }
        starts[n] = at;
        n += 1;
        const uint8_t *newline = memchr(text + at, '\n', to - at);
        if (newline) {
            at = (size_t)(newline - text) + 1;
        } else {
            at = to;
        }
    }
    starts[n] = to;
    *count = n;
    return starts;
}

static bool line_same(const uint8_t *a, const size_t *la, long i, const uint8_t *b, const size_t *lb, long j) {
    size_t na = la[i + 1] - la[i];
    size_t nb = lb[j + 1] - lb[j];
    return na == nb && memcmp(a + la[i], b + lb[j], na) == 0;
}

/* The runs of equal lines of old[from, old_to) and new[from, new_to) (Myers' algorithm, at most DIFF_EDITS_MAX lines inserted or
 * deleted), appended to *blocks in file order. False when there are more edits: no block is added. */
static bool diff_blocks(const uint8_t *old, size_t old_to, const uint8_t *new, size_t new_to, size_t from, SrcBlock **blocks,
                        size_t *nblocks, size_t *bcap) {
    size_t n_count = 0;
    size_t m_count = 0;
    size_t *la = line_starts(old, from, old_to, &n_count);
    size_t *lb = line_starts(new, from, new_to, &m_count);
    long n = (long)n_count;
    long m = (long)m_count;
    long width = 2 * DIFF_EDITS_MAX + 1;
    long *v = xmalloc((size_t)width * sizeof *v);
    long *trace = xmalloc((size_t)(DIFF_EDITS_MAX + 1) * (size_t)width * sizeof *trace);
    for (long k = 0; k < width; ++k) {
        v[k] = -1;
    }
    long found_d = -1;
    for (long d = 0; d <= DIFF_EDITS_MAX && found_d < 0; ++d) {
        for (long k = -d; k <= d; k += 2) {
            long x = 0;
            if (k == -d || (k != d && v[k - 1 + DIFF_EDITS_MAX] < v[k + 1 + DIFF_EDITS_MAX])) {
                x = v[k + 1 + DIFF_EDITS_MAX];             /* down: a line inserted */
                if (x < 0) {
                    x = 0;
                }
            } else {
                x = v[k - 1 + DIFF_EDITS_MAX] + 1;         /* right: a line deleted */
            }
            long y = x - k;
            while (x < n && y < m && line_same(old, la, x, new, lb, y)) {
                x += 1;
                y += 1;
            }
            v[k + DIFF_EDITS_MAX] = x;
            if (x >= n && y >= m) {
                found_d = d;
                break;
            }
        }
        memcpy(trace + d * width, v, (size_t)width * sizeof *v);
    }
    bool ok = found_d >= 0;
    if (ok) {
        /* back from (n, m): each step is a run of equal lines (a diagonal), then one insertion or deletion */
        size_t first = *nblocks;
        long x = n;
        long y = m;
        for (long d = found_d; d >= 0; --d) {
            long k = x - y;
            long prev_k = k;
            long start_x = 0;
            if (d > 0) {
                const long *vp = trace + (d - 1) * width;
                if (k == -d || (k != d && vp[k - 1 + DIFF_EDITS_MAX] < vp[k + 1 + DIFF_EDITS_MAX])) {
                    prev_k = k + 1;
                    start_x = vp[prev_k + DIFF_EDITS_MAX];
                    if (start_x < 0) {
                        start_x = 0;
                    }
                } else {
                    prev_k = k - 1;
                    start_x = vp[prev_k + DIFF_EDITS_MAX] + 1;
                }
            }
            long run_x = start_x;                       /* the diagonal of this step runs from (run_x, run_x - k) to (x, y) */
            if (x > run_x) {
                *blocks = xgrow(*blocks, bcap, *nblocks + 1, sizeof **blocks, 16);
                SrcBlock *blk = &(*blocks)[*nblocks];
                blk->old_start = la[run_x];
                blk->new_start = lb[run_x - k];
                blk->length = la[x] - la[run_x];
                *nblocks += 1;
            }
            if (d > 0) {
                x = trace[(d - 1) * width + prev_k + DIFF_EDITS_MAX];
                if (x < 0) {
                    x = 0;                                  /* (the start of diagonal 0 before any step) */
                }
                y = x - prev_k;
            }
        }
        /* the runs were found from the end: put them in file order */
        for (size_t i = first, j = *nblocks; i + 1 < j; ++i, --j) {
            SrcBlock swap = (*blocks)[i];
            (*blocks)[i] = (*blocks)[j - 1];
            (*blocks)[j - 1] = swap;
        }
    }
    free(v);
    free(trace);
    free(la);
    free(lb);
    return ok;
}

/* The common prefix and suffix of two texts (the suffix does not reach into the prefix). */
static void common_ends(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, size_t *prefix_out, size_t *suffix_out) {
    size_t minlen = alen;
    if (blen < minlen) {
        minlen = blen;
    }
    size_t prefix = 0;
    /* (whole blocks first: the two texts are equal nearly everywhere, and memcmp compares a block many bytes at a time) */
    while (prefix + SRC_CMP_BLOCK <= minlen && memcmp(a + prefix, b + prefix, SRC_CMP_BLOCK) == 0) {
        prefix += SRC_CMP_BLOCK;
    }
    while (prefix < minlen && a[prefix] == b[prefix]) {
        prefix += 1;
    }
    size_t suffix = 0;
    while (suffix + SRC_CMP_BLOCK <= minlen - prefix &&
           memcmp(a + alen - suffix - SRC_CMP_BLOCK, b + blen - suffix - SRC_CMP_BLOCK, SRC_CMP_BLOCK) == 0) {
        suffix += SRC_CMP_BLOCK;
    }
    while (suffix < minlen - prefix && a[alen - 1 - suffix] == b[blen - 1 - suffix]) {
        suffix += 1;
    }
    *prefix_out = prefix;
    *suffix_out = suffix;
}

/* The common prefix and suffix of the kept source `old` and the new one, as common_ends finds them, when the bytes before `lo` and the
 * last `tail` bytes of the new source are known to be those of the old (a client's buffer says so: buffers.h): the comparison starts
 * there instead of at the ends, and costs what the edit spans rather than what the file holds. lo and tail may each be anything up to
 * the length of the shorter text. The result is common_ends's: its prefix is the first byte that differs, and no byte before lo does;
 * its suffix is the longest that does not reach into the prefix, and the last `tail` bytes are common. */
static void common_ends_from(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, size_t lo, size_t tail, size_t *prefix_out,
                             size_t *suffix_out) {
    size_t minlen = alen;
    if (blen < minlen) {
        minlen = blen;
    }
    size_t prefix = lo;
    if (prefix > minlen) {
        prefix = minlen;
    }
    while (prefix < minlen && a[prefix] == b[prefix]) {
        prefix += 1;
    }
    size_t suffix = tail;
    if (suffix > minlen - prefix) {
        suffix = minlen - prefix;
    }
    while (suffix < minlen - prefix && a[alen - 1 - suffix] == b[blen - 1 - suffix]) {
        suffix += 1;
    }
    *prefix_out = prefix;
    *suffix_out = suffix;
}

/* The common prefix and suffix of the kept source and the new one (newsrc, `version` of the client's buffer, or 0 for the disk's): from
 * the edit's range when the client's buffer knows it relative to the kept source, else by comparing the whole of both. In paranoid mode
 * the range's answer is checked against the whole comparison. */
static void source_ends(Rec *R, const uint8_t *newsrc, size_t newlen, uint64_t version, size_t *prefix, size_t *suffix) {
    size_t lo = 0;
    size_t tail = 0;
    bool known = version != 0 && R->source_version != 0 && buffer_changes_since(R->input, R->source_version, &lo, &tail);
    if (!known) {
        common_ends(newsrc, newlen, R->source, R->source_len, prefix, suffix);
        return;
    }
    if (FAULT(FAULT_EDITRANGE)) {
        lo += 1;
    }
    common_ends_from(newsrc, newlen, R->source, R->source_len, lo, tail, prefix, suffix);
    R->st.source_ranged = true;
    if (!R->paranoid) {
        return;
    }
    size_t whole_prefix = 0;
    size_t whole_suffix = 0;
    common_ends(newsrc, newlen, R->source, R->source_len, &whole_prefix, &whole_suffix);
    if (whole_prefix != *prefix || whole_suffix != *suffix) {
        fprintf(stderr, "NuTeX: PARANOID MISMATCH in the edit's range: from the buffer's range (lo %zu, tail %zu) prefix %zu suffix %zu, "
                "compared in full prefix %zu suffix %zu\n", lo, tail, *prefix, *suffix, whole_prefix, whole_suffix);
        fflush(stderr);
        exit(99);
    }
}

/* The blocks of a text that an edit left alone: the runs of equal lines between the first changed byte and the common suffix, then
 * the suffix. An edit in two places (a \\label and a reference to it) leaves the units between them where they were in the source,
 * only moved. `same`: the texts are equal, and the suffix (which starts at 0 in both) is all of it. */
static void blocks_find(const uint8_t *old, size_t old_suffix_start, const uint8_t *new, size_t newlen, size_t new_suffix_start,
                        size_t prefix, bool same, SrcBlock **blocks, size_t *nblocks, size_t *bcap) {
    *nblocks = 0;
    if (!same) {
        size_t from = prefix;
        while (from > 0 && new[from - 1] != '\n') {
            from -= 1;
        }
        diff_blocks(old, old_suffix_start, new, new_suffix_start, from, blocks, nblocks, bcap);
    }
    *blocks = xgrow(*blocks, bcap, *nblocks + 1, sizeof **blocks, 16);
    (*blocks)[*nblocks] = (SrcBlock){old_suffix_start, new_suffix_start, newlen - new_suffix_start};
    *nblocks += 1;
}

static void find_blocks(Rec *R, const uint8_t *newsrc, size_t newlen, size_t prefix, bool same_source) {
    blocks_find(R->source, R->old_suffix_start, newsrc, newlen, R->new_suffix_start, prefix, same_source, &R->blocks, &R->nblocks,
                &R->bcap);
}

/* The block of map m that new position `pos` is in, or NULL. */
const SrcBlock *block_at(BlockMap m, size_t pos) {
    for (size_t i = 0; i < m.n; ++i) {
        const SrcBlock *b = &m.b[i];
        if (pos >= b->new_start && (pos < b->new_start + b->length || i + 1 == m.n)) {
            return b;
        }
    }
    return NULL;
}

/* Old unit j lies inside block b of map m (of the file it began in): its source and the byte after it (which decided where it ended)
 * are unchanged, and so are the bytes of the line after it that it read ahead and gave back (5.57, before ahead_end: 5.74). The last
 * block runs to the end of the file. */
bool unit_in_block(const Rec *R, size_t j, BlockMap m, const SrcBlock *b) {
    const Unit *u = &R->units[j];
    size_t first = u->src_start;
    if (u->fresh) {
        first = 0;                      /* (its first line, read when the file was opened) */
    }
    if (first < b->old_start) {
        return false;
    }
    if (u->opens && u->opens_base == unit_anchor_index(u) + 1) {
        /* an opener that stayed in its file read it up to where the unit after it found it */
        const Frame *nf = opener_frame(R, j);
        if (nf == NULL) {
            return false;
        }
        if (b == &m.b[m.n - 1]) {
            return true;
        }
        return nf->lv[u->opens_base - 1].position <= b->old_start + b->length;
    }
    if (u->moves) {
        return b == &m.b[m.n - 1];      /* (it read its file to the end, or to an \endinput) */
    }
    if (b == &m.b[m.n - 1]) {
        return true;
    }
    size_t block_end = b->old_start + b->length;
    if (u->src_end >= block_end) {
        return false;
    }
    return u->ahead_end <= block_end;
}

/* ---- checkpoints inside included files (5.31) ---- */

/* The id of a file name (Rec.fnames, compared by its text; few names, looked up when a frame is made). Id 0 is the root file. */
uint32_t fname_id(Rec *R, const char *name) {
    for (size_t i = 0; i < R->nfnames; ++i) {
        if (strcmp(R->fnames[i], name) == 0) {
            return (uint32_t)i;
        }
    }
    R->fnames = xgrow(R->fnames, &R->fnames_cap, R->nfnames + 1, sizeof *R->fnames, 16);
    size_t n = strlen(name) + 1;
    R->fnames[R->nfnames] = xmalloc(n);
    memcpy(R->fnames[R->nfnames], name, n);
    R->nfnames += 1;
    return (uint32_t)(R->nfnames - 1);
}

/* A copy of level `l` of the input stack, for a frame. */
static void frame_level_take(Rec *R, FrameLevel *d, const InputLevel *l) {
    TexState *s = R->s;
    memset(d, 0, sizeof *d);
    d->kind = l->kind;
    if (l->kind == LV_FILE) {
        d->name = fname_id(R, l->name);
        d->serial = l->serial;
        d->position = l->position;
        d->line_number = l->line_number;
        d->loc = l->loc;
        d->limit = l->limit;
        d->state = l->state;
        d->eof_seen = l->eof_seen;
        if (l->limit >= 0) {
            d->line = xmalloc((size_t)l->limit + 1);
            memcpy(d->line, l->line, (size_t)l->limit + 1);
        }
        return;
    }
    d->token_type = l->token_type;
    d->macro_name = l->macro_name;
    d->index = l->index;
    d->count = level_length(l);
    if (d->count > 0) {
        d->tokens = xmalloc(d->count * sizeof *d->tokens);
        memcpy(d->tokens, level_tokens(l), d->count * sizeof *d->tokens);
    }
    if (l->args == NULL || l->param_count == 0) {
        return;
    }
    d->param_count = l->param_count;
    d->arg_lengths = xmalloc((size_t)l->param_count * sizeof *d->arg_lengths);
    size_t total = 0;
    for (int k = 0; k < l->param_count; ++k) {
        const MacroArg *a = &s->param_stack[l->param_start + k];
        d->arg_lengths[k] = a->length;
        total += a->length;
    }
    if (total > 0) {
        d->args = xmalloc(total * sizeof *d->args);
    }
    total = 0;
    for (int k = 0; k < l->param_count; ++k) {
        const MacroArg *a = &s->param_stack[l->param_start + k];
        if (a->length > 0) {
            memcpy(d->args + total, a->tokens, a->length * sizeof *d->args);
        }
        total += a->length;
    }
}

/* The frame of the input stack below its innermost file (the top level, or at a loop checkpoint the file under the token levels, 5.93),
 * made again only when that file is another opening than at the last call. False when the levels below cannot be a frame: a \read
 * line or a \scantokens text is a file level whose place cannot be named. */
bool live_frame_update(Rec *R) {
    TexState *s = R->s;
    size_t base = loop_file_base(s);
    if (base == SIZE_MAX) {
        tex_fatal(s, "internal error: a checkpoint with no file on the input stack");
    }
    const InputLevel *top = &s->input[base];
    if (top->serial == R->live_serial) {
        return R->live_ok;
    }
    frame_release(R->live);
    R->live = NULL;
    R->live_serial = top->serial;
    R->live_ok = false;
    size_t nfiles = 0;
    size_t tokens = 0;
    long params = 0;
    for (size_t i = 0; i < base; ++i) {
        const InputLevel *l = &s->input[i];
        if (l->kind == LV_FILE) {
            if (l->name_code != 20) {
                return false;
            }
            nfiles += 1;
        } else {
            tokens += level_length(l) - l->index;
            if (l->args != NULL) {
                params += l->param_count;
            }
        }
    }
    R->live_ok = true;
    if (base == 0) {
        return true;                    /* the root file alone: no frame */
    }
    Frame *f = xcalloc(1, sizeof *f);
    f->refs = 1;
    f->depth = base + 1;
    f->params = params;
    f->tokens = tokens;
    f->places = xmalloc((nfiles + 1) * sizeof *f->places);
    for (size_t i = 0; i < base; ++i) {
        const InputLevel *l = &s->input[i];
        if (l->kind != LV_FILE) {
            continue;
        }
        f->places[f->nplaces].name = fname_id(R, l->name);
        f->places[f->nplaces].pos = l->position;
        f->nplaces += 1;
    }
    f->anchor = fname_id(R, top->name);
    f->lv = xcalloc(base, sizeof *f->lv);
    for (size_t i = 0; i < base; ++i) {
        frame_level_take(R, &f->lv[i], &s->input[i]);
    }
    R->live = f;
    return true;
}

/* Two levels of frames (of two builds) are alike, apart from the place of a file in it (compared through the maps of the files). */
bool frame_level_equal(const FrameLevel *a, const FrameLevel *b) {
    if (a->kind != b->kind) {
        return false;
    }
    if (a->kind == LV_FILE) {
        if (a->name != b->name || a->line_number != b->line_number || a->loc != b->loc || a->limit != b->limit) {
            return false;
        }
        if (a->state != b->state || a->eof_seen != b->eof_seen) {
            return false;
        }
        return a->limit < 0 || memcmp(a->line, b->line, (size_t)a->limit + 1) == 0;
    }
    if (a->token_type != b->token_type || a->macro_name != b->macro_name || a->index != b->index || a->count != b->count) {
        return false;
    }
    if (a->count > 0 && memcmp(a->tokens, b->tokens, a->count * sizeof *a->tokens) != 0) {
        return false;
    }
    if (a->param_count != b->param_count) {
        return false;
    }
    size_t total = 0;
    for (int k = 0; k < a->param_count; ++k) {
        if (a->arg_lengths[k] != b->arg_lengths[k]) {
            return false;
        }
        total += a->arg_lengths[k];
    }
    return total == 0 || memcmp(a->args, b->args, total * sizeof *a->args) == 0;
}

/* The map of the file named `name` from the kept build's text to this build's: the root file's blocks, the blocks of a file on disk that
 * changed (made now if they are not yet), or one block over all of a file that did not change. */
BlockMap file_map(Rec *R, uint32_t name) {
    if (name == 0) {
        return (BlockMap){R->blocks, R->nblocks};
    }
    for (size_t i = 0; i < R->nfmaps; ++i) {
        FileMap *m = &R->fmaps[i];
        if (m->name != name) {
            continue;
        }
        if (m->old_blob == 0 || m->new_blob == 0) {
            return (BlockMap){NULL, 0};     /* (the file was absent before or is absent now: no place in it maps) */
        }
        if (!m->made) {
            const Blob *a = blob_get(R->s, m->old_blob);
            const Blob *b = blob_get(R->s, m->new_blob);
            size_t prefix = 0;
            size_t suffix = 0;
            common_ends(a->data, a->length, b->data, b->length, &prefix, &suffix);
            bool same = prefix == b->length && b->length == a->length;
            size_t old_suffix_start = a->length - suffix;
            size_t new_suffix_start = b->length - suffix;
            if (same) {
                old_suffix_start = 0;
                new_suffix_start = 0;
            }
            blocks_find(a->data, old_suffix_start, b->data, b->length, new_suffix_start, prefix, same, &m->blocks, &m->nblocks,
                        &m->bcap);
            /* The lines before the one with the first changed byte are a block too: the unit that input the file runs again, and the
             * units after it begin there. (The root file has no such block: no unit before the first changed byte is tried.) The
             * first block of the diff, when it continues them, joins it. */
            size_t from = prefix;
            while (from > 0 && b->data[from - 1] != '\n') {
                from -= 1;
            }
            if (!same && from > 0) {
                if (m->blocks[0].old_start == from && m->blocks[0].new_start == from) {
                    m->blocks[0].old_start = 0;
                    m->blocks[0].new_start = 0;
                    m->blocks[0].length += from;
                } else {
                    if (m->nblocks == m->bcap) {
                        m->bcap = m->bcap * 2;
                        m->blocks = xrealloc(m->blocks, m->bcap * sizeof *m->blocks);
                    }
                    memmove(m->blocks + 1, m->blocks, m->nblocks * sizeof *m->blocks);
                    m->blocks[0] = (SrcBlock){0, 0, from};
                    m->nblocks += 1;
                }
            }
            m->made = true;
        }
        return (BlockMap){m->blocks, m->nblocks};
    }
    return (BlockMap){&R->same_block, 1};
}

enum { ORDER_BEFORE, ORDER_SAME, ORDER_AFTER, ORDER_UNKNOWN };

/* The name of the file at level i of a frame's files (i == nplaces: the file on top), 0 for the root file without a frame. */
static uint32_t frame_name_at(const Frame *f, uint32_t i) {
    if (f == NULL) {
        return 0;
    }
    if (i == f->nplaces) {
        return f->anchor;
    }
    return f->places[i].name;
}

/* Frame f has file levels below i that are those of frame g, at the same places (both of the old timeline), and a level i. */
static bool frame_prefix_same(const Frame *f, const Frame *g, uint32_t i) {
    if (f == NULL || g == NULL || f->nplaces < i || g->nplaces < i) {
        return false;
    }
    for (uint32_t k = 0; k < i; ++k) {
        if (f->places[k].name != g->places[k].name || f->places[k].pos != g->places[k].pos) {
            return false;
        }
    }
    return true;
}

/* Old unit j begins in file `oname` and the build is in file `nname`, both read (at level i of the input's files) from one place of
 * the file below, which unit_order found the same: the old timeline read `oname` there before `nname` when one of the old units after
 * j, still read from that place, begins in `nname` (ORDER_BEFORE: biblatex's \begin{document} ends the .aux and then reads the .bbl
 * from the same line). Else it is not known. Only the speed depends on the answer (unit_order). */
static int sibling_order(Rec *R, size_t j, uint32_t i, uint32_t nname) {
    if (R->sib_valid && R->sib_j == j && R->sib_serial == R->live_serial) {
        return R->sib_order;
    }
    const Frame *of = R->units[j].frame;
    int order = ORDER_UNKNOWN;
    const Frame *seen = of;
    for (size_t k = j + 1; k < R->nunits; ++k) {
        const Frame *f = R->units[k].frame;
        if (f == seen) {
            continue;
        }
        seen = f;
        if (!frame_prefix_same(f, of, i)) {
            break;                          /* (the old timeline has left the place both files are read from) */
        }
        if (frame_name_at(f, i) == nname) {
            order = ORDER_BEFORE;
            break;
        }
    }
    R->sib_valid = true;
    R->sib_j = j;
    R->sib_serial = R->live_serial;
    R->sib_order = order;
    return order;
}

/* Old unit j began on a loop stack (5.93) at the place `opos` of file level i, from which the build's file at level i + 1 (`next`)
 * is read: unlike a unit that began at the line end there, which comes after that file has ended, it may have begun before the file
 * was opened (\tableofcontents ends the paragraph of its heading, then reads the .toc). It did when one of the old units after it,
 * still read from that place, is in a file `next` read from it (ORDER_BEFORE); else it comes after the build. The answer is kept for
 * the old unit and the file (Rec.deep_*). Only the speed depends on it. */
static int loop_deeper_order(Rec *R, size_t j, uint32_t i, size_t opos, uint32_t next) {
    const Unit *u = &R->units[j];
    if (R->deep_valid && R->deep_j == j && R->deep_loop == u->loop && R->deep_next == next && R->deep_i == i) {
        return R->deep_order;
    }
    int order = ORDER_AFTER;
    for (size_t k = j + 1; k < R->nunits; ++k) {
        const Unit *v = &R->units[k];
        const Frame *f = v->frame;
        uint32_t depth = 0;
        if (f != NULL) {
            depth = f->nplaces;
        }
        if (v->span != NULL || depth < i || (i > 0 && !frame_prefix_same(f, u->frame, i))) {
            break;
        }
        if (depth == i) {
            if (frame_name_at(f, i) != frame_name_at(u->frame, i) || v->src_start != opos || v->loop == NULL) {
                break;                      /* (the old timeline has gone on in the file of level i) */
            }
            continue;                       /* (another loop unit of that line) */
        }
        if (f->places[i].pos != opos || f->places[i].name != frame_name_at(u->frame, i)) {
            break;
        }
        if (frame_name_at(f, i + 1) == next) {
            order = ORDER_BEFORE;
            break;
        }
    }
    R->deep_valid = true;
    R->deep_j = j;
    R->deep_loop = u->loop;
    R->deep_i = i;
    R->deep_next = next;
    R->deep_order = order;
    return order;
}

/* Old unit j begins at the same place of the same file as the build (unit_order), and one of them, or both, on a loop stack (5.93): a
 * unit that begins on one comes before one that begins at the line end there (its line is not read to the end yet). Both on one: j
 * is at the build's place when it would read there what it read (loop_fits_old); otherwise the old loop units after it at that place
 * are searched for one that would, and j comes before the build when one is found (the old timeline gets there: the units before it
 * are skipped), after it when none is (the build executes on to its next checkpoint). The old unit found at the loop checkpoint
 * before this one (Rec.loop_hit, at loop_serial - 1), which the build executed from, is behind the build with all before it: the
 * iterations of a loop whose place is a counter (plain TeX's \loop) all read the same tokens, and would otherwise all be found at
 * the first. Only the speed depends on this: a unit is replayed only where it reads what it read, and D refuses none of its reads. */
static int loop_order(Rec *R, size_t j) {
    const Unit *u = &R->units[j];
    const Loop *live = R->live_loop;
    if (u->loop == NULL && live == NULL) {
        return ORDER_SAME;
    }
    if (u->loop == NULL) {
        return ORDER_AFTER;
    }
    if (live == NULL) {
        return ORDER_BEFORE;
    }
    if (R->loop_hit_valid && R->loop_hit_serial == R->loop_serial) {
        if (j < R->loop_hit) {
            return ORDER_BEFORE;
        }
        if (j == R->loop_hit) {
            return ORDER_SAME;
        }
    }
    if (R->loop_hit_valid && R->loop_hit_serial + 1 == R->loop_serial && j <= R->loop_hit) {
        return ORDER_BEFORE;
    }
    for (size_t k = j; k < R->nunits; ++k) {
        const Unit *v = &R->units[k];
        if (v->loop == NULL || v->span != NULL || v->frame != u->frame || v->src_start != u->src_start) {
            break;
        }
        if (loop_fits_old(R->s, v->loop, v->loop_keep, loop_next_old(R, k), live)) {
            R->loop_hit_valid = true;
            R->loop_hit_serial = R->loop_serial;
            R->loop_hit = k;
            if (k == j) {
                return ORDER_SAME;
            }
            return ORDER_BEFORE;
        }
    }
    return ORDER_AFTER;
}

/* Where old unit j begins against where the build is now (a checkpoint): before it (the old timeline moves past j), at the same place
 * (j may be replayed; *map and *block are the map and the block of the file it begins in that hold the place), after it, or not known
 * (two files read from one line, unless the old timeline tells their order: sibling_order). The places are compared file level by file level from the root up, each mapped through its file's
 * map by the block that holds the new place, as the root file alone was before 5.31. At the same place of a file, a unit that begins
 * there comes after one that begins in a file read from the line before it. Only the speed depends on this: a unit is replayed only
 * at its own place. */
static int unit_order(Rec *R, size_t j, BlockMap *map, const SrcBlock **block) {
    const Unit *u = &R->units[j];
    const Frame *of = u->frame;
    const Frame *nf = R->live;
    uint32_t on = 0;
    if (of != NULL) {
        on = of->nplaces;
    }
    uint32_t nn = 0;
    if (nf != NULL) {
        nn = nf->nplaces;
    }
    for (uint32_t i = 0;; ++i) {
        bool old_top = i == on;
        bool new_top = i == nn;
        uint32_t oname = 0;
        size_t opos = 0;
        if (old_top) {
            if (of != NULL) {
                oname = of->anchor;
            }
            opos = u->src_start;
        } else {
            oname = of->places[i].name;
            opos = of->places[i].pos;
        }
        uint32_t nname = 0;
        size_t npos = 0;
        if (new_top) {
            if (nf != NULL) {
                nname = nf->anchor;
            }
            npos = R->s->input[loop_file_base(R->s)].position;
        } else {
            nname = nf->places[i].name;
            npos = nf->places[i].pos;
        }
        if (oname != nname) {
            if (i == 0) {
                return ORDER_UNKNOWN;
            }
            return sibling_order(R, j, i, nname);
        }
        BlockMap m = file_map(R, oname);
        const SrcBlock *b = block_at(m, npos);
        if (b == NULL) {
            return ORDER_UNKNOWN;
        }
        long mapped = (long)opos + ((long)b->new_start - (long)b->old_start);
        if (mapped < (long)npos) {
            return ORDER_BEFORE;
        }
        if (mapped > (long)npos) {
            return ORDER_AFTER;
        }
        if (old_top && new_top) {
            int order = loop_order(R, j);
            if (order != ORDER_SAME) {
                return order;
            }
            *map = m;
            *block = b;
            return ORDER_SAME;
        }
        if (old_top) {
            if (u->loop != NULL) {
                return loop_deeper_order(R, j, i, opos, frame_name_at(nf, i + 1));
            }
            return ORDER_AFTER;             /* (the old unit begins after the file read from this line has ended) */
        }
        if (new_top) {
            return ORDER_BEFORE;
        }
    }
}

/* Old unit j, at the same place as the build now, sees the same input stack below its file: the same depth, macro parameters and tokens
 * to be read (what a unit that stays in its file can observe of it, through TeX's capacities). */
static bool frame_fits(const Rec *R, size_t j) {
    const Frame *of = R->units[j].frame;
    const Frame *nf = R->live;
    if (of == NULL || nf == NULL) {
        return of == nf;
    }
    return of->depth == nf->depth && of->params == nf->params && of->tokens == nf->tokens;
}

/* The root file has just been opened (a build begins): the unit being recorded begins on it. */
static void root_opened(Rec *R) {
    TexState *s = R->s;
    R->cur.anchor = 0;
    R->cur.anchor_serial = s->input_top->serial;
    R->cur.births0 = s->level_births;
    s->unit_files = 1;
    s->unit_anchor_serial = R->cur.anchor_serial;
    frame_release(R->live);
    R->live = NULL;
    R->live_serial = s->input_top->serial;
    R->live_ok = true;
    loop_live_set(R, NULL);
}

/* mouth_read_ahead_back may give back a line read ahead (5.57) when it is a line of the file the running unit began in, or (5.74) of a
 * file of its frame it went on in after it left its own (it will end as a closer: LaTeX's \begin{document} reads the .aux, and its
 * \ignorespaces then reads the first letter of the next line of the document), read by main_control's own fetch (not a page piece run
 * alone): the unit then keeps how far it read, so that an edit there runs it again. */
bool rec_read_ahead_allowed(const TexState *s) {
    const Rec *R = s->rec;
    if (R == NULL || !R->cur.open || R->cur.gonly || R->cur.in_g) {
        return false;
    }
    if (s->input_length < 2) {
        return false;
    }
    size_t f = s->input_length - 2;
    const InputLevel *l = &s->input[f];
    if (l->kind != LV_FILE) {
        return false;
    }
    if (f == R->cur.anchor) {
        return l->serial == R->cur.anchor_serial;
    }
    if (f > R->cur.anchor) {
        return false;
    }
    /* a level of the frame the unit began on, as unit_finalize finds the file a closer ends on */
    const Frame *fr = R->cur.frame;
    if (fr == NULL || f + 1 >= fr->depth) {
        return false;
    }
    const FrameLevel *fl = &fr->lv[f];
    return fl->kind == LV_FILE && fl->serial == l->serial;
}

/* The unit gives back the line of file f that begins at line_start, having looked at its bytes before ahead_end to make token t. A
 * line the context of an error showed in this unit, after it was read, was looked at whole. Places are kept for one file: a line given
 * back earlier in another (which the unit then left, or the file it began in, which it reads to its end when it leaves it) is covered
 * by what the unit reads of that file anyway. */
void rec_read_ahead(TexState *s, const InputLevel *f, size_t ahead_end, size_t line_start, Token t) {
    Rec *R = s->rec;
    Cur *c = &R->cur;
    size_t end = ahead_end;
    bool shown = c->shown_overflow;
    for (uint32_t i = 0; i < c->nshown; ++i) {
        if (c->shown_birth[i] == f->birth && c->shown_position[i] == f->position) {
            shown = true;
        }
    }
    if (shown) {
        end = f->position;
    }
    if (FAULT(FAULT_PEEKSHORT) && end > line_start) {
        end -= 1;                       /* fault: the last byte the tokenizer looked at is not kept */
    }
    if (c->ahead_end != 0 && c->ahead_serial != f->serial) {
        c->ahead_end = 0;
    }
    if (end > c->ahead_end) {
        c->ahead_end = end;
    }
    c->ahead_serial = f->serial;
    c->back_at = line_start;
    c->ahead_tok = t;
}

/* show_context printed the line in file level f's buffer: a line given back later in this unit was looked at whole (rec_read_ahead). */
void rec_line_shown(TexState *s, const InputLevel *f) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        return;
    }
    Cur *c = &R->cur;
    for (uint32_t i = 0; i < c->nshown; ++i) {
        if (c->shown_birth[i] == f->birth && c->shown_position[i] == f->position) {
            return;
        }
    }
    if (c->nshown == SHOWN_MAX) {
        c->shown_overflow = true;
        return;
    }
    c->shown_birth[c->nshown] = f->birth;
    c->shown_position[c->nshown] = f->position;
    c->nshown += 1;
}

/* ---- lazy reflow (5.84) ---- */


/* Whether a line (or the end of input) is waiting on stdin. */
static bool lazy_input_waiting(void) {
    struct pollfd p = {STDIN_FILENO, POLLIN, 0};
    int ready = poll(&p, 1, 0);
    if (ready < 0) {
        if (errno != EINTR) {
            fprintf(stderr, "NuTeX: polling for input: %s\n", strerror(errno));
        }
        return false;
    }
    return ready > 0;
}

/* How often a build that paused looks at its input at unit boundaries (ms): a poll costs a system call, and there are tens of
 * thousands of boundaries in a large document. */
#define LAZY_POLL_MS 1.0

/* The build in progress hands control to the hook: it has paused (`reached`: the target page was shipped, the client is told), or
 * input is waiting while it finishes. Returns what the hook answered. */
static LazyAction lazy_hand_over(Rec *R, bool reached) {
    TexState *s = R->s;
    R->lazy.input_seen = false;
    R->lazy.paused = true;
    if (reached) {
        R->lazy.target = 0;             /* (the hook sets another when the client asks for later pages) */
        if (FAULT(FAULT_LAZYWRITE) && R->log_path != NULL) {
            (void)file_write_or_say(R->log_path, s->logbuf.data, s->logbuf.length);    /* fault: the paused build's transcript on disk */
        }
    }
    double t0 = now_ms();
    LazyAction action = R->lazy.hook(R->lazy.context, reached);
    double waited = now_ms() - t0;
    R->st.t_lazy += waited;
    if (R->deadline > 0) {
        R->deadline += waited;          /* (--build-timeout counts the build's work, not the client's pauses) */
    }
    R->lazy.last_poll = now_ms();
    return action;
}

/* A unit boundary of the build in progress (R->cur closed, between two units, executed or replayed): the first pass of a warm build
 * pauses here once its target page has been shipped, and a build that paused hands waiting input to the hook. The hook does not
 * change the engine's state; a discard jumps out as an interruption does (rec_poll). */
static void lazy_point(Rec *R) {
    if (R->lazy.hook == NULL || R->finished) {
        return;
    }
    TexState *s = R->s;
    bool reached = false;
    if (R->lazy.target > 0 && !R->lazy.later_pass && R->warm && (long)pdf_page_count(s) >= R->lazy.target) {
        reached = true;
    }
    if (!reached) {
        if (!R->lazy.paused) {
            return;
        }
        if (!R->lazy.input_seen) {
            double now = now_ms();
            if (now - R->lazy.last_poll < LAZY_POLL_MS) {
                return;
            }
            R->lazy.last_poll = now;
            if (!lazy_input_waiting()) {
                return;
            }
        }
    }
    LazyAction action = lazy_hand_over(R, reached);
    switch (action) {
    case LAZY_GO_ON:
        return;
    case LAZY_DISCARD:
        R->lazy.discarded = true;
        R->interrupted = true;
        s->failed = true;
        s->exit_status = 130;
        longjmp(s->jump, 1);
    }
}

bool session_wants_unicode(const Rec *R) {
    return R->wants_unicode;
}

void session_take_written(Rec *R, char ***names, size_t *count) {
    *names = R->written;
    *count = R->nwritten;
    R->written = NULL;
    R->nwritten = 0;
}

/* Takes the names (and the array) over; a name the session has already is dropped */
void session_add_written(Rec *R, char **names, size_t count) {
    if (count == 0) {
        free(names);
        return;
    }
    char **all = xcalloc(R->nwritten + count + 1, sizeof *all);
    size_t n = 0;
    for (size_t i = 0; i < R->nwritten; ++i) {
        all[n] = R->written[i];
        n += 1;
    }
    for (size_t i = 0; i < count; ++i) {
        bool known = false;
        for (size_t k = 0; k < R->nwritten; ++k) {
            if (strcmp(R->written[k], names[i]) == 0) {
                known = true;
            }
        }
        if (known) {
            free(names[i]);
            continue;
        }
        all[n] = names[i];
        n += 1;
    }
    free(names);
    free(R->written);
    R->written = all;
    R->nwritten = n;
}

void session_lazy_hook(Rec *R, LazyHook hook, void *context) {
    R->lazy.hook = hook;
    R->lazy.context = context;
}

void session_lazy_target(Rec *R, long pages) {
    if (pages < 0) {
        pages = 0;
    }
    R->lazy.target = pages;
}

bool session_lazy_discarded(const Rec *R) {
    return R->lazy.discarded;
}

long session_pages(const Rec *R) {
    if (R->s == NULL) {
        return 0;
    }
    if (R->positioned) {
        return R->kept_pages;
    }
    return (long)pdf_page_count(R->s);
}

int session_status_now(const Rec *R) {
    const TexState *s = R->s;
    if (s == NULL) {
        return 0;
    }
    if (s->exit_status != 0) {
        return s->exit_status;
    }
    if (s->failed) {
        return 1;
    }
    return 0;
}

void session_transcript_now(const Rec *R, const uint8_t **data, size_t *length) {
    *data = NULL;
    *length = 0;
    if (R->s == NULL) {
        return;
    }
    *data = R->s->logbuf.data;
    *length = R->s->logbuf.length;
}

const char *session_place_now(const Rec *R, long *line) {
    *line = 0;
    const TexState *s = R->s;
    if (s == NULL || s->input_length == 0) {
        return NULL;
    }
    const InputLevel *l = s->input_top;
    if (l->kind != LV_FILE || l->name_code != 20 || l->name == NULL) {
        return NULL;
    }
    *line = l->line_number;
    return l->name;
}

void session_view_sync(Rec *R) {
    if (R->s == NULL) {
        return;
    }
    pdf_view_sync(R->s);
}

/* Old unit j lies before the build's place (unit_order) and the unit after it after: when it stands for a level-2 span whose units are
 * in the far store, the place is inside the span, where one of its units may begin (5.92). */
static bool inside_far_span(Rec *R, size_t j) {
    const Span *sp = R->units[j].span;
    if (sp == NULL || sp->kids != SPAN_FAR) {
        return false;
    }
    if (R->para_span == (long)j) {
        return false;                       /* (paranoid mode compares its units executed with it where they end) */
    }
    if (j + 1 >= R->nunits) {
        return true;
    }
    BlockMap map = {NULL, 0};
    const SrcBlock *blk = NULL;
    return unit_order(R, j + 1, &map, &blk) == ORDER_AFTER;
}

/* The old units from R->j on replayed where they can be, at a checkpoint (or where a warm build begins: rec_build_start): each at the
 * place the build has reached, in order, as the fast finish where nothing differs (5.4 step 7), a span at a time where one fits (5.54,
 * 5.60), else unit by unit. *pos and *line: where the build is (and goes on from). True: the final unit was replayed, the build is
 * finished (its reuse time counted). */
static bool replay_old_units(Rec *R, size_t *pos_io, long *line_io, double t0) {
    TexState *s = R->s;
    size_t pos = *pos_io;
    long line = *line_io;
    for (;;) {
        BlockMap map = {NULL, 0};
        const SrcBlock *blk = NULL;
        int order = ORDER_UNKNOWN;
        while (R->j < R->nunits) {
            order = unit_order(R, R->j, &map, &blk);
            if (order != ORDER_BEFORE) {
                break;
            }
            if (inside_far_span(R, R->j) && span_descend(R, R->j)) {
                continue;                   /* (the build is inside a level-2 span: its units took its place, 5.92) */
            }
            skip_old(R, R->j++);
        }
        expire_files(R);
        if (R->para_span >= 0) {
            span_paranoid_point(R);      /* (paranoid: the units executed in place of a level-2 span, where they end: 5.85) */
        }
        if (R->j >= R->nunits || order != ORDER_SAME || !unit_in_block(R, R->j, map, blk) || !frame_fits(R, R->j)) {
            R->twin = -1;
            if (R->j < R->nunits && order == ORDER_SAME && R->units[R->j].span == NULL) {
                /* the old unit at this place, though its text or the frame changed: its box records are tested one by one
                 * against the old state where it began (D) and the input (5.41) */
                R->twin = (long)R->j;
            }
            break;
        }
        R->twin = (long)R->j;           /* (if it is not replayed, the unit executed here has its box records, 5.41) */
        if (R->units[R->j].span != NULL) {
            R->twin = -1;               /* (a unit standing for a level-2 span keeps no box records: 5.85) */
        }
        if (R->paranoid) {
            if (R->units[R->j].span != NULL) {
                /* a level-2 span is never reused here: where it fits, its units are executed and compared where they end with what it
                 * leaves; where it does not, its units read back take its place and are tried one by one (5.92) */
                if (span_paranoid_try(R, map, blk)) {
                    break;
                }
                if (span_descend(R, R->j)) {
                    continue;
                }
                break;
            }
            if (reusable(R, R->j, false)) R->para_j = (long)R->j;
            break;
        }
        if (R->d.count == 0 && stack_in_sync(R)) {
            /* fast finish (5.4 step 7): nothing differs, so every remaining unit of the block is valid */
            size_t before = R->nn;
            bool upset = false;
            bool block_ended = false;
            for (;;) {
                if (R->j >= R->nunits) break;
                if (!unit_in_block(R, R->j, map, blk)) { block_ended = true; break; }
                if (span_forward(R, map, blk)) {
                    lazy_point(R);          /* (a span: its units replayed in one step, 5.54, 5.85) */
                    if (R->d.count || !stack_in_sync(R)) { upset = true; break; }
                    continue;
                }
                if (R->units[R->j].span != NULL) {
                    /* (a unit standing for a span that does not fit: its units read back take its place, or are executed: 5.92) */
                    if (span_descend(R, R->j)) {
                        continue;
                    }
                    break;
                }
                if (!reusable(R, R->j, true)) break;
                if (!replay(R, R->j, true)) break;
                ++R->j;
                if (R->finished) break;
                lazy_point(R);
                if (R->units[R->j - 1].closer || R->units[R->j - 1].opens) { block_ended = true; break; }     /* (it ended in another file) */
                if (R->d.count || !stack_in_sync(R)) { upset = true; break; }       /* a page phase that ran live changed something */
            }
            R->st.units_fastfinished += (long)(R->nn - before);
            R->st.units_replayed -= (long)(R->nn - before);
            if (R->finished) { R->st.t_finish += now_ms() - t0; return true; }
            loop_file_place(s, &pos, &line);
            if (upset || block_ended) continue;
            if (R->j < R->nunits && R->units[R->j].span == NULL) {
                R->twin = (long)R->j;   /* (the unit the fast finish could not replay) */
            } else {
                R->twin = -1;
            }
            break;
        }
        if (span_forward(R, map, blk)) {
            /* (a span where D is empty but the save stacks differ in the lines of group boundaries, 5.56, or where no cell of it is
             * in D, 5.60) */
            if (R->finished) { R->st.t_reuse += now_ms() - t0; return true; }
            expire_files(R);
            lazy_point(R);
            loop_file_place(s, &pos, &line);
            continue;
        }
        if (R->units[R->j].span != NULL) {
            /* (its units read back take its place and are tried one by one, 5.92; or they are executed, 5.85) */
            if (span_descend(R, R->j)) {
                continue;
            }
            ++R->st.reuse_rejected;
            break;
        }
        if (!reusable(R, R->j, false)) { ++R->st.reuse_rejected; break; }
        if (!replay(R, R->j, false)) { ++R->st.reuse_rejected; break; }
        ++R->j;
        if (R->finished) { R->st.t_reuse += now_ms() - t0; return true; }
        expire_files(R);
        lazy_point(R);
        loop_file_place(s, &pos, &line);
    }
    *pos_io = pos;
    *line_io = line;
    return false;
}

bool rec_checkpoint(TexState *s) {
    Rec *R = s->rec;
    if (!R || !R->cur.open) return false;
    if (s->input_length == 0) {
        return false;
    }
    InputLevel *l = s->input_top;
    if (l->kind != LV_FILE || l->name_code != 20 || l->eof_seen || s->force_eof || s->have_after_token ||
        s->scanner_status != SCAN_NORMAL || align_in_progress(s)) {
        return false;
    }
    /* no box or alignment in progress, and no paragraph unless it is the outer one with nothing in its list yet (5.1, 5.89) */
    bool outer_vertical = s->mode == VMODE_ID && s->nest_len == 1;
    if (!outer_vertical && !outer_par_at_boundary(s, l)) {
        return false;
    }
    bool left = true;
    if (s->input_length > R->cur.anchor) {
        const InputLevel *a = &s->input[R->cur.anchor];
        if (a->kind == LV_FILE && a->serial == R->cur.anchor_serial) {
            left = false;       /* (a token list level keeps the serial of the file level it took the place of) */
        }
    }
    if (left) {
        /* A unit that has left the file it began in (a closer) ends at the first checkpoint where no conditional is open: where it
         * ends depends on the conditionals (5.49). */
        rec_note_cond_read(s, true);
        if (s->cond_length != 0) {
            return false;   /* (ending it in a file opened inside a conditional would make an opener of it, never replayed: 5.49) */
        }
    }
    if (s->cond_length != 0 && s->input_length < 2) {
        return false;       /* (conditionals may be open only in a file read by \input, so that a unit of the root file begins on none: 5.49) */
    }
    bool same_level = l->serial == R->cur.anchor_serial && s->input_length == R->cur.anchor + 1;
    if (same_level && l->position == R->cur.src_start && R->cur.fresh == fresh_now(s) && R->cur.loop == NULL) {
        return false;                                   /* (nothing was read since the unit began; the first line of a file is) */
    }
    if (!live_frame_update(R)) return false;           /* (a \read line or a \scantokens text below: 5.31) */
    size_t pos = l->position;
    if (!outer_vertical) {
        R->st.par_checkpoints += 1;
    }
    outer_par_store(s, l);
    outer_par_lift(s);
    s->loop_pars = 0;
    s->loop_par_tokens = false;
    R->cur.loop_keep = 0;
    loop_live_set(R, NULL);
    finish_unit(R, pos, false, !same_level);
    lazy_point(R);
    double t0 = now_ms();
    long line = l->line_number;
    R->twin = -1;
    if (R->warm && replay_old_units(R, &pos, &line, t0)) {
        return true;
    }
    R->st.t_reuse += now_ms() - t0;
    unit_begin(R, pos, line);
    return false;
}

/* (5.94) The running unit, which began at a line end of an included file, may end at a loop checkpoint whose innermost file is level
 * `base` below it: a file level of the unit's frame, the same level (its serial). It is then a closer that ends on a loop stack
 * (Unit.closer, loop_end): it read its own file to the end and every level of the frame between it and `base` that is gone, and of
 * the lowest *keep token levels above `base`, which are levels of its frame still there (InputLevel.birth), the part it read
 * (closer_fits compares the frame in full); every level above those it pushed itself. So the stack it leaves is made from what it
 * read, and a replay lands on the next old unit's loop stack in full (closer_land), where the levels it kept are as they are in the
 * build in what the frame does not compare (loop_kept_fit). No conditional is open (as at a closer's other checkpoints: where it
 * ends depends on them, a conditional read). */
static bool loop_return_possible(Rec *R, size_t base, uint32_t *keep) {
    TexState *s = R->s;
    const Cur *c = &R->cur;
    if (c->loop != NULL || c->frame == NULL || base >= c->anchor || base + 1 >= c->frame->depth) {
        return false;
    }
    const FrameLevel *fl = &c->frame->lv[base];
    if (fl->kind != LV_FILE || fl->serial != s->input[base].serial) {
        return false;
    }
    uint32_t kept = 0;
    for (size_t i = base + 1; i < s->input_length; ++i) {
        if (s->input[i].birth > c->births0) {
            break;
        }
        if (i + 1 >= c->frame->depth || c->frame->lv[i].kind != LV_TOKENS || s->input[i].kind != LV_TOKENS) {
            tex_fatal(s, "internal error: a level a unit began on, above the file it returned to, is not a token list of its frame");
        }
        kept += 1;
    }
    rec_note_cond_read(s, true);
    if (s->cond_length != 0) {
        return false;
    }
    *keep = kept;
    return true;
}

/* A loop checkpoint (5.93, rec_loop.c): main_control is between two commands where the innermost file is inside a line, under token
 * lists still to be read, and paragraphs of the outer vertical list ended since the last checkpoint (TexState.loop_pars). Taken
 * where the nest is the outer vertical list alone, nothing is being scanned, no alignment is in progress (conditionals may be open:
 * Unit.cond_reads, as in a file read by \input, 5.49), no \afterassignment token waits, no line was given back and no file's bytes are owed, the running unit began on the same file level,
 * and the token levels above it can be kept (loop_stack_possible, loop_take). True: the build was finished by replaying the rest. */
bool rec_loop_checkpoint(TexState *s) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open || R->cur.gonly || R->cur.in_g || s->mc_nested) {
        return false;
    }
    if (s->nest_len != 1 || s->mode != VMODE_ID || s->scanner_status != SCAN_NORMAL || s->have_after_token || s->force_eof) {
        return false;
    }
    if (align_in_progress(s) || s->ahead_back || s->file_length_pending || s->input_length < 2) {
        return false;
    }
    /* Only paragraphs begun by the tokens of a macro count (TexState.loop_par_tokens: LaTeX's \par ends a paragraph of the file's text
     * inside a macro, after which the line ends). A unit that began at a line end takes one after its second such paragraph (the
     * heading of LaTeX's \section is one), a unit that began on a loop stack after its first. */
    uint32_t needed = 2;
    if (R->cur.loop != NULL) {
        needed = 1;
    }
    if (s->loop_pars < needed && s->unit_calls < LOOP_CALLS) {
        return false;
    }
    size_t base = 0;
    if (!loop_stack_possible(s, &base)) {
        return false;
    }
    const InputLevel *f = &s->input[base];
    bool returning = false;
    uint32_t return_keep = 0;
    if (base != R->cur.anchor || f->serial != R->cur.anchor_serial) {
        if (!loop_return_possible(R, base, &return_keep)) {
            return false;                   /* (the unit began in another file: it ends where it can end there) */
        }
        returning = true;
    }
    if (!live_frame_update(R)) {
        return false;
    }
    Loop *lp = loop_take(R, base);
    if (lp == NULL) {
        return false;
    }
    s->loop_pars = 0;
    s->loop_par_tokens = false;
    R->st.loop_checkpoints += 1;
    outer_par_store(s, f);
    R->cur.loop_keep = loop_keep_now(R, base);
    if (returning) {
        R->cur.loop_keep = return_keep;
    }
    loop_live_set(R, lp);
    size_t pos = f->position;
    long line = f->line_number;
    finish_unit(R, pos, false, returning);
    lazy_point(R);
    double t0 = now_ms();
    R->twin = -1;
    if (R->warm && replay_old_units(R, &pos, &line, t0)) {
        return true;
    }
    R->st.t_reuse += now_ms() - t0;
    unit_begin(R, pos, line);
    return false;
}

/* ---- outputs ---- */

static char *join_suffix(const char *path, const char *suffix) {
    char *r = xmalloc(strlen(path) + strlen(suffix) + 1);
    sprintf(r, "%s%s", path, suffix);
    return r;
}

static char *join_path(const char *dir, const char *name) {
    if (!dir) {
        return xstrdup(name);
    }
    char *r = xmalloc(strlen(dir) + strlen(name) + 2);
    sprintf(r, "%s/%s", dir, name);
    return r;
}

/* Whether a build that ended with exit status `status` failed: the one place where a build with an error is treated differently from a
 * good one (docs/tex-core-roadmap.md 5.21), in every kind of run (`nutex build`, `serve`, `watch`). The outputs of a build are one
 * transaction (stage.h): a build that ends well commits them, and the output directory is then what a cold run leaves; a build that
 * fails commits nothing, so that every file of the last good build stays as it was (the PDF and the transcript a viewer shows, and the
 * .aux, .toc, .bbl ... that the next build starts from), and its own transcript goes to LOG.failed. With --draft (5.28) a build that
 * ran to its end and whose only errors were undefined control sequences, which draft mode draws in red (draft.c), is what the user
 * asked to see, and its transcript is the one of that PDF, so the build is committed as a good one and LOG.failed is removed; its
 * status is still 1. Any other error (a runaway argument, a missing brace or $, an environment ended by another ...) has made TeX's
 * recovery drop or move material, and its pages are not the document the user is writing: the build fails as without the switch
 * (the history of its last pass, tex.h, says which), as it does when BibTeX or Biber failed after that pass. A build stopped by a
 * fatal error is abandoned (5.21): its pages are not the document's, so it fails as without the switch. */
static bool build_failed(const Rec *R, int status) {
    if (R->commit_failed) {
        return false;
    }
    if (R->cfg.draft) {
        if (R->stopped) {
            return true;
        }
        if (R->bib_failed) {
            return true;
        }
        return R->committed_history >= HISTORY_ERROR;
    }
    return status != 0;
}

/* Whether the file at `path`, as the build sees it (stage.h: what its passes staged, else the disk's), differs from virtual file i of
 * the pass (a file that cannot be read differs). */
static bool vfile_differs(const TexState *s, size_t i, const char *path) {
    return !stage_holds(path, s->vfiles[i].data.data, s->vfiles[i].data.length);
}

/* Whether a later virtual file of the pass has the path of virtual file i (the later one is what is there). */
static bool vfile_shadowed(const TexState *s, size_t i) {
    for (size_t k = i + 1; k < s->vfile_count; ++k) {
        if (strcmp(vfile_path(s->vfiles[k].name), vfile_path(s->vfiles[i].name)) == 0) {
            return true;
        }
    }
    return false;
}

/* Whether the pass that has just ended wrote a file that differs from the one the build sees: write_outputs will set outputs_changed,
 * and session_build_settled will run another pass. Only TeX's own files count: what a shell command did to the directory (shell.c) is
 * there for the next pass as for the next build, and causes no pass by itself. */
static bool vfiles_differ(const Rec *R) {
    const TexState *s = R->s;
    for (size_t i = 0; i < s->vfile_count; ++i) {
        if (vfile_shadowed(s, i) || vfile_kind(s->vfiles[i].name) != VFILE_TEX) {
            continue;
        }
        char *path = join_path(R->output_dir, vfile_path(s->vfiles[i].name));
        bool differs = vfile_differs(s, i, path);
        free(path);
        if (differs) {
            return true;
        }
    }
    return false;
}

static bool path_listed(char *const *names, size_t count, const char *name) {
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(names[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static void path_list_free(char **names, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        free(names[i]);
    }
    free(names);
}

/* Forgets the outputs of the build in progress (Rec.out) but what it is begun with. */
static void out_reset(Rec *R) {
    free(R->out.log);
    R->out.log = NULL;
    R->out.log_length = 0;
    path_list_free(R->out.written, R->out.nwritten);
    R->out.written = NULL;
    R->out.nwritten = 0;
    R->out.on = false;
    R->out.pdf_ship = false;
    R->out.pdf_written = false;
}

static uint8_t *pass_file_reads(Rec *R, size_t kept);

/* Whether `reads` (pass_file_reads) holds a read of the file at `path` by the pass: of its content, its date or its length (an
 * FPATH_FILE path), or of what a shell command found there (FPATH_META), under any spelling of the path (stage_path_key). */
static bool pass_read_path(const Rec *R, const uint8_t *reads, const char *path) {
    const TexState *s = R->s;
    char *key = stage_path_key(path);
    bool found = false;
    for (size_t id = 0; id < s->fpath_count && !found; ++id) {
        if (reads[id] == 0) {
            continue;
        }
        FpathKind kind = (FpathKind)s->fpath_kinds[id];
        if (kind != FPATH_FILE && kind != FPATH_META) {
            continue;
        }
        char *other = stage_path_key(s->fpaths[id]);
        if (strcmp(other, key) == 0) {
            found = true;
        }
        free(other);
    }
    free(key);
    return found;
}

/* Whether `path` names one of `names` (stage_path_key). */
static bool path_key_listed(char *const *names, size_t count, const char *path) {
    char *key = stage_path_key(path);
    bool found = false;
    for (size_t i = 0; i < count && !found; ++i) {
        char *other = stage_path_key(names[i]);
        if (strcmp(other, key) == 0) {
            found = true;
        }
        free(other);
    }
    free(key);
    return found;
}

/* (--stats) Rec.kept_inputs after a pass: for the first pass of the build, the files on disk (relative paths, as the build saw them)
 * whose content the pass read and that it neither wrote nor had a command write; for a later pass, those of the list that it read too
 * and did not write. `written`: the paths the pass wrote (TeX's files, then the commands'). */
static void inputs_follow(Rec *R, bool first_pass, const uint8_t *reads, char *const *written, size_t nwritten) {
    const TexState *s = R->s;
    char **next = NULL;
    size_t n = 0;
    for (size_t id = 0; id < s->fpath_count; ++id) {
        if (reads[id] == 0 || (FpathKind)s->fpath_kinds[id] != FPATH_FILE) {
            continue;
        }
        if (cell_peek(s, CELL(REGION_FILE, 2 * id)) == 0) {
            continue;                       /* (looked for, not there) */
        }
        char *key = stage_path_key(s->fpaths[id]);
        bool take = key[0] != '/' && !path_listed(next, n, key) && !path_key_listed(written, nwritten, key);
        if (take && !first_pass) {
            take = path_listed(R->kept_inputs, R->nkept_inputs, key);
        }
        if (!take) {
            free(key);
            continue;
        }
        next = xrealloc(next, (n + 1) * sizeof *next);
        next[n] = key;
        n += 1;
    }
    path_list_free(R->kept_inputs, R->nkept_inputs);
    R->kept_inputs = next;
    R->nkept_inputs = n;
}

/* Stages the outputs of the pass that has just ended (stage.h): its transcript, every virtual file, and the removal of each file that
 * the build held before the pass (the last good build's files for its first pass, else what the pass before left) and this pass
 * neither wrote nor read, so that the later passes do not find it, as in a new directory, and the directory once committed is what a
 * cold run leaves. A file the build held that the pass read and did not write stays, as it was (what an earlier pass, or the last good
 * build, left there): it is one of the build's inputs, as in pdfLaTeX's directory, which keeps every file. `kept`: how many units of
 * the kept timeline the pass kept before those it made (Rec.ntail): with those, the units whose reads are the pass's. Notes whether a
 * virtual file differs from what the build saw before (outputs_changed: another pass). The PDF is made from the state when the build
 * is committed (build_end). */
static void write_outputs(Rec *R, size_t kept) {
    TexState *s = R->s;
    bool first_pass = !R->out.on;
    free(R->out.log);
    R->out.log = xmalloc(s->logbuf.length + 1);
    if (s->logbuf.length > 0) {
        memcpy(R->out.log, s->logbuf.data, s->logbuf.length);
    }
    R->out.log_length = s->logbuf.length;
    R->out.on = true;
    R->out.pdf_ship = pdf_page_count(s) > 0 && !pdf_output_failed(s);
    R->out.pdf_written = false;
    if (R->commit_failed && R->stopped && R->cfg.pdf_path != NULL) {
        /* (the test hook: the build will be committed, and the state of a pass stopped by a fatal error is put back to the kept
         * timeline's, so its PDF is written now, from its own state, before the stage is: pdfTeX writes none after a fatal error) */
        if (R->out.pdf_ship) {
            if (!pdf_write_file(s, R->cfg.pdf_path, NULL)) {
                fprintf(stderr, "NuTeX: cannot write %s\n", R->cfg.pdf_path);
            }
        } else if (unlink(R->cfg.pdf_path) != 0 && errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", R->cfg.pdf_path, strerror(errno));
        }
        R->out.pdf_written = true;
    }
    char **now = NULL;
    size_t n = 0;
    /* the paths shell commands wrote, removed or made (shell.c): staged as they left them, never removed as files TeX no longer writes
     * (a command that is not run again leaves what it did; the next build, warm or cold, starts from it) */
    char **commanded = NULL;
    size_t ncommanded = 0;
    for (size_t i = 0; i < s->vfile_count; ++i) {
        if (vfile_shadowed(s, i)) {
            continue;
        }
        VFileKind kind = vfile_kind(s->vfiles[i].name);
        char *path = join_path(R->output_dir, vfile_path(s->vfiles[i].name));
        bool staged = true;
        switch (kind) {
        case VFILE_TEX:
            break;
        case VFILE_CMD_WRITTEN:
            staged = stage_put(path, s->vfiles[i].data.data, s->vfiles[i].data.length);
            break;
        case VFILE_CMD_REMOVED:
            staged = stage_remove(path);
            break;
        case VFILE_CMD_DIR_MADE:
            staged = stage_mkdir(path);
            break;
        case VFILE_CMD_DIR_REMOVED:
            staged = stage_rmdir(path);
            break;
        }
        if (!staged) {
            /* (said: the build cannot be committed, stage_broken) */
        }
        if (kind != VFILE_TEX) {
            commanded = xrealloc(commanded, (ncommanded + 1) * sizeof *commanded);
            commanded[ncommanded] = path;
            ncommanded += 1;
            continue;
        }
        if (vfile_differs(s, i, path)) {
            /* a file the document wrote that differs from what the build saw is one a further pass may read back (the .aux):
             * session_build_settled runs again while this is set */
            R->outputs_changed = true;
        }
        if (!stage_put(path, s->vfiles[i].data.data, s->vfiles[i].data.length)) {
            /* (said: the build cannot be committed, stage_broken) */
        }
        now = xrealloc(now, (n + 1) * sizeof *now);
        now[n] = path;
        n += 1;
    }
    /* the reads of the pass, when they decide something: a file the build held may stay, and the statistics of a one-shot build
     * follow the files read (Rec.kept_inputs: a served build, whose builds are timed, does not pay for them) */
    bool follow = R->cfg.stats && !R->cfg.long_running;
    uint8_t *reads = NULL;
    if (follow) {
        reads = pass_file_reads(R, kept);
    }
    /* a file the build held before this pass (the last good build's, for the first pass; else the pass before's, the last good
     * build's being removed already unless that pass kept them) and this pass did not write is removed, unless a shell command made
     * it, nuindex made it (idx_after_pass, after the pass, decides on it), or the pass read it: those stay listed */
    char **read_kept = NULL;                /* (those the pass read: listed after the others, below) */
    size_t nread_kept = 0;
    for (int list = 0; list < 2; ++list) {
        char **names = R->written;
        size_t count = R->nwritten;
        bool held = first_pass;
        if (list == 1) {
            names = R->out.written;
            count = R->out.nwritten;
            held = true;
        }
        for (size_t i = 0; i < count; ++i) {
            if (path_listed(now, n, names[i]) || path_listed(commanded, ncommanded, names[i]) ||
                path_listed(read_kept, nread_kept, names[i])) {
                continue;
            }
            if (list == 0 && !first_pass && path_listed(R->out.written, R->out.nwritten, names[i])) {
                continue;                   /* (the pass before held it: decided with that list) */
            }
            if (idx_output(R, names[i])) {
                now = xrealloc(now, (n + 1) * sizeof *now);
                now[n] = xstrdup(names[i]);
                n += 1;
                continue;
            }
            if (held && stage_exists(names[i])) {
                if (reads == NULL) {
                    reads = pass_file_reads(R, kept);
                }
                if (pass_read_path(R, reads, names[i])) {
                    read_kept = xrealloc(read_kept, (nread_kept + 1) * sizeof *read_kept);
                    read_kept[nread_kept] = xstrdup(names[i]);
                    nread_kept += 1;
                    continue;
                }
            }
            if (!stage_remove(names[i])) {
                /* (said: the build cannot be committed, stage_broken) */
            }
        }
    }
    if (follow) {
        /* (what the build made in this pass: TeX's files, nuindex's, the commands') */
        char **wrote = xcalloc(n + ncommanded + 1, sizeof *wrote);
        size_t nwrote = 0;
        for (size_t i = 0; i < n; ++i) {
            wrote[nwrote] = now[i];
            nwrote += 1;
        }
        for (size_t i = 0; i < ncommanded; ++i) {
            wrote[nwrote] = commanded[i];
            nwrote += 1;
        }
        inputs_follow(R, first_pass, reads, wrote, nwrote);
        free(wrote);
    }
    free(reads);
    /* the files the pass read stay listed, after those it made */
    if (nread_kept > 0) {
        now = xrealloc(now, (n + nread_kept) * sizeof *now);
        for (size_t i = 0; i < nread_kept; ++i) {
            now[n] = read_kept[i];
            n += 1;
        }
    }
    free(read_kept);
    path_list_free(commanded, ncommanded);
    path_list_free(R->out.written, R->out.nwritten);
    R->out.written = now;
    R->out.nwritten = n;
}

/* A build begins: what it writes is staged until it ends (build_end). */
static void build_begin(Rec *R) {
    stage_begin();
    out_reset(R);
    path_list_free(R->kept_inputs, R->nkept_inputs);
    R->kept_inputs = NULL;
    R->nkept_inputs = 0;
    R->out.kept = false;
    R->out.disk_current = R->disk_current;
    R->bib_failed = false;
    bib_build_begin(R);
}

/* The build has failed (or was interrupted): nothing it staged reaches the disk, and its transcript is LOG.failed (none for an interrupted
 * build; a one-shot run with no transcript file prints it). Returns `status`. */
static int build_fail(Rec *R, int status) {
    stage_discard();
    bib_build_end(R, false);
    idx_build_end(R, false);
    free(R->transcript);
    R->transcript = NULL;
    if (!R->out.on && !R->interrupted && R->s != NULL) {
        /* no pass wrote its outputs: the build found the kept timeline unchanged, its files on disk, and failed after it (an error
         * of BibTeX's or Biber's on a database that changed). Its transcript is the kept timeline's, the state's now. */
        TexState *s = R->s;
        R->out.log = xmalloc(s->logbuf.length + 1);
        if (s->logbuf.length > 0) {
            memcpy(R->out.log, s->logbuf.data, s->logbuf.length);
        }
        R->out.log_length = s->logbuf.length;
        R->out.on = true;
    }
    if (R->out.on && !R->interrupted) {
        if (R->log_path != NULL) {
            char *failed_path = join_suffix(R->log_path, ".failed");
            if (!file_write_or_say(failed_path, R->out.log, R->out.log_length)) {
                /* (said: the build's status says it failed already) */
            }
            R->transcript = failed_path;
        } else if (!R->cfg.long_running && R->out.log_length > 0) {
            /* (a one-shot run with no transcript file prints it, whatever happened; a server's stdout is its replies) */
            if (fwrite(R->out.log, 1, R->out.log_length, stdout) != R->out.log_length) {
                fprintf(stderr, "NuTeX: cannot write the transcript to stdout: %s\n", strerror(errno));
            }
        }
    }
    /* what is on disk is what was there when the build began: the kept timeline's files then, unless a pass of this build was kept
     * (its timeline is not the one those files came from) */
    R->disk_current = R->out.disk_current && !R->out.kept;
    out_reset(R);
    return status;
}

typedef enum { PDF_COMMIT_WRITTEN, PDF_COMMIT_FATAL, PDF_COMMIT_FAILED, PDF_COMMIT_FAR_BROKEN } PdfCommit;

/* Writes the PDF of the build from the state (the last kept pass's) when it is committed. The writer may meet a fatal error of its own
 * there (a font program it cannot read: pdfTeX meets it when it writes the fonts at the end of the job), which unwinds to s->jump: it
 * is caught here, its message and the end of the job are added to the transcript of the build (Rec.out), and the state is left as the
 * pass left it. */
static PdfCommit pdf_commit(Rec *R) {
    size_t log_before = R->s->logbuf.length;
    int exit_before = R->s->exit_status;
    bool failed_before = R->s->failed;
    int history_before = R->s->history;
    jmp_buf outer;
    memcpy(outer, R->s->jump, sizeof outer);
    volatile bool written = false;
    volatile bool fatal = false;
    if (!setjmp(R->s->jump)) {
        written = pdf_write_file(R->s, R->cfg.pdf_path, NULL);
    } else {
        fatal = true;
    }
    TexState *s = R->s;
    memcpy(s->jump, outer, sizeof outer);
    if (fatal) {
        print_pages_written(s);             /* ("no output PDF file produced", as at the end of a pass with a fatal error) */
        size_t added = s->logbuf.length - log_before;
        R->out.log = xrealloc(R->out.log, R->out.log_length + added + 1);
        if (added > 0) {
            memcpy(R->out.log + R->out.log_length, s->logbuf.data + log_before, added);
        }
        R->out.log_length += added;
        s->logbuf.length = log_before;
        s->exit_status = exit_before;
        s->failed = failed_before;
        s->history = history_before;
        return PDF_COMMIT_FATAL;
    }
    if (!written) {
        if (store_broken()) {
            return PDF_COMMIT_FAR_BROKEN;
        }
        fprintf(stderr, "NuTeX: cannot write %s\n", R->cfg.pdf_path);
        return PDF_COMMIT_FAILED;
    }
    pdf_last_stats(s, &R->st.pdf);
    return PDF_COMMIT_WRITTEN;
}

/* The build has ended with exit status `status`. When it ended well its outputs are committed: the PDF made from the state (the last
 * kept pass's), the files its passes staged, its transcript in LOG, and LOG.failed removed. Otherwise nothing it staged reaches the
 * disk and its transcript is LOG.failed (build_fail). The PDF is written first (into a new file put in place of the old one): when
 * the writer stops on a fatal error, or the file cannot be written, the build fails with nothing else written. Returns the status
 * (1 for the writer's fatal error, 2 for a file that could not be written). *again: the far store broke while the PDF was assembled
 * (5.87): nothing was written, the session was dropped, and the build is to be made again from the start. */
static int build_end(Rec *R, int status, bool *again) {
    *again = false;
    if (stage_broken() && status == 0) {
        status = 2;
    }
    bool good = !R->interrupted && !build_failed(R, status) && !stage_broken();
    if (!good) {
        return build_fail(R, status);
    }
    if (R->out.on && R->cfg.pdf_path != NULL && !R->out.pdf_written) {
        if (R->out.pdf_ship) {
            PdfCommit made = pdf_commit(R);
            switch (made) {
            case PDF_COMMIT_WRITTEN:
                break;
            case PDF_COMMIT_FATAL:
                if (status == 0) {
                    status = 1;
                }
                if (build_failed(R, status) || R->cfg.draft) {
                    /* (with --draft too: the job was stopped by a fatal error, and there is no PDF to show) */
                    return build_fail(R, status);
                }
                break;
            case PDF_COMMIT_FAILED:
                if (status == 0) {
                    status = 2;
                }
                return build_fail(R, status);
            case PDF_COMMIT_FAR_BROKEN:
                /* a far page read back afresh was refused (said): nothing is written, and the build is made again (5.87) */
                stage_discard();
                bib_build_end(R, false);
                idx_build_end(R, false);
                out_reset(R);
                *again = true;
                return status;
            }
        } else if (unlink(R->cfg.pdf_path) != 0 && errno != ENOENT) {
            /* a build committed without a page to write (its PDF output failed, pdf_output_failed) leaves no PDF, as a cold run
             * does; one that shipped no page has its blank page (ship_blank_page) */
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", R->cfg.pdf_path, strerror(errno));
            if (status == 0) {
                status = 2;
            }
            return build_fail(R, status);
        }
    }
    if (!stage_commit() && status == 0) {
        status = 2;                         /* (said) */
    }
    bib_build_end(R, true);
    idx_build_end(R, true);
    if (R->out.on) {
        free(R->transcript);
        R->transcript = NULL;
        if (R->log_path != NULL) {
            if (!file_write_or_say(R->log_path, R->out.log, R->out.log_length) && status == 0) {
                status = 2;
            }
            R->transcript = xstrdup(R->log_path);
        } else if (R->out.log_length > 0) {
            if (fwrite(R->out.log, 1, R->out.log_length, stdout) != R->out.log_length) {
                fprintf(stderr, "NuTeX: cannot write the transcript to stdout: %s\n", strerror(errno));
            }
        }
        free(R->disk_transcript);
        R->disk_transcript = NULL;
        if (R->transcript != NULL) {
            R->disk_transcript = xstrdup(R->transcript);
        }
        bool same_files = R->nwritten == R->out.nwritten;
        for (size_t i = 0; i < R->nwritten && same_files; ++i) {
            if (!path_listed(R->out.written, R->out.nwritten, R->written[i])) {
                same_files = false;
            }
        }
        path_list_free(R->written, R->nwritten);
        R->written = R->out.written;
        R->nwritten = R->out.nwritten;
        R->out.written = NULL;
        R->out.nwritten = 0;
        if (!same_files) {
            session_outputs_record(R);
        }
        R->disk_current = true;
    }
    if (R->log_path != NULL) {
        char *failed_path = join_suffix(R->log_path, ".failed");
        if (unlink(failed_path) != 0 && errno != ENOENT) {
            fprintf(stderr, "NuTeX: cannot remove %s: %s\n", failed_path, strerror(errno));
        }
        free(failed_path);
    }
    out_reset(R);
    return status;
}

/* ---- sessions ---- */

Rec *session_new(const CoreConfig *cfg) {
    rheap_init();                           /* (this thread makes the bodies: 5.86) */
    Rec *R = xcalloc(1, sizeof *R);
    R->cfg = *cfg;
    R->input = xstrdup(cfg->input);
    R->log_path = xstrdup(cfg->log_path);
    R->output_dir = xstrdup(cfg->output_dir);
    if (cfg->jobname) R->jobname = xstrdup(cfg->jobname);
    else {
        const char *base = strrchr(cfg->input, '/');
        base = base ? base + 1 : cfg->input;
        const char *dot = strrchr(base, '.');
        size_t n = dot ? (size_t)(dot - base) : strlen(base);
        R->jobname = xmalloc(n + 1);
        memcpy(R->jobname, base, n);
        R->jobname[n] = 0;
    }
    {
        const char *t = getenv("NUTEX_BUILD_TIMEOUT_MS"), *i = getenv("NUTEX_INTERRUPT_ON_INPUT");
        R->timeout_ms = t ? atol(t) : 0;
        R->interrupt_input = i && *i && strcmp(i, "0");
    }
    const char *p = getenv("NUTEX_PARANOID");
    R->paranoid = p && *p && strcmp(p, "0");
    R->check_refs = getenv("NUTEX_CHECK_REFS") != NULL;
    R->commit_failed = getenv("NUTEX_COMMIT_FAILED") != NULL;
    R->check_spans = getenv("NUTEX_CHECK_SPANS") != NULL;
    R->check_page_runs = getenv("NUTEX_CHECK_PAGE_RUNS") != NULL;
    R->span_units = SPAN_UNITS_DEFAULT;
    {
        const char *t = getenv("NUTEX_SPAN_UNITS");
        if (t != NULL && *t != 0) {
            char *end = NULL;
            long units = strtol(t, &end, 10);
            if (*end != 0 || units < 2 || units > SPAN_UNITS_MAX) {
                fprintf(stderr, "NuTeX: NUTEX_SPAN_UNITS must be a number from 2 to %d; %s is not used\n", SPAN_UNITS_MAX, t);
            } else {
                R->span_units = (uint32_t)units;
            }
        }
    }
    R->para_j = -1;
    freeze_config(R);
    (void)fname_id(R, R->input);               /* id 0: the root file (file_map) */
    R->same_block = (SrcBlock){0, 0, 0};
    fault_parse();
    return R;
}


__attribute__((noinline)) void state_attach(Rec *R) {
    TexState *s = state_new(R->cfg.etex, R->cfg.unicode);
    s->max_print_line = env_width("max_print_line", 79);
    s->error_line = env_width("error_line", 79);
    s->half_error_line = env_width("half_error_line", 50);
    s->check_refs = R->check_refs;
    s->draft = R->cfg.draft;
    s->shell_escape = R->cfg.shell_escape;
    s->kind_from_files = R->cfg.kind_from_files;
    if (R->cfg.tex_tree) {
        s->tree = R->cfg.tex_tree;          /* the state frees it with its other indexes */
        R->cfg.tex_tree = NULL;
    }
    double t_fmt = now_ms();
    if (R->cfg.fmt_data && !fmt_load(s, R->cfg.fmt_data, R->cfg.fmt_len, R->cfg.fmt_payload)) {
        fputs("NuTeX: the format snapshot is damaged or does not fit this build\n", stderr);
        exit(2);
    }
    if (R->cfg.fmt_data && getenv("NUTEX_FMT_STATS")) fprintf(stderr, "format load: %.2f ms\n", now_ms() - t_fmt);
    s->jobname = xstrdup(R->jobname);
    s->output_dir = xstrdup(R->output_dir);
    s->rec = R;
    R->s = s;
    rec_base_counts(R);
}

void units_free(Rec *R, Unit *u, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        bool last = true;
        if (u[i].share != NULL) {
            u[i].share->refs -= 1;          /* (pieces shared with the copies of a level-1 span, 5.54: the last unit frees them) */
            if (u[i].share->refs > 0) {
                last = false;
            } else {
                free(u[i].share);
            }
            u[i].share = NULL;
        }
        for (uint32_t p = 0; last && p < u[i].np; ++p) {
            Piece *pc = &u[i].pc[p];
            for (uint32_t k = 0; k < pc->nov; ++k) toktab_rec_release(R->s, val_tok(R->s, pc->body->writes[pc->ov[k].index].cell, pc->ov[k].value));
            body_release(R, pc->body);
            free(pc->sl);
            free(pc->ov);
        }
        if (last) {
            free(u[i].pc);
        }
        u[i].pc = NULL;
        span_release(R, u[i].span);
        u[i].span = NULL;
        free(u[i].span_sl);
        u[i].span_sl = NULL;
        span_adj_release(R->s, u[i].span_adj, u[i].nadj);
        free(u[i].span_adj);
        u[i].span_adj = NULL;
        u[i].nadj = 0;
        frame_release(u[i].frame);
        loop_release(R->s, u[i].loop);
        u[i].loop = NULL;
        conds_release(u[i].cond_in);
        conds_release(u[i].cond_out);
        boxset_release(u[i].boxes);
    }
}

/* The units of the timeline a kept build replaced, kept until session_free_replaced (5.64): freeing them takes 8 to 14 ms on a long
 * document (a hundred thousand free() calls and token lists given back, over memory nothing has touched since they were made), which
 * the reply need not wait for. */
static void units_replaced(Rec *R, Unit *u, size_t n) {
    /* Backpressure at commit, after live pages, never in the command reader. Keep at most this many retired units,
     * including all passes of a build. Excess units belong to this commit until released here. */
    enum { RETIRED_LIMIT = 49152 };
    size_t room = RETIRED_LIMIT - R->nreplaced;
    if (n > room) {
        units_free(R, u + room, n - room);
        n = room;
    }
    if (n == 0) {
        return;
    }
    if (R->nreplaced + n > R->replaced_cap) {
        R->replaced_cap = R->nreplaced + n + 64;
        R->replaced = xrealloc(R->replaced, R->replaced_cap * sizeof *R->replaced);
    }
    memcpy(R->replaced + R->nreplaced, u, n * sizeof *u);
    R->nreplaced += n;
}

/* Gives the free memory inside malloc's heaps back to the system (5.78). The replaced timeline is freed in a hundred thousand pieces
 * scattered through the heap, between bodies that stay: malloc keeps those pages, and after twenty warm builds of a 2,586-page
 * document they were 506 MB of a 1,948 MB resident set, for 1,322 MB live. malloc_trim returns every whole free page of every arena
 * (the writer's threads have their own), 2 to 12 ms on that heap, after the reply. It is made once TRIM_BODIES bodies have been
 * freed since the last one (Rec.trim_owed, counted by body_free): an edit inside a paragraph frees about ten, and a trim after it
 * would only make the next build fault the same pages in again (a millisecond at 324 pages); an edit that moves pages frees
 * thousands. Other C libraries (musl) return free pages themselves and have no malloc_trim. */
#define TRIM_BODIES 1024

bool rec_heap_give_back(Rec *R) {
    if (R->trim_owed < TRIM_BODIES) {
        return false;
    }
    R->trim_owed = 0;
#ifdef __GLIBC__
    malloc_trim(0);         /* (its result says only whether anything was returned) */
#endif
    if (!R->fz.give_owed) {
        R->fz.give_owed = true;             /* (the idle pass gives back the rest: freeze_give_back_slice, 5.86) */
        R->fz.give_region = 0;
        R->fz.give_array = 0;
        R->fz.give_at = 0;
    }
    return true;
}

bool session_release_slice(Rec *R) {
    size_t n = R->nreplaced;
    if (n > 32) {
        n = 32;
    }
    if (n == 0) {
        rec_heap_give_back(R);
        return false;
    }
    R->nreplaced -= n;
    units_free(R, R->replaced + R->nreplaced, n);
    /* Poll once more after the last release, before the optional heap trim. */
    return true;
}

void session_free_replaced(Rec *R) {
    if (R == NULL || R->nreplaced == 0) {
        return;
    }
    double t0 = now_ms();
    size_t n = R->nreplaced;
    units_free(R, R->replaced, R->nreplaced);
    R->nreplaced = 0;
    double t1 = now_ms();
    bool trimmed = rec_heap_give_back(R);
    if (getenv("NUTEX_DEBUG_PASSES") != NULL) {
        if (trimmed) {
            fprintf(stderr, "replaced units freed: %zu in %.2f ms, memory given back in %.2f ms\n", n, t1 - t0, now_ms() - t1);
        } else {
            fprintf(stderr, "replaced units freed: %zu in %.2f ms\n", n, t1 - t0);
        }
    }
}

void rec_free_replaced(TexState *s) {
    session_free_replaced(s->rec);
}

static void build_reset(Rec *R) {
    R->sib_valid = false;
    R->deep_valid = false;
    for (size_t i = 0; i < R->nfmaps; ++i) {
        free(R->fmaps[i].blocks);
    }
    R->nfmaps = 0;
    frame_release(R->live);
    R->live = NULL;
    loop_live_set(R, NULL);
    if (R->s != NULL) {
        loop_release(R->s, R->cur.loop);
    }
    R->cur.loop = NULL;
    R->loop_hit_valid = false;
    conds_release(R->live_conds);
    R->live_conds = NULL;
    R->live_serial = 0;
    R->live_ok = false;
    R->nn = 0;
    R->nfexp = 0;
    shadow_truncate(R, 0);
    R->eqp = 0;
    free(R->d.e);
    free(R->d.bucket);
    memset(&R->d, 0, sizeof R->d);
    R->finished = false;
    R->para_j = -1;
    span_paranoid_drop(R);
    R->cur.open = false;
    spans_abandon(R);
}

/* The state of the world between commands: what a fatal error or a rewind leaves behind. */
static void reset_transient(TexState *s) {
    s->box_watch = 0;
    s->ahead_back = false;
    s->ahead_back_tok = 0;
    s->link_unnumbered = NULL;
    s->annot_unnumbered = NULL;
    s->box_cond_low = 0;
    s->unit_cond_base = 0;
    s->unit_cond_low = 0;
    s->unit_cond_read = false;
    while (s->input_length) mouth_pop_file(s);
    s->cond_length = 0;
    s->if_limit = s->cur_if = 0;
    s->if_line = 0;
    s->skip_line = 0;
    s->scanner_status = SCAN_NORMAL;
    s->warning_index = NAME_NONE;
    s->runaway_buffer = NULL;
    s->capture = NULL;
    s->pseudo = false;
    s->live_page_piece = false;
    s->live_page_context = false;
    s->page_defer = false;              /* (a jump out of a run of page pieces, 5.66) */
    s->mc_nested = false;               /* (a fatal error in an output routine that a page piece ran alone jumps out of its main_control) */
    s->c_style_fatal = false;           /* (the kind of the last build's fatal error says nothing about this build's) */
    s->write_target = NULL;
    s->log_only = s->term_only = false;
    s->name_in_progress = s->is_in_csname = false;
    s->name_fetch = false;              /* (a jump out of get_r_token's fetch) */
    s->append_fetch = false;            /* (a jump out of scan_toks's fetch) */
    memset(&s->cmp, 0, sizeof s->cmp);  /* (a jump out of the operands of a comparison) */
    s->proj.state = PROJ_IDLE;          /* (a jump out of a call's matching; the log's buffer is kept) */
    s->proj.logging = false;
    s->proj.nlog = 0;
    s->proj.watch = false;
    s->param_ptr = 0;
    s->expand_depth = 0;
    s->force_eof = false;
    s->have_after_token = false;
    s->after_token = 0;
    s->deletions_allowed = true;
    nest_reset(s);
    s->para_ignoring = false;
    s->loop_pars = 0;
    s->loop_par_tokens = false;
    s->ended = false;
    s->exit_status = 0;
    s->arith_error = false;             /* (error_count and failed are tracked: a rewind sets them, 5.21) */
    s->tally = 0;
    s->cur_cmd = 0; s->cur_chr = 0; s->cur_cs = NAME_NONE; s->cur_tok = 0;
    s->long_state = 0;
}

/* The FILE cells fpaths_refresh found changed (`cells`), and k, the first old unit to go back to. */
typedef struct { Rec *R; size_t k; bool any; Cell *cells; size_t ncells, cap; } FileChange;

/* Where in the root file a unit began: its first byte, or for a unit that began in an included file, the start of the line after the
 * one of the root file that is being read (5.31). It does not decrease from one unit to the next. */
static size_t unit_root_place(const Unit *u) {
    if (u->frame == NULL) {
        return u->src_start;
    }
    return u->frame->places[0].pos;
}

/* Unit u's read-ahead (Unit.ahead_end) is a place in the root file: it began there, or it is a closer that ended there (5.74). */
static bool ahead_in_root(const Unit *u) {
    if (u->closer) {
        return u->end_depth == 1;
    }
    return u->frame == NULL;
}

static bool body_reads_cell(const Body *b, uint64_t key) {
    size_t lo = 0, hi = b->nreads;
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (b->reads[mid] < key) lo = mid + 1; else hi = mid; }
    return lo < b->nreads && (b->reads[lo] >> 1) == (key >> 1);
}

/* Whether body b reads a FILE cell: by value (keys of REGION_FILE) or a content cell for its length (READ_FSIZE keys, which are of FILE
 * cells alone). The keys are sorted, the flagged ones last. Kept in the body with the reads it was worked out from (Body.fscan_reads):
 * the bodies of a timeline are looked at by every build after a file changed, and most read no file. */
static bool body_reads_files(Body *b) {
    if (b->reads != NULL && b->fscan_reads == b->reads && b->fscan_n == b->nreads) {
        return b->fscan_any;
    }
    bool any = false;
    if (b->nreads > 0 && b->reads[b->nreads - 1] >= READ_FSIZE && !FAULT(FAULT_FSIZESCAN)) {
        any = true;
    }
    if (!any) {
        uint64_t key_lo = (uint64_t)CELL(REGION_FILE, 0) << 1;
        uint64_t key_hi = (uint64_t)CELL(REGION_FILE + 1, 0) << 1;
        size_t lo = 0;
        size_t hi = b->nreads;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (b->reads[mid] < key_lo) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        if (lo < b->nreads && b->reads[lo] < key_hi) {
            any = true;
        }
    }
    b->fscan_reads = b->reads;
    b->fscan_n = b->nreads;
    b->fscan_any = any;
    return any;
}

/* The first of the `n` sorted keys that is not below `key` (n when none). */
static size_t keys_lower_bound(const uint64_t *keys, size_t n, uint64_t key) {
    size_t lo = 0;
    size_t hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (keys[mid] < key) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

/* Marks in `reads` (a byte for each path of s->fpaths, `count` of them) the paths whose FILE cells body b reads: by value, or a content
 * cell for its length alone (READ_FSIZE). */
static void body_mark_file_reads(Body *b, uint8_t *reads, size_t count) {
    if (!body_reads_files(b)) {
        return;
    }
    uint64_t key_lo = (uint64_t)CELL(REGION_FILE, 0) << 1;
    uint64_t key_hi = (uint64_t)CELL(REGION_FILE + 1, 0) << 1;
    for (int sized = 0; sized < 2; ++sized) {
        uint64_t flag = 0;
        if (sized == 1) {
            flag = READ_FSIZE;
        }
        size_t i = keys_lower_bound(b->reads, b->nreads, flag | key_lo);
        while (i < b->nreads && b->reads[i] < (flag | key_hi)) {
            Cell cell = (Cell)((b->reads[i] & ~READ_FLAGS) >> 1);
            size_t id = CELL_INDEX(cell) / 2;
            if (id < count) {
                reads[id] = 1;
            }
            i += 1;
        }
    }
}

typedef struct { uint8_t *reads; size_t count; } FileReads;

static void span_mark_file_read(void *context, Cell cell) {
    FileReads *fr = context;
    size_t id = CELL_INDEX(cell) / 2;
    if (id < fr->count) {
        fr->reads[id] = 1;
    }
}

static void unit_mark_file_reads(const Unit *u, FileReads *fr) {
    if (u->span != NULL && u->span->reads_files) {
        if (!span_reads_region(u->span, REGION_FILE, span_mark_file_read, fr)) {
            /* (a span that reads files holds a FILE cell: none here marks nothing) */
        }
    }
    for (uint32_t p = 0; p < u->np; ++p) {
        body_mark_file_reads(u->pc[p].body, fr->reads, fr->count);
    }
}

/* The paths of s->fpaths whose FILE cells the pass that has just ended read, a byte for each (1: read): the reads of the first `kept`
 * units of the kept timeline, which the pass kept, and of the units it made (Rec.ntail), run or replayed. A unit's reads are those its
 * body recorded, whether it ran or was replayed, and nothing writes a FILE cell, so a warm pass finds the reads a cold one makes. */
static uint8_t *pass_file_reads(Rec *R, size_t kept) {
    FileReads fr;
    fr.count = R->s->fpath_count;
    fr.reads = xcalloc(fr.count + 1, 1);
    if (kept > R->nunits) {
        kept = R->nunits;
    }
    for (size_t i = 0; i < kept; ++i) {
        unit_mark_file_reads(&R->units[i], &fr);
    }
    for (size_t i = 0; i < R->nn; ++i) {
        unit_mark_file_reads(&R->ntail[i], &fr);
    }
    return fr.reads;
}

/* Whether body b reads FILE cell `cell`: its value, or (a content cell) the file's length alone (READ_FSIZE, 5.60). */
static bool body_reads_file_cell(const Body *b, Cell cell) {
    uint64_t key = (uint64_t)cell << 1;
    if (body_reads_cell(b, key)) {
        return true;
    }
    if (b->nreads > 0 && b->reads[b->nreads - 1] >= READ_FSIZE && body_reads_cell(b, READ_FSIZE | key)) {
        return true;
    }
    return false;
}

/* fpaths_refresh found that FILE cell `cell` changed: it goes into D with the value the kept timeline had; the old units that read it are
 * looked for once every changed cell is known (file_readers). */
static void file_changed(void *context, Cell cell, Value old_value) {
    FileChange *fc = context;
    d_put(fc->R, cell, old_value, 0);
    if (CELL_INDEX(cell) % 2 == 0 && fc->R->s->fpath_kinds[CELL_INDEX(cell) / 2] == FPATH_FILE) {
        /* the content of a file: units that began in it are tried where their text is now (file_map, 5.31) */
        Rec *R = fc->R;
        R->fmaps = xgrow(R->fmaps, &R->fmaps_cap, R->nfmaps + 1, sizeof *R->fmaps, 8);
        FileMap *m = &R->fmaps[R->nfmaps];
        memset(m, 0, sizeof *m);
        m->name = fname_id(R, R->s->fpaths[CELL_INDEX(cell) / 2]);
        m->old_blob = (uint32_t)old_value;
        m->new_blob = (uint32_t)cell_peek(R->s, cell);
        R->nfmaps += 1;
    }
    fc->cells = xgrow(fc->cells, &fc->cap, fc->ncells + 1, sizeof *fc->cells, 8);
    fc->cells[fc->ncells] = cell;
    fc->ncells += 1;
    fc->any = true;
    ++fc->R->st.files_changed;
}

/* The first old unit from `from` on that reads one of the `n` FILE cells, `from` when none does: after span_descend put a level-2
 * span's units from `from` on, the first of them that reads a file that changed. */
static size_t first_file_reader(const Rec *R, size_t from, const Cell *cells, size_t n) {
    for (size_t i = from; i < R->nunits; ++i) {
        const Unit *u = &R->units[i];
        if (u->span != NULL && u->span->reads_files) {
            for (size_t c = 0; c < n; ++c) {
                if (span_reads_cell(u->span, cells[c])) {
                    return i;
                }
            }
        }
        for (uint32_t p = 0; p < u->np; ++p) {
            Body *b = u->pc[p].body;
            if (!body_reads_files(b)) {
                continue;
            }
            for (size_t c = 0; c < n; ++c) {
                if (body_reads_file_cell(b, cells[c])) {
                    return i;
                }
            }
        }
    }
    return from;
}

/* Whether a unit of the kept timeline reads the disk file at s->fpaths[id]: its content, or whether it is there and its length (its
 * FILE content cell). nuindex in a build runs for an index whose output the document reads (idxbuild.c). */
bool rec_timeline_reads_fpath(Rec *R, size_t id) {
    Cell cell = CELL(REGION_FILE, 2 * id);
    for (size_t i = 0; i < R->nunits; ++i) {
        const Unit *u = &R->units[i];
        if (u->span != NULL && u->span->reads_files && span_reads_cell(u->span, cell)) {
            return true;
        }
        for (uint32_t p = 0; p < u->np; ++p) {
            Body *b = u->pc[p].body;
            if (body_reads_files(b) && body_reads_file_cell(b, cell)) {
                return true;
            }
        }
    }
    return false;
}

/* The old units that read the FILE cells that changed (5.65): from the end, the last one that reads each (nothing writes a FILE cell, so
 * it stays in D until the old units that read it are behind us: Rec.fexp, 0 when none does); from the start, the first that reads any,
 * which moves k back to it. One sweep each for all the cells, a body that reads no file passed over by its flag. */
static void file_readers(FileChange *fc) {
    Rec *R = fc->R;
    if (fc->ncells == 0) {
        return;
    }
    size_t *until = xcalloc(fc->ncells, sizeof *until);
    bool *found = xcalloc(fc->ncells, sizeof *found);
    size_t left = fc->ncells;
    for (size_t c = 0; c < fc->ncells; ++c) {
        Cell cell = fc->cells[c];
        /* An odd cell is a timestamp, never a file length or a frame's source. If not pushed in this process, it
         * has no readers (until stays zero). Don't use this test on a timeline restored from another process. */
        if (CELL_INDEX(cell) % 2 != 0 && !R->session_loaded && !cset_has(&R->locate_reads_seen, cell)) {
            found[c] = true;
            left -= 1;
        }
    }
    bool search_first = left != 0;
    for (size_t i = R->nunits; i-- > 0 && left > 0;) {
        const Unit *u = &R->units[i];
        if (u->span != NULL && u->span->reads_files) {
            for (size_t c = 0; c < fc->ncells; ++c) {
                if (!found[c] && span_reads_cell(u->span, fc->cells[c])) {
                    until[c] = i;
                    found[c] = true;
                    left -= 1;
                }
            }
        }
        for (uint32_t p = 0; p < u->np; ++p) {
            Body *b = u->pc[p].body;
            if (!body_reads_files(b)) {
                continue;
            }
            for (size_t c = 0; c < fc->ncells; ++c) {
                if (found[c]) {
                    continue;
                }
                if (body_reads_file_cell(b, fc->cells[c])) {
                    until[c] = i;
                    found[c] = true;
                    left -= 1;
                }
            }
        }
    }
    size_t limit = fc->k;
    if (limit > R->nunits) {
        limit = R->nunits;
    }
    size_t first = fc->k;
    for (size_t i = 0; search_first && i < limit; ++i) {
        const Unit *u = &R->units[i];
        bool reads = false;
        if (u->span != NULL && u->span->reads_files) {
            for (size_t c = 0; c < fc->ncells && !reads; ++c) {
                reads = span_reads_cell(u->span, fc->cells[c]);
            }
        }
        for (uint32_t p = 0; p < u->np && !reads; ++p) {
            Body *b = u->pc[p].body;
            if (!body_reads_files(b)) {
                continue;
            }
            for (size_t c = 0; c < fc->ncells && !reads; ++c) {
                reads = body_reads_file_cell(b, fc->cells[c]);
            }
        }
        if (reads) {
            first = i;
            break;
        }
    }
    if (R->paranoid) {
        /* every unit and every cell looked at without the bodies' flags, as each changed cell was looked for before 5.65 */
        for (size_t c = 0; c < fc->ncells; ++c) {
            size_t last = 0;
            for (size_t i = R->nunits; i-- > 0;) {
                bool reads = false;
                if (R->units[i].span != NULL) {
                    reads = span_reads_cell(R->units[i].span, fc->cells[c]);
                }
                for (uint32_t p = 0; p < R->units[i].np && !reads; ++p) {
                    reads = body_reads_file_cell(R->units[i].pc[p].body, fc->cells[c]);
                }
                if (reads) {
                    last = i;
                    break;
                }
            }
            if (last != until[c]) {
                paranoid_fail(R, last, "the last old unit that reads a file that changed is not the one the search found");
            }
            for (size_t i = 0; i < limit && i < first; ++i) {
                if (R->units[i].span != NULL && span_reads_cell(R->units[i].span, fc->cells[c])) {
                    paranoid_fail(R, i, "a level-2 span before the first unit the search found reads a file that changed");
                }
                for (uint32_t p = 0; p < R->units[i].np; ++p) {
                    if (body_reads_file_cell(R->units[i].pc[p].body, fc->cells[c])) {
                        paranoid_fail(R, i, "an old unit before the first one the search found reads a file that changed");
                    }
                }
            }
        }
    }
    fc->k = first;
    R->fexp = xrealloc(R->fexp, (R->nfexp + fc->ncells) * sizeof *R->fexp);
    for (size_t c = 0; c < fc->ncells; ++c) {
        R->fexp[R->nfexp].cell = fc->cells[c];
        R->fexp[R->nfexp].until = until[c];
        R->nfexp += 1;
    }
    free(until);
    free(found);
}

static void fcommit_save(Rec *R) {
    TexState *s = R->s;
    size_t n = 2 * s->fpath_count;
    R->fcommit = xrealloc(R->fcommit, (n + 1) * sizeof *R->fcommit);
    for (size_t i = 0; i < n; ++i) R->fcommit[i] = cell_peek(s, CELL(REGION_FILE, i));
    R->nfcommit = n;
}

static void fcommit_restore(Rec *R) {
    for (size_t i = 0; i < R->nfcommit; ++i) cell_init_raw(R->s, CELL(REGION_FILE, i), R->fcommit[i]);
}

/* ---- line marks across an edit (5.27) ---- */

/* The line ends in text[from, to) as split_line finds them: a LF, a CR, or a CR and LF together (counted at the LF). */
static long line_ends(const uint8_t *text, size_t length, size_t from, size_t to) {
    long count = 0;
    size_t at = from;
    while (at < to) {
        const uint8_t *lf = memchr(text + at, '\n', to - at);
        if (!lf) {
            break;
        }
        count += 1;
        at = (size_t)(lf - text) + 1;
    }
    at = from;
    while (at < to) {
        const uint8_t *cr = memchr(text + at, '\r', to - at);
        if (!cr) {
            break;
        }
        size_t i = (size_t)(cr - text);
        bool lf_follows = i + 1 < length && text[i + 1] == '\n';
        if (!lf_follows) {
            count += 1;
        }
        at = i + 1;
    }
    return count;
}

/* Whether a line of the file begins at `at` (split_line). */
static bool line_starts_at(const uint8_t *text, size_t length, size_t at) {
    if (at >= length) {
        return false;
    }
    if (at == 0) {
        return true;
    }
    if (text[at - 1] == '\n') {
        return true;
    }
    if (text[at - 1] == '\r' && text[at] != '\n') {
        return true;
    }
    return false;
}

/* How the lines of one block move: the old lines first..last (numbers as \inputlineno gives them) begin inside the block and are lines
 * of the new source too, `delta` further on. */
typedef struct { long first, last, delta; } LineMove;

/* The new number of old line `line` (0: the line is gone). The lines up to `kept`, which begin before the first changed byte, keep
 * their numbers; a line that begins in a block moves with it. */
static long line_moved(long line, long kept, const LineMove *moves, size_t nmoves) {
    if (line <= kept) {
        return line;
    }
    for (size_t i = 0; i < nmoves; ++i) {
        if (line >= moves[i].first && line <= moves[i].last) {
            return line + moves[i].delta;
        }
    }
    return 0;
}

/* How the lines of one file move between the kept build's text and this build's: the lines up to `kept` keep their numbers, a line
 * that begins in a block moves with it (moves), every other line is gone; all of them are gone when the file is gone (or was absent). */
typedef struct { bool present, gone; long kept; LineMove *moves; size_t nmoves; } FileLines;

/* The moves of the lines of the blocks of a file (in file order, the last one running to the end of the file), counted from `from`
 * (a line start in both texts, with `from_ends` line ends before it in either) through the middle of both texts. */
static void file_lines_blocks(FileLines *fl, const uint8_t *old, size_t oldlen, const uint8_t *newt, size_t newlen, const SrcBlock *blocks,
                              size_t nblocks, size_t from, long from_ends) {
    fl->moves = xmalloc((nblocks + 1) * sizeof *fl->moves);
    fl->nmoves = 0;
    long old_ends = from_ends;
    long new_ends = from_ends;
    size_t old_at = from;
    size_t new_at = from;
    for (size_t i = 0; i < nblocks; ++i) {
        const SrcBlock *b = &blocks[i];
        if (b->old_start < old_at || b->new_start < new_at) {
            continue;               /* (a suffix that overlaps the prefix: an edit that only removed or only added bytes) */
        }
        old_ends += line_ends(old, oldlen, old_at, b->old_start);
        new_ends += line_ends(newt, newlen, new_at, b->new_start);
        old_at = b->old_start;
        new_at = b->new_start;
        bool suffix = i + 1 == nblocks;
        long first = old_ends + 2;
        if (line_starts_at(old, oldlen, b->old_start) && line_starts_at(newt, newlen, b->new_start)) {
            first = old_ends + 1;
        }
        long last = LONG_MAX;
        if (!suffix) {
            if (b->length == 0) {
                continue;
            }
            last = old_ends + line_ends(old, oldlen, b->old_start, b->old_start + b->length - 1) + 1;
        }
        if (first > last) {
            continue;
        }
        fl->moves[fl->nmoves].first = first;
        fl->moves[fl->nmoves].last = last;
        fl->moves[fl->nmoves].delta = new_ends - old_ends;
        fl->nmoves += 1;
    }
}

/* The start of a warm build, after find_blocks and the refresh of the files on disk: every line a mark names takes the number its
 * line has in the new text of its file (the root file, or an included file that changed: its FileMap), or 0 when the edit removed it.
 * A LINE cell that changed and that an old unit from k on reads goes into D with its old value until those units are behind us, as a
 * changed FILE cell does: the units that turned the mark into digits run again, the units that only made it or passed it on are
 * replayed. */
/* A LINE cell a level-2 span reads (lines_move): it is one that moved, read by old unit `j`. */
typedef struct { const uint32_t *slot; bool *read; size_t *until; size_t j; uint32_t nids; } LineReaders;

static void line_reader_found(void *context, Cell cell) {
    LineReaders *lr = context;
    uint32_t id = CELL_INDEX(cell);
    if (id > lr->nids || lr->slot[id] == 0) {
        return;
    }
    size_t i = lr->slot[id] - 1;
    lr->read[i] = true;
    lr->until[i] = lr->j;
}

static void lines_move(Rec *R, const uint8_t *newsrc, size_t newlen, size_t prefix, bool same_source) {
    TexState *s = R->s;
    if (R->nline_ids == 0) {
        return;
    }
    FileLines *files = xcalloc(R->nfnames + 1, sizeof *files);
    if (!same_source) {
        const uint8_t *old = R->source;
        size_t oldlen = R->source_len;
        size_t from = prefix;
        while (from > 0 && newsrc[from - 1] != '\n') {
            from -= 1;
        }
        /* (the bytes before `prefix` are the same in both sources, and a line end before `from` is a LF) */
        long from_ends = line_ends(old, oldlen, 0, from);
        /* the lines that begin before the first changed byte: the one that holds the byte before it, and those above */
        long kept = 0;
        if (prefix > 0 && from < prefix) {
            kept = from_ends + line_ends(old, oldlen, from, prefix - 1) + 1;
        } else if (prefix > 0) {
            kept = from_ends;               /* (`from` is `prefix`: the byte before it is the LF that ends line from_ends) */
        }
        files[0].present = true;
        files[0].kept = kept;
        file_lines_blocks(&files[0], old, oldlen, newsrc, newlen, R->blocks, R->nblocks, from, from_ends);
    }
    /* an included file that changed: its map (5.31) begins with the lines before its first changed byte, so nothing is kept apart */
    for (size_t i = 0; i < R->nfmaps; ++i) {
        uint32_t name = R->fmaps[i].name;
        if (name == 0 || name >= R->nfnames || files[name].present) {
            continue;
        }
        files[name].present = true;
        if (R->fmaps[i].old_blob == 0 || R->fmaps[i].new_blob == 0) {
            files[name].gone = true;
            continue;
        }
        BlockMap map = file_map(R, name);
        const Blob *a = blob_get(s, R->fmaps[i].old_blob);
        const Blob *b = blob_get(s, R->fmaps[i].new_blob);
        file_lines_blocks(&files[name], a->data, a->length, b->data, b->length, map.b, map.n, 0, 0);
    }
    /* the new numbers (0: the line is gone). Each line keeps one id: the lines kept and the lines of the blocks are distinct in the new
     * text; should two ids still meet on a line, the one the index holds keeps it and the other is gone. The index changes only for the
     * ids that moved: one by one when they are few (an edit that adds no line moves none), made again when they are many. */
    size_t nids = (size_t)R->nline_ids + 1;
    Value *new_value = xcalloc(nids, sizeof *new_value);
    uint32_t *changed = xmalloc(nids * sizeof *changed);
    bool *is_changed = xcalloc(nids, sizeof *is_changed);
    size_t nchanged = 0;
    long marks = 0;
    for (uint32_t id = 1; id <= R->nline_ids; ++id) {
        Value stored = cell_peek(s, CELL(REGION_LINE, id));
        if (stored <= 0) {
            continue;
        }
        marks += 1;
        uint32_t file = R->line_file[id];
        long now = (long)stored - 1;
        if (file < R->nfnames && files[file].present) {
            const FileLines *fl = &files[file];
            if (fl->gone) {
                now = 0;
            } else {
                now = line_moved((long)stored - 1, fl->kept, fl->moves, fl->nmoves);
            }
        }
        if (now > 0) {
            new_value[id] = (Value)now + 1;
        }
        if (new_value[id] != stored) {
            changed[nchanged] = id;
            is_changed[id] = true;
            nchanged += 1;
        }
    }
    for (size_t i = 0; i <= R->nfnames; ++i) {
        free(files[i].moves);
    }
    free(files);
    if (nchanged > 0 && nchanged * 4 < (size_t)marks) {
        for (size_t i = 0; i < nchanged; ++i) {
            uint32_t id = changed[i];
            Value stored = cell_peek(s, CELL(REGION_LINE, id));
            line_index_remove(&R->lines, line_key(R->line_file[id], (long)stored - 1), id);
        }
        for (size_t i = 0; i < nchanged; ++i) {
            uint32_t id = changed[i];
            if (new_value[id] <= 0) {
                continue;
            }
            if (!line_index_put(&R->lines, line_key(R->line_file[id], (long)new_value[id] - 1), id)) {
                new_value[id] = 0;
            }
        }
    } else if (nchanged > 0) {
        line_index_clear(&R->lines);
        for (uint32_t id = 1; id <= R->nline_ids; ++id) {
            if (new_value[id] <= 0) {
                continue;
            }
            if (!line_index_put(&R->lines, line_key(R->line_file[id], (long)new_value[id] - 1), id)) {
                new_value[id] = 0;
                if (!is_changed[id]) {
                    changed[nchanged] = id;         /* (an id that kept its line and lost it to one that moved there: gone) */
                    is_changed[id] = true;
                    nchanged += 1;
                }
            }
        }
    }
    /* the cells that change; the old units from k on that read one */
    uint32_t *moved = xmalloc(nids * sizeof *moved);
    Value *old_value = xmalloc(nids * sizeof *old_value);
    size_t nmoved = 0;
    size_t candidates = 0;
    for (size_t i = 0; i < nchanged; ++i) {
        uint32_t id = changed[i];
        Cell cell = CELL(REGION_LINE, id);
        Value stored = cell_peek(s, cell);
        if (stored == new_value[id]) {
            continue;
        }
        cell_init_raw(s, cell, new_value[id]);
        nmoved += 1;
        if (R->session_loaded || cset_has(&R->locate_reads_seen, cell)) {
            moved[candidates] = id;
            old_value[candidates] = stored;
            candidates += 1;
        }
    }
    free(changed);
    free(is_changed);
    free(new_value);
    R->st.line_marks_moved = (long)nmoved;
    nmoved = candidates;
    if (nmoved == 0 || FAULT(FAULT_LINEMARK)) {
        free(moved);
        free(old_value);
        return;
    }
    /* until[i]: the last old unit that reads moved[i] (0 with none, as no unit before k is ever tested again) */
    size_t *until = xcalloc(nmoved + 1, sizeof *until);
    bool *read = xcalloc(nmoved + 1, sizeof *read);
    uint32_t *slot = xcalloc((size_t)R->nline_ids + 1, sizeof *slot);      /* id â its index in moved, plus one */
    for (size_t i = 0; i < nmoved; ++i) {
        slot[moved[i]] = (uint32_t)i + 1;
    }
    uint64_t key_lo = (uint64_t)CELL(REGION_LINE, 0) << 1;
    uint64_t key_hi = (uint64_t)CELL(REGION_LINE, 0xFFFFFFu) << 1;
    for (size_t j = R->k; j < R->nunits; ++j) {
        const Unit *u = &R->units[j];
        if (u->span != NULL && u->span->reads_files) {
            LineReaders lr = {slot, read, until, j, R->nline_ids};
            span_reads_region(u->span, REGION_LINE, line_reader_found, &lr);
        }
        for (uint32_t p = 0; p < u->np; ++p) {
            const Body *b = u->pc[p].body;
            size_t lo = 0;
            size_t hi = b->nreads;
            while (lo < hi) {
                size_t mid = (lo + hi) / 2;
                if (b->reads[mid] < key_lo) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            for (size_t r = lo; r < b->nreads && b->reads[r] <= key_hi + 1; ++r) {
                uint32_t id = CELL_INDEX((Cell)(b->reads[r] >> 1));
                if (id > R->nline_ids || slot[id] == 0) {
                    continue;
                }
                size_t i = slot[id] - 1;
                read[i] = true;
                until[i] = j;
            }
        }
    }
    for (size_t i = 0; i < nmoved; ++i) {
        if (!read[i]) {
            continue;
        }
        Cell cell = CELL(REGION_LINE, moved[i]);
        d_put(R, cell, old_value[i], 0);
        R->fexp = xrealloc(R->fexp, (R->nfexp + 1) * sizeof *R->fexp);
        R->fexp[R->nfexp].cell = cell;
        R->fexp[R->nfexp].until = until[i];
        R->nfexp += 1;
    }
    free(slot);
    free(read);
    free(until);
    free(moved);
    free(old_value);
}

/* The LINE cells of the build that is kept, for an abandoned build to go back to; the ids whose line is gone are handed out again. */
static void lines_commit(Rec *R) {
    TexState *s = R->s;
    R->line_commit = xrealloc(R->line_commit, ((size_t)R->nline_ids + 1) * sizeof *R->line_commit);
    for (uint32_t id = 0; id <= R->nline_ids; ++id) {
        R->line_commit[id] = cell_peek(s, CELL(REGION_LINE, id));
    }
    R->nline_commit = (size_t)R->nline_ids + 1;
    line_free_rebuild(R);
}

/* An abandoned warm build: the LINE cells go back to the kept build's, and the ids handed out since are free again. */
static void lines_restore(Rec *R) {
    TexState *s = R->s;
    uint32_t kept_ids = 0;
    if (R->nline_commit > 0) {
        kept_ids = (uint32_t)(R->nline_commit - 1);
    }
    for (uint32_t id = 1; id <= R->nline_ids; ++id) {
        Value value = 0;
        if (id <= kept_ids) {
            value = R->line_commit[id];
        }
        cell_init_raw(s, CELL(REGION_LINE, id), value);
    }
    R->nline_ids = kept_ids;
    line_index_rebuild(R);
    line_free_rebuild(R);
}

/* No timeline (a cold build begins): no line has a mark. */
static void lines_reset(Rec *R) {
    line_index_clear(&R->lines);
    R->nline_ids = 0;
    R->nline_free = 0;
    R->nline_commit = 0;
}

/* The session lets go of its timeline (the units kept and replaced, their spans) and its state (with its shipped
 * pages and the writer's cache): what a cold build makes again and a repack loads again (5.87). */
void rec_let_go(Rec *R) {
    if (R->s != NULL) {
        session_free_replaced(R);
        spans_free(R);
        units_free(R, R->units, R->nunits);
        R->nunits = 0;
        units_free(R, R->ntail, R->nn);
        R->nn = 0;
        shadow_truncate(R, 0);
        R->s->rec = NULL;
        state_free(R->s);
        R->s = NULL;
        lines_reset(R);
    }
    R->positioned = false;
    R->fz.planned = false;
    R->timeline_serial += 1;
}

/* The far store is broken (5.87): a record could not be read back or was not what referred to it. Nothing that refers to the store
 * can be trusted, so the session lets go of everything, the store starts afresh, and the next build is cold. */
static void store_drop_session(Rec *R) {
    fprintf(stderr, "NuTeX: the session is dropped (the far store is broken); building from the start\n");
    rec_let_go(R);
    R->disk_current = false;
    R->session_dirty = true;
    store_reset();
}

/* Where the transcript of the last build went: LOG, or LOG.failed for a build that failed (NULL: on stdout, or nowhere, as for an
 * interrupted build). */
const char *session_transcript_path(const Rec *R) { return R->transcript; }

/* NUTEX_DEBUG_PASSES: one line per pass of a settled build, on stderr. */
static void debug_pass(const Rec *R, int pass, bool committed) {
    const Stats *t = &R->st;
    fprintf(stderr, "pass %d: unchanged=%d first_unit=%ld files_changed=%ld committed=%d executed=%ld replayed=%ld fastfinished=%ld "
            "conflicts=%ld page_live=%ld page_fired=%ld page_runs=%ld d_final=%ld pages_serialised=%ld loop_checkpoints=%ld boxes recorded=%ld tried=%ld applied=%ld ms total=%.2f "
            "locate=%.2f rewind=%.2f run=%.2f execute=%.2f reuse=%.2f page_live=%.2f output=%.2f commit=%.2f serialise=%.2f\n",
            pass, t->unchanged, t->first_unit, t->files_changed, committed, t->units_executed, t->units_replayed, t->units_fastfinished,
            t->units_g_conflicts, t->units_g_live, t->units_g_fired, t->page_runs, t->d_final, t->pdf.pages_serialised, t->loop_checkpoints, t->boxes_recorded, t->boxes_tried,
            t->boxes_applied, t->t_total, t->t_locate, t->t_rewind, t->t_run, t->t_execute, t->t_reuse, t->t_g_live, t->t_g_output,
            t->t_commit, t->pdf.ms_serialise);
}

/* The kept units from R->at_k up to `to` applied to the state, which an abandoned build left where unit at_k begins (Rec.positioned):
 * their bodies as a replay leaves them (an append gives the value it gave before), their transcript laid out after the one there. */
static void state_forward(Rec *R, size_t to) {
    for (size_t i = R->at_k; i < to; ++i) {
        if (R->units[i].span != NULL) {
            span_unit_apply(R, &R->units[i]);
        }
        for (uint32_t p = 0; p < R->units[i].np; ++p) {
            body_apply(R, R->units[i].pc[p].body, R->units[i].line, NULL);
        }
    }
    R->at_k = to;
}

void rec_state_to_end(Rec *R) {
    if (!R->positioned) {
        return;
    }
    state_forward(R, R->nunits);
    R->s->history = R->committed_history;
    R->positioned = false;
}

enum { PASSES_MAX = 5 };

/* BibTeX after a kept pass (bibbuild.c, 5.72): it may write a new .bbl (outputs_changed: another pass), and its failure is the
 * build's. */
static int bibtex_step(Rec *R, int status, bool committed) {
    R->bib_failed = false;
    if (!committed || R->interrupted) {
        return status;
    }
    int bib_status = bib_after_pass(R);
    int idx_status = idx_after_pass(R);
    if (bib_status == 0) {
        bib_status = idx_status;
    }
    if (bib_status != 0) {
        R->bib_failed = true;
    }
    if (bib_status != 0 && status == 0) {
        return bib_status;
    }
    return status;
}

static int build_pass(Rec *R, bool *committed_out);

/* A document build, repeated while a pass writes a file that differs from what the build saw before it (the .aux, .toc ... that the
 * next pass reads back), at most PASSES_MAX passes (docs/tex-core-roadmap.md 5.7, 5.16, 5.21). Each pass after the first is a warm
 * build: the file that changed is in D, and only the units that read it run again. A pass with an error goes on like any other, as a
 * sequence of TeX runs would; an interrupted one ends the build. After every kept pass BibTeX runs when the .aux asks for it
 * (bibtex_step), and a .bbl it changes is such a file. What the passes write is staged (stage.h): the passes after the first see it,
 * and the disk gets it when the build ends (build_end). */
static int settle(Rec *R, bool *committed_out) {
    int passes = 1;
    bool committed = false;
    bool debug = getenv("NUTEX_DEBUG_PASSES") != NULL;
    bool cold_start = R->s == NULL;
    R->lazy.settled = true;
    int status = build_pass(R, &committed);
    if (debug) {
        debug_pass(R, 1, committed);
    }
    status = bibtex_step(R, status, committed);
    R->lazy.later_pass = true;          /* (only the first pass pauses: 5.84) */
    while (passes < PASSES_MAX && R->outputs_changed && !R->interrupted) {
        /* A cold multi-pass build has no prior interactive reply to protect.
         * The next pass only reads the committed timeline, not earlier retirements. */
        if (cold_start) {
            session_free_replaced(R);
        }
        Stats keep = R->st;
        bool again_committed = false;
        int again_status = build_pass(R, &again_committed);
        R->st.t_lazy += keep.t_lazy;
        R->st.shell_runs += keep.shell_runs;        /* (the commands of every pass: shell.c) */
        R->st.t_shell += keep.t_shell;
        R->st.shell_reused += keep.shell_reused;
        if (debug) {
            debug_pass(R, passes + 1, again_committed);
        }
        if (R->st.unchanged) {
            R->st = keep;                       /* nothing the build reads changed: the last pass stands */
            break;
        }
        passes += 1;
        committed = again_committed;
        status = bibtex_step(R, again_status, again_committed);
    }
    R->lazy.later_pass = false;
    R->lazy.settled = false;
    R->st.passes = passes;
    if (committed_out) {
        *committed_out = committed;
    }
    return status;
}

enum { BUILD_ATTEMPTS_MAX = 2 };

/* A whole build: its passes (all of them, or one), then its outputs committed or dropped (build_end). When the far store broke while
 * the PDF was assembled, the session is dropped and the build made again from the start, once. */
static int build_whole(Rec *R, bool *committed_out, bool settled) {
    for (int attempt = 1;; ++attempt) {
        build_begin(R);
        int status = 0;
        if (settled) {
            status = settle(R, committed_out);
        } else {
            status = build_pass(R, committed_out);
        }
        bool again = false;
        status = build_end(R, status, &again);
        if (!again) {
            return status;
        }
        store_drop_session(R);
        if (attempt >= BUILD_ATTEMPTS_MAX) {
            fprintf(stderr, "NuTeX: the far store broke again in a build from the start; nothing is written\n");
            if (committed_out) {
                *committed_out = false;
            }
            return 2;
        }
    }
}

int session_build_settled(Rec *R, bool *committed_out) {
    return build_whole(R, committed_out, true);
}

int session_build(Rec *R, bool *committed_out) {
    return build_whole(R, committed_out, false);
}

/* The kept source is `version` of the client's buffer of the main file (0: the disk's): what changes in the buffer from now on is counted
 * from it. */
static void source_kept(Rec *R, uint64_t version) {
    R->source_version = version;
    if (version != 0) {
        buffer_settled(R->input, version);
    }
}

bool session_writes_file(const Rec *R, const char *name) {
    char canon[BUFFER_NAME_MAX + 1];
    if (R->cfg.pdf_path != NULL && buffer_canonical(R->cfg.pdf_path, canon) && strcmp(canon, name) == 0) {
        return true;
    }
    if (R->log_path != NULL) {
        if (buffer_canonical(R->log_path, canon) && strcmp(canon, name) == 0) {
            return true;
        }
        char *failed_path = join_suffix(R->log_path, ".failed");
        bool failed = buffer_canonical(failed_path, canon) && strcmp(canon, name) == 0;
        free(failed_path);
        if (failed) {
            return true;
        }
    }
    for (size_t i = 0; i < R->nwritten; ++i) {
        if (buffer_canonical(R->written[i], canon) && strcmp(canon, name) == 0) {
            return true;
        }
    }
    return false;
}

/* The end of the first pass of a warm build that ran to its end without pausing (the last page shown is the last page of the
 * document, or past it): when another pass will follow (a file the pass wrote differs from the disk's: the .aux, the .bcf that Biber
 * reads), the build pauses here, before it writes anything, as at a unit boundary (lazy_point). The client learns that the pass reached
 * the pages it shows before Biber and the later passes run, and a request that changes what is built discards the pass, which has
 * written nothing. */
static void lazy_end_point(Rec *R) {
    if (R->lazy.hook == NULL || R->lazy.target <= 0 || !R->lazy.settled || R->lazy.later_pass || !R->warm || R->lazy.paused) {
        return;
    }
    if (R->stopped || R->interrupted || R->redo_without_live_pages) {
        return;
    }
    if (!vfiles_differ(R)) {
        return;                         /* (the build ends with this pass: it is written at once) */
    }
    LazyAction action = lazy_hand_over(R, true);
    switch (action) {
    case LAZY_GO_ON:
        return;
    case LAZY_DISCARD:
        R->lazy.discarded = true;
        R->interrupted = true;
        R->stopped = true;
        R->s->failed = true;
        R->s->exit_status = 130;
        return;
    }
}

static int build_pass(Rec *R, bool *committed_out) {
    double t_start = now_ms();
    if (!R->lazy.later_pass && !R->no_live_pages) {
        /* a build begins (not a later pass of it, nor the same build made again without page pieces run alone) */
        R->lazy.paused = false;
        R->lazy.input_seen = false;
        R->lazy.discarded = false;
    }
    session_repack_cancel(R);               /* (a repack begun between builds is not loaded: 5.87) */
    if (store_broken()) {
        store_drop_session(R);              /* (broken between builds: by a view of a far page, 5.87) */
    }
    R->interrupted = false;
    R->wants_unicode = false;
    R->outputs_changed = false;
    R->deadline = R->timeout_ms > 0 ? t_start + (double)R->timeout_ms : 0;
    memset(&R->st, 0, sizeof R->st);
    build_reset(R);
    if (committed_out) *committed_out = false;
    uint8_t *newsrc;
    size_t newlen;
    uint64_t version = 0;               /* (of the client's buffer of the main file, buffers.h; 0: read from disk) */
    bool buffered = buffer_copy(R->input, &newsrc, &newlen, &version);
    if (!buffered && !file_read_all(R->input, &newsrc, &newlen)) {
        fprintf(stderr, "NuTeX: cannot read %s\n", R->input);
        free(R->transcript);
        R->transcript = NULL;
        return 2;
    }
    R->warm = R->s != NULL;
    R->k = 0;

    /* 1. locate */
    double t0 = now_ms();
    size_t prefix = 0, suffix = 0;
    FileChange fc = {R, 0, false, NULL, 0, 0};
    if (R->warm) {
        TexState *s = R->s;
        source_ends(R, newsrc, newlen, version, &prefix, &suffix);
        bool same_source = prefix == newlen && newlen == R->source_len;
        /* the last old unit that starts before the first changed byte (strictly: a line ending
         * is decided by the byte after it) */
        size_t k = R->nunits;
        for (;;) {
            k = R->nunits;
            if (!same_source) {
                size_t lo = 0, hi = R->nunits;       /* first unit with src_start >= prefix */
                while (lo < hi) { size_t mid = (lo + hi) / 2; if (unit_root_place(&R->units[mid]) < prefix) lo = mid + 1; else hi = mid; }
                k = lo ? lo - 1 : 0;
                /* a unit that read the first line of the next one ahead and gave it back depends on that line too (5.57): a unit of the
                 * root file, or a closer that ended in it (5.74) */
                while (k > 0 && ahead_in_root(&R->units[k - 1]) && R->units[k - 1].ahead_end > prefix) {
                    k -= 1;
                }
            }
            if (k < R->nunits && span_descend(R, k)) {
                continue;                   /* (the edit is inside a level-2 span: its units took its place, 5.92) */
            }
            break;
        }
        /* files read from disk that changed: move k back to the first unit that read one */
        fc.k = k;
        fpaths_refresh(s, file_changed, &fc);
        file_readers(&fc);
        while (fc.k < R->nunits && span_descend(R, fc.k)) {
            fc.k = first_file_reader(R, fc.k, fc.cells, fc.ncells);    /* (among the units of the level-2 span that read one, 5.92) */
        }
        free(fc.cells);
        k = fc.k;
        /* a build begins in the root file alone, at a line end: from a unit that began inside an included file, back to the unit that
         * read the line of the root file inputting it (the units between are tried again and replayed; 5.31), and from one that began
         * on a loop stack back to the one that began the loop (5.93) */
        while (k > 0 && k < R->nunits && (R->units[k].frame != NULL || R->units[k].loop != NULL)) {
            k -= 1;
        }
        R->st.first_unit = (long)k;
        if (!R->positioned) {
            R->kept_pages = (long)pdf_page_count(s);    /* (the state is the kept timeline's end) */
        }
        if (k >= R->nunits) {
            rec_state_to_end(R);
            /* nothing the kept timeline saw has changed: its status stands. Its files are the ones the build sees, unless a pass
             * abandoned in this build staged its own, or the timeline is a failed build's, whose files were never committed; then they
             * are written again from the kept state (5.21), which makes this a pass of its own. */
            fcommit_save(R);
            if (!R->disk_current) {
                R->stopped = false;             /* (this build changed nothing and ran to its end: it is the kept build) */
                write_outputs(R, R->nunits);
                R->disk_current = true;
            } else {
                /* the kept build's files are on disk, its transcript among them: that is this build's, though this build wrote
                 * nothing. A discarded paused build since (5.84) named none, and its client may show its partial diagnostics. */
                R->st.unchanged = true;
                free(R->transcript);
                R->transcript = NULL;
                if (R->disk_transcript != NULL && !FAULT2(FAULT2_KEPTDIAGS)) {
                    R->transcript = xstrdup(R->disk_transcript);
                }
            }
            R->st.committed = true;
            R->st.t_locate = now_ms() - t0;
            R->st.t_total = now_ms() - t_start;
            source_kept(R, version);        /* (the same bytes as the kept source: same_source) */
            free(newsrc);
            if (committed_out) *committed_out = true;
            build_reset(R);
            return R->committed_status;
        }
        R->k = k;
        if (R->positioned && R->at_k < k) {
            /* an abandoned build left the state before k: forward to it with the LINE cells still the kept build's (before
             * lines_move), as the units were laid out */
            state_forward(R, k);
        }
        R->old_suffix_start = R->source_len - suffix;
        R->new_suffix_start = newlen - suffix;
        if (same_source) R->old_suffix_start = R->new_suffix_start = 0;     /* a changed file, not a changed source: all of it is common */
        find_blocks(R, newsrc, newlen, prefix, same_source);
        lines_move(R, newsrc, newlen, prefix, same_source);
    } else R->st.cold = true;
    R->st.t_locate = now_ms() - t0;
    R->newsrc = newsrc;

    /* 2. rewind (5.4 step 2) */
    t0 = now_ms();
    TexState *s;
    if (R->warm) {
        s = R->s;
        rewind_units(R);
        const Unit *first = &R->units[R->k];
        s->logbuf.length = first->log_start;
        scal_set(s, &first->start);
        s->history = first->history;
        s->failed = first->failed;
        reset_transient(s);
        R->j = R->k;
        for (size_t i = 0; i < s->save_length; ++i) shadow_push(R, &s->save[i]);
        R->eqp = s->save_length;
        if (!R->lazy.later_pass) {
            R->fz.edit_page = (long)pdf_page_count(s) + 1;     /* (the page the edit is on: the window of 5.85 follows it) */
        }
    } else {
        lines_reset(R);
        state_attach(R);
        s = R->s;
        strbuf_append_text(&s->logbuf, "This is NuTeX\n");
        if (R->cfg.etex) strbuf_append_bytes(&s->logbuf, (const uint8_t *)"entering extended mode\n", 23);
        if (R->cfg.shell_escape) {
            strbuf_append_text(&s->logbuf, " \\write18 enabled.\n");      /* (pdfTeX's line for -shell-escape) */
        }
        strbuf_append_bytes(&s->logbuf, (const uint8_t *)"**", 2);
        strbuf_append_bytes(&s->logbuf, (const uint8_t *)R->input, strlen(R->input));
        strbuf_append(&s->logbuf, '\n');
        R->header_len = s->logbuf.length;
        R->j = 0;
    }
    R->st.t_rewind = now_ms() - t0;

    /* 3. execute */
    double t_run0 = now_ms();
    size_t start_pos = R->warm ? R->units[R->k].src_start : 0;
    long start_line = R->warm ? R->units[R->k].line : 0;
    s->rec = R;
    R->twin = -1;
    bool from_start = !R->warm || R->k == 0;
    if (from_start) {
        unit_begin(R, start_pos, start_line);
    }
    R->stopped = false;
    pdf_view_run(true);
    if (!setjmp(s->jump)) {
        if (from_start) {
            print_char(s, '(');
            ++s->open_parens;
            print_text_codes(s, (const uint8_t *)(R->input), strlen(R->input));
            mouth_open_file(s, R->input, newsrc, newlen, NULL);
            root_opened(R);
            /* tex.web: main_control begins with \everyjob (a format sets it: expl3 starts its system constants here) */
            uint32_t every_job = (uint32_t)cell_get(s, CELL(REGION_TOKS, TOKS_EVERYJOB));
            if (every_job) begin_token_list(s, toklist_retain(toktab_get(s, every_job)), TT_EVERY_JOB);
        } else {
            mouth_open_file_at(s, R->input, newsrc, newlen, NULL, start_pos, start_line);
            root_opened(R);
            if (R->units[R->k - 1].gives_back) {
                s->ahead_back = true;       /* (the unit before gave this line back: 5.57) */
                s->ahead_back_birth = s->input_top->birth;
                s->ahead_back_tok = R->units[R->k - 1].ahead_tok;
            }
            /* The unit the rewind lands on, and those after it, are replayed where they can be, as at a checkpoint (5.60): a unit that
             * read a changed file for its length alone, or whose source is the same and only D refuses something else, need not run. */
            double t_replay0 = now_ms();
            bool done = replay_old_units(R, &start_pos, &start_line, t_replay0);
            if (!done) {
                R->st.t_reuse += now_ms() - t_replay0;
                if (R->j == R->k) {
                    R->twin = (long)R->k;   /* (the unit the rewind lands on begins where it began: its box records are tested, 5.41) */
                }
                unit_begin(R, start_pos, start_line);
                if (FAULT(FAULT_DISPGRAF) && s->nest_len == 2) {
                    set_prev_graf(s, get_prev_graf(s) + 1);
                }
            }
        }
        if (!R->finished) {
            main_control(s);
        }
        if (!R->finished) {
            final_cleanup(s);
            if (R->cfg.pdf_path != NULL) {
                ship_blank_page(s);         /* (an item of the final unit: a replay of the unit ships it again) */
            }
        }
    } else {
        R->stopped = true;                  /* a fatal error or an interruption jumped out of the build */
        node_note_unwind(&s->nodes);
    }
    s = R->s;                    /* (after the longjmp, the local copy may be stale) */
    if (s->wants_unicode) {
        s->wants_unicode = false;
        R->wants_unicode = true;            /* (an 8-bit build met a package that needs a Unicode engine: abandoned, nothing written) */
        R->interrupted = true;
    }
    pdf_view_run(false);
    R->redo_without_live_pages = false;
    if (R->stopped && s->live_page_piece && s->live_page_context && !R->interrupted) {
        /* the transcript holds a context the page piece could not show, and the build ended before the unit could be executed from
         * source instead: nothing is written, and the build is made again */
        R->redo_without_live_pages = true;
    }
    if (!R->finished) {
        print_pages_written(s);
        if (R->cur.open) finish_unit(R, newlen, true, R->cur.frame != NULL);     /* (a final unit that began in an included file read the frame's files to their end) */
    }
    lazy_end_point(R);
    int status = s->exit_status ? s->exit_status : (s->failed ? 1 : 0);

    /* 4. outputs, then keep or abandon (5.21) */
    t0 = now_ms();
    R->st.t_run = t0 - t_run0;
    R->st.d_final = (long)R->d.count;
    R->st.units_total = (long)(R->k + R->nn);
    if (!R->interrupted && !R->redo_without_live_pages) {
        size_t kept_units = 0;
        if (R->warm) {
            kept_units = R->k;
        }
        write_outputs(R, kept_units);       /* (staged; an interrupted pass writes nothing, nor one that is made again) */
    }
    if (R->prun.open) {
        conds_release(R->prun.before);  /* (a jump out of a run of page pieces: its record goes with the build) */
        R->prun.before = NULL;
        R->prun.open = false;
    }
    reset_transient(s);
    loop_live_set(R, NULL);                 /* (the stack it stood for is gone) */
    loop_release(s, R->cur.loop);
    R->cur.loop = NULL;
    bool kept = !R->stopped;
    if (kept && R->para_span >= 0) {
        fprintf(stderr, "NuTeX: PARANOID MISMATCH in span old unit %ld: the units executed in its place never reached its end\n",
                R->para_span);
        fflush(stderr);
        exit(99);
    }
    span_paranoid_drop(R);
    if (kept) {
        /* the build ran to its end, with or without errors: its units are the timeline now */
        R->timeline_serial += 1;
        spans_commit(R);
        if (R->warm) {
            units_replaced(R, R->units + R->k, R->nunits - R->k);       /* (freed after the reply, 5.64) */
            R->nunits = R->k;
        }
        if (R->nunits + R->nn > R->ucap) {
            R->ucap = R->nunits + R->nn + 64;
            R->units = xrealloc(R->units, R->ucap * sizeof *R->units);
        }
        memcpy(R->units + R->nunits, R->ntail, R->nn * sizeof *R->ntail);
        R->nunits += R->nn;
        R->nn = 0;
        free(R->source);
        R->source = newsrc;
        R->source_len = newlen;
        R->newsrc = NULL;
        source_kept(R, version);
        fcommit_save(R);
        lines_commit(R);
        R->committed_history = s->history;
        R->committed_status = status;
        R->disk_current = true;             /* (the files the build sees: this pass staged them) */
        R->out.kept = true;
        R->session_dirty = true;            /* (the session on disk, if any, is an older timeline: 5.44) */
    } else {
        /* abandoned (5.4 step 8, 5.21): the state goes back to the timeline of the last kept build; the files the build sees are this
         * pass's (staged) unless it was interrupted */
        if (!R->interrupted && !R->redo_without_live_pages) {
            R->disk_current = false;
        }
        spans_abandon(R);
        if (R->warm) {
            for (size_t i = R->nn; i-- > 0;) {
                if (FAULT(FAULT_LAZYUNDO) && R->lazy.discarded && i + 1 == R->nn) {
                    continue;               /* fault: the last unit of a discarded paused build is left applied */
                }
                body_undo(R, &R->ntail[i]);
                ++R->st.units_undone;
            }
            units_free(R, R->ntail, R->nn);
            R->nn = 0;
            const Unit *first = &R->units[R->k];
            s->logbuf.length = first->log_start;
            scal_set(s, &first->start);
            s->history = first->history;
            s->failed = first->failed;
            /* the LINE cells first: the transcripts of the old units are laid out again with their timeline's numbers (5.48) */
            lines_restore(R);
            /* the state is the kept timeline's where unit k begins: the units after it are applied when something needs them
             * (Rec.positioned), not here, so that a lazy build discarded by the next request costs what it undoes (5.84) */
            R->positioned = true;
            R->at_k = R->k;
            fcommit_restore(R);
            shadow_truncate(R, 0);
        } else {
            /* an abandoned first build leaves no timeline: the next build is cold */
            units_free(R, R->ntail, R->nn);
            R->nn = 0;
            shadow_truncate(R, 0);
            s->rec = NULL;
            state_free(s);
            R->s = NULL;
            lines_reset(R);
        }
        free(newsrc);
        R->newsrc = NULL;
    }
    R->st.committed = kept;
    R->st.interrupted = R->interrupted;
    R->st.t_commit = now_ms() - t0;
    R->st.t_total = now_ms() - t_start;
    if (committed_out) *committed_out = kept;
    if (R->redo_without_live_pages) {
        R->redo_without_live_pages = false;
        R->no_live_pages = true;
        status = build_pass(R, committed_out);
        R->no_live_pages = false;
    }
    if (store_broken()) {
        /* a far page could not be read back (said): this build's files were not written; the session goes and the build is made again
         * from the start, so that the reply is a cold build's (5.87) */
        store_drop_session(R);
        status = build_pass(R, committed_out);
    }
    return status;
}

static int path_order(const void *a, const void *b) {
    const char *const *x = a;
    const char *const *y = b;
    return strcmp(*x, *y);
}

/* `text` as a JSON string: a quote, a backslash and a control character escaped, other bytes as they are. */
static void json_string(FILE *out, const char *text) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)text; *p != 0; ++p) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', out);
            fputc(*p, out);
        } else if (*p < 0x20) {
            fprintf(out, "\\u%04x", (unsigned)*p);
        } else {
            fputc(*p, out);
        }
    }
    fputc('"', out);
}

void session_stats_json(const Rec *R, FILE *out) {
    const Stats *t = &R->st;
    const char *source_ranged = "false";
    if (t->source_ranged) {
        source_ranged = "true";
    }
    fprintf(out,
            "{\"passes\":%ld,\"cold\":%s,\"unchanged\":%s,\"source_ranged\":%s,\"committed\":%s,\"first_unit\":%ld,\"units_total\":%ld,\"units_executed\":%ld,"
            "\"units_replayed\":%ld,\"units_fastfinished\":%ld,\"units_undone\":%ld,"
            "\"reuse_rejected\":%ld,\"cells_in_D_peak\":%ld,\"cells_in_D_final\":%ld,"
            "\"files_changed\":%ld,\"line_marks_moved\":%ld,\"paranoid_checks\":%ld,"
            "\"boxes_tried\":%ld,\"boxes_applied\":%ld,"
            "\"interrupted\":%s,\"shell_runs\":%ld,\"shell_reused\":%ld,\"ms_shell\":%.4f,\"units_split\":%ld,\"page_phases_replayed\":%ld,\"page_phases_executed\":%ld,\"page_phases_fired\":%ld,\"page_runs\":%ld,\"page_phase_conflicts\":%ld,\"split_refused\":%ld,\"pieces_replayed\":%ld,\"openers_replayed\":%ld,\"par_checkpoints\":%ld,\"loop_checkpoints\":%ld,"
            "\"pdf\":{\"pages_serialised\":%ld,\"pages_reused\":%ld,\"fonts_serialised\":%ld,\"fonts_reused\":%ld,\"bytes_written\":%zu,"
            "\"ms_serialise\":%.4f,\"ms_compress\":%.4f,\"ms_write\":%.4f,\"ms_rename\":%.4f,",
            t->passes, t->cold ? "true" : "false", t->unchanged ? "true" : "false", source_ranged, t->committed ? "true" : "false", t->first_unit,
            t->units_total, t->units_executed, t->units_replayed, t->units_fastfinished, t->units_undone,
            t->reuse_rejected, t->d_peak, t->d_final, t->files_changed,
            t->line_marks_moved, t->paranoid_checks, t->boxes_tried, t->boxes_applied, t->interrupted ? "true" : "false", t->shell_runs, t->shell_reused, t->t_shell, t->units_split, t->units_g_replayed, t->units_g_live, t->units_g_fired, t->page_runs, t->units_g_conflicts, t->split_refused, t->pieces_replayed, t->openers_replayed, t->par_checkpoints, t->loop_checkpoints, t->pdf.pages_serialised, t->pdf.pages_reused, t->pdf.fonts_serialised, t->pdf.fonts_reused, t->pdf.bytes,
            t->pdf.ms_serialise, t->pdf.ms_compress, t->pdf.ms_write, t->pdf.ms_rename);
    /* the streams the writer deflated, by kind */
    static const char *const stream_kind_names[PDF_STREAM_KINDS] = { "page", "font", "cmap", "form", "object", "image" };
    fprintf(out, "\"streams\":{");
    for (int k = 0; k < PDF_STREAM_KINDS; ++k) {
        const PdfStreamStats *ks = &t->pdf.streams[k];
        const char *comma = ",";
        if (k == 0) {
            comma = "";
        }
        fprintf(out, "%s\"%s\":{\"deflated\":%ld,\"bytes\":%zu,\"ms\":%.4f,\"reused\":%ld}", comma,
                stream_kind_names[k], ks->deflated, ks->bytes, ks->ms, ks->reused);
    }
    fprintf(out, "},\"stream_memo\":{\"entries\":%ld,\"bytes\":%zu,\"budget\":%zu,\"evicted\":%ld,\"refused\":%ld},", t->pdf.memo_entries,
            t->pdf.memo_bytes, t->pdf.memo_budget, t->pdf.memo_evicted, t->pdf.memo_refused);
    fprintf(out, "\"id_bytes\":%zu,\"id_hashed\":%zu,\"spans_reused\":%ld,\"spans_made\":%ld},", t->pdf.id_bytes, t->pdf.id_hashed,
            t->pdf.spans_reused, t->pdf.spans_made);
    /* spans (5.54, 5.85): level 1, the counts of this build; level 2, the counts of this build, then the timeline's and the idle
     * pass's since the session began */
    fprintf(out, "\"spans\":{\"l1\":{\"built\":%ld,\"refused\":%ld,\"units_undone\":%ld,\"units_replayed\":%ld,\"d_written\":%ld,"
            "\"loops\":%ld},", t->l1_built, t->l1_refused, t->l1_units_undone, t->l1_units_replayed, t->l1_dwritten, t->l1_loops);
    size_t l2_in_files = 0;
    size_t l2_bytes = 0;
    size_t l2_far = 0;
    uint64_t l2_far_bytes = 0;
    for (size_t i = 0; i < R->nunits; ++i) {
        const Span *sp = R->units[i].span;
        if (sp != NULL) {
            l2_bytes += span_bytes(sp);
            if (R->units[i].frame != NULL) {
                l2_in_files += 1;
            }
            if (sp->kids == SPAN_FAR) {
                l2_far += 1;
                l2_far_bytes += sp->far.len;
            }
        }
    }
    fprintf(out, "\"l2\":{\"reused\":%ld,\"refused\":%ld,\"undone\":%ld,\"skipped\":%ld,\"checked\":%ld,\"bytes\":%zu,"
            "\"units\":%zu,\"made\":%ld,\"made_in_files\":%ld,\"made_from_l1\":%ld,\"in_files\":%zu,\"reused_in_files\":%ld,"
            "\"freeze_ms\":%.3f,\"descended\":%ld,\"descended_units\":%ld,\"descend_ms\":%.3f,\"far_refused\":%ld,"
            "\"far\":%zu,\"far_bytes\":%llu,\"far_written\":%ld,\"far_written_bytes\":%llu,\"d_written\":%ld}},", t->l2_reused, t->l2_refused,
            t->l2_undone, t->l2_skipped, t->l2_checked, l2_bytes, R->nunits, R->fz.segments, R->fz.in_files, R->fz.from_l1, l2_in_files,
            t->l2_reused_in_files, R->fz.ms, t->l2_descended, t->l2_descended_units, t->t_descend, t->l2_far_refused, l2_far,
            (unsigned long long)l2_far_bytes, R->fz.far_written, (unsigned long long)R->fz.far_bytes, t->l2_dwritten);
    /* far pages (5.87): items with a record in the far store, those whose glyphs are not in RAM, and the store's files */
    PdfFarStats fs = pdf_far_stats();
    StoreStats ss = store_stats();
    fprintf(out, "\"far\":{\"items\":%zu,\"far\":%zu,\"attached_live\":%llu,\"puts\":%llu,\"gets\":%llu,\"broken\":%d},",
            fs.items, fs.far, (unsigned long long)ss.attached_live, (unsigned long long)ss.puts, (unsigned long long)ss.gets, (int)ss.broken);
    /* repacks (5.87): loaded and discarded since the process began, the last load's time and the bytes resident after it */
    fprintf(out, "\"repack\":{\"count\":%ld,\"discarded\":%ld,\"ms_load\":%.3f},", R->rp.count, R->rp.discarded, R->rp.ms_load);
    fprintf(out, "\"ms\":{\"total\":%.4f,\"locate\":%.4f,\"rewind\":%.4f,\"run\":%.4f,\"execute\":%.4f,\"reuse\":%.4f,\"page_live\":%.4f,"
            "\"output\":%.4f,\"finish\":%.4f,\"commit\":%.4f},",
            t->t_total, t->t_locate, t->t_rewind, t->t_run, t->t_execute, t->t_reuse, t->t_g_live, t->t_g_output, t->t_finish, t->t_commit);
    /* lazy reflow (5.84): the time the build spent in the serve loop's hook (counted in ms.total) */
    fprintf(out, "\"lazy\":{\"ms_hook\":%.4f},", t->t_lazy);
    /* a saved session (5.44): whether this process began from one, and how long loading it took */
    const char *loaded = "false";
    if (R->session_loaded) {
        loaded = "true";
    }
    fprintf(out, "\"session\":{\"loaded\":%s,\"ms_load\":%.4f},", loaded, R->session_load_ms);
    /* the files there when the build began that every pass read and none wrote (Rec.kept_inputs: a one-shot build's), sorted */
    char **inputs = xcalloc(R->nkept_inputs + 1, sizeof *inputs);
    for (size_t i = 0; i < R->nkept_inputs; ++i) {
        inputs[i] = R->kept_inputs[i];
    }
    if (R->nkept_inputs > 1) {
        qsort(inputs, R->nkept_inputs, sizeof *inputs, path_order);
    }
    fprintf(out, "\"kept_inputs\":[");
    for (size_t i = 0; i < R->nkept_inputs; ++i) {
        if (i > 0) {
            fputc(',', out);
        }
        json_string(out, inputs[i]);
    }
    fprintf(out, "]}\n");
    free(inputs);
    /* NUTEX_MEMSTATS=1: the memory census (rec_mem.c, 5.78), on stderr, after the statistics */
    const char *memstats = getenv("NUTEX_MEMSTATS");
    if (memstats != NULL && strcmp(memstats, "1") == 0) {
        rec_memory_census(R, stderr, "memory");
    }
}
