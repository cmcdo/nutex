/* Record and replay: checkpoints inside token-list loops (docs/tex-core-roadmap.md 5.93). A macro loop that typesets paragraphs runs
 * from one line of its file (biblatex's \printbibliography over the sorted entries), so without these it is one unit. A loop
 * checkpoint is taken between two commands of the outer vertical list after a paragraph ended there (rec_loop_checkpoint,
 * rec_build.c), with the innermost file inside a line and token lists above it. What it keeps of the input stack is a loop stack
 * (Loop, record_int.h); this file makes them, compares them, puts them back on the input stack and lands a replayed unit on the one
 * it left. The state they stand for is listed at the top of record.c. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "record.h"

#include <string.h>

#include "record_int.h"

Loop *loop_retain(Loop *l) {
    if (l != NULL) {
        l->refs += 1;
    }
    return l;
}

static void loop_level_release(TexState *s, LoopLevel *v) {
    toktab_rec_release(s, v->list);
    for (uint32_t k = 0; k < v->param_count; ++k) {
        toktab_rec_release(s, v->args[k]);
    }
    free(v->args);
    v->args = NULL;
}

void loop_release(TexState *s, Loop *l) {
    if (l == NULL) {
        return;
    }
    l->refs -= 1;
    if (l->refs != 0) {
        return;
    }
    for (uint32_t i = 0; i < l->nlv; ++i) {
        loop_level_release(s, &l->lv[i]);
    }
    free(l->lv);
    free(l->line);
    free(l);
}

/* The innermost file level of the input stack (SIZE_MAX: none). */
size_t loop_file_base(const TexState *s) {
    size_t i = s->input_length;
    while (i > 0) {
        i -= 1;
        if (s->input[i].kind == LV_FILE) {
            return i;
        }
    }
    return SIZE_MAX;
}

/* A token level whose end does nothing but pop it (tex.web's end_token_list for token types up to `macro`): the levels a loop stack
 * may hold. A template, an output routine's text, a mark or an \every... list is never on one. */
static bool loop_kind_plain(int token_type) {
    switch (token_type) {
    case TT_BACKED_UP:
        return true;
    case TT_INSERTED:
        return true;
    case TT_MACRO:
        return true;
    case TT_PARAMETER_LIST:
        return true;
    default:
        return false;
    }
}

/* The input stack can be a loop stack: after the used-up levels of the plain kinds are popped (TeX pops them at the next get_next,
 * unobservably, as mouth_boundary does), it is a file of the document (the root file or one read from disk by \input, not at its
 * end), with one or more token levels of the plain kinds above it and nothing else. *base: the file's level. */
bool loop_stack_possible(TexState *s, size_t *base) {
    while (s->input_length > 1) {
        const InputLevel *top = s->input_top;
        if (top->kind != LV_TOKENS || top->index < level_length(top) || !loop_kind_plain(top->token_type)) {
            break;
        }
        end_token_list(s);
    }
    size_t b = loop_file_base(s);
    if (b == SIZE_MAX || b + 1 >= s->input_length) {
        return false;
    }
    const InputLevel *f = &s->input[b];
    if (f->name_code != 20 || f->eof_seen || (b != 0 && !f->on_disk)) {
        return false;
    }
    for (size_t i = b + 1; i < s->input_length; ++i) {
        const InputLevel *v = &s->input[i];
        if (v->kind != LV_TOKENS || !loop_kind_plain(v->token_type)) {
            return false;
        }
    }
    *base = b;
    return true;
}

/* The index of the table for `count` tokens, held by the recorder: the table's own entry when `list` is one of its lists (a macro's
 * body), else a new list. 0 for none. */
static uint32_t loop_intern(TexState *s, TokList *list, const Token *tokens, size_t count) {
    if (count == 0) {
        return 0;
    }
    TokList *owned = NULL;
    if (list != NULL) {
        owned = toklist_retain(list);
    } else {
        owned = toklist_new(tokens, count);
    }
    uint32_t id = toktab_intern(s, owned);
    toktab_rec_retain(s, id);
    return id;
}

/* The loop stack of the input stack above file level `base` (loop_stack_possible), or NULL when its arguments and the lists that are
 * not a macro's body hold more than LOOP_COPY_MAX tokens (an \@for over a long list: storing it at every checkpoint would take a
 * quadratic amount). */
Loop *loop_take(Rec *R, size_t base) {
    TexState *s = R->s;
    size_t copied = 0;
    for (size_t i = base + 1; i < s->input_length; ++i) {
        const InputLevel *v = &s->input[i];
        if (v->list == NULL) {
            copied += v->count;
        }
        if (v->args != NULL) {
            for (int k = 0; k < v->param_count; ++k) {
                copied += s->param_stack[v->param_start + k].length;
            }
        }
    }
    if (copied > LOOP_COPY_MAX) {
        return NULL;
    }
    const InputLevel *f = &s->input[base];
    Loop *l = xcalloc(1, sizeof *l);
    l->refs = 1;
    l->loc = f->loc;
    l->limit = f->limit;
    l->state = f->state;
    if (f->limit >= 0) {
        l->line = xmalloc((size_t)f->limit + 1);
        memcpy(l->line, f->line, (size_t)f->limit + 1);
    }
    l->sync_file_at = s->sync_file_at;
    l->sync_cs_at = s->sync_cs_at;
    l->nlv = (uint32_t)(s->input_length - base - 1);
    l->lv = xcalloc(l->nlv, sizeof *l->lv);
    for (uint32_t i = 0; i < l->nlv; ++i) {
        const InputLevel *v = &s->input[base + 1 + i];
        LoopLevel *d = &l->lv[i];
        d->token_type = v->token_type;
        d->macro_name = v->macro_name;
        d->index = (uint32_t)v->index;
        d->count = (uint32_t)v->count;
        d->sync_col = v->sync_col;
        d->interchar_char = v->interchar_char;
        d->one = v->list == NULL && v->tokens == v->one && v->count <= 2;
        d->list = loop_intern(s, v->list, v->tokens, v->count);
        if (v->args != NULL && v->param_count > 0) {
            d->param_count = (uint32_t)v->param_count;
            d->args = xcalloc(d->param_count, sizeof *d->args);
            for (uint32_t k = 0; k < d->param_count; ++k) {
                const MacroArg *a = &s->param_stack[v->param_start + (long)k];
                d->args[k] = loop_intern(s, NULL, a->tokens, a->length);
            }
        }
    }
    return l;
}

/* How many of the token levels above file level `base` are levels the running unit began on (they were there where it began:
 * InputLevel.birth no later than then). They are the lowest ones, the input stack being a stack. */
uint32_t loop_keep_now(const Rec *R, size_t base) {
    const TexState *s = R->s;
    const Cur *c = &R->cur;
    if (c->loop == NULL) {
        return 0;
    }
    uint32_t keep = 0;
    for (size_t i = base + 1; i < s->input_length; ++i) {
        if (s->input[i].birth > c->births0) {
            break;
        }
        keep += 1;
    }
    if (keep > c->loop->nlv) {
        tex_fatal(R->s, "internal error: a loop checkpoint finds more levels of the unit's start than it began on");
    }
    return keep;
}

static bool list_ids_equal(TexState *s, uint32_t a, uint32_t b) {
    if (a == b) {
        return true;
    }
    if (a == 0 || b == 0) {
        return false;
    }
    return toklist_equal(toktab_get(s, a), toktab_get(s, b));
}

/* As many levels, each of the same kind and flags with the same arguments, and the same columns: what loop_fits_old and loop_same
 * both ask. */
static bool loop_levels_equal(TexState *s, const Loop *a, const Loop *b) {
    if (a->nlv != b->nlv || a->sync_file_at != b->sync_file_at || a->sync_cs_at != b->sync_cs_at) {
        return false;
    }
    for (uint32_t i = 0; i < a->nlv; ++i) {
        const LoopLevel *x = &a->lv[i];
        const LoopLevel *y = &b->lv[i];
        if (x->token_type != y->token_type || x->sync_col != y->sync_col || x->interchar_char != y->interchar_char) {
            return false;
        }
        if ((x->index > 0) != (y->index > 0) || x->param_count != y->param_count) {
            return false;
        }
        for (uint32_t k = 0; k < x->param_count; ++k) {
            if (!list_ids_equal(s, x->args[k], y->args[k])) {
                return false;
            }
        }
    }
    return true;
}

static bool loop_line_equal(const Loop *a, const Loop *b) {
    if (a->loc != b->loc || a->limit != b->limit || a->state != b->state) {
        return false;
    }
    if (a->limit >= 0 && memcmp(a->line, b->line, (size_t)a->limit + 1) != 0) {
        return false;
    }
    return true;
}

/* `n` tokens of level x from its place and of level y from its place are the same. */
static bool loop_tokens_equal(TexState *s, const LoopLevel *x, const LoopLevel *y, uint32_t n) {
    if (n == 0 || (x->list == y->list && x->index == y->index)) {
        return true;                            /* (the same entry of the table at the same place) */
    }
    const Token *tx = toktab_get(s, x->list)->tokens + x->index;
    const Token *ty = toktab_get(s, y->list)->tokens + y->index;
    return memcmp(tx, ty, n * sizeof *tx) == 0;
}

/* An old unit that began on loop stack `old`, kept its lowest `keep` token levels and ended on `old_end` (NULL: at a line end) reads on
 * `live` what it read on `old`: the same levels (kinds, flags, arguments, columns); of each level it kept, the tokens it read from it
 * (from its place to the place where it ended), which `live` has; of each level above, all of the rest, which the unit read and then
 * found the end of; and when it kept none, the file's line from where it stood. What it did not read is not compared: the rest of a
 * level it kept stays the build's own (loop_land, loop_compose), and the part already read is seen only by the context of an error
 * (Unit.loop_ctx, loop_same). */
bool loop_fits_old(TexState *s, const Loop *old, uint32_t keep, const Loop *old_end, const Loop *live) {
    if (old == live) {
        return true;
    }
    if (!loop_levels_equal(s, old, live)) {
        return false;
    }
    if (keep == 0 && !loop_line_equal(old, live)) {
        return false;
    }
    if (keep > 0 && (old_end == NULL || keep > old->nlv || keep > old_end->nlv)) {
        tex_fatal(s, "internal error: a unit keeps levels of a loop stack it does not have");
    }
    for (uint32_t i = 0; i < old->nlv; ++i) {
        const LoopLevel *x = &old->lv[i];
        const LoopLevel *y = &live->lv[i];
        uint32_t left_old = x->count - x->index;
        uint32_t left_live = y->count - y->index;
        if (i < keep) {
            uint32_t read = old_end->lv[i].index - x->index;
            if (old_end->lv[i].index < x->index || read > left_live) {
                return false;
            }
            if (FAULT2(FAULT2_LOOPTAIL)) {
                continue;                       /* fault: the tokens read from a level kept are not compared */
            }
            if (!loop_tokens_equal(s, x, y, read)) {
                return false;
            }
            continue;
        }
        if (left_old != left_live) {
            return false;
        }
        if (!loop_tokens_equal(s, x, y, left_old)) {
            return false;
        }
    }
    return true;
}

/* Two loop stacks are the same in full: alike, and the same lists at the same places under the same macro names (what the context of an
 * error shows). */
bool loop_same(TexState *s, const Loop *a, const Loop *b) {
    if (a == b) {
        return true;
    }
    if (!loop_levels_equal(s, a, b) || !loop_line_equal(a, b)) {
        return false;
    }
    for (uint32_t i = 0; i < a->nlv; ++i) {
        const LoopLevel *x = &a->lv[i];
        const LoopLevel *y = &b->lv[i];
        if (x->index != y->index || x->count != y->count || x->macro_name != y->macro_name || x->one != y->one) {
            return false;
        }
        if (!list_ids_equal(s, x->list, y->list)) {
            return false;
        }
    }
    return true;
}

/* (5.94) A closer that ended on loop stack `dest` over file level `base`, having kept the lowest `keep` token levels above it (levels of
 * its frame, whose tokens, place, name and arguments closer_fits compares), is replayed on the build's stack, whose levels above `base`
 * are those of the frame: each of the kept ones is as `dest` holds it in what the frame does not compare (its kind, its columns, how it
 * holds its tokens), and no further in its list than `dest` is, so that the replay lands on `dest` in full (closer_land). */
bool loop_kept_fit(const TexState *s, size_t base, uint32_t keep, const Loop *dest) {
    if (dest == NULL || keep > dest->nlv || base + 1 + (size_t)keep > s->input_length) {
        return false;
    }
    for (uint32_t i = 0; i < keep; ++i) {
        const InputLevel *v = &s->input[base + 1 + i];
        const LoopLevel *d = &dest->lv[i];
        if (v->kind != LV_TOKENS || v->token_type != d->token_type || v->macro_name != d->macro_name) {
            return false;
        }
        if (v->sync_col != d->sync_col || v->interchar_char != d->interchar_char || v->count != d->count || v->index > d->index) {
            return false;
        }
        bool one = v->list == NULL && v->tokens == v->one && v->count <= 2;
        if (one != d->one || (uint32_t)v->param_count != d->param_count) {
            return false;
        }
    }
    return true;
}

static void loop_level_copy(TexState *s, LoopLevel *d, const LoopLevel *v) {
    *d = *v;
    toktab_rec_retain(s, d->list);
    d->args = NULL;
    if (v->param_count > 0) {
        d->args = xcalloc(v->param_count, sizeof *d->args);
        for (uint32_t k = 0; k < v->param_count; ++k) {
            d->args[k] = v->args[k];
            toktab_rec_retain(s, d->args[k]);
        }
    }
}

/* The loop stack a replay of an old unit lands on, from the one the build is on (`live`, alike the unit's `old_start`): the lowest
 * `keep` levels are the build's own, moved on by as many tokens as the old unit read from each; the file's line, the levels above
 * them and the columns are those of `old_end`, the stack the old unit left (the next old unit's). NULL when it left none. Where that
 * is `old_end` itself it is shared (a reference taken): where the unit kept no level, and where the build is on `old_start` itself
 * (a kept level of the old timeline at its end is the level it began on, moved on by what it read, and the file's line is the one
 * it began on, the unit never having read the file), so that a run of replayed units shares the old timeline's stacks. */
Loop *loop_compose(Rec *R, const Loop *live, const Loop *old_start, uint32_t keep, const Loop *old_end) {
    TexState *s = R->s;
    if (old_end == NULL) {
        if (keep != 0) {
            tex_fatal(s, "internal error: a unit that ends at a line end keeps levels of a loop stack");
        }
        return NULL;
    }
    if (keep > 0 && (live == NULL || old_start == NULL || keep > live->nlv || keep > old_start->nlv || keep > old_end->nlv)) {
        tex_fatal(s, "internal error: a unit keeps more levels of a loop stack than it has");
    }
    if (keep == 0 || live == old_start) {
        return loop_retain((Loop *)old_end);
    }
    const Loop *line_of = old_end;
    if (keep > 0) {
        line_of = live;                         /* (the unit never read the file: the line is the build's) */
    }
    Loop *l = xcalloc(1, sizeof *l);
    l->refs = 1;
    l->loc = line_of->loc;
    l->limit = line_of->limit;
    l->state = line_of->state;
    if (line_of->limit >= 0) {
        l->line = xmalloc((size_t)line_of->limit + 1);
        memcpy(l->line, line_of->line, (size_t)line_of->limit + 1);
    }
    l->sync_file_at = old_end->sync_file_at;
    l->sync_cs_at = old_end->sync_cs_at;
    l->nlv = old_end->nlv;
    l->lv = xcalloc(l->nlv, sizeof *l->lv);
    for (uint32_t i = 0; i < l->nlv; ++i) {
        if (i >= keep) {
            loop_level_copy(s, &l->lv[i], &old_end->lv[i]);
            continue;
        }
        if (old_end->lv[i].index < old_start->lv[i].index) {
            tex_fatal(s, "internal error: a level of a loop stack went back");
        }
        loop_level_copy(s, &l->lv[i], &live->lv[i]);
        l->lv[i].index += old_end->lv[i].index - old_start->lv[i].index;
        if (l->lv[i].index > l->lv[i].count) {
            tex_fatal(s, "internal error: a level of a loop stack moved past its end");
        }
    }
    return l;
}

/* Pushes level v of a loop stack on the input stack. */
static void loop_push_level(TexState *s, const LoopLevel *v) {
    size_t total = 0;
    size_t *lengths = NULL;
    Token *args = NULL;
    if (v->param_count > 0) {
        lengths = xcalloc(v->param_count, sizeof *lengths);
        for (uint32_t k = 0; k < v->param_count; ++k) {
            if (v->args[k] != 0) {
                lengths[k] = toktab_get(s, v->args[k])->length;
            }
            total += lengths[k];
        }
        args = xcalloc(total + 1, sizeof *args);
        size_t at = 0;
        for (uint32_t k = 0; k < v->param_count; ++k) {
            if (lengths[k] > 0) {
                memcpy(args + at, toktab_get(s, v->args[k])->tokens, lengths[k] * sizeof *args);
            }
            at += lengths[k];
        }
    }
    TokList *list = NULL;
    Token one[2] = {0, 0};
    size_t count = v->count;
    if (v->list != 0) {
        TokList *whole = toktab_get(s, v->list);
        if (v->one) {
            for (size_t i = 0; i < whole->length && i < 2; ++i) {
                one[i] = whole->tokens[i];
            }
        } else {
            list = toklist_retain(whole);
        }
    }
    mouth_push_copy(s, v->token_type, list, one, count, v->index, v->macro_name, (int)v->param_count, lengths, args);
    InputLevel *level = s->input_top;
    level->sync_col = v->sync_col;
    level->interchar_char = v->interchar_char;
    free(lengths);
    free(args);
}

/* Puts the innermost file's line as loop stack l keeps it, and the token levels from `from` up, on the input stack. */
static void loop_push(TexState *s, const Loop *l, uint32_t from, bool line) {
    if (line) {
        InputLevel *f = s->input_top;
        size_t n = 0;
        if (l->limit >= 0) {
            n = (size_t)l->limit + 1;
        }
        f->line = xrealloc(f->line, n + 4);
        if (n > 0) {
            memcpy(f->line, l->line, n);
        }
        memset(f->line + n, 0, 4);
        f->loc = l->loc;
        f->limit = l->limit;
        f->state = l->state;
    }
    for (uint32_t i = from; i < l->nlv; ++i) {
        loop_push_level(s, &l->lv[i]);
    }
    s->sync_file_at = l->sync_file_at;
    s->sync_cs_at = l->sync_cs_at;
}

static size_t loop_base_or_fail(TexState *s) {
    size_t base = loop_file_base(s);
    if (base == SIZE_MAX) {
        tex_fatal(s, "internal error: no file under a loop stack");
    }
    return base;
}

/* The input stack becomes the one loop stack l (NULL: none) describes over the innermost file, which is put at `position`, line
 * `line_number`: where a replay that could not be made takes the build back to (unit_takeback). */
void loop_put(Rec *R, const Loop *l, size_t position, long line_number) {
    TexState *s = R->s;
    size_t base = loop_base_or_fail(s);
    while (s->input_length > base + 1) {
        mouth_pop_level(s);
    }
    mouth_seek(s, position, line_number);
    if (l != NULL) {
        loop_push(s, l, 0, true);
    }
}

/* A replayed old unit lands on the input stack it left (5.93): the build's token levels above the `keep` it kept go, each of those
 * moves on by as many tokens as the old unit read from it, and when it kept none the file is put where it left it (`position`, line
 * `line_number`) with the line of `old_end`; the levels of `old_end` above the kept ones are pushed. */
void loop_land(Rec *R, const Loop *old_start, uint32_t keep, const Loop *old_end, size_t position, long line_number) {
    TexState *s = R->s;
    size_t base = loop_base_or_fail(s);
    if (s->input_length - base - 1 < keep) {
        tex_fatal(s, "internal error: a replayed unit keeps more levels than the input stack has");
    }
    while (s->input_length > base + 1 + keep) {
        mouth_pop_level(s);
    }
    for (uint32_t i = 0; i < keep; ++i) {
        InputLevel *v = &s->input[base + 1 + i];
        if (FAULT2(FAULT2_LOOPKEEP)) {
            continue;                           /* fault: the kept levels stay where they were */
        }
        v->index += old_end->lv[i].index - old_start->lv[i].index;
        if (v->index > v->count) {
            tex_fatal(s, "internal error: a replayed unit moves a level past its end");
        }
    }
    if (keep == 0) {
        mouth_seek(s, position, line_number);
    }
    if (old_end != NULL) {
        loop_push(s, old_end, keep, keep == 0);
    }
}

/* The loop stack the old unit j left: the next old unit's, when j ended on one. */
const Loop *loop_next_old(const Rec *R, size_t j) {
    if (!R->units[j].loop_end) {
        return NULL;
    }
    if (j + 1 >= R->nunits || R->units[j + 1].loop == NULL) {
        tex_fatal(R->s, "internal error: a unit that ended on a loop stack has no unit after it that began on one");
    }
    return R->units[j + 1].loop;
}

/* The holders of the token lists that l holds, once for all its holders (rec_count_holders). */
void loop_count(TexState *s, Loop *l, uint32_t *seen, uint32_t tick) {
    (void)s;
    if (l == NULL || l->mark == tick) {
        return;
    }
    l->mark = tick;
    for (uint32_t i = 0; i < l->nlv; ++i) {
        const LoopLevel *v = &l->lv[i];
        if (v->list != 0) {
            ++seen[v->list];
        }
        for (uint32_t k = 0; k < v->param_count; ++k) {
            if (v->args[k] != 0) {
                ++seen[v->args[k]];
            }
        }
    }
}

/* A loop stack read from a saved session names lists of the table, places inside them and kinds a loop stack can hold. */
bool loop_well_formed(const TexState *s, const Loop *l) {
    const TokTable *t = &s->toktab;
    for (uint32_t i = 0; i < l->nlv; ++i) {
        const LoopLevel *v = &l->lv[i];
        if (!loop_kind_plain(v->token_type)) {
            return false;
        }
        uint32_t length = 0;
        if (v->list != 0) {
            if (v->list >= t->count || t->lists[v->list] == NULL) {
                return false;
            }
            length = t->lists[v->list]->length;
        }
        if (length != v->count || v->index > v->count || v->param_count > 9) {
            return false;
        }
        if (v->one && v->count > 2) {
            return false;
        }
        for (uint32_t k = 0; k < v->param_count; ++k) {
            if (v->args[k] != 0 && (v->args[k] >= t->count || t->lists[v->args[k]] == NULL)) {
                return false;
            }
        }
    }
    return true;
}

/* Where the innermost file stands: the place of a checkpoint, a loop checkpoint's too. */
void loop_file_place(const TexState *s, size_t *position, long *line_number) {
    size_t base = loop_file_base(s);
    if (base == SIZE_MAX) {
        *position = 0;
        *line_number = 0;
        return;
    }
    *position = s->input[base].position;
    *line_number = s->input[base].line_number;
}

/* The build is at a checkpoint on loop stack l (NULL: a line end; the reference is taken): loop_order's answers for the last one go. */
void loop_live_set(Rec *R, Loop *l) {
    loop_release(R->s, R->live_loop);
    R->live_loop = l;
    R->loop_serial += 1;
}

/* show_context ran: when the running unit began on a loop stack, it showed the parts of those lists already read and the names of
 * their macros, which loop_fits_old does not compare (Unit.loop_ctx). */
void rec_loop_context(TexState *s) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open || R->cur.loop == NULL) {
        return;
    }
    R->cur.loop_ctx = true;
}
