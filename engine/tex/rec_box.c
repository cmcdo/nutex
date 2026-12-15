/* Record and replay: box records (docs/tex-core-roadmap.md 5.41, 5.42) and the cuts made when they are needed (5.46). Split from
 * record.c (5.70); the state it keeps is listed there. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "record.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "record_int.h"

/* ---- the checkpoint ---- */

/* ---- box records (5.41) ---- */

void vmap_free(VMap *m) {
    free(m->k);
    free(m->v);
    free(m->l);
    memset(m, 0, sizeof *m);
}

static size_t vmap_slot(const VMap *m, Cell cell) {
    size_t mask = m->cap - 1;
    size_t i = (cell * 2654435761u) & mask;
    while (m->k[i] != 0 && m->k[i] != (uint64_t)cell + 1) {
        i = (i + 1) & mask;
    }
    return i;
}

bool vmap_get(const VMap *m, Cell cell, Value *v, uint32_t *l) {
    if (m->cap == 0) {
        return false;
    }
    size_t i = vmap_slot(m, cell);
    if (m->k[i] == 0) {
        return false;
    }
    *v = m->v[i];
    *l = m->l[i];
    return true;
}

/* Sets the cell's entry; with `keep`, an entry already there stays as it is. */
void vmap_put(VMap *m, Cell cell, Value v, uint32_t l, bool keep) {
    if ((m->count + 1) * 2 > m->cap) {
        VMap bigger = {NULL, NULL, NULL, 0, 0};
        bigger.cap = 64;
        if (m->cap > 0) {
            bigger.cap = m->cap * 2;
        }
        bigger.k = xcalloc(bigger.cap, sizeof *bigger.k);
        bigger.v = xmalloc(bigger.cap * sizeof *bigger.v);
        bigger.l = xmalloc(bigger.cap * sizeof *bigger.l);
        for (size_t i = 0; i < m->cap; ++i) {
            if (m->k[i] != 0) {
                size_t j = vmap_slot(&bigger, (Cell)(m->k[i] - 1));
                bigger.k[j] = m->k[i];
                bigger.v[j] = m->v[i];
                bigger.l[j] = m->l[i];
                bigger.count += 1;
            }
        }
        vmap_free(m);
        *m = bigger;
    }
    size_t i = vmap_slot(m, cell);
    if (m->k[i] != 0) {
        if (!keep) {
            m->v[i] = v;
            m->l[i] = l;
        }
        return;
    }
    m->k[i] = (uint64_t)cell + 1;
    m->v[i] = v;
    m->l[i] = l;
    m->count += 1;
}

static const Token *box_level_tokens(const BoxLevel *l) {
    if (l->list != NULL) {
        return l->list->tokens;
    }
    return l->one;
}

static void box_level_free(BoxLevel *l) {
    if (l->list != NULL) {
        toklist_release(l->list);
    }
    free(l->arg_lengths);
    free(l->args);
    memset(l, 0, sizeof *l);
}

static void box_memo_free(BoxMemo *m) {
    free(m->raw_start);
    free(m->raw);
    for (size_t i = 0; i < m->above; ++i) {
        box_level_free(&m->orig[i]);
    }
    free(m->orig);
    free(m->bf.rest);
    free(m->bf.bytes);
    free(m->bf.end_line);
    for (size_t i = 0; i < m->nleft; ++i) {
        box_level_free(&m->left[i]);
    }
    free(m->left);
    if (m->box != NULL) {
        node_release(m->box);
    }
    memset(m, 0, sizeof *m);
}

BoxSet *boxset_retain(BoxSet *b) {
    if (b != NULL) {
        b->refs += 1;
    }
    return b;
}

void boxset_release(BoxSet *b) {
    if (b == NULL) {
        return;
    }
    b->refs -= 1;
    if (b->refs > 0) {
        return;
    }
    for (uint32_t i = 0; i < b->n; ++i) {
        box_memo_free(&b->m[i]);
    }
    free(b->m);
    free(b);
}

static void *box_dup(const void *from, size_t bytes) {
    void *to = xmalloc(bytes + 1);
    if (bytes > 0) {
        memcpy(to, from, bytes);
    }
    return to;
}

static void box_level_copy(BoxLevel *to, const BoxLevel *from) {
    *to = *from;
    if (from->list != NULL) {
        toklist_retain(from->list);
    }
    to->arg_lengths = NULL;
    to->args = NULL;
    if (from->param_count <= 0) {
        return;
    }
    size_t total = 0;
    for (int a = 0; a < from->param_count; ++a) {
        total += from->arg_lengths[a];
    }
    to->arg_lengths = box_dup(from->arg_lengths, (size_t)from->param_count * sizeof *to->arg_lengths);
    to->args = box_dup(from->args, total * sizeof *to->args);
}

/* A copy of record `from` for a unit whose pieces hold the box's from `piece0` on. */
static void box_memo_copy(BoxMemo *to, const BoxMemo *from, uint32_t piece0) {
    *to = *from;
    to->piece0 = piece0;
    to->raw_start = box_dup(from->raw_start, (from->npieces + 1) * sizeof *to->raw_start);
    to->raw = box_dup(from->raw, from->raw_start[from->npieces] * sizeof *to->raw);
    to->orig = xcalloc(from->above + 1, sizeof *to->orig);
    for (size_t i = 0; i < from->above; ++i) {
        if (i == 0 && from->file) {
            continue;
        }
        box_level_copy(&to->orig[i], &from->orig[i]);
    }
    to->bf.rest = NULL;
    to->bf.bytes = NULL;
    to->bf.end_line = NULL;
    if (from->file) {
        size_t nrest = from->bf.nrest;
        size_t nend = 0;
        if (from->bf.end_limit >= 0) {
            nend = (size_t)from->bf.end_limit + 1;
        }
        to->bf.rest = box_dup(from->bf.rest, nrest);
        to->bf.bytes = box_dup(from->bf.bytes, from->bf.end_position - from->bf.position);
        to->bf.end_line = box_dup(from->bf.end_line, nend);
    }
    to->left = xcalloc(from->nleft + 1, sizeof *to->left);
    for (size_t i = 0; i < from->nleft; ++i) {
        box_level_copy(&to->left[i], &from->left[i]);
    }
    to->box = node_retain(from->box);
}

static void boxset_add(Cur *c, const BoxMemo *m) {
    if (c->boxes == NULL) {
        c->boxes = xcalloc(1, sizeof *c->boxes);
        c->boxes->refs = 1;
    }
    BoxSet *set = c->boxes;
    if (set->n == set->cap) {
        set->cap = set->cap * 2 + 4;
        set->m = xrealloc(set->m, set->cap * sizeof *set->m);
    }
    set->m[set->n] = *m;
    set->n += 1;
}

/* A copy of a token level as it stands: a list is shared (lists do not change), a level that reads an argument of a macro call gets a
 * list of its own, and a macro call's arguments are copied. */
static void box_level_take(const TexState *s, const InputLevel *l, BoxLevel *out) {
    memset(out, 0, sizeof *out);
    out->token_type = l->token_type;
    out->macro_name = l->macro_name;
    out->sync_col = l->sync_col;
    out->count = l->count;
    out->index = l->index;
    out->end = l->index;
    if (l->list != NULL) {
        out->list = toklist_retain(l->list);
    } else if (l->tokens == l->one && l->count <= 2) {
        for (size_t i = 0; i < l->count; ++i) {
            out->one[i] = l->one[i];
        }
    } else {
        out->list = toklist_new(l->tokens, l->count);
    }
    if (l->args == NULL || l->param_count <= 0) {
        return;
    }
    out->param_count = l->param_count;
    out->arg_lengths = xmalloc((size_t)l->param_count * sizeof *out->arg_lengths);
    size_t total = 0;
    for (int i = 0; i < l->param_count; ++i) {
        const MacroArg *a = &s->param_stack[l->param_start + i];
        out->arg_lengths[i] = a->length;
        total += a->length;
    }
    out->args = xmalloc((total + 1) * sizeof *out->args);
    size_t at = 0;
    for (int i = 0; i < l->param_count; ++i) {
        const MacroArg *a = &s->param_stack[l->param_start + i];
        if (a->length > 0) {
            memcpy(out->args + at, a->tokens, a->length * sizeof *out->args);
        }
        at += a->length;
    }
}

static bool box_args_equal(const TexState *s, const InputLevel *l, const BoxLevel *b) {
    int n = 0;
    if (l->args != NULL) {
        n = l->param_count;
    }
    if (n != b->param_count) {
        return false;
    }
    size_t at = 0;
    for (int i = 0; i < n; ++i) {
        const MacroArg *a = &s->param_stack[l->param_start + i];
        if (a->length != b->arg_lengths[i]) {
            return false;
        }
        if (a->length > 0 && memcmp(a->tokens, b->args + at, a->length * sizeof *b->args) != 0) {
            return false;
        }
        at += a->length;
    }
    return true;
}

/* The level holds, from where it stands, what the box read of the recorded one (tokens [index, end)); when the box read the recorded
 * level to its end, nothing after them; and the same arguments. */
static bool box_level_fits(const TexState *s, const InputLevel *l, const BoxLevel *b) {
    if (l->kind != LV_TOKENS || l->token_type != b->token_type || (l->sync_col != b->sync_col && !FAULT2(FAULT2_BOXCOL))) {
        return false;
    }
    size_t read = b->end - b->index;
    if (l->index > l->count || l->count - l->index < read) {
        return false;
    }
    if (b->end == b->count && l->count - l->index != read) {
        return false;
    }
    if (read > 0 && memcmp(l->tokens + l->index, box_level_tokens(b) + b->index, read * sizeof(Token)) != 0) {
        return false;
    }
    return box_args_equal(s, l, b);
}

static bool box_template(int token_type) {
    return token_type == TT_U_TEMPLATE || token_type == TT_V_TEMPLATE;
}

static void box_watch_update(TexState *s, const Cur *c) {
    size_t watch = 0;
    for (uint32_t k = 0; k < c->nmarks; ++k) {
        if (c->marks[k].low > watch) {
            watch = c->marks[k].low;
        }
    }
    s->box_watch = watch;
}

void box_popped_clear(Cur *c) {
    for (size_t i = 0; i < c->npopped; ++i) {
        box_level_free(&c->popped[i].lv);
    }
    c->npopped = 0;
}

/* Every box being recorded is dropped (the unit ends, or a jump left them open), and the maps for the tests of box records. */
void box_marks_clear(TexState *s, Cur *c) {
    vmap_free(&c->bold.prefix);
    vmap_free(&c->bold.start);
    c->bold.np = 0;
    c->bold.nw = 0;
    for (uint32_t k = 0; k < c->nmarks; ++k) {
        free(c->marks[k].index);
        free(c->marks[k].f_rest);
        free(c->marks[k].pre_sonly);
        if (c->marks[k].pre != NULL) {
            body_release(s->rec, c->marks[k].pre);
            c->marks[k].pre = NULL;
        }
        if (c->marks[k].shadow != NULL) {
            body_release(s->rec, c->marks[k].shadow);
            c->marks[k].shadow = NULL;
        }
    }
    c->nmarks = 0;
    box_popped_clear(c);
    s->box_watch = 0;
    s->box_cond_low = 0;
}

void rec_box_level_popped(TexState *s) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        s->box_watch = 0;
        return;
    }
    Cur *c = &R->cur;
    size_t length = s->input_length;
    uint32_t mask = 0;
    for (uint32_t k = 0; k < c->nmarks; ++k) {
        BoxMark *m = &c->marks[k];
        if (m->low == length) {
            mask |= (uint32_t)1 << k;
            m->low -= 1;
        }
    }
    box_watch_update(s, c);
    if (mask == 0) {
        return;
    }
    const InputLevel *l = s->input_top;
    if (c->npopped == c->poppedcap) {
        c->poppedcap = c->poppedcap * 2 + 8;
        c->popped = xrealloc(c->popped, c->poppedcap * sizeof *c->popped);
    }
    BoxPopped *p = &c->popped[c->npopped];
    memset(p, 0, sizeof *p);
    p->slot = length - 1;
    p->mask = mask;
    if (l->kind == LV_FILE) {
        p->file = true;                     /* (a box that reads a file to its end is not recorded) */
    } else {
        box_level_take(s, l, &p->lv);
    }
    c->npopped += 1;
}

/* The box that begins here gets pieces of its own: the running piece ends, and the box is watched until package. */
static void box_mark_push(Rec *R, int group, long spec_code, long dimen, uint32_t ordinal) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    BoxMark *m = &c->marks[c->nmarks];
    memset(m, 0, sizeof *m);
    m->nest_len = s->nest_len + 1;
    m->depth = s->input_length;
    m->low = s->input_length;
    m->index = xmalloc((m->depth + 1) * sizeof *m->index);
    m->file_slot = -1;
    for (size_t i = 0; i < m->depth; ++i) {
        const InputLevel *l = &s->input[i];
        m->index[i] = 0;
        if (l->kind == LV_TOKENS) {
            m->index[i] = l->index;
        } else {
            m->file_slot = (long)i;
        }
    }
    if (m->file_slot >= 0) {
        const InputLevel *f = &s->input[m->file_slot];
        m->f_loc = f->loc;
        m->f_limit = f->limit;
        m->f_line_number = f->line_number;
        m->f_state = f->state;
        m->f_position = f->position;
        size_t n = 0;
        if (f->loc <= f->limit) {
            n = (size_t)(f->limit - f->loc + 1);
        }
        m->f_rest = xmalloc(n + 1);
        if (n > 0) {
            memcpy(m->f_rest, f->line + f->loc, n);
        }
    }
    m->pop0 = c->npopped;
    m->piece0 = (uint32_t)c->npieces;
    m->cond_length = s->cond_length;
    m->cond_read_count = s->cond_read_count;
    m->saved_cond_low = s->box_cond_low;
    s->box_cond_low = s->cond_length;
    m->if_limit = s->if_limit;
    m->cur_if = s->cur_if;
    m->if_line = s->if_line;
    m->group = group;
    m->spec_code = spec_code;
    m->dimen = dimen;
    m->ordinal = ordinal;
    m->ok = !s->have_after_token && !s->cmp.on && s->scanner_status == SCAN_NORMAL && !s->force_eof;
    c->nmarks += 1;
    box_watch_update(s, c);
}

/* The record of the box that has just been packaged (mark m, the innermost), if it can be one: false when it cannot. */
/* Whether the box of mark `k` can keep a record, as far as its pieces do not say: the scanner, the conditionals and the input it read
 * and left (box_memo_make). */
static bool box_memo_possible(Rec *R, const BoxMark *m, uint32_t k, const char **why) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    if (!m->ok || s->cur_box == NULL || m->low == 0) {
        *why = "scanner at the start or no box";
        return false;
    }
    if (s->cond_length != m->cond_length || s->box_cond_low < m->cond_length || s->if_limit != m->if_limit || s->cur_if != m->cur_if ||
        s->if_line != m->if_line || s->cond_read_count != m->cond_read_count) {
        *why = "conditionals";              /* (also: it looked at the depth or the type of a conditional open where it began, 5.49) */
        return false;
    }
    if (s->have_after_token || s->cmp.on || s->scanner_status != SCAN_NORMAL || s->force_eof) {
        *why = "scanner at the end";
        return false;
    }
    /* the input: the lowest level found there that the box read, and those it popped above it */
    size_t t = m->low - 1;
    if (t >= s->input_length) {
        *why = "no level";
        return false;
    }
    size_t npop = 0;
    for (size_t i = m->pop0; i < c->npopped; ++i) {
        const BoxPopped *p = &c->popped[i];
        if ((p->mask & ((uint32_t)1 << k)) == 0) {
            continue;
        }
        if (p->file || box_template(p->lv.token_type)) {
            *why = "a popped file or template";
            return false;
        }
        npop += 1;
    }
    if (npop != m->depth - m->low) {
        *why = "popped count";
        return false;
    }
    for (size_t i = m->low; i < s->input_length; ++i) {
        const InputLevel *l = &s->input[i];
        if (l->kind != LV_TOKENS || box_template(l->token_type)) {
            *why = "a file or template left";
            return false;
        }
    }
    const InputLevel *tl = &s->input[t];
    if (tl->kind == LV_FILE) {
        if ((long)t != m->file_slot || tl->eof_seen || tl->name_code != 20 || tl->position < m->f_position || tl->position > tl->length) {
            *why = "the file it read";
            return false;
        }
    } else if (box_template(tl->token_type) || m->index[t] > tl->index) {
        *why = "the level it read";
        return false;
    }
    return true;
}

/* The record of the box of mark `k`, which has just ended, when it can have one (box_memo_possible, and its pieces print nothing, write
 * no file and have no flag but those body_apply replays). */
static bool box_memo_make(Rec *R, const BoxMark *m, uint32_t k, BoxMemo *out, const char **why) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    memset(out, 0, sizeof *out);
    if (!box_memo_possible(R, m, k, why)) {
        return false;
    }
    for (size_t p = m->piece0; p < c->npieces; ++p) {
        const Body *b = c->pieces[p];
        int other_flags = b->flags & ~(F_RESETS_ERRORS | F_USES_LINE | F_SAVE_LINE);   /* (these replay as in body_apply) */
        if (b->ntr != 0 || b->nvops != 0 || other_flags != 0 || b->has_dreport || b->hist_floor != 0) {
            *why = "a piece prints, writes a file or has a flag";
            return false;
        }
    }
    size_t t = m->low - 1;
    size_t npop = 0;
    for (size_t i = m->pop0; i < c->npopped; ++i) {
        if ((c->popped[i].mask & ((uint32_t)1 << k)) != 0) {
            npop += 1;
        }
    }
    const InputLevel *tl = &s->input[t];
    out->above = npop + 1;
    out->orig = xcalloc(out->above, sizeof *out->orig);
    if (tl->kind == LV_FILE) {
        out->file = true;
        BoxFile *f = &out->bf;
        f->loc = m->f_loc;
        f->limit = m->f_limit;
        f->rel_lines = tl->serial == c->anchor_serial && t == c->anchor;
        long base = 0;
        if (f->rel_lines) {
            base = c->unit_line;
        }
        f->line_number = m->f_line_number - base;
        f->state = m->f_state;
        f->position = m->f_position;
        f->same_line = tl->position == m->f_position && tl->line_number == m->f_line_number && tl->loc >= m->f_loc;
        long window_end = m->f_limit;
        f->peek_to_limit = true;
        if (f->same_line && tl->loc + BOX_PEEK < m->f_limit) {
            window_end = tl->loc + BOX_PEEK;
            f->peek_to_limit = false;
        }
        size_t n = 0;
        if (m->f_loc <= window_end) {
            n = (size_t)(window_end - m->f_loc + 1);
        }
        f->nrest = n;
        f->rest = xmalloc(n + 1);
        if (n > 0) {
            memcpy(f->rest, m->f_rest, n);
        }
        size_t nb = tl->position - m->f_position;
        f->bytes = xmalloc(nb + 1);
        if (nb > 0) {
            memcpy(f->bytes, tl->data + m->f_position, nb);
        }
        f->end_position = tl->position;
        f->end_loc = tl->loc;
        f->end_limit = tl->limit;
        f->end_line_number = tl->line_number - base;
        f->end_state = tl->state;
        size_t ne = 0;
        if (tl->limit >= 0) {
            ne = (size_t)tl->limit + 1;
        }
        f->end_line = xmalloc(ne + 1);
        if (ne > 0) {
            memcpy(f->end_line, tl->line, ne);
        }
    } else {
        box_level_take(s, tl, &out->orig[0]);
        out->orig[0].index = m->index[t];
        out->orig[0].end = tl->index;
    }
    /* the popped levels, from the lowest up (they were popped from the top down) */
    size_t at = out->above;
    for (size_t i = m->pop0; i < c->npopped; ++i) {
        BoxPopped *p = &c->popped[i];
        if ((p->mask & ((uint32_t)1 << k)) == 0) {
            continue;
        }
        at -= 1;
        BoxLevel *o = &out->orig[at];
        box_level_copy(o, &p->lv);
        o->index = m->index[p->slot];
        o->end = o->count;
    }
    /* the levels it left */
    out->nleft = s->input_length - m->low;
    out->left = xcalloc(out->nleft + 1, sizeof *out->left);
    for (size_t i = 0; i < out->nleft; ++i) {
        box_level_take(s, &s->input[m->low + i], &out->left[i]);
    }
    /* the pieces, and the first writes each logged */
    out->piece0 = m->piece0;
    out->npieces = (uint32_t)(c->npieces - m->piece0);
    out->raw_start = xmalloc((out->npieces + 1) * sizeof *out->raw_start);
    size_t nraw = 0;
    for (size_t p = m->piece0; p < c->npieces; ++p) {
        nraw += c->pw1[p] - c->pw0[p];
    }
    out->raw = xmalloc((nraw + 1) * sizeof *out->raw);
    uint32_t r = 0;
    for (uint32_t p = 0; p < out->npieces; ++p) {
        out->raw_start[p] = r;
        size_t q = m->piece0 + p;
        for (size_t i = c->pw0[q]; i < c->pw1[q]; ++i) {
            out->raw[r].cell = c->wlog[i].cell;
            out->raw[r].blind = c->wlog[i].blind;
            out->raw[r].dropped = c->wlog[i].dropped;
            r += 1;
        }
    }
    out->raw_start[out->npieces] = r;
    out->ordinal = m->ordinal;
    out->at = m->at;
    out->sync_cs_at = m->sync_cs_at;
    out->end_cs_at = s->sync_cs_at;
    out->inner = c->box_ordinal - m->ordinal - 1;
    out->group = m->group;
    out->spec_code = m->spec_code;
    out->dimen = m->dimen;
    out->box = node_retain(s->cur_box);
    return true;
}

/* What the old timeline had in a cell where the box began, for a cell the box's own pieces had not written yet: what the old unit's
 * pieces before the box left in it, else what the old timeline had where the unit began (D says where that differs from this timeline;
 * where it does not, this timeline's value where the unit began: the first entry of the raw record, or the cell as it is now). */

void box_old_value(Rec *R, const BoxOld *o, Cell cell, Value *v, uint32_t *l) {
    if (vmap_get(&o->prefix, cell, v, l)) {
        return;
    }
    DEnt *e = d_find(&R->d, cell);
    if (e != NULL) {
        *v = e->ov;
        *l = e->ol;
        return;
    }
    if (vmap_get(&o->start, cell, v, l)) {
        return;
    }
    *v = cell_peek(R->s, cell);
    *l = level_peek(R->s, cell);
}

/* Whether the pieces of record `m` of old unit `tw` read here what they read there (the save stack and the scalars included). */
static bool box_fits_pieces(Rec *R, const Unit *tw, const BoxMemo *m, const char **why) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    if (m->npieces == 0) {
        return true;
    }
    const Body *first = tw->pc[m->piece0].body;
    Scal now = scal_now(s);
    if (now.parens != first->in.parens || now.align != first->in.align || now.depth != first->in.depth || now.group != first->in.group) {
        *why = "scalars";
        return false;
    }
    /* a piece that looked at a line number, or whose save stack holds the line of a group, runs again when the unit has moved */
    if (c->unit_line != tw->line) {
        for (uint32_t p = 0; p < m->npieces; ++p) {
            const Body *b = tw->pc[m->piece0 + p].body;
            if ((b->flags & (F_USES_LINE | F_SAVE_LINE)) != 0) {
                *why = "line numbers moved";
                return false;
            }
        }
    }
    /* a line mark a piece made names the line it was made on: its id must name that line here, as in reusable_why */
    for (uint32_t p = 0; p < m->npieces; ++p) {
        const Body *b = tw->pc[m->piece0 + p].body;
        for (uint32_t i = 0; i < b->nmade; ++i) {
            Value expected = (Value)(c->unit_line + b->made[i].offset) + 1;
            if (b->made[i].absolute) {
                expected = (Value)b->made[i].offset + 1;
            }
            if (cell_peek(s, CELL(REGION_LINE, b->made[i].id)) != expected) {
                *why = "a line mark would name another line";
                return false;
            }
        }
    }
    /* the save stack, piece by piece, on a copy of its top */
    size_t lowest = s->save_length;
    for (uint32_t p = 0; p < m->npieces; ++p) {
        const Body *b = tw->pc[m->piece0 + p].body;
        if (b->low < lowest) {
            lowest = b->low;
        }
    }
    size_t simcap = s->save_length - lowest + 16;
    SaveEntry *sim = xmalloc(simcap * sizeof *sim);
    size_t simlen = s->save_length;
    for (size_t i = lowest; i < s->save_length; ++i) {
        sim[i - lowest] = s->save[i];
    }
    bool ok = true;
    for (uint32_t p = 0; p < m->npieces && ok; ++p) {
        const Body *b = tw->pc[m->piece0 + p].body;
        if (simlen != (size_t)b->low + b->nstart) {
            ok = false;
            break;
        }
        for (uint32_t i = 0; i < b->nstart; ++i) {
            if (!entry_equal(&sim[b->low + i - lowest], &b->sstart[i], (b->flags & F_SAVE_LINE) != 0)) {
                ok = false;
                break;
            }
        }
        simlen = b->low;
        for (uint32_t i = 0; i < b->nend && ok; ++i) {
            size_t at = simlen - lowest;
            if (at >= simcap) {
                simcap = at * 2 + 16;
                sim = xrealloc(sim, simcap * sizeof *sim);
            }
            sim[at] = b->send[i];
            simlen += 1;
        }
    }
    free(sim);
    if (!ok) {
        *why = "save stack";
        return false;
    }
    /* the reads */
    BoxOld *o = &c->bold;
    if (m->piece0 < o->np) {
        vmap_free(&o->prefix);
        o->np = 0;
    }
    for (uint32_t p = o->np; p < m->piece0; ++p) {
        const Body *b = tw->pc[p].body;
        for (uint32_t i = 0; i < b->nwrites; ++i) {
            vmap_put(&o->prefix, b->writes[i].cell, b->writes[i].new_v, b->writes[i].new_l, false);
        }
    }
    o->np = m->piece0;
    for (size_t i = o->nw; i < c->nw; ++i) {
        vmap_put(&o->start, c->wlog[i].cell, c->wlog[i].value, c->wlog[i].level, true);
    }
    o->nw = c->nw;
    CSet written = {0};
    VMap written_v = {NULL, NULL, NULL, 0, 0};    /* the same cells with the values the pieces write (5.51) */
    if (FAULT(FAULT_BOXREAD)) {
        ok = false;                         /* fault: the reads of a box record are not tested (see below) */
    }
    for (uint32_t p = 0; p < m->npieces && ok; ++p) {
        const Body *b = tw->pc[m->piece0 + p].body;
        for (uint32_t i = 0; i < b->nreads; ++i) {
            uint64_t key = b->reads[i];
            Cell cell = (Cell)((key & ~READ_FLAGS) >> 1);
            if (cset_has(&written, cell)) {
                continue;
            }
            Value ov;
            uint32_t ol;
            box_old_value(R, o, cell, &ov, &ol);
            Value cv = cell_peek(s, cell);
            if (key & READ_KIND) {
                if (cv != ov && !meaning_kind_plain(cv)) {
                    ok = false;
                }
            } else if (key & READ_SKIP) {
                if (cv != ov && !meaning_kind_skip(cv)) {
                    ok = false;
                }
            } else if (key & READ_CMP) {
                if (cv != ov) {
                    ok = false;
                }
            } else if (key & READ_PROJ) {
                /* (the records are tested below) */
            } else if (key & READ_FSIZE) {
                if (file_size_of(s, cv) != file_size_of(s, ov)) {
                    ok = false;
                }
            } else if (key & 1) {
                if (level_peek(s, cell) != ol) {
                    ok = false;
                }
            } else if (cv != ov) {
                ok = false;
            }
            if (!ok) {
                if (trace_on) {
                    trace_cell(s, "  box read of", cell, " has another value");
                    fprintf(stderr, "    (key kind %d, piece %u: now %lld level %u, then %lld level %u)\n", (int)((key >> 40) & 3) * 2 + (int)(key & 1), (unsigned)p,
                            (long long)cv, (unsigned)level_peek(s, cell), (long long)ov, (unsigned)ol);
                }
                break;
            }
        }
        if (ok && b->nproj > 0) {
            /* a macro an earlier piece of the box wrote holds that write where this piece reads it, as in the old timeline; a record
             * that must be worked out again on it is refused (projs_hold bans the cells in `written`) */
            ProjWhere where;
            where.R = R;
            where.box = o;
            where.earlier = &written_v;
            if (!projs_hold(&where, b, &written)) {
                ok = false;
            }
        }
        for (uint32_t i = 0; i < b->nwrites; ++i) {
            cset_add(&written, b->writes[i].cell);
            vmap_put(&written_v, b->writes[i].cell, b->writes[i].new_v, b->writes[i].new_l, false);
        }
    }
    free(written.k);
    vmap_free(&written_v);
    if (FAULT(FAULT_BOXREAD)) {
        return true;
    }
    if (!ok) {
        *why = "a read";
    }
    return ok;
}

/* Whether the input stack holds, at its top, what record `m` read of it. */
static bool box_fits_input(const TexState *s, const BoxMemo *m, long unit_line) {
    if (s->input_length < m->above) {
        return false;
    }
    size_t base = s->input_length - m->above;
    for (size_t i = 1; i < m->above; ++i) {
        if (!box_level_fits(s, &s->input[base + i], &m->orig[i])) {
            return false;
        }
    }
    const InputLevel *l = &s->input[base];
    if (!m->file) {
        return box_level_fits(s, l, &m->orig[0]);
    }
    const BoxFile *f = &m->bf;
    if (l->kind != LV_FILE || l->name_code != 20 || l->eof_seen) {
        return false;
    }
    long line_base = 0;
    if (f->rel_lines) {
        line_base = unit_line;
    }
    if (l->loc != f->loc || l->state != f->state || l->line_number - line_base != f->line_number || l->position != f->position) {
        return false;
    }
    if (f->peek_to_limit) {
        if (l->limit != f->limit) {
            return false;
        }
    } else if (l->limit < f->loc + (long)f->nrest) {
        return false;
    }
    if (f->nrest > 0 && memcmp(l->line + f->loc, f->rest, f->nrest) != 0) {
        return false;
    }
    size_t nb = f->end_position - f->position;
    if (l->length < f->end_position) {
        return false;
    }
    if (nb > 0 && memcmp(l->data + f->position, f->bytes, nb) != 0) {
        return false;
    }
    return true;
}

/* A body for this timeline: the old one when the cells it writes hold here what they held there before it ran, else a copy whose writes
 * begin from the values here (a write that did not read the cell first may begin from another value). */
static Body *box_body_here(Rec *R, Body *b) {
    TexState *s = R->s;
    bool same = true;
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        const WriteRec *w = &b->writes[i];
        if (cell_peek(s, w->cell) != w->old_v || level_peek(s, w->cell) != w->old_l) {
            same = false;
            break;
        }
    }
    if (same) {
        b->refs += 1;
        return b;
    }
    Body *n = rheap_alloc(sizeof *n);
    *n = *b;
    n->refs = 1;
    n->mark = 0;
    n->fscan_reads = NULL;              /* (its own reads: body_reads_files works it out for them) */
    n->cfilter = NULL;                  /* (and its own filter, made below) */
    n->reads = rec_reads_retain(b->reads);     /* (the same reads: the pooled array is shared, 5.78) */
    n->writes = body_array(b->nwrites, sizeof *n->writes);
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        WriteRec w = b->writes[i];
        w.old_v = cell_peek(s, w.cell);
        w.old_l = level_peek(s, w.cell);
        if (cell_relative(w.cell)) {
            w.new_v = rec_fold(R, b, i, w.old_v);      /* (a count adds what it added there: a box record makes no appends) */
        }
        n->writes[i] = w;
        toktab_rec_retain(s, val_tok(s, w.cell, w.old_v));
        toktab_rec_retain(s, val_tok(s, w.cell, w.new_v));
    }
    n->sstart = body_array(b->nstart, sizeof *n->sstart);
    for (uint32_t i = 0; i < b->nstart; ++i) {
        n->sstart[i] = b->sstart[i];
        rec_retain_entry(s, &n->sstart[i]);
    }
    n->send = body_array(b->nend, sizeof *n->send);
    for (uint32_t i = 0; i < b->nend; ++i) {
        n->send[i] = b->send[i];
        rec_retain_entry(s, &n->send[i]);
    }
    n->tr = NULL;
    n->ntr = 0;
    n->vops = NULL;
    n->nvops = 0;
    n->script = NULL;
    n->sline = NULL;
    n->nscript = 0;
    n->cslot = NULL;
    n->nadmit = 0;
    body_made(n, b->made, b->nmade);
    n->cmps = body_array(b->ncmp, sizeof *n->cmps);
    if (b->ncmp > 0) {
        memcpy(n->cmps, b->cmps, b->ncmp * sizeof *n->cmps);
    }
    body_projs(n, b->projs, b->nproj, b->ptok);
    n->dreport = NULL;
    n->ndreport = 0;
    return n;
}

static void cmp_push(Cur *c, const CmpRec *r) {
    if (c->ncmp == c->cmpcap) {
        c->cmpcap = c->cmpcap * 2 + 16;
        c->cmps = xrealloc(c->cmps, c->cmpcap * sizeof *c->cmps);
    }
    c->cmps[c->ncmp] = *r;
    c->ncmp += 1;
}

/* Applies record `m` of old unit `tw` here: its pieces become pieces of the unit being executed (their reads and first writes join the
 * raw record, as if they had run), the input stack is put where the box left it, and its box is the box. */
static void box_apply(Rec *R, const Unit *tw, const BoxMemo *m) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    /* A box that wrote \pdflastlink's cell made a link (or numbered one): that is the last link now, and it is in the box, finished,
     * and not made by this run, so the paragraph's link is forgotten (pdf_last_link). A box that made none leaves it. The same for
     * \pdflastannot's cell and the paragraph's annotation (pdf_last_annot). */
    for (uint32_t i = 0; i < m->raw_start[m->npieces]; ++i) {
        if (m->raw[i].cell == CELL(REGION_PSEUDO, PS_LASTLINK) && !FAULT(FAULT_LINKPEND)) {
            s->link_unnumbered = NULL;
        }
        if (m->raw[i].cell == CELL(REGION_PSEUDO, PS_LASTANNOT) && !FAULT(FAULT_ANNOTPEND)) {
            s->annot_unnumbered = NULL;
        }
    }
    for (uint32_t p = 0; p < m->npieces; ++p) {
        Body *b = tw->pc[m->piece0 + p].body;
        size_t w0 = c->nw;
        for (uint32_t i = m->raw_start[p]; i < m->raw_start[p + 1]; ++i) {
            const BoxRaw *e = &m->raw[i];
            if (c->nw == c->wcap) {
                c->wcap = c->wcap * 2 + 128;
                c->wlog = xrealloc(c->wlog, c->wcap * sizeof *c->wlog);
            }
            LogOld *w = &c->wlog[c->nw];
            c->nw += 1;
            w->cell = e->cell;
            w->value = cell_peek(s, e->cell);
            w->level = level_peek(s, e->cell);
            w->blind = e->blind;
            w->dropped = e->dropped;
            toktab_rec_retain(s, val_tok(s, w->cell, w->value));
        }
        for (uint32_t i = 0; i < b->nreads; ++i) {
            push_read(R, b->reads[i]);
        }
        for (uint32_t i = 0; i < b->ncmp; ++i) {
            cmp_push(c, &b->cmps[i]);
        }
        for (uint32_t i = 0; i < b->nproj; ++i) {
            proj_push(c, &b->projs[i], b->ptok);
        }
        for (uint32_t i = 0; i < b->nmade; ++i) {
            if (c->nmade == c->madecap) {
                c->madecap = c->madecap * 2 + 16;
                c->made = xrealloc(c->made, c->madecap * sizeof *c->made);
            }
            c->made[c->nmade] = b->made[i];
            c->nmade += 1;
        }
        Body *here = box_body_here(R, b);
        body_apply(R, here, c->unit_line, NULL);
        /* (what the pieces added to pdfTeX's object counters counts as added by this run: pdf_last_link works out the number of a link
         * made before the box from it) */
        for (uint32_t i = 0; i < here->nwrites; ++i) {
            const WriteRec *w = &here->writes[i];
            if (w->cell == CELL(REGION_PSEUDO, PS_OBJPTR)) {
                s->objects_added += (long)(w->new_v - w->old_v);
            } else if (w->cell == CELL(REGION_PSEUDO, PS_OBJSTM_OBJS)) {
                s->streamed_added += (long)(w->new_v - w->old_v);
            }
        }
        piece_push(c, here, w0, c->nw);
    }
    for (size_t i = 1; i < m->above; ++i) {
        mouth_pop_level(s);
    }
    InputLevel *t = s->input_top;
    if (m->file && m->bf.same_line) {
        t->loc = m->bf.end_loc;             /* (the line is the one in the buffer: only what the box read of it was compared) */
        t->state = m->bf.end_state;
    } else if (m->file) {
        const BoxFile *f = &m->bf;
        size_t ne = 0;
        if (f->end_limit >= 0) {
            ne = (size_t)f->end_limit + 1;
        }
        t->line = xrealloc(t->line, ne + 4);
        if (ne > 0) {
            memcpy(t->line, f->end_line, ne);
        }
        t->loc = f->end_loc;
        t->limit = f->end_limit;
        t->state = f->end_state;
        long base = 0;
        if (f->rel_lines) {
            base = c->unit_line;
        }
        t->line_number = f->end_line_number + base;
        t->position = f->end_position;
    } else {
        t->index += m->orig[0].end - m->orig[0].index;
    }
    for (size_t i = 0; i < m->nleft; ++i) {
        const BoxLevel *l = &m->left[i];
        TokList *list = NULL;
        if (l->list != NULL) {
            list = toklist_retain(l->list);
        }
        mouth_push_copy(s, l->token_type, list, l->one, l->count, l->index, l->macro_name, l->param_count, l->arg_lengths, l->args);
        s->input_top->sync_col = l->sync_col;
    }
    s->sync_cs_at = m->end_cs_at;
    s->cur_box = node_retain(m->box);
}

/* Paranoid mode: a piece made inside a box whose record would have been applied is the record's piece at the same place, compared
 * as it is made (as piece_done compares the pieces of a unit that would have been replayed). */
void box_piece_check(Rec *R, const Body *b) {
    Cur *c = &R->cur;
    for (uint32_t k = 0; k < c->nmarks; ++k) {
        const BoxMemo *e = c->marks[k].expect;
        if (e == NULL || c->marks[k].virt) {
            continue;                       /* (a box whose cut is not made has no piece yet: the piece being made is before it) */
        }
        size_t at = c->npieces - 1 - c->marks[k].piece0;
        if (at >= e->npieces) {
            paranoid_fail(R, (size_t)R->twin, "box record: more pieces than the record has");
            continue;
        }
        const Body *ob = R->units[R->twin].pc[e->piece0 + at].body;
        body_compare(R, (size_t)R->twin, b, ob, c->unit_line, true);
        for (uint32_t i = 0; i < b->nwrites; ++i) {
            cset_add(&c->para_seen, b->writes[i].cell);
        }
        for (uint32_t i = 0; i < ob->nwrites; ++i) {
            cset_add(&c->para_seen, ob->writes[i].cell);
        }
    }
}

/* Paranoid mode: whether a box whose record would have been applied is open. Its pieces are compared with the record's as they are
 * made, against the state then (box_piece_check), so while one is open every cut is made where its box begins (rec_box_begin). */
static bool box_expect_open(const Cur *c) {
    for (uint32_t k = 0; k < c->nmarks; ++k) {
        if (c->marks[k].expect != NULL) {
            return true;
        }
    }
    return false;
}

/* Paranoid mode: the box that ran is what the record that would have been applied says. */
static void box_compare(Rec *R, const Unit *tw, const BoxMemo *x, const BoxMemo *y) {
    size_t j = (size_t)R->twin;
    const Cur *c = &R->cur;
    (void)c;
    (void)tw;
    if (x->npieces != y->npieces) {
        paranoid_fail(R, j, "box record: number of pieces");
    }
    if (!node_equal(x->box, y->box)) {
        paranoid_fail(R, j, "box record: the box");
    }
    if (x->end_cs_at != y->end_cs_at) {
        paranoid_fail(R, j, "box record: the column of a control sequence it left");
    }
    if (x->above != y->above || x->file != y->file || x->nleft != y->nleft) {
        paranoid_fail(R, j, "box record: the input it read or left");
    }
    for (size_t i = 0; i < x->above && i < y->above; ++i) {
        if (i == 0 && x->file) {
            continue;
        }
        size_t a = x->orig[i].end - x->orig[i].index;
        size_t b = y->orig[i].end - y->orig[i].index;
        if (a != b || x->orig[i].token_type != y->orig[i].token_type ||
            (a > 0 && memcmp(box_level_tokens(&x->orig[i]) + x->orig[i].index, box_level_tokens(&y->orig[i]) + y->orig[i].index, a * sizeof(Token)) != 0)) {
            paranoid_fail(R, j, "box record: a level it read");
        }
    }
    if (x->file && (x->bf.end_position != y->bf.end_position || x->bf.end_loc != y->bf.end_loc || x->bf.end_limit != y->bf.end_limit ||
                    x->bf.end_state != y->bf.end_state || x->bf.end_line_number != y->bf.end_line_number)) {
        paranoid_fail(R, j, "box record: where it left the file");
    }
    for (size_t i = 0; i < x->nleft && i < y->nleft; ++i) {
        const BoxLevel *a = &x->left[i];
        const BoxLevel *b = &y->left[i];
        bool same = a->token_type == b->token_type && a->count == b->count && a->index == b->index && a->param_count == b->param_count &&
                    a->sync_col == b->sync_col;
        if (same && a->count > 0) {
            same = memcmp(box_level_tokens(a), box_level_tokens(b), a->count * sizeof(Token)) == 0;
        }
        if (same && a->param_count > 0) {
            size_t total = 0;
            for (int k = 0; k < a->param_count; ++k) {
                same = same && a->arg_lengths[k] == b->arg_lengths[k];
                total += a->arg_lengths[k];
            }
            same = same && (total == 0 || memcmp(a->args, b->args, total * sizeof(Token)) == 0);
        }
        if (!same) {
            paranoid_fail(R, j, "box record: a level it left");
        }
    }
}

/* Where the innermost file stands now, as a box record keeps it (BoxLine). */
static BoxLine box_line_here(const TexState *s, const Cur *c) {
    BoxLine at = {false, 0};
    if (s->input_file == 0) {
        return at;
    }
    size_t slot = s->input_file - 1;
    const InputLevel *lv = &s->input[slot];
    at.line = lv->line_number;
    if (lv->serial == c->anchor_serial && slot == c->anchor) {
        at.rel = true;
        at.line = lv->line_number - c->unit_line;
    }
    return at;
}

/* A record was kept or applied inside every box being recorded: their cuts stay, and the unit keeps its pieces. */
static void box_pin(Cur *c) {
    for (uint32_t k = 0; k < c->nmarks; ++k) {
        c->marks[k].pinned = true;
    }
    c->had_box = true;
}

/* A box's cut has been taken back: the segment that was running where it began goes on, and with it its save-only reads (5.45). Its
 * serial comes back, so that the stamps of the cells it read and wrote say so again; the boxes' segments had serials of their own, above
 * it, which no later segment gets (serial_bump), so a cell only they looked at counts as not looked at in the segment: a read of it is
 * noted again (the piece's sort removes the copy), and a write logged again after the box's own, which comes first in Cur.wlog. A
 * save-only read goes on pending, marked as resumed (sonly_drop_later). The test of an assignment (`compare`) goes on only when the box
 * logged no write of its cell: its end of group asks whether the segment wrote the cell since (the write stamp), which a box's write,
 * stamped with the box's serial, would not say. After the serials wrapped around (every stamp cleared) nothing goes on. */
static void sonly_resume(Rec *R, const BoxMark *m) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    if (m->pre_era != R->serial_era) {
        return;
    }
    s->rec_serial = m->pre_serial;
    for (size_t k = 0; k < m->pre_nsonly; ++k) {
        const SaveOnly *o = &m->pre_sonly[k];
        if (o->compare) {
            bool box_wrote = false;
            for (size_t i = m->box_w0; i < c->nw; ++i) {
                if (c->wlog[i].cell == o->cell) {
                    box_wrote = true;
                    break;
                }
            }
            if (box_wrote) {
                continue;
            }
        }
        if (c->nsonly == c->sonlycap) {
            c->sonlycap = 2 * c->sonlycap + 16;
            c->sonly = xrealloc(c->sonly, c->sonlycap * sizeof *c->sonly);
        }
        c->sonly[c->nsonly] = *o;
        c->sonly[c->nsonly].resumed = true;
        c->nsonly += 1;
    }
}

/* The box of mark `m` has ended and leaves no record, and none was kept inside it: its cut is taken back. The pieces made since the
 * segment that was running where it began (that segment's piece, if it made one, and the box's) are dropped, and that segment runs
 * on, as if the box had never been cut out: the raw record (reads, first writes, transcript, operations) is kept for the unit from its
 * start, and a segment is a range of it. What a piece took out of the segment is put back: the save entries it found below where the
 * segment began (the first piece that found each one found it as it was, since a piece that pops an entry below where it began
 * captures it), and its flags and history floor, and its save-only reads still pending (sonly_resume). Paranoid mode compares each piece as
 * it is made and keeps every cut. */
static void box_reopen(Rec *R, const BoxMark *m) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    size_t first = m->piece0;
    if (m->pre_made) {
        first -= 1;
    }
    size_t s0 = m->pre_seg.s0;
    size_t lowest = s0;
    UFlags f = m->pre_f;
    int floor = m->pre_floor;
    for (size_t p = first; p < c->npieces; ++p) {
        const Body *b = c->pieces[p];
        if (b->low < lowest) {
            lowest = b->low;
        }
        f.line = f.line || (b->flags & F_USES_LINE) != 0;
        f.saveline = f.saveline || (b->flags & F_SAVE_LINE) != 0;
        f.hist = f.hist || (b->flags & F_HISTORY) != 0;
        f.errors = f.errors || (b->flags & F_ERRORS) != 0;
        f.resets = f.resets || (b->flags & F_RESETS_ERRORS) != 0;
        f.fired = f.fired || (b->flags & F_FIRED) != 0;
        if (b->hist_floor > floor) {
            floor = b->hist_floor;
        }
    }
    for (size_t i = 0; i < c->nscap; ++i) {
        rec_release_entry(s, &c->scap[i]);
    }
    c->nscap = 0;
    size_t n = s0 - lowest;
    if (n > c->scapcap) {
        c->scapcap = n + 32;
        c->scap = xrealloc(c->scap, c->scapcap * sizeof *c->scap);
    }
    bool *have = xcalloc(n + 1, sizeof *have);
    for (size_t p = first; p < c->npieces; ++p) {
        const Body *b = c->pieces[p];
        for (uint32_t i = 0; i < b->nstart; ++i) {
            size_t at = (size_t)b->low + i;
            if (at >= s0 || have[at - lowest]) {
                continue;
            }
            size_t k = s0 - 1 - at;             /* (scap holds the entries in the order they were popped: from the top down) */
            c->scap[k] = b->sstart[i];
            rec_retain_entry(s, &c->scap[k]);
            have[at - lowest] = true;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        if (!have[i]) {
            tex_fatal(s, "internal error: a save entry below a box's segment was not found when its cut was taken back");
        }
    }
    free(have);
    c->nscap = n;
    c->slow = lowest;
    for (size_t p = first; p < c->npieces; ++p) {
        body_release(R, c->pieces[p]);
    }
    c->npieces = first;
    c->seg = m->pre_seg;
    c->tr_dest = -1;                        /* (the next character says its destination again) */
    c->nsonly = 0;
    flags_put(s, f);
    s->hist_floor = floor;
    sonly_resume(R, m);
}

/* ---- cuts made when they are needed (5.46) ----
 *
 * Where a box begins, the running segment ends and the box's begins (seg_end, seg_begin), but the piece of the segment that ended is
 * only begun: what is made from the state there is made (piece_head: the save stack, the scalars, the flags), and the rest, made from
 * the raw record (its reads sorted, its writes, transcript and file operations), waits. Most boxes keep no record (1,889 of 3,079 on
 * the thesis), and for those the cut is forgotten (cut_merge) when the box ends with fewer reads and writes than BOX_KEEP_MIN noted
 * (an upper bound of what its pieces would hold), without any piece made; before this, the piece was made and taken back
 * (box_reopen) and the reads of the segment were sorted again at the next box. The cut is made (cut_make) when a piece must be made
 * after it: a box that may keep a record ends, a record is applied, the page builder runs, the unit ends. Then the cuts of every
 * box open are made, outermost first, so that pieces stay in order. The writes of a piece made after its end are compared with the
 * values the cells had at its end: the value logged by the first write after the cut (the cut began a segment, so every cell written
 * since was logged again with the value it had there), else the value now. Paranoid mode makes the reads and writes at the cut as
 * well (`shadow`) and stops if the two differ; it compares the piece with the old unit's there, and makes every cut. */

/* The values that the cells written in the wlog entries [w0, w1) had at w1: those logged again from w1 on (the first time). */
static void values_at(const Cur *c, size_t w0, size_t w1, VMap *at) {
    CSet written = {0};
    for (size_t i = w0; i < w1; ++i) {
        cset_add(&written, c->wlog[i].cell);
    }
    if (written.count == 0) {
        free(written.k);
        return;
    }
    for (size_t i = w1; i < c->nw; ++i) {
        const LogOld *w = &c->wlog[i];
        if (cset_has(&written, w->cell)) {
            vmap_put(at, w->cell, w->value, w->level, true);
        }
    }
    free(written.k);
}

/* Paranoid mode: the parts of piece `b` made after its cut are those `shadow` made at the cut. */
static void shadow_compare(Rec *R, const Body *b, const Body *shadow) {
    TexState *s = R->s;
    bool same = b->nreads == shadow->nreads && b->nwrites == shadow->nwrites && b->nmade == shadow->nmade && b->ncmp == shadow->ncmp && b->nproj == shadow->nproj &&
                b->ntr == shadow->ntr && b->nvops == shadow->nvops;
    if (same && b->nreads > 0) {
        same = memcmp(b->reads, shadow->reads, b->nreads * sizeof *b->reads) == 0;
    }
    for (uint32_t i = 0; i < b->nwrites && same; ++i) {
        const WriteRec *x = &b->writes[i];
        const WriteRec *y = &shadow->writes[i];
        same = x->cell == y->cell && x->old_v == y->old_v && x->old_l == y->old_l && x->new_v == y->new_v && x->new_l == y->new_l;
    }
    if (same && b->ntr > 0) {
        same = memcmp(b->tr, shadow->tr, b->ntr) == 0;
    }
    if (!same) {
        tex_fatal(s, "internal error: a piece made after its cut differs from the piece made at the cut");
    }
}

/* Makes the piece of the segment `pre_seg` .. `cut` whose head is *pre (and, in paranoid mode, *shadow its reads and writes made at
 * the cut) and puts it after the unit's pieces; true when it was not empty. */
static bool cut_piece(Rec *R, Body **pre, Body **shadow, const Seg *pre_seg, const Seg *cut) {
    Cur *c = &R->cur;
    Body *b = *pre;
    *pre = NULL;
    VMap at = {0};
    values_at(c, pre_seg->w, cut->w, &at);
    piece_fill(R, b, pre_seg, cut, &at);
    vmap_free(&at);
    if (*shadow != NULL) {
        shadow_compare(R, b, *shadow);
        body_release(R, *shadow);
        *shadow = NULL;
    }
    if (piece_empty(b)) {
        body_release(R, b);
        return false;
    }
    piece_push(c, b, pre_seg->w, cut->w);
    box_piece_check(R, b);                  /* (paranoid mode compared it with the old unit's piece at the cut: piece_para) */
    return true;
}

/* The cut where the box of mark `m` began is made. */
static void cut_make(Rec *R, BoxMark *m) {
    Cur *c = &R->cur;
    m->pre_made = cut_piece(R, &m->pre, &m->shadow, &m->pre_seg, &m->cut);
    m->piece0 = (uint32_t)c->npieces;
    m->virt = false;
}

/* The cuts of the boxes open are made, outermost first. */
void cuts_make(Rec *R) {
    Cur *c = &R->cur;
    for (uint32_t k = 0; k < c->nmarks; ++k) {
        if (c->marks[k].virt) {
            cut_make(R, &c->marks[k]);
        }
    }
}

/* The box of mark `m`, whose cut was not made, has ended and keeps no record, and none was kept or applied inside it: the cut is
 * forgotten, and the segment that was running where it began runs on, as box_reopen does for a cut that was made: the flags and the
 * history floor of both, and the save entries that segment captured below where it began, followed by those the box's segment
 * captured below the lowest of them (the entries above it there were pushed after the segment began: not its inputs), and its
 * save-only reads still pending (sonly_resume). */
static void cut_merge(Rec *R, BoxMark *m) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    Body *pre = m->pre;
    m->pre = NULL;
    UFlags f = flags_or(m->pre_f, flags_take(s));
    int floor = m->pre_floor;
    if (s->hist_floor > floor) {
        floor = s->hist_floor;
    }
    size_t s0 = m->pre_seg.s0;
    size_t pre_low = pre->low;
    if (pre->nstart != s0 - pre_low || c->nscap != m->cut.s0 - c->slow || m->cut.s0 < pre_low) {
        tex_fatal(s, "internal error: the save entries of a box's cut do not join");
    }
    size_t lowest = pre_low;
    if (c->slow < lowest) {
        lowest = c->slow;
    }
    size_t n = s0 - lowest;
    SaveEntry *merged = xmalloc((n + 1) * sizeof *merged);      /* (from the top down, as scap) */
    for (size_t i = pre_low; i < s0; ++i) {
        merged[s0 - 1 - i] = pre->sstart[i - pre_low];         /* the holds move over */
    }
    pre->nstart = 0;
    for (size_t k = 0; k < c->nscap; ++k) {
        size_t at = m->cut.s0 - 1 - k;
        if (at < pre_low) {
            merged[s0 - 1 - at] = c->scap[k];                   /* the hold moves over */
        } else {
            rec_release_entry(s, &c->scap[k]);
        }
    }
    if (n > c->scapcap) {
        c->scapcap = n + 32;
        c->scap = xrealloc(c->scap, c->scapcap * sizeof *c->scap);
    }
    if (n > 0) {
        memcpy(c->scap, merged, n * sizeof *merged);
    }
    free(merged);
    c->nscap = n;
    c->slow = lowest;
    /* the destination warnings the segment before the cut took go back, unless the unit printed others since (the later ones are
     * the ones the piece takes: body_dreport) */
    if (pre->has_dreport && !c->has_dreport) {
        rec_note_dest_report(s, pre->dreport, pre->ndreport);
    }
    body_release(R, pre);
    c->seg = m->pre_seg;
    c->tr_dest = -1;                        /* (the next character says its destination again) */
    c->nsonly = 0;
    flags_put(s, f);
    s->hist_floor = floor;
    sonly_resume(R, m);
}

/* begin_box, after the box's group has begun and before its list: the box gets pieces of its own, and in a unit executed again a record
 * of it from the last build is applied when it fits. */
bool rec_box_begin(TexState *s, int group, long spec_code, long dimen) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open || R->cur.in_g || R->cur.gonly) {
        return false;
    }
    Cur *c = &R->cur;
    if (s->nest_len + 1 > BOX_CUT_DEPTH || c->nmarks == BOX_STACK_MAX) {
        return false;
    }
    Seg pre_seg = c->seg;
    uint32_t pre_serial = s->rec_serial;
    size_t pre_nsonly = c->nsonly;
    SaveOnly *pre_sonly = NULL;                 /* (most boxes begin with none pending) */
    if (pre_nsonly > 0) {
        pre_sonly = xmalloc(pre_nsonly * sizeof *pre_sonly);
        memcpy(pre_sonly, c->sonly, pre_nsonly * sizeof *pre_sonly);
    }
    size_t box_w0 = c->nw;
    seg_end(R);
    UFlags pre_f = c->segf;
    int pre_floor = c->segfloor;
    Body *pre = piece_head(R);              /* (the rest of the piece is made when the cut is: cut_make) */
    Body *shadow = NULL;
    if (R->paranoid) {
        /* the reads and writes made here, compared with those made later; and the piece compared with the old unit's now, before
         * the box's segment begins (para_begin_seg) */
        shadow = xcalloc(1, sizeof *shadow);
        shadow->refs = 1;
        Seg here = seg_here(R, false);
        piece_fill(R, shadow, &pre_seg, &here, NULL);
        Body view = *pre;
        view.reads = shadow->reads;
        view.nreads = shadow->nreads;
        view.writes = shadow->writes;
        view.nwrites = shadow->nwrites;
        view.made = shadow->made;
        view.nmade = shadow->nmade;
        view.cmps = shadow->cmps;
        view.ncmp = shadow->ncmp;
        view.projs = shadow->projs;
        view.nproj = shadow->nproj;
        view.ptok = shadow->ptok;
        view.nptok = shadow->nptok;
        view.tr = shadow->tr;
        view.ntr = shadow->ntr;
        view.vops = shadow->vops;
        view.nvops = shadow->nvops;
        if (!piece_empty(&view)) {
            piece_para(R, &view);
        }
    }
    seg_begin(R, false);
    Seg cut = c->seg;
    if (R->paranoid) {
        c->had_box = true;                  /* (paranoid mode compares pieces as they are made: it keeps every cut, see box_reopen) */
    }
    uint32_t ordinal = c->box_ordinal;
    c->box_ordinal += 1;
    const BoxMemo *expect = NULL;
    if (R->warm && R->twin >= 0) {
        const Unit *tw = &R->units[R->twin];
        const BoxMemo *m = NULL;
        if (tw->boxes != NULL) {
            for (uint32_t i = 0; i < tw->boxes->n; ++i) {
                if (tw->boxes->m[i].ordinal == ordinal) {
                    m = &tw->boxes->m[i];
                    break;
                }
            }
        }
        if (m != NULL) {
            R->st.boxes_tried += 1;
            const char *why = NULL;
            bool fits = m->group == group && m->spec_code == spec_code && m->dimen == dimen;
            if (!fits) {
                why = "another box";
            }
            if (fits && (s->have_after_token || s->cmp.on || s->scanner_status != SCAN_NORMAL || s->force_eof)) {
                fits = false;
                why = "the state of the scanner";
            }
            BoxLine here = box_line_here(s, c);
            if (fits && (here.rel != m->at.rel || here.line != m->at.line) && !FAULT(FAULT_BOXLINE)) {
                fits = false;
                why = "the line it begins on";
            }
            if (fits && s->sync_cs_at != m->sync_cs_at && !FAULT2(FAULT2_BOXCOL)) {
                fits = false;
                why = "the column of the control sequence it is made by";     /* (its glyphs' columns: cursor sync, 5.91) */
            }
            if (fits && !box_fits_input(s, m, c->unit_line)) {
                fits = false;
                why = "the input";
            }
            if (fits && !box_fits_pieces(R, tw, m, &why)) {
                fits = false;
            }
            if (trace_on) {
                if (fits) {
                    fprintf(stderr, "  box %u of the unit: its record applies (%u pieces)\n", (unsigned)ordinal, (unsigned)m->npieces);
                } else {
                    fprintf(stderr, "  box %u of the unit: its record does not apply (%s)\n", (unsigned)ordinal, why);
                }
            }
            if (fits) {
                if (R->paranoid) {
                    expect = m;
                } else {
                    cuts_make(R);
                    cut_piece(R, &pre, &shadow, &pre_seg, &cut);
                    uint32_t piece0 = (uint32_t)c->npieces;
                    box_apply(R, tw, m);
                    seg_begin(R, false);
                    /* the unit keeps the record for the next build, and those of the boxes inside it; their ordinals are used up */
                    for (uint32_t i = 0; i < tw->boxes->n; ++i) {
                        const BoxMemo *x = &tw->boxes->m[i];
                        if (x->ordinal < m->ordinal || x->ordinal > m->ordinal + m->inner) {
                            continue;
                        }
                        BoxMemo kept;
                        box_memo_copy(&kept, x, piece0 + (x->piece0 - m->piece0));
                        boxset_add(c, &kept);
                    }
                    c->box_ordinal += m->inner;
                    box_pin(c);
                    R->st.boxes_applied += 1;
                    free(pre_sonly);
                    return true;
                }
            }
        }
    }
    box_mark_push(R, group, spec_code, dimen, ordinal);
    BoxMark *mark = &c->marks[c->nmarks - 1];
    mark->expect = expect;
    mark->at = box_line_here(s, c);
    mark->sync_cs_at = s->sync_cs_at;
    mark->pre_seg = pre_seg;
    mark->pre_f = pre_f;
    mark->pre_floor = pre_floor;
    mark->pre_made = false;
    mark->pre_serial = pre_serial;
    mark->pre_era = R->serial_era;
    mark->pre_sonly = pre_sonly;
    mark->pre_nsonly = pre_nsonly;
    mark->box_w0 = box_w0;
    mark->pinned = false;
    mark->virt = true;
    mark->pre = pre;
    mark->cut = cut;
    mark->shadow = shadow;
    if (R->paranoid && box_expect_open(c)) {
        cuts_make(R);
    }
    return false;
}

/* package, after the box has been packaged: the box's last piece ends, and its record is kept when it can be one. */
void rec_box_end(TexState *s, bool adjust_material) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        return;
    }
    Cur *c = &R->cur;
    if (c->nmarks == 0) {
        return;
    }
    uint32_t k = c->nmarks - 1;
    BoxMark *m = &c->marks[k];
    if (m->nest_len != s->nest_len + 1) {
        return;                             /* (a box inside it that was not cut out) */
    }
    bool merged = false;
    uint64_t *sorted = NULL;                /* (the reads of the box's piece, sorted when its size was found) */
    size_t nsorted = 0;
    if (m->virt && !m->pinned && !R->paranoid) {
        /* Whether it would keep a record, without making its piece: the box is one segment, the running one */
        const char *why = NULL;
        size_t noted = (c->nreads - m->cut.r) + (c->nw - m->cut.w);       /* (at least what its piece would hold) */
        if (adjust_material) {
            why = "adjust material";
        } else if (noted < BOX_KEEP_MIN) {
            why = "too small";
        } else if (!box_memo_possible(R, m, k, &why)) {
            /* (why says) */
        } else if (!seg_keepable(R)) {
            why = "a piece prints, writes a file or has a flag";
        } else if (seg_size_now(R, &sorted, &nsorted) < BOX_KEEP_MIN) {
            why = "too small";
            free(sorted);
            sorted = NULL;
        }
        if (why != NULL) {
            if (trace_on) {
                fprintf(stderr, "  box %u of the unit: no record (%s, %zu noted), its cut is not made\n", (unsigned)m->ordinal, why, noted);
            }
            cut_merge(R, m);
            merged = true;
        }
    }
    if (!merged) {
        cuts_make(R);
        seg_end(R);
        Body *t = NULL;
        if (sorted != NULL) {
            t = make_piece_read(R, sorted, nsorted);
        } else {
            t = make_piece(R);
        }
        if (piece_empty(t)) {
            body_release(R, t);
        } else {
            piece_done(R, t);
        }
        BoxMemo memo;
        const char *why = "adjust material";
        bool made = !adjust_material && box_memo_make(R, m, k, &memo, &why);
        if (trace_on && !made) {
            fprintf(stderr, "  box %u of the unit: no record (%s)\n", (unsigned)m->ordinal, why);
        }
        if (m->expect != NULL) {
            if (!made) {
                paranoid_fail(R, (size_t)R->twin, "box record: the box that ran makes none");
            } else {
                box_compare(R, &R->units[R->twin], &memo, m->expect);
            }
        }
        if (made) {
            size_t size = 0;
            for (uint32_t p = 0; p < memo.npieces; ++p) {
                const Body *b = c->pieces[memo.piece0 + p];
                size += b->nreads + b->nwrites;
            }
            if (size >= BOX_KEEP_MIN) {
                boxset_add(c, &memo);
                box_pin(c);
                R->st.boxes_recorded += 1;
                if (trace_on) {
                    fprintf(stderr, "  box %u of the unit: recorded (%u pieces, size %zu, depth %zu, above %zu)\n", (unsigned)memo.ordinal, (unsigned)memo.npieces, size, (size_t)m->nest_len, memo.above);
                }
            } else {
                if (trace_on) {
                    fprintf(stderr, "  box %u of the unit: too small (%zu)\n", (unsigned)memo.ordinal, size);
                }
                box_memo_free(&memo);
            }
        }
        if (m->pinned || R->paranoid) {
            seg_begin(R, false);
        } else {
            box_reopen(R, m);
        }
    }
    free(m->index);
    free(m->f_rest);
    free(m->pre_sonly);
    m->pre_sonly = NULL;
    size_t inner_low = s->box_cond_low;
    size_t outer_low = m->saved_cond_low;
    if (inner_low < outer_low) {
        outer_low = inner_low;
    }
    c->nmarks -= 1;
    if (c->nmarks == 0) {
        box_popped_clear(c);
        s->box_cond_low = 0;
    } else {
        s->box_cond_low = outer_low;
    }
    box_watch_update(s, c);
}
