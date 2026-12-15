/* Record and replay: macro bodies read whole by one call's matching (docs/tex-core-roadmap.md 5.51). The hooks the expansion calls
 * (rec_proj_*) and the test of a READ_PROJ key against D. Split from record.c (5.70); the state it keeps is listed there. */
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

/* ---- macro bodies read whole by one call's matching (5.51) ----
 *
 * `\expandafter C M`, where M is a parameterless macro and C a macro with parameters whose matching reads M's body to its end and then
 * goes on with the tokens after it (`post`) to where the match ends: what the rest of the piece can see of M's body is only what C's
 * body does with C's arguments. When the read of M's meaning is the piece's first read of it, the call comes straight from it (the
 * meaning read by \expandafter's second token, M's level and the level of C's token the last two pushed, nothing pushed or read since
 * but C's token), no token of M's body is read before the matching and M's level is gone when it ends, every token of the body is plain
 * (a control sequence of a meaning cmd_kind_plain allows and that the segment has not written, a character that is not a special, a
 * tab or a carriage return), \tracingmacros is not positive at either call and nothing raised an error, the read becomes a READ_PROJ key
 * and the piece keeps a ProjRec (record_int.h). The matcher of macro_call run on an array of tokens (macro_match_tokens) must give the
 * same arguments as the call did, or nothing is kept.
 *
 * Reuse (projs_hold): when M's meaning now differs from the old timeline's, or a control sequence of M's body as it now is has another
 * meaning, the record is worked out again: M is still a parameterless macro of the same command, every token of its body plain and none
 * a cell the piece writes, the matching of the body and the recorded post tokens ends exactly at the end of post, and each argument C's
 * body uses is the recorded one token for token (or, rule B, gives its \ifx the recorded outcome). Any other use of M's value in the
 * piece is a read of the value: the cell is unread when the key is made. Faults `projargs` (the arguments are not compared) and
 * `projifx` (the outcome of an \ifx is not worked out again). */

/* Whether a token is a special one (category 0) of this kind. */
static bool tok_kind_is(Token t, int kind) {
    return !TOK_IS_CS(t) && TOK_CAT(t) == 0 && TOK_SPECIAL_KIND(t) == (Token)kind;
}

size_t rec_proj_mark(const TexState *s) {
    const Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        return SIZE_MAX;
    }
    return R->cur.nreads;
}

/* The token just read is a macro's name: where the piece's read of its meaning is, when that read was made by this token's reading and
 * is the piece's first (the last key noted since `mark`); else CMP_NO_READ. */
uint32_t rec_proj_read(TexState *s, size_t mark) {
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open || mark == SIZE_MAX) {
        return CMP_NO_READ;
    }
    const Cur *c = &R->cur;
    if (c->nreads == 0 || c->nreads - 1 < mark || c->nreads - 1 >= CMP_NO_READ) {
        return CMP_NO_READ;
    }
    size_t pos = c->nreads - 1;
    Cell cell = CELL(REGION_MEANING, s->cur_cs);
    if (c->reads[pos] != ((uint64_t)cell << 1)) {
        return CMP_NO_READ;
    }
    return (uint32_t)pos;
}

/* Whether a token of a body that a call's matching reads is plain: it is read with no effect but the brace count (no \outer error, no
 * alignment template, no special token), whatever the call is. */
static bool proj_token_plain(const TexState *s, Token t) {
    if (TOK_IS_CS(t)) {
        Value meaning = cell_peek(s, CELL(REGION_MEANING, TOK_CS_ID(t)));
        return cmd_kind_plain(MEANING_CMD(meaning));
    }
    int cat = TOK_CAT(t);
    if (cat == 0 || cat == CAT_TAB_MARK || cat == CAT_CAR_RET) {
        return false;
    }
    return true;
}

/* \expandafter has expanded the macro whose name it read second (`cs`, its meaning read at `pos`) and put its first token (`back`) back.
 * The macro is a candidate when it was a parameterless macro, its body is the level below that token, both just pushed. */
void rec_proj_candidate(TexState *s, uint32_t pos, NameId cs, Token back) {
    ProjScan *k = &s->proj;
    k->state = PROJ_IDLE;
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        return;
    }
    const Cur *c = &R->cur;
    Cell cell = CELL(REGION_MEANING, cs);
    if (pos >= c->nreads || c->reads[pos] != ((uint64_t)cell << 1)) {
        return;
    }
    if (s->input_length < 2) {
        return;
    }
    const InputLevel *top = s->input_top;
    const InputLevel *body = top - 1;
    if (top->kind != LV_TOKENS || top->token_type != TT_BACKED_UP || top->count != 1 || top->index != 0 || top->one[0] != back) {
        return;
    }
    if (top->birth != s->level_births || body->birth + 1 != top->birth) {
        return;
    }
    if (body->kind != LV_TOKENS || body->token_type != TT_MACRO || body->macro_name != cs || body->list == NULL) {
        return;
    }
    Value meaning = cell_peek(s, cell);
    int cmd = MEANING_CMD(meaning);
    if (cmd < CMD_CALL || cmd > CMD_LONG_OUTER_CALL) {
        return;
    }
    const TokList *list = toktab_get(s, (uint32_t)MEANING_OPERAND(meaning));
    if (body->list != list) {
        return;                                 /* (a body with line marks is read as another list: 5.27) */
    }
    uint32_t first = 1;
    if (list->length > 0 && list->tokens[0] == TOK_SPECIAL(SPEC_PROTECTED, 0)) {
        first = 2;
    }
    if (list->length <= first || list->tokens[first - 1] != TOK_SPECIAL(SPEC_END_MATCH, 0)) {
        return;                                 /* (parameters, or an empty body, which nothing reads) */
    }
    if (body->index != first) {
        return;
    }
    if ((long)cell_peek(s, CELL(REGION_INT, INT_TRACINGMACROS)) > 0) {
        return;                                 /* (the body is in the transcript) */
    }
    k->state = PROJ_CANDIDATE;
    k->serial = s->rec_serial;
    k->errors = s->error_count;
    k->history = s->history;
    k->cell = cell;
    k->pos = pos;
    k->cmd = cmd;
    k->list = list;
    k->first = first;
    k->body_birth = body->birth;
    k->body_depth = s->input_length - 1;
}

/* Whether a level is one token put back (back_input) that has not been read. */
static bool level_one_unread(const InputLevel *l) {
    return l->kind == LV_TOKENS && l->token_type == TT_BACKED_UP && l->count == 1 && l->index == 0 && l->tokens == l->one;
}

/* A macro with parameters is called (macro_call, before it matches them; `r0` is where its parameter text begins). It is the candidate's
 * C when its token was just read from a level of one token put back, that level, the levels of single tokens put back below it, unread,
 * and the candidate's body, untouched, are the levels pushed last, one after the other: since M was expanded, nothing was read but C's
 * token, and nothing was pushed but the tokens a chain of \expandafter put back. Those below C's (`pre`) are what the matching reads
 * before M's body. */
void rec_proj_call(TexState *s, const TokList *macro, size_t r0) {
    ProjScan *k = &s->proj;
    k->state = PROJ_IDLE;
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open || s->rec_serial != k->serial) {
        return;
    }
    if (s->input_length < k->body_depth + 1 || s->input_length - k->body_depth - 1 > PROJ_PRE_MAX) {
        return;
    }
    const InputLevel *top = s->input_top;
    size_t above = s->input_length - k->body_depth;  /* levels above M's: C's, then the pre tokens */
    if (top->birth != s->level_births || top->birth != k->body_birth + above) {
        return;
    }
    if (top->kind != LV_TOKENS || top->token_type != TT_BACKED_UP || top->count != 1 || top->index != 1 || top->tokens != top->one ||
        top->one[0] != s->cur_tok) {
        return;
    }
    const InputLevel *body = &s->input[k->body_depth - 1];
    if (body->birth != k->body_birth || body->index != k->first) {
        return;
    }
    uint32_t npre = 0;
    for (size_t i = s->input_length - 1; i-- > k->body_depth;) {
        const InputLevel *l = &s->input[i];
        if (!level_one_unread(l) || l->birth != k->body_birth + (i - (k->body_depth - 1))) {
            return;
        }
        if (!TOK_IS_CS(l->one[0]) && TOK_CAT(l->one[0]) == 0) {
            return;
        }
        k->pre[npre] = l->one[0];
        npre += 1;
    }
    k->npre = npre;
    if ((long)cell_peek(s, CELL(REGION_INT, INT_TRACINGMACROS)) > 0) {
        return;                                 /* (the arguments are in the transcript) */
    }
    k->c_list = macro;
    k->c_r0 = (uint32_t)r0;
    k->c_long = true;
    if (s->cur_cmd == CMD_CALL || s->cur_cmd == CMD_OUTER_CALL) {
        k->c_long = false;
    }
    k->nlog = 0;
    k->logging = true;
    k->state = PROJ_MATCHING;
}

/* Tokens the matching has just read. A matching that reads more than PROJ_LOG_MAX keeps nothing. */
void rec_proj_log(TexState *s, const Token *tokens, size_t n) {
    ProjScan *k = &s->proj;
    if (n == 0 || !k->logging) {
        return;                                 /* (the callers read `logging` once: after an overflow they still call) */
    }
    if (k->nlog + n > PROJ_LOG_MAX) {
        k->logging = false;
        k->state = PROJ_IDLE;
        return;
    }
    if (k->nlog + n > k->logcap) {
        size_t cap = 256;
        while (cap < k->nlog + n) {
            cap *= 2;
        }
        k->log = xrealloc(k->log, cap * sizeof *k->log);
        k->logcap = cap;
    }
    memcpy(k->log + k->nlog, tokens, n * sizeof *tokens);
    k->nlog += n;
}

static void ptok_push(Cur *c, const Token *tokens, size_t n) {
    if (c->nptok + n > c->ptokcap) {
        size_t cap = c->ptokcap * 2 + 256;
        while (cap < c->nptok + n) {
            cap *= 2;
        }
        c->ptok = xrealloc(c->ptok, cap * sizeof *c->ptok);
        c->ptokcap = cap;
    }
    if (n > 0) {
        memcpy(c->ptok + c->nptok, tokens, n * sizeof *tokens);
    }
    c->nptok += n;
}

/* A record with its tokens (from `pool`) joins the raw record. */
void proj_push(Cur *c, const ProjRec *r, const Token *pool) {
    if (c->nproj == c->projcap) {
        c->projcap = c->projcap * 2 + 16;
        c->projs = xrealloc(c->projs, c->projcap * sizeof *c->projs);
    }
    ProjRec copy = *r;
    copy.base = (uint32_t)c->nptok;
    ptok_push(c, pool + r->base, r->ntok);
    c->projs[c->nproj] = copy;
    c->nproj += 1;
}

/* Two records that stand for the same dependence: the same macro, command and call, the same post tokens, the same use of each argument
 * and the same arguments where they are used (with `exact`, also the tokens of the arguments \ifx read, which a new run may not give). */
bool proj_equal(const ProjRec *a, const Token *pa, const ProjRec *b, const Token *pb, bool exact) {
    if (a->cell != b->cell || a->cmd != b->cmd || a->first != b->first || a->c_long != b->c_long || a->nparams != b->nparams) {
        return false;
    }
    if (a->nptext != b->nptext || a->npre != b->npre || a->npost != b->npost) {
        return false;
    }
    const Token *ta = pa + a->base;
    const Token *tb = pb + b->base;
    size_t head = (size_t)a->nptext + a->npre + a->npost;
    if (memcmp(ta, tb, head * sizeof *ta) != 0) {
        return false;
    }
    ta += head;
    tb += head;
    for (uint8_t i = 0; i < a->nparams; ++i) {
        if (a->use[i] != b->use[i] || a->narg[i] != b->narg[i]) {
            if (exact || a->use[i] != PARAM_IFX || b->use[i] != PARAM_IFX) {
                return false;
            }
        }
        bool compare_tokens = false;
        switch (a->use[i]) {
        case PARAM_UNUSED:
            break;
        case PARAM_TOKENS:
            compare_tokens = true;
            break;
        case PARAM_IFX:
            if (a->ifx_other[i] != b->ifx_other[i] || a->ifx_first[i] != b->ifx_first[i] || a->ifx_outcome[i] != b->ifx_outcome[i]) {
                return false;
            }
            compare_tokens = exact;
            break;
        }
        if (compare_tokens && a->narg[i] > 0 && memcmp(ta, tb, a->narg[i] * sizeof *ta) != 0) {
            return false;
        }
        ta += a->narg[i];
        tb += b->narg[i];
    }
    return true;
}

/* C's matching has ended (macro_call; when `ok`, C's level with its arguments is on top). */
void rec_proj_matched(TexState *s, bool ok) {
    ProjScan *k = &s->proj;
    k->state = PROJ_IDLE;
    k->logging = false;
    if (!ok) {
        return;
    }
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open) {
        return;
    }
    if (s->rec_serial != k->serial || s->error_count != k->errors || s->history != k->history) {
        return;
    }
    Cur *c = &R->cur;
    if (k->pos >= c->nreads || c->reads[k->pos] != ((uint64_t)k->cell << 1)) {
        return;
    }
    if ((long)cell_peek(s, CELL(REGION_INT, INT_TRACINGMACROS)) > 0) {
        return;
    }
    /* M's level was read to its end: it is no longer on the input stack */
    if (s->input_length >= k->body_depth && s->input[k->body_depth - 1].birth == k->body_birth) {
        return;
    }
    Value meaning = cell_peek(s, k->cell);
    if (MEANING_CMD(meaning) != k->cmd || toktab_get(s, (uint32_t)MEANING_OPERAND(meaning)) != k->list) {
        return;
    }
    const TokList *body = k->list;
    size_t nbody = body->length - k->first;
    size_t npre = k->npre;
    if (k->nlog < npre + nbody || memcmp(k->log, k->pre, npre * sizeof *k->log) != 0) {
        return;
    }
    if (memcmp(k->log + npre, body->tokens + k->first, nbody * sizeof *k->log) != 0) {
        return;
    }
    for (size_t i = 0; i < nbody; ++i) {
        Token t = body->tokens[k->first + i];
        if (!proj_token_plain(s, t)) {
            return;
        }
        if (TOK_IS_CS(t)) {
            const Region *r = &s->regions[REGION_MEANING];
            size_t index = CELL_INDEX(CELL(REGION_MEANING, TOK_CS_ID(t)));
            if (index < r->size && r->wstamp[index] == s->rec_serial) {
                return;                         /* (its meaning then is not the one the piece found) */
            }
        }
    }
    /* C, on top with its arguments */
    const InputLevel *cl = s->input_top;
    if (s->input_length == 0 || cl->kind != LV_TOKENS || cl->token_type != TT_MACRO || cl->list != k->c_list) {
        return;
    }
    const TokList *cm = k->c_list;
    size_t end = k->c_r0;
    uint8_t nmatch = 0;
    while (end < cm->length && !tok_kind_is(cm->tokens[end], SPEC_END_MATCH)) {
        if (tok_kind_is(cm->tokens[end], SPEC_MATCH)) {
            nmatch += 1;
        }
        end += 1;
    }
    if (end >= cm->length || nmatch != cl->param_count || nmatch > PROJ_PARAMS) {
        return;
    }
    uint32_t uses[PROJ_PARAMS];
    memset(uses, 0, sizeof uses);
    for (size_t i = end + 1; i < cm->length; ++i) {
        Token t = cm->tokens[i];
        if (tok_kind_is(t, SPEC_OUT_PARAM)) {
            uint32_t which = TOK_SPEC_CODE(t);
            if (which < 1 || which > nmatch) {
                return;
            }
            uses[which - 1] += 1;
        }
    }
    /* the matcher on an array gives what the call gave */
    MatchSpan spans[PROJ_PARAMS];
    int count = 0;
    if (!macro_match_tokens(cm->tokens + k->c_r0, k->c_long, TOK_CS(s->par_id), k->log, k->nlog, &R->proj_args, spans, &count)) {
        return;
    }
    if (count != (int)nmatch) {
        return;
    }
    for (int i = 0; i < count; ++i) {
        const MacroArg *a = &s->param_stack[cl->param_start + i];
        if (a->length != spans[i].length) {
            return;
        }
        if (a->length > 0 && memcmp(a->tokens, R->proj_args.data + spans[i].start, a->length * sizeof(Token)) != 0) {
            return;
        }
    }
    /* the record */
    ProjRec rec;
    memset(&rec, 0, sizeof rec);
    rec.cell = k->cell;
    rec.cmd = k->cmd;
    rec.first = k->first;
    rec.c_long = k->c_long;
    rec.nparams = nmatch;
    rec.nptext = (uint32_t)(end - k->c_r0 + 1);
    rec.npre = (uint32_t)npre;
    rec.npost = (uint32_t)(k->nlog - npre - nbody);
    size_t ntok = (size_t)rec.nptext + rec.npre + rec.npost;
    for (uint8_t i = 0; i < nmatch; ++i) {
        rec.use[i] = PARAM_UNUSED;
        if (uses[i] > 0) {
            rec.use[i] = PARAM_TOKENS;
            rec.narg[i] = (uint32_t)s->param_stack[cl->param_start + i].length;
            ntok += rec.narg[i];
        }
    }
    if (ntok >= UINT32_MAX / 2 || c->nptok + ntok >= UINT32_MAX) {
        return;
    }
    rec.base = (uint32_t)c->nptok;
    rec.ntok = (uint32_t)ntok;
    ptok_push(c, cm->tokens + k->c_r0, rec.nptext);
    ptok_push(c, k->log, rec.npre);
    ptok_push(c, k->log + npre + nbody, rec.npost);
    for (uint8_t i = 0; i < nmatch; ++i) {
        if (rec.use[i] != PARAM_UNUSED) {
            ptok_push(c, s->param_stack[cl->param_start + i].tokens, rec.narg[i]);
        }
    }
    /* the same record made a moment ago in this segment stands for this one */
    bool repeated = false;
    size_t from = c->seg.pj;
    if (c->nproj > from + 8) {
        from = c->nproj - 8;
    }
    for (size_t i = c->nproj; i-- > from && !repeated;) {
        repeated = proj_equal(&c->projs[i], c->ptok, &rec, c->ptok, true);
    }
    c->reads[k->pos] = READ_PROJ | ((uint64_t)k->cell << 1);
    cell_unread(s, k->cell);                    /* (any other use of M's meaning in the piece is noted afresh as a read of it) */
    k->watch = false;
    if (repeated) {
        c->nptok -= ntok;
        return;
    }
    if (c->nproj == c->projcap) {
        c->projcap = c->projcap * 2 + 16;
        c->projs = xrealloc(c->projs, c->projcap * sizeof *c->projs);
    }
    c->projs[c->nproj] = rec;
    c->nproj += 1;
    /* rule B: an argument of one token that C's body uses once may be read by an \ifx and nothing else */
    uint32_t mask = 0;
    for (uint8_t i = 0; i < nmatch; ++i) {
        if (uses[i] == 1 && rec.narg[i] == 1) {
            mask |= 1u << i;
            k->watch_arg[i] = s->param_stack[cl->param_start + i].tokens;
        }
    }
    if (mask == 0) {
        return;
    }
    k->watch = true;
    k->watch_mask = mask;
    k->watch_serial = s->rec_serial;
    k->watch_errors = s->error_count;
    k->watch_history = s->history;
    k->watch_rec = c->nproj - 1;
    k->watch_birth = cl->birth;
    k->watch_depth = s->input_length;
}

/* The token just read (by \ifx) is the only token of a watched argument, read from its own level: which argument (0 for #1), or -1. */
int rec_proj_ifx_param(const TexState *s) {
    const ProjScan *k = &s->proj;
    if (!k->watch || s->rec_serial != k->watch_serial) {
        return -1;
    }
    if (s->input_length < k->watch_depth || s->input[k->watch_depth - 1].birth != k->watch_birth) {
        return -1;                              /* (C's level has ended) */
    }
    const InputLevel *top = s->input_top;
    if (top->kind != LV_TOKENS || top->token_type != TT_PARAMETER_LIST || top->count != 1 || top->index != 1) {
        return -1;
    }
    for (int i = 0; i < PROJ_PARAMS; ++i) {
        if ((k->watch_mask & (1u << i)) != 0 && top->tokens == k->watch_arg[i]) {
            return i;
        }
    }
    return -1;
}

/* A token as \ifx reads it, (cmd, chr), is what the cells give for it now: its meaning, or its category and code. */
static bool ifx_operand_is(const TexState *s, Token t, int cmd, long chr) {
    if (TOK_IS_CS(t)) {
        Value meaning = cell_peek(s, CELL(REGION_MEANING, TOK_CS_ID(t)));
        return MEANING_CMD(meaning) == cmd && (long)MEANING_OPERAND(meaning) == chr;
    }
    return TOK_CAT(t) == (Token)cmd && (long)TOK_CODE(t) == chr && TOK_CAT(t) != 0;
}

/* Whether the meaning of the token's cell (a control sequence) has been written in the running segment. */
static bool written_in_segment(const TexState *s, Token t) {
    if (!TOK_IS_CS(t)) {
        return false;
    }
    const Region *r = &s->regions[REGION_MEANING];
    size_t index = CELL_INDEX(CELL(REGION_MEANING, TOK_CS_ID(t)));
    return index < r->size && r->wstamp[index] == s->rec_serial;
}

/* \ifx has compared two tokens; `from_first` and `from_second` say which watched argument each came from (-1: none). When exactly one
 * did, that argument's use in the record becomes this \ifx (rule B): the other token, which one the argument was, the outcome. Both
 * tokens must be what their cells say (no \noexpand mark) and not written in the segment, so that their meanings then are the ones the
 * piece found (the other is read as a value besides); an outcome that needed the digits of line marks is not kept. */
void rec_proj_ifx(TexState *s, int from_first, int from_second, Token first, int first_cmd, long first_chr, Token second, int second_cmd,
                  long second_chr, bool outcome, bool by_marks) {
    ProjScan *k = &s->proj;
    if (!k->watch) {
        return;
    }
    if (from_first >= 0) {
        k->watch_mask &= ~(1u << from_first);
    }
    if (from_second >= 0) {
        k->watch_mask &= ~(1u << from_second);
    }
    if (k->watch_mask == 0) {
        k->watch = false;
    }
    int from = -1;
    bool param_first = false;
    Token param = 0;
    Token other = 0;
    if (from_first >= 0 && from_second < 0) {
        from = from_first;
        param_first = true;
        param = first;
        other = second;
    } else if (from_second >= 0 && from_first < 0) {
        from = from_second;
        param = second;
        other = first;
    } else {
        return;
    }
    Rec *R = s->rec;
    if (R == NULL || !R->cur.open || by_marks) {
        return;
    }
    if (s->rec_serial != k->watch_serial || s->error_count != k->watch_errors || s->history != k->watch_history) {
        return;
    }
    Cur *c = &R->cur;
    if (k->watch_rec >= c->nproj || k->watch_rec < c->seg.pj) {
        return;
    }
    if (!ifx_operand_is(s, first, first_cmd, first_chr) || !ifx_operand_is(s, second, second_cmd, second_chr)) {
        return;
    }
    if (written_in_segment(s, param) || written_in_segment(s, other)) {
        return;
    }
    ProjRec *rec = &c->projs[k->watch_rec];
    if (rec->use[from] != PARAM_TOKENS || rec->narg[from] != 1) {
        return;
    }
    rec->use[from] = PARAM_IFX;
    rec->ifx_other[from] = other;
    rec->ifx_first[from] = param_first;
    rec->ifx_outcome[from] = outcome;
}

/* The body of the record's macro as its meaning now is, when it is still a parameterless macro of the same command; else NULL. */
static TokList *proj_body_now(TexState *s, const ProjRec *p) {
    Value meaning = cell_peek(s, p->cell);
    if (MEANING_CMD(meaning) != p->cmd) {
        return NULL;
    }
    TokList *list = toktab_get(s, (uint32_t)MEANING_OPERAND(meaning));
    if (list->length < p->first || list->tokens[p->first - 1] != TOK_SPECIAL(SPEC_END_MATCH, 0)) {
        return NULL;
    }
    if (p->first == 2 && list->tokens[0] != TOK_SPECIAL(SPEC_PROTECTED, 0)) {
        return NULL;
    }
    if (toklist_has_marks(list)) {
        return NULL;
    }
    return list;
}

/* The outcome of the record's \ifx on argument i, whose new token is `t`, with the meanings as they are now; false when it is not the
 * recorded one, or `t` is a cell whose value at the \ifx need not be the one now (`banned`), or the other token one (`earlier`). */
static bool proj_ifx_holds(TexState *s, const ProjRec *p, int i, Token t, const CSet *banned, const CSet *earlier) {
    int cmd = 0;
    long chr = 0;
    if (TOK_IS_CS(t)) {
        Cell cell = CELL(REGION_MEANING, TOK_CS_ID(t));
        if (cset_has(banned, cell)) {
            return false;
        }
        Value meaning = cell_peek(s, cell);
        cmd = MEANING_CMD(meaning);
        chr = (long)MEANING_OPERAND(meaning);
    } else {
        cmd = (int)TOK_CAT(t);
        chr = (long)TOK_CODE(t);
    }
    Token other = p->ifx_other[i];
    int ocmd = 0;
    long ochr = 0;
    if (TOK_IS_CS(other)) {
        Cell cell = CELL(REGION_MEANING, TOK_CS_ID(other));
        if (earlier != NULL && cset_has(earlier, cell)) {
            return false;
        }
        Value meaning = cell_peek(s, cell);
        ocmd = MEANING_CMD(meaning);
        ochr = (long)MEANING_OPERAND(meaning);
    } else {
        ocmd = (int)TOK_CAT(other);
        ochr = (long)TOK_CODE(other);
    }
    bool decided = true;
    bool same = false;
    if (p->ifx_first[i]) {
        same = ifx_same_plain(cmd, chr, ocmd, ochr, &decided);
    } else {
        same = ifx_same_plain(ocmd, ochr, cmd, chr, &decided);
    }
    if (!decided) {
        /* two macros of other bodies (lists are kept once each: other lists are other bodies), unless a line mark stands for the
         * digits of the other body (5.27), which is not worked out here */
        if (toklist_has_marks(toktab_get(s, (uint32_t)chr)) || toklist_has_marks(toktab_get(s, (uint32_t)ochr))) {
            return false;
        }
        same = false;
    }
    return same == p->ifx_outcome[i];
}

/* Whether the call of record `p` (its tokens in `pool`) reads the macro's body as it now is to the same end with the same arguments where
 * they are used. `banned`: cells whose value where the piece reads them need not be the one now (the piece's writes, and with a box the
 * writes of its earlier pieces, `earlier`). */
bool proj_holds(Rec *R, const ProjRec *p, const Token *pool, const CSet *banned, const CSet *earlier) {
    TexState *s = R->s;
    if (cset_has(banned, p->cell)) {
        return false;
    }
    TokList *list = proj_body_now(s, p);
    if (list == NULL) {
        return false;
    }
    const Token *body = list->tokens + p->first;
    size_t nbody = list->length - p->first;
    MatchBuf *in = &R->proj_in;
    in->length = 0;
    for (size_t i = 0; i < nbody; ++i) {
        Token t = body[i];
        if (!proj_token_plain(s, t)) {
            return false;
        }
        if (TOK_IS_CS(t) && cset_has(banned, CELL(REGION_MEANING, TOK_CS_ID(t)))) {
            return false;
        }
    }
    const Token *tokens = pool + p->base;
    const Token *pre = tokens + p->nptext;
    const Token *post = pre + p->npre;
    size_t need = p->npre + nbody + p->npost;
    if (need > in->capacity) {
        size_t cap = in->capacity * 2 + 256;
        while (cap < need) {
            cap *= 2;
        }
        in->data = xrealloc(in->data, cap * sizeof *in->data);
        in->capacity = cap;
    }
    if (p->npre > 0) {
        memcpy(in->data, pre, p->npre * sizeof *pre);
    }
    if (nbody > 0) {
        memcpy(in->data + p->npre, body, nbody * sizeof *body);
    }
    if (p->npost > 0) {
        memcpy(in->data + p->npre + nbody, post, p->npost * sizeof *post);
    }
    in->length = need;
    MatchSpan spans[PROJ_PARAMS];
    int count = 0;
    if (!macro_match_tokens(tokens, p->c_long, TOK_CS(s->par_id), in->data, in->length, &R->proj_args, spans, &count)) {
        return false;
    }
    if (count != (int)p->nparams) {
        return false;
    }
    const Token *arg = post + p->npost;
    for (uint8_t i = 0; i < p->nparams; ++i) {
        const Token *got = R->proj_args.data + spans[i].start;
        switch (p->use[i]) {
        case PARAM_UNUSED:
            break;
        case PARAM_TOKENS:
            if (FAULT(FAULT_PROJARGS)) {
                break;                          /* fault: an argument C's body uses is not compared */
            }
            if (spans[i].length != p->narg[i]) {
                return false;
            }
            if (p->narg[i] > 0 && memcmp(got, arg, p->narg[i] * sizeof *arg) != 0) {
                return false;
            }
            break;
        case PARAM_IFX:
            if (FAULT(FAULT_PROJIFX)) {
                break;                          /* fault: the outcome of the \ifx is not worked out again */
            }
            if (spans[i].length != 1) {
                return false;
            }
            if (!proj_ifx_holds(s, p, i, got[0], banned, earlier)) {
                return false;
            }
            break;
        }
        arg += p->narg[i];
    }
    return true;
}

static bool proj_changed(const ProjWhere *w, Cell cell) {
    Rec *R = w->R;
    TexState *s = R->s;
    if (w->box != NULL) {
        Value ov = 0;
        uint32_t ol = 0;
        box_old_value(R, w->box, cell, &ov, &ol);
        return cell_peek(s, cell) != ov;
    }
    if (R->d.count == 0 || R->d.bucket[d_bucket(cell)] == 0) {
        return false;
    }
    DEnt *e = d_find(&R->d, cell);
    if (e == NULL) {
        return false;
    }
    if (R->d_exempt != NULL && cset_has(R->d_exempt, cell)) {
        return false;
    }
    return cell_peek(s, cell) != e->ov;
}

/* Whether the record must be worked out again: its macro's meaning, or the meaning of a control sequence in the macro's body as it now
 * is, differs from the old timeline's there. Otherwise everything the record depends on is as it was where the piece was placed last,
 * and it held there. */
bool proj_needs_test(const ProjWhere *w, const ProjRec *p) {
    TexState *s = w->R->s;
    /* the macro's meaning where the piece reads it: an earlier piece of the box writes it again (as it wrote it in the old timeline),
     * or it is the cell's value now */
    Value meaning = 0;
    uint32_t level = 0;
    bool rewritten = false;
    if (w->earlier != NULL) {
        rewritten = vmap_get(w->earlier, p->cell, &meaning, &level);
    }
    if (!rewritten) {
        if (proj_changed(w, p->cell)) {
            return true;
        }
        meaning = cell_peek(s, p->cell);
    }
    if (MEANING_CMD(meaning) < CMD_CALL || MEANING_CMD(meaning) > CMD_LONG_OUTER_CALL) {
        return true;
    }
    const TokList *list = toktab_get(s, (uint32_t)MEANING_OPERAND(meaning));
    for (uint32_t i = 0; i < list->length; ++i) {
        Token t = list->tokens[i];
        if (!TOK_IS_CS(t)) {
            continue;
        }
        Cell cell = CELL(REGION_MEANING, TOK_CS_ID(t));
        if (w->earlier != NULL && vmap_get(w->earlier, cell, &meaning, &level)) {
            continue;                           /* (written again by an earlier piece: as in the old timeline) */
        }
        if (proj_changed(w, cell)) {
            return true;
        }
    }
    return false;
}
