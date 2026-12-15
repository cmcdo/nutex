/* Record and replay: runs of page pieces (docs/tex-core-roadmap.md 5.66), the page pieces of a replayed unit run as one, and their
 * check (NUTEX_CHECK_PAGE_RUNS). Split from record.c (5.70); the state it keeps is listed there. */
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

/* ---- runs of page pieces (5.66) ----
 *
 * A replayed unit whose page state differs runs its page pieces on the live page builder: the old script goes through it, an output
 * routine it starts runs to its end, and what happened is recorded. A unit of a paragraph has three of them (its \parskip, what
 * \everypar leaves, its lines) between typesetting pieces that are applied, and recording each, testing it against D and moving D past
 * it cost more than running the builder. The page pieces of one unit therefore run as one run (PageRun, record_int.h): one record,
 * opened at the first page piece that runs live and made into one page piece when the run ends, whose script is the scripts of the old
 * pieces in order. The typesetting pieces applied while it is open are admitted only where they commute with it (run_admits); the run's
 * piece is placed after them. The page builder keeps its page in its copy while the run is open (page_defer) and stores it once at the
 * end. D and the shadow of the old stack move past the old page pieces when the run ends; nothing in between reads what they change. */

static size_t run_map_slot(const RunMap *m, Cell cell) {
    size_t mask = m->cap - 1;
    size_t i = (cell * 2654435761u) & mask;
    while (m->gen[i] == m->g && m->k[i] != cell) {
        i = (i + 1) & mask;
    }
    return i;
}

/* What the map knows of `cell` (0: nothing), and its slot. */
static uint8_t run_map_what(const RunMap *m, Cell cell, size_t *slot) {
    if (m->count == 0) {
        return 0;
    }
    size_t i = run_map_slot(m, cell);
    *slot = i;
    if (m->gen[i] != m->g) {
        return 0;
    }
    return m->what[i];
}

static void run_map_grow(RunMap *m) {
    RunMap bigger;
    memset(&bigger, 0, sizeof bigger);
    bigger.cap = 256;
    if (m->cap > 0) {
        bigger.cap = m->cap * 2;
    }
    bigger.g = 1;
    bigger.k = xmalloc(bigger.cap * sizeof *bigger.k);
    bigger.gen = xcalloc(bigger.cap, sizeof *bigger.gen);
    bigger.what = xmalloc(bigger.cap * sizeof *bigger.what);
    bigger.first_v = xmalloc(bigger.cap * sizeof *bigger.first_v);
    bigger.old_v = xmalloc(bigger.cap * sizeof *bigger.old_v);
    bigger.first_l = xmalloc(bigger.cap * sizeof *bigger.first_l);
    bigger.old_l = xmalloc(bigger.cap * sizeof *bigger.old_l);
    for (size_t i = 0; i < m->cap; ++i) {
        if (m->gen[i] != m->g) {
            continue;
        }
        size_t j = run_map_slot(&bigger, m->k[i]);
        bigger.k[j] = m->k[i];
        bigger.gen[j] = bigger.g;
        bigger.what[j] = m->what[i];
        bigger.first_v[j] = m->first_v[i];
        bigger.old_v[j] = m->old_v[i];
        bigger.first_l[j] = m->first_l[i];
        bigger.old_l[j] = m->old_l[i];
        bigger.count += 1;
    }
    free(m->k);
    free(m->gen);
    free(m->what);
    free(m->first_v);
    free(m->old_v);
    free(m->first_l);
    free(m->old_l);
    *m = bigger;
}

/* The slot of `cell`, made if the map has none (with nothing known). */
static size_t run_map_entry(RunMap *m, Cell cell) {
    if ((m->count + 1) * 2 > m->cap) {
        run_map_grow(m);
    }
    size_t i = run_map_slot(m, cell);
    if (m->gen[i] != m->g) {
        m->k[i] = cell;
        m->gen[i] = m->g;
        m->what[i] = 0;
        m->count += 1;
    }
    return i;
}

static void run_map_clear(RunMap *m) {
    m->count = 0;
    m->g += 1;
    if (m->g == 0) {
        if (m->cap > 0) {
            memset(m->gen, 0, m->cap * sizeof *m->gen);     /* (the generations wrapped: no slot may look current) */
        }
        m->g = 1;
    }
}

void run_map_free(RunMap *m) {
    free(m->k);
    free(m->gen);
    free(m->what);
    free(m->first_v);
    free(m->old_v);
    free(m->first_l);
    free(m->old_l);
    memset(m, 0, sizeof *m);
}

/* The bit of run->old_bits for `cell`. */
static uint64_t run_old_bit(Cell cell, size_t *word) {
    uint32_t h = (uint32_t)((cell * 2654435761u) >> 22) & 1023u;
    *word = h >> 6;
    return (uint64_t)1 << (h & 63u);
}

/* `cell` is one the old pieces of the run wrote, or the page cell (RUN_OLD): its bit is set. */
static void run_mark_old(PageRun *run, Cell cell) {
    size_t word = 0;
    uint64_t bit = run_old_bit(cell, &word);
    run->old_bits[word] |= bit;
}

/* Whether the run may have written `cell` or the old pieces it stands for may have (then the map says): the run's writes are noted in
 * the write stamps of the running segment, which is the run's (a write taken back clears its stamp, and is not in the record). */
static bool run_may_hold(const Rec *R, Cell cell) {
    const TexState *s = R->s;
    const Region *r = &s->regions[CELL_REGION(cell)];
    size_t index = CELL_INDEX(cell);
    if (index < r->size && r->wstamp[index] == s->rec_serial) {
        return true;
    }
    size_t word = 0;
    uint64_t bit = run_old_bit(cell, &word);
    return (R->prun.old_bits[word] & bit) != 0;
}

/* What the run read and wrote since it was last looked at goes into its map. */
static void run_sync(Rec *R) {
    PageRun *run = &R->prun;
    const Cur *c = &R->cur;
    if (c->nreads < run->nr) {
        run->nr = 0;                        /* (a read taken back: the map keeps it, which only refuses more) */
    }
    for (size_t i = run->nr; i < c->nreads; ++i) {
        Cell cell = (Cell)((c->reads[i] & ~READ_FLAGS) >> 1);
        size_t slot = run_map_entry(&run->map, cell);
        run->map.what[slot] |= RUN_READ;
    }
    run->nr = c->nreads;
    if (c->nw < run->nw) {
        tex_fatal(R->s, "internal error: a run of page pieces lost writes");
    }
    for (size_t i = run->nw; i < c->nw; ++i) {
        const LogOld *w = &c->wlog[i];
        size_t slot = run_map_entry(&run->map, w->cell);
        if ((run->map.what[slot] & RUN_WROTE) == 0) {
            run->map.what[slot] |= RUN_WROTE;
            run->map.first_v[slot] = w->value;
            run->map.first_l[slot] = w->level;
        }
    }
    run->nw = c->nw;
}

/* A run begins with the old page piece about to run live. `solo`: it ends after that piece (where pieces may not change places, or an
 * old piece that leaves save entries). */
void run_open(Rec *R, const Unit *nt, long end_line, bool solo) {
    TexState *s = R->s;
    PageRun *run = &R->prun;
    run->open = true;
    run->solo = solo;
    run->nadmit = 0;
    run->t_start = now_ms();
    run->before = conds_now(R);
    run->save_length = s->save_length;
    run->scal = scal_now(s);
    run->history = s->history;
    run->log_length = s->logbuf.length;
    run->nolds = 0;
    run_map_clear(&run->map);
    memset(run->old_bits, 0, sizeof run->old_bits);
    unit_begin_g(R, nt->src_end, end_line, nt->line);
    run->nr = R->cur.nreads;
    run->nw = R->cur.nw;
    run->serial = s->rec_serial;
    R->cur.nscript = 0;
    s->live_page_piece = true;
    s->live_page_context = false;
    if (!solo) {
        size_t slot = run_map_entry(&run->map, CELL(REGION_PSEUDO, PS_PAGE_LIST));
        run->map.what[slot] |= RUN_OLD;                 /* (the page the builder keeps: the cell is behind until the end) */
        run_mark_old(run, CELL(REGION_PSEUDO, PS_PAGE_LIST));
        page_defer_begin(s);
    }
}

/* Old page piece k (body old_g) joins the run, entries q0 to q1 of its script: they go through the live page builder, an output routine a
 * call starts runs to its end. `last`: the piece's last entries (a piece whose calls were made between the typesetting pieces before
 * it runs in parts between them, run_sched). True when the output routine fired. */
bool run_step(Rec *R, const Body *old_g, uint32_t k, uint32_t q0, uint32_t q1, bool last, long end_line, long unit_line) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    PageRun *run = &R->prun;
    size_t n = q1 - q0;
    size_t need = c->nscript + n;
    if (need > c->scriptcap) {
        c->scriptcap = need * 2;
        c->script = xrealloc(c->script, c->scriptcap * sizeof *c->script);
        c->sline = xrealloc(c->sline, c->scriptcap * sizeof *c->sline);
    }
    if (need > run->slots_cap) {
        run->slots_cap = need * 2;
        run->slots = xrealloc(run->slots, run->slots_cap * sizeof *run->slots);
    }
    for (size_t q = 0; q < n; ++q) {                /* the run's record carries the scripts in order, for the next replay */
        Node *node = NULL;
        if (old_g->script[q0 + q] != NULL) {
            node = node_retain(old_g->script[q0 + q]);
        }
        c->script[c->nscript + q] = node;
        c->sline[c->nscript + q] = old_g->sline[q0 + q];
        run->slots[c->nscript + q] = run->nadmit;
    }
    c->nscript += n;
    InputLevel *anchor = &s->input[loop_file_base(s)];     /* the file the unit began in (lines of the page builder's calls are counted
                                                               in it; under the levels of a loop stack: 5.93) */
    if (trace_on) {
        fprintf(stderr, "  page piece %u live: script of %zu events:", (unsigned)k, n);
        for (size_t q = q0; q < q1; ++q) {
            int type = -1;
            if (old_g->script[q] != NULL) {
                type = old_g->script[q]->type;
            }
            fprintf(stderr, " %d", type);
        }
        fprintf(stderr, "\n");
    }
    bool fired = false;
    size_t i = q0;
    while (i < q1) {
        size_t e = i;
        while (e < q1 && old_g->script[e] != NULL) {
            ++e;
        }
        if (e > i) {
            outer_append_nodes(s, old_g->script + i, e - i);
        }
        if (e < q1) {
            anchor->line_number = unit_line + old_g->sline[e];     /* the line the call was made on: group boundaries in the output routine remember it */
            page_build(s);
            if (cell_peek(s, CELL(REGION_PSEUDO, PS_OUTPUT_ACTIVE))) {
                double t_output = now_ms();
                run_output_routine(s);
                R->st.t_g_output += now_ms() - t_output;
                fired = true;
            }
            ++e;
        }
        i = e;
    }
    anchor->line_number = end_line;
    if (s->nest_len != 1 || cell_peek(s, CELL(REGION_PSEUDO, PS_OUTPUT_ACTIVE))) {
        tex_fatal(s, "internal error: the page phase of a replayed unit did not finish");
    }
    if (!last) {
        ++R->st.units_g_live;
        if (fired) {
            ++R->st.units_g_fired;
        }
        return fired;                               /* (the old piece stands after typesetting pieces still to come: D moves past it later) */
    }
    if (run->nolds == run->olds_cap) {
        run->olds_cap = run->olds_cap ? run->olds_cap * 2 : 8;
        run->olds = xrealloc(run->olds, run->olds_cap * sizeof *run->olds);
    }
    run->olds[run->nolds] = k;
    run->nolds += 1;
    for (uint32_t w = 0; w < old_g->nwrites; ++w) {
        const WriteRec *wr = &old_g->writes[w];
        size_t slot = run_map_entry(&run->map, wr->cell);   /* (what the old timeline changed here: D moves past it when the run ends) */
        run->map.what[slot] |= RUN_OLD;
        run_mark_old(run, wr->cell);
        if (cell_relative(wr->cell)) {
            run->map.what[slot] &= (uint8_t)~RUN_OLD_VALUE;     /* (a relative write's value is the placement's: not kept) */
        } else {
            run->map.what[slot] |= RUN_OLD_VALUE;
            run->map.old_v[slot] = wr->new_v;
            run->map.old_l[slot] = wr->new_l;
        }
    }
    ++R->st.units_g_live;
    if (fired) {
        ++R->st.units_g_fired;
    }
    return fired;
}

/* A typesetting piece applied inside the run reads `cell`, which the run or the old pieces it stands for wrote: it still commutes with
 * the run where the cell holds what it held before the run's first write and what the old pieces left in the old timeline, and is not in
 * D (then the piece reads the same value before the run as after it, and D, moved past the run, would not hold the cell either: the
 * \parskip's page piece leaves the contribution list as empty as it found it, and \everypar looks at it). Not the page cell, which is
 * behind the builder's copy. */
static bool run_read_holds(Rec *R, Cell cell) {
    TexState *s = R->s;
    PageRun *run = &R->prun;
    if (cell == CELL(REGION_PSEUDO, PS_PAGE_LIST) || d_find(&R->d, cell) != NULL) {
        return false;
    }
    size_t slot = 0;
    uint8_t what = run_map_what(&run->map, cell, &slot);
    if ((what & RUN_OLD) != 0 && (what & RUN_OLD_VALUE) == 0) {
        return false;
    }
    Value now = cell_peek(s, cell);
    uint32_t level = level_peek(s, cell);
    if ((what & RUN_WROTE) != 0) {
        if (run->map.first_v[slot] != now || run->map.first_l[slot] != level) {
            return false;
        }
    }
    if ((what & RUN_OLD_VALUE) != 0) {
        if (run->map.old_v[slot] != now || run->map.old_l[slot] != level) {
            return false;
        }
    }
    return (what & (RUN_WROTE | RUN_OLD_VALUE)) != 0;
}

/* Whether old typesetting piece b, about to be applied, commutes with the open run, so that the run's piece may be placed after it: it
 * reads no cell the run or the old pieces it stands for wrote (nor the page the builder keeps), writes no cell the run read or wrote,
 * prints nothing, writes no file, leaves the scalars as it found them but for the groups (a paragraph of LaTeX's begins in a group and
 * ends it) and the count of errors (which the end of a paragraph resets), and the run has printed nothing and kept the history, the
 * scalars and the save stack. The calls the run made so far did not fire the output routine (the run ends where one does) and made
 * only global assignments: what they did does not depend on the groups open, and the run's record begins where the piece leaves the
 * save stack (run_rebase). */
bool run_admits(Rec *R, const Body *b) {
    TexState *s = R->s;
    const Cur *c = &R->cur;
    PageRun *run = &R->prun;
    if (run->solo) {
        return false;
    }
    /* (resetting the count of errors at the end of a paragraph commutes with a run that raised none: it printed nothing) */
    if ((b->flags & (F_ERRORS | F_TAINT | F_FINAL)) != 0 || b->hist_floor > s->history || b->ntr != 0 || b->nvops != 0) {
        if (trace_on) {
            fprintf(stderr, "  the run ends before a piece that prints, writes a file or has a flag\n");
        }
        return false;
    }
    bool same_scalars = b->in.file_off == b->out.file_off && b->in.term_off == b->out.term_off && b->in.parens == b->out.parens &&
                        b->in.align == b->out.align;
    if (!same_scalars) {
        if (trace_on) {
            fprintf(stderr, "  the run ends before a piece that changes the scalars\n");
        }
        return false;
    }
    bool stack_alone = c->ncap == 0 && c->nscap == 0 && c->nsonly == 0 && c->low == s->save_length && c->slow == s->save_length;
    if (!stack_alone || s->save_length != run->save_length || !stack_in_sync(R)) {
        if (trace_on) {
            fprintf(stderr, "  the run ends: it looked at the save stack\n");
        }
        return false;
    }
    if (s->logbuf.length != run->log_length || s->history != run->history) {
        if (trace_on) {
            fprintf(stderr, "  the run ends: it printed\n");
        }
        return false;
    }
    Scal now = scal_now(s);
    if (!scal_equal(&now, &run->scal) || now.errors != run->scal.errors) {
        if (trace_on) {
            fprintf(stderr, "  the run ends: it changed the scalars\n");
        }
        return false;
    }
    if (s->rec_serial != run->serial) {
        return false;                           /* (a segment began inside the run: its write stamps are not all the run's) */
    }
    run_sync(R);
    if (!FAULT(FAULT_PAGERUN)) {
        for (uint32_t i = 0; i < b->nreads; ++i) {
            Cell cell = (Cell)((b->reads[i] & ~READ_FLAGS) >> 1);
            if (!run_may_hold(R, cell)) {
                continue;
            }
            size_t slot = 0;
            uint8_t what = run_map_what(&run->map, cell, &slot);
            if ((what & (RUN_WROTE | RUN_OLD)) != 0 && !run_read_holds(R, cell)) {
                if (trace_on) {
                    trace_cell(s, "  the run ends before a piece that reads", cell, "");
                }
                return false;
            }
        }
    }
    for (uint32_t i = 0; i < b->nwrites; ++i) {
        Cell cell = b->writes[i].cell;
        size_t slot = 0;
        if (run_map_what(&run->map, cell, &slot) != 0) {
            if (trace_on) {
                trace_cell(s, "  the run ends before a piece that writes", cell, "");
            }
            return false;
        }
    }
    return true;
}

/* Room for one more piece in the unit being replayed: a run's piece run again in parts among the typesetting pieces before it gives one
 * piece for each part a typesetting piece ends (run_sched). */
void unit_room(Unit *nt) {
    if (nt->np < nt->pcap) {
        return;
    }
    uint32_t cap = nt->pcap * 2 + 4;
    nt->pc = xrealloc(nt->pc, cap * sizeof *nt->pc);
    memset(nt->pc + nt->pcap, 0, (cap - nt->pcap) * sizeof *nt->pc);
    nt->pcap = cap;
}

/* The run's piece `b`, with `nscript` entries in its script, takes where each was made among the typesetting pieces right before it
 * (Body.cslot); none where every one was made after all of them. */
static void run_place(const PageRun *run, Body *b, size_t nscript) {
    if (run->nadmit == 0 || nscript != b->nscript) {
        return;
    }
    bool in_place = true;
    for (size_t q = 0; q < nscript; ++q) {
        if (run->slots[q] != run->nadmit) {
            in_place = false;
        }
    }
    if (in_place) {
        return;
    }
    b->cslot = rheap_alloc((nscript + 1) * sizeof *b->cslot);
    memcpy(b->cslot, run->slots, nscript * sizeof *b->cslot);
    b->nadmit = run->nadmit;
}

/* A piece the run admitted has been applied: the run's record begins where it left the save stack and the groups, which the run has not
 * touched (run_admits). */
void run_rebase(Rec *R) {
    TexState *s = R->s;
    Cur *c = &R->cur;
    PageRun *run = &R->prun;
    if (s->save_length == run->save_length && s->group_depth == run->scal.depth && s->cur_group == run->scal.group) {
        return;
    }
    c->s0 = s->save_length;
    c->low = s->save_length;
    c->slow = s->save_length;
    c->seg.s0 = s->save_length;
    c->seg.start = scal_now(s);
    run->save_length = s->save_length;
    run->scal = scal_now(s);
}

/* The run ends: its record becomes a page piece of the unit being replayed, placed after the pieces it admitted; the shadow of the old
 * stack and D move past the old page pieces it stands for (D first takes what the run changed, then the values the old pieces left). */
void run_close(Rec *R, const Unit *u, Unit *nt) {
    TexState *s = R->s;
    PageRun *run = &R->prun;
    page_defer_end(s);
    s->live_page_piece = false;
    size_t nscript = R->cur.nscript;
    Unit tmp = unit_finalize(R, nt->src_end, false, false);
    Piece p = tmp.pc[0];
    free(tmp.pc);
    unit_room(nt);
    nt->pc[nt->np] = p;
    nt->np += 1;
    run_place(run, p.body, nscript);
    uint32_t low = p.body->low;
    if (run->solo) {
        /* (one old piece, which may leave save entries: the shadow moves past it as it moved in the old timeline) */
        for (uint32_t i = 0; i < run->nolds; ++i) {
            const Body *b = u->pc[run->olds[i]].body;
            shadow_truncate(R, b->low);
            for (uint32_t x = 0; x < b->nend; ++x) {
                SaveEntry e = relocate(b, &b->send[x], nt->line);
                shadow_push(R, &e);
            }
            if (b->low < low) {
                low = b->low;
            }
        }
    }
    /* (otherwise every old piece of the run left the stack where it found it, nstart = nend = 0: the shadow stays where the pieces it
       admitted left it) */
    if (!FAULT(FAULT_GTOUCH)) {
        d_after_live(R, p.body);            /* fault: what the page pieces that ran again changed does not go into D */
    }
    for (uint32_t i = 0; i < run->nolds; ++i) {
        skip_cells(R, &u->pc[run->olds[i]]);
    }
    eq_extend(R, low);
    conds_release(run->before);
    run->before = NULL;
    run->open = false;
    R->st.page_runs += 1;
    R->st.t_g_live += now_ms() - run->t_start;
}

/* The run's piece whose calls were made among the typesetting pieces that begin at piece k (Body.cslot, nadmit), or UINT32_MAX. */
uint32_t run_block_owner(const Unit *u, uint32_t k) {
    uint32_t g = k;
    while (g < u->np && (u->pc[g].body->flags & F_PAGE) == 0) {
        ++g;
    }
    if (g == u->np) {
        return UINT32_MAX;
    }
    const Body *b = u->pc[g].body;
    if (b->cslot == NULL || b->nadmit != g - k) {
        return UINT32_MAX;
    }
    return g;
}

/* Whether old page piece g, a run's piece whose calls were made among the typesetting pieces before it, runs again: a run is open and
 * the piece did not fire (the pieces before it are applied in the run or end it, and such a page piece met in a run runs in it), or one
 * of its reads fails against D (read_fails; a macro body record whose cell is in D counts as failing) on a cell none of those pieces
 * writes (they are applied as they were, or the unit is executed), so that the test where it stands would fail. Its calls are then made
 * in their places among the pieces (in the loop of replay_unit); otherwise it is tested where it stands, and the unit is executed if it
 * does not hold there. Either answer is sound: a wrong one costs an execution or a piece run that could have been reused. */
bool run_sched(Rec *R, const Unit *u, uint32_t g) {
    const Body *b = u->pc[g].body;
    if (FAULT(FAULT_PAGEREORDER)) {
        return false;                           /* fault: the piece runs again after the typesetting pieces, its calls out of place */
    }
    if (R->prun.open && (b->flags & F_FIRED) == 0) {
        return true;
    }
    if (R->d.count == 0) {
        return false;
    }
    for (uint32_t i = 0; i < b->nreads; ++i) {
        Cell cell = (Cell)((b->reads[i] & ~READ_FLAGS) >> 1);
        bool proj_in_d = (b->reads[i] & READ_PROJ) != 0 && d_find(&R->d, cell) != NULL;
        if (!proj_in_d && read_fails(R, b, i) == NULL) {
            continue;
        }
        bool written = false;
        for (uint32_t t = g - b->nadmit; t < g && !written; ++t) {
            const Body *tb = u->pc[t].body;
            for (uint32_t w = 0; w < tb->nwrites; ++w) {
                if (tb->writes[w].cell == cell) {
                    written = true;
                    break;
                }
            }
        }
        if (!written) {
            return true;
        }
    }
    return false;
}

/* After a step of the run: false when the unit must be executed (the run closed); the run closes after a call that fired the output
 * routine, and after the step of a solo run. */
bool run_stepped(Rec *R, const Unit *u, Unit *nt, bool fired) {
    TexState *s = R->s;
    PageRun *run = &R->prun;
    bool cond_touched = s->unit_cond_read || s->cond_length != s->unit_cond_base;
    if (cond_touched) {
        /* The page piece that ran alone looked at the conditionals or left others open (an output routine that does): what it found is
         * not what it found inside the unit, whose earlier pieces were replayed. The unit is executed. */
        Conds *before = conds_retain(run->before);
        run_close(R, u, nt);
        conds_set(s, before);
        conds_release(before);
        return false;
    }
    if (s->live_page_context) {
        /* The piece printed the context of the input (a \\show in an output routine): the lines of the file it would show are not on
         * the input stack of a piece that runs alone. The unit is executed from source. */
        s->live_page_context = false;
        run_close(R, u, nt);
        return false;
    }
    if (fired || run->solo) {
        run_close(R, u, nt);
    }
    return true;
}

/* ---- NUTEX_CHECK_PAGE_RUNS (5.66) ----
 *
 * Paranoid mode replays nothing, so the runs of page pieces have a check of their own, as the level-1 spans have (NUTEX_CHECK_SPANS): every
 * unit that a replay could run with runs is replayed first with every page piece in a run of its own, as before 5.66 (one record, one
 * test against D and one move of D for every page piece), what that did is kept, taken back, and the unit is replayed with runs. Both
 * must replay or both refuse; then every cell either wrote and every cell in D, their levels, D, the save stack and the shadow of the old
 * stack, the output items, the files written, the transcript, the scalars and the input must be the same, and every read of a page piece
 * of the first that no page piece before it wrote must be a read of a page piece of the second (the record of a run reads what its
 * pieces read). */
typedef struct RunView {
    Cell *cells;
    Value *v;
    uint32_t *l;
    size_t ncells;
    DEnt *d;
    size_t nd;
    SaveEntry *save;
    size_t nsave;
    SaveEntry *shadow;
    size_t nshadow, eqp;
    PdfItem **items;
    size_t nitems;
    size_t nvf;
    char **vname;
    size_t *vlen;
    uint8_t *log;
    size_t nlog;
    Scal scal;
    int history;
    bool failed;
    size_t position;
    long line;
    bool ahead_back;
} RunView;

/* The state after unit nt was replayed: `cells` are looked at (their values held, so that a list made again has the same entry). */
static void run_view_take(Rec *R, const Cell *cells, size_t ncells, size_t log0, RunView *v) {
    TexState *s = R->s;
    memset(v, 0, sizeof *v);
    v->ncells = ncells;
    v->cells = xmalloc((ncells + 1) * sizeof *v->cells);
    v->v = xmalloc((ncells + 1) * sizeof *v->v);
    v->l = xmalloc((ncells + 1) * sizeof *v->l);
    for (size_t i = 0; i < ncells; ++i) {
        v->cells[i] = cells[i];
        v->v[i] = cell_peek(s, cells[i]);
        v->l[i] = level_peek(s, cells[i]);
        toktab_rec_retain(s, val_tok(s, cells[i], v->v[i]));
    }
    v->d = d_snapshot(R, &v->nd);
    v->nsave = s->save_length;
    v->save = xmalloc((v->nsave + 1) * sizeof *v->save);
    for (size_t i = 0; i < v->nsave; ++i) {
        v->save[i] = s->save[i];
        rec_retain_entry(s, &v->save[i]);
    }
    v->nshadow = R->nshadow;
    v->eqp = R->eqp;
    v->shadow = xmalloc((v->nshadow + 1) * sizeof *v->shadow);
    for (size_t i = 0; i < v->nshadow; ++i) {
        v->shadow[i] = R->shadow[i];
        rec_retain_entry(s, &v->shadow[i]);
    }
    PdfItem *const *items = pdf_items(s, &v->nitems);
    v->items = xmalloc((v->nitems + 1) * sizeof *v->items);
    for (size_t i = 0; i < v->nitems; ++i) {
        v->items[i] = pdf_item_retain(items[i]);
    }
    v->nvf = s->vfile_count;
    v->vname = xmalloc((v->nvf + 1) * sizeof *v->vname);
    v->vlen = xmalloc((v->nvf + 1) * sizeof *v->vlen);
    for (size_t i = 0; i < v->nvf; ++i) {
        v->vname[i] = xstrdup(s->vfiles[i].name);
        v->vlen[i] = s->vfiles[i].data.length;
    }
    v->nlog = s->logbuf.length - log0;
    v->log = xmalloc(v->nlog + 1);
    if (v->nlog > 0) {
        memcpy(v->log, s->logbuf.data + log0, v->nlog);
    }
    v->scal = scal_now(s);
    v->history = s->history;
    v->failed = s->failed;
    v->position = s->input_top->position;
    v->line = s->input_top->line_number;
    v->ahead_back = s->ahead_back;
}

static void run_view_free(Rec *R, RunView *v) {
    TexState *s = R->s;
    for (size_t i = 0; i < v->ncells; ++i) {
        toktab_rec_release(s, val_tok(s, v->cells[i], v->v[i]));
    }
    for (size_t i = 0; i < v->nsave; ++i) {
        rec_release_entry(s, &v->save[i]);
    }
    for (size_t i = 0; i < v->nshadow; ++i) {
        rec_release_entry(s, &v->shadow[i]);
    }
    for (size_t i = 0; i < v->nitems; ++i) {
        pdf_item_release(v->items[i]);
    }
    for (size_t i = 0; i < v->nvf; ++i) {
        free(v->vname[i]);
    }
    free(v->cells);
    free(v->v);
    free(v->l);
    free(v->d);
    free(v->save);
    free(v->shadow);
    free(v->items);
    free(v->vname);
    free(v->vlen);
    free(v->log);
    memset(v, 0, sizeof *v);
}

/* The holders of the view and of the pieces NUTEX_CHECK_PAGE_RUNS keeps while it replays the unit a second time. */
void run_check_count(Rec *R, uint32_t *seen, uint32_t tick) {
    TexState *s = R->s;
    const RunView *v = R->run_held;
    if (v != NULL) {
        for (size_t i = 0; i < v->ncells; ++i) {
            ++seen[val_tok(s, v->cells[i], v->v[i])];
        }
        for (size_t i = 0; i < v->nsave; ++i) {
            ++seen[entry_tok(s, &v->save[i])];
        }
        for (size_t i = 0; i < v->nshadow; ++i) {
            ++seen[entry_tok(s, &v->shadow[i])];
        }
    }
    const Unit *u = R->run_pieces_held;
    if (u != NULL) {
        for (uint32_t k = 0; k < u->np; ++k) {
            Body *b = u->pc[k].body;
            if (b->mark != tick) {
                b->mark = tick;
                count_body(R, b, seen);
            }
        }
    }
}

/* NULL when the two are the same, else what differs. The bytes the files gained are the transcript's and the shipped items' business:
 * a file written by a replayed unit is a list of operations (Body.vops) whose lengths are compared. */
static const char *run_view_diff(const RunView *x, const RunView *y) {
    for (size_t i = 0; i < x->ncells; ++i) {
        if (x->v[i] != y->v[i]) {
            return "the value of a cell";
        }
        if (x->l[i] != y->l[i]) {
            return "the level of a cell";
        }
    }
    if (!d_snapshot_same(x->d, x->nd, y->d, y->nd)) {
        return "D";
    }
    if (x->nsave != y->nsave) {
        return "the depth of the save stack";
    }
    for (size_t i = 0; i < x->nsave; ++i) {
        if (!entry_same(&x->save[i], &y->save[i])) {
            return "an entry of the save stack";
        }
    }
    if (x->nshadow != y->nshadow || x->eqp != y->eqp) {
        return "the shadow of the old stack";
    }
    for (size_t i = 0; i < x->nshadow; ++i) {
        if (!entry_same(&x->shadow[i], &y->shadow[i])) {
            return "an entry of the shadow of the old stack";
        }
    }
    if (x->nitems != y->nitems) {
        return "the number of output items";
    }
    for (size_t i = 0; i < x->nitems; ++i) {
        if (x->items[i] != y->items[i] && !pdf_item_equal(x->items[i], y->items[i])) {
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
    if (x->nlog != y->nlog || (x->nlog > 0 && memcmp(x->log, y->log, x->nlog) != 0)) {
        return "the transcript";
    }
    if (!scal_equal(&x->scal, &y->scal) || x->scal.errors != y->scal.errors || x->history != y->history || x->failed != y->failed) {
        return "the scalars";
    }
    if (x->position != y->position || x->line != y->line || x->ahead_back != y->ahead_back) {
        return "the input";
    }
    return NULL;
}

/* Whether body b is one of old unit u's (applied, not run again). */
static bool body_of_unit(const Unit *u, const Body *b) {
    for (uint32_t k = 0; k < u->np; ++k) {
        if (u->pc[k].body == b) {
            return true;
        }
    }
    return false;
}

static int u64_order(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    if (x < y) {
        return -1;
    }
    if (x > y) {
        return 1;
    }
    return 0;
}

/* NULL when every read of a page piece of `pieces` that ran again, of a cell no page piece before it in that unit wrote, is a read of
 * a page piece of `runs`; else what is missing. */
static const char *run_reads_missing(const Unit *u, const Unit *pieces, const Unit *runs) {
    size_t total = 0;
    for (uint32_t k = 0; k < runs->np; ++k) {
        if (runs->pc[k].body->flags & F_PAGE) {
            total += runs->pc[k].body->nreads;
        }
    }
    uint64_t *keys = xmalloc((total + 1) * sizeof *keys);
    size_t m = 0;
    for (uint32_t k = 0; k < runs->np; ++k) {
        const Body *b = runs->pc[k].body;
        if (b->flags & F_PAGE) {
            memcpy(keys + m, b->reads, b->nreads * sizeof *keys);
            m += b->nreads;
        }
    }
    if (m > 1) {
        qsort(keys, m, sizeof *keys, u64_order);
    }
    CSet written = {0};
    const char *missing = NULL;
    for (uint32_t k = 0; k < pieces->np && missing == NULL; ++k) {
        const Body *b = pieces->pc[k].body;
        if (!(b->flags & F_PAGE)) {
            continue;
        }
        if (!body_of_unit(u, b)) {
            for (uint32_t i = 0; i < b->nreads; ++i) {
                Cell cell = (Cell)((b->reads[i] & ~READ_FLAGS) >> 1);
                if (cset_has(&written, cell)) {
                    continue;
                }
                if (bsearch(&b->reads[i], keys, m, sizeof *keys, u64_order) == NULL) {
                    missing = "a read of a page piece run again that the run does not read";
                    break;
                }
            }
        }
        for (uint32_t i = 0; i < b->nwrites; ++i) {
            cset_add(&written, b->writes[i].cell);
        }
    }
    free(written.k);
    free(keys);
    return missing;
}

/* The cells the pieces of unit nt wrote and those in D. */
static Cell *run_cells(const Rec *R, const Unit *nt, size_t *n) {
    size_t count = R->d.count;
    for (uint32_t k = 0; k < nt->np; ++k) {
        count += nt->pc[k].body->nwrites;
    }
    Cell *cells = xmalloc((count + 1) * sizeof *cells);
    size_t m = 0;
    for (uint32_t k = 0; k < nt->np; ++k) {
        const Body *b = nt->pc[k].body;
        for (uint32_t i = 0; i < b->nwrites; ++i) {
            cells[m] = b->writes[i].cell;
            m += 1;
        }
    }
    for (size_t i = 0; i < R->d.cap && m < count; ++i) {
        if (R->d.e[i].used == 1) {
            cells[m] = R->d.e[i].cell;
            m += 1;
        }
    }
    *n = m;
    return cells;
}

static void run_check_fail(Rec *R, size_t j, const char *detail) {
    char text[256];
    snprintf(text, sizeof text, "a unit replayed with runs of page pieces is not the unit replayed piece by piece (%s)", detail);
    paranoid_fail(R, j, text);
}

/* Whether old unit j is one NUTEX_CHECK_PAGE_RUNS compares: one with a page piece, that a replay leaves nothing but its pieces (not
 * the final unit, nor one that ends in another file or on other conditionals). */
bool run_check_wanted(const Rec *R, size_t j) {
    const Unit *u = &R->units[j];
    if ((u->pc[0].body->flags & F_FINAL) != 0 || u->closer || u->opens || u->cond_reads || u->boxes != NULL) {
        return false;
    }
    if (u->loop != NULL || u->loop_end) {
        return false;                       /* (its takeback puts a loop stack back: not compared here, 5.93) */
    }
    for (uint32_t k = 0; k < u->np; ++k) {
        if (u->pc[k].body->flags & F_PAGE) {
            return true;
        }
    }
    return false;
}

bool replay_compared(Rec *R, size_t j, bool fast) {
    TexState *s = R->s;
    const Unit *u = &R->units[j];
    size_t pos = s->input_top->position;
    long line = s->input_top->line_number;
    FreshLine fresh = fresh_keep(s);
    bool back_before = s->ahead_back;
    uint64_t birth_before = s->ahead_back_birth;
    Token tok_before = s->ahead_back_tok;
    size_t log0 = s->logbuf.length;
    Stats st0 = R->st;
    R->no_page_runs = true;
    bool by_pieces = replay_unit(R, j, fast, true);
    R->no_page_runs = false;
    if (!by_pieces) {
        bool by_runs = replay_unit(R, j, fast, false);
        if (by_runs) {
            run_check_fail(R, j, "replayed with runs, refused piece by piece");
        }
        fresh_free(&fresh);
        return false;
    }
    Unit pieces = unit_plain_copy(&R->ntail[R->nn - 1]);
    for (uint32_t k = 0; k < pieces.np; ++k) {
        pieces.pc[k].body->refs += 1;           /* (the copy holds the bodies until the comparison is done) */
    }
    size_t ncells = 0;
    Cell *cells = run_cells(R, &R->ntail[R->nn - 1], &ncells);
    RunView a;
    run_view_take(R, cells, ncells, log0, &a);
    R->run_held = &a;
    R->run_pieces_held = &pieces;
    unit_takeback(R, u, u->np, pos, line, &fresh);
    s->ahead_back = back_before;
    s->ahead_back_birth = birth_before;
    s->ahead_back_tok = tok_before;
    R->st = st0;
    bool by_runs = replay_unit(R, j, fast, false);
    if (!by_runs) {
        run_check_fail(R, j, "refused with runs, replayed piece by piece");
    }
    const Unit *nt = &R->ntail[R->nn - 1];
    RunView b;
    run_view_take(R, cells, ncells, log0, &b);
    const char *diff = run_view_diff(&a, &b);
    if (diff == NULL) {
        diff = run_reads_missing(u, &pieces, nt);
    }
    if (diff == NULL) {
        /* a cell the run wrote that no piece replayed piece by piece wrote, nor D holds: the run must leave it as it found it */
        CSet seen = {0};
        for (size_t i = 0; i < ncells; ++i) {
            cset_add(&seen, cells[i]);
        }
        for (uint32_t k = 0; k < nt->np && diff == NULL; ++k) {
            const Body *body = nt->pc[k].body;
            for (uint32_t i = 0; i < body->nwrites; ++i) {
                const WriteRec *w = &body->writes[i];
                if (cset_has(&seen, w->cell)) {
                    continue;
                }
                if (cell_peek(s, w->cell) != w->old_v || level_peek(s, w->cell) != w->old_l) {
                    diff = "a cell only the run changed";
                    break;
                }
            }
        }
        free(seen.k);
    }
    R->run_held = NULL;
    R->run_pieces_held = NULL;
    if (diff != NULL) {
        run_check_fail(R, j, diff);
    }
    run_view_free(R, &a);
    run_view_free(R, &b);
    free(cells);
    for (uint32_t k = 0; k < pieces.np; ++k) {
        body_release(R, pieces.pc[k].body);
    }
    unit_plain_free(&pieces);
    fresh_free(&fresh);
    return true;
}
