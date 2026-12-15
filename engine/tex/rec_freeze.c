/* Record and replay: the idle pass (docs/tex-core-roadmap.md 5.85, 5.87). Between builds, runs of plain units far from where the
 * author works (outside W pages of the last edit and of the pages a `nutex serve` client shows) are replaced by one unit each standing for a
 * level-2 span of the run (rec_span.c, span_compose): what undoing and applying the run does in one step, and its input set. The
 * units are written to the far store as the span's record (span_put_children, 5.92), read back when a build needs them; then their
 * bodies, read arrays, node lists and level-1 spans are dropped. Then the far pass sends the glyphs of the shipped pages
 * outside the window to the far store, and the recorder's heap and the empty pages of the cell arrays are given back. In a build a
 * unit standing for a span is a unit like any other, only large (rec_span.c). The state it keeps is listed in record.c. */
#define _POSIX_C_SOURCE 200809L
#include "tex.h"
#include "record.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "record_int.h"
#include "pdfout.h"

/* ---- the freeze pass, between builds ---- */

enum { FREEZE_UNITS_MAX = 4096 };       /* units in one level-2 span, at most */
#define FREEZE_SLICE_MS 2.0             /* the work of one slice of the pass, at most (then the caller looks at its input) */
/* The pages a level-2 span holds at least (5.87): each span is a checkpoint of the past, so fewer, longer ones keep less (a
 * span's save stacks, frame and input set are paid once for four pages); an edit inside one runs its pages again. Measured at
 * 2,586 pages: 4 keeps 3 MB more than 10 and a far edit costs 4-7 ms against 13-15 ms. */
enum { FREEZE_SPACING_PAGES = 4 };

void freeze_config(Rec *R) {
    R->fz.on = R->cfg.long_running;     /* (a one-shot run freezes only when the window is asked for) */
    R->fz.window = 10;
    R->fz.spacing = FREEZE_SPACING_PAGES;
    R->fz.edit_page = 1;                /* (before the first edit the author is taken to be at the start) */
    const char *w = getenv("NUTEX_FREEZE_WINDOW");
    if (w != NULL) {
        char *end = NULL;
        errno = 0;
        long v = strtol(w, &end, 10);
        if (errno != 0 || end == w || *end != 0 || v < -1 || v > 1000000) {
            fprintf(stderr, "NuTeX: NUTEX_FREEZE_WINDOW must be a number of pages (or -1: no freezing); ignored\n");
        } else if (v < 0) {
            R->fz.on = false;
        } else {
            R->fz.on = true;
            R->fz.window = v;
        }
    }
    const char *p = getenv("NUTEX_FREEZE_PAGES");
    if (p != NULL) {
        char *end = NULL;
        errno = 0;
        long v = strtol(p, &end, 10);
        if (errno != 0 || end == p || *end != 0 || v < 1 || v > 100000) {
            fprintf(stderr, "NuTeX: NUTEX_FREEZE_PAGES must be a number of pages from 1; ignored\n");
        } else {
            R->fz.spacing = v;
        }
    }
    R->fz.eager = getenv("NUTEX_FREEZE_EAGER") != NULL;
    R->para_span = -1;
    store_set_dir(R->cfg.session_dir);  /* (the far store's own file is made there, 5.87; without one, in $TMPDIR) */
}

void freeze_free(Rec *R) {
    free(R->fz.pages);
    R->fz.pages = NULL;
    R->fz.pages_cap = 0;
    span_paranoid_drop(R);
}

static long unit_pages(const Unit *u) {
    if (u->span != NULL) {
        return (long)u->span->pages;
    }
    long n = 0;
    for (uint32_t k = 0; k < u->np; ++k) {
        const Body *b = u->pc[k].body;
        for (uint32_t x = 0; x < b->nvops; ++x) {
            if (b->vops[x].item != NULL && b->vops[x].item->kind == PI_PAGE) {
                n += 1;
            }
        }
    }
    return n;
}

static void freeze_plan(Rec *R) {
    if (R->fz.pages_cap < R->nunits + 1) {
        R->fz.pages_cap = R->nunits + 64;
        R->fz.pages = xrealloc(R->fz.pages, R->fz.pages_cap * sizeof *R->fz.pages);
    }
    long total = 0;
    for (size_t i = 0; i < R->nunits; ++i) {
        R->fz.pages[i] = total;
        total += unit_pages(&R->units[i]);
    }
    R->fz.pages[R->nunits] = total;
    R->fz.cursor = R->nunits;
    R->fz.serial = R->timeline_serial;
    R->fz.planned = true;
    R->fz.census_owed = true;
    R->fz.view_first = pdf_view_first();
    R->fz.view_last = pdf_view_last();
    R->fz.far_at = 0;
}

/* Whether page `page` (from 1) is within W pages of the last edit or of the pages shown: the window of freeze_hot, for the far pass. */
static bool far_page_hot(const void *context, long page) {
    const Rec *R = context;
    long w = R->fz.window;
    if (page >= R->fz.edit_page - w && page <= R->fz.edit_page + w) {
        return true;
    }
    if (R->fz.view_last > 0 && page >= R->fz.view_first - w && page <= R->fz.view_last + w) {
        return true;
    }
    return false;
}

/* "./x" and "x" name the same file (files.c). */
static const char *freeze_skip_dot_slash(const char *name) {
    while (name[0] == '.' && name[1] == '/') {
        name += 2;
        while (*name == '/') {
            name += 1;
        }
    }
    return name;
}

/* Whether `disk` (the path a file was read from) is where virtual file `v` goes on disk: its name, in the output directory when there is
 * one and the name is relative (files_flush). */
static bool freeze_vfile_is(const TexState *s, const VFile *v, const char *disk) {
    const char *name = freeze_skip_dot_slash(vfile_path(v->name));
    disk = freeze_skip_dot_slash(disk);
    if (s->output_dir == NULL || name[0] == '/') {
        return strcmp(name, disk) == 0;
    }
    const char *dir = freeze_skip_dot_slash(s->output_dir);
    size_t ndir = strlen(dir);
    while (ndir > 0 && dir[ndir - 1] == '/') {
        ndir -= 1;
    }
    if (ndir == 0) {
        return strcmp(name, disk) == 0;
    }
    if (strncmp(disk, dir, ndir) != 0 || disk[ndir] != '/') {
        return false;
    }
    return strcmp(freeze_skip_dot_slash(disk + ndir + 1), name) == 0;
}

/* Whether a unit was read from a file this document writes (the .aux read back at \begin{document}, the .toc read by
 * \tableofcontents: files with a virtual file of the same place). The author never edits there, so where such a unit stands says
 * nothing about where the author is: thousands of them stand before the first page ships (5.86), and they are frozen whatever the
 * window (5.87). A name compared, between builds: process state, never an input of a unit. */
static bool freeze_unit_in_written_file(const Rec *R, const Unit *u) {
    if (u->frame == NULL || u->frame->anchor >= R->nfnames) {
        return false;
    }
    const char *disk = R->fnames[u->frame->anchor];
    const TexState *s = R->s;
    for (size_t k = 0; k < s->vfile_count; ++k) {
        if (freeze_vfile_is(s, &s->vfiles[k], disk)) {
            return true;
        }
    }
    return false;
}

/* Whether unit i is in the window: the page it begins on (one after those shipped before it) is within W pages of the last edit or of
 * the pages shown, and it was not read from a file the document writes. */
static bool freeze_hot(const Rec *R, size_t i) {
    if (freeze_unit_in_written_file(R, &R->units[i])) {
        return false;
    }
    long page = R->fz.pages[i] + 1;
    long w = R->fz.window;
    if (page >= R->fz.edit_page - w && page <= R->fz.edit_page + w) {
        return true;
    }
    if (R->fz.view_last > 0 && page >= R->fz.view_first - w && page <= R->fz.view_last + w) {
        return true;
    }
    return false;
}

static bool freeze_candidate(const Rec *R, size_t i) {
    if (i + 1 >= R->nunits) {
        return false;                   /* (the last unit, and a span needs a unit after it) */
    }
    if (freeze_hot(R, i)) {
        return false;
    }
    return span_unit_plain(&R->units[i], 2);
}

/* The arrays of the timeline at the size it has: the kept units (fewer once runs of them are frozen), the timeline a build makes (empty
 * between builds) and the replaced units (none once released). Between builds only. */
static void timeline_arrays_fit(Rec *R) {
    size_t want = R->nunits + 64;
    if (R->ucap > 2 * want) {
        R->units = xrealloc(R->units, want * sizeof *R->units);
        R->ucap = want;
    }
    if (R->nn == 0 && R->ncap > 0) {
        free(R->ntail);
        R->ntail = NULL;
        R->ncap = 0;
    }
    if (R->nreplaced == 0 && R->replaced_cap > 0) {
        free(R->replaced);
        R->replaced = NULL;
        R->replaced_cap = 0;
    }
    if (R->fz.pages_cap > 2 * want) {
        R->fz.pages = xrealloc(R->fz.pages, want * sizeof *R->fz.pages);
        R->fz.pages_cap = want;
    }
}

enum { GIVE_PAGES_STEP = 256 };           /* pages of a cell array looked at between two looks at the clock */
enum { GIVE_CHUNKS_STEP = 64 };           /* empty chunks of the recorder's heap given back between two looks at the clock */

/* A slice of giving back (Rec.fz.give_owed, 5.86): the timeline's arrays fitted, the empty chunks of the recorder's heap (rec_heap.c),
 * then the pages of the cell arrays that hold no state, until FREEZE_SLICE_MS from t0. True while there is more to do. */
static bool freeze_give_back_slice(Rec *R, double t0) {
    TexState *s = R->s;
    if (R->cur.open) {
        return false;                       /* (a segment is recording: its stamps are live; never so between builds) */
    }
    if (R->fz.give_region == 0 && R->fz.give_array == 0 && R->fz.give_at == 0) {
        timeline_arrays_fit(R);
    }
    while (!rheap_give_back(GIVE_CHUNKS_STEP)) {
        if (now_ms() - t0 >= FREEZE_SLICE_MS) {
            return true;
        }
    }
    while (R->fz.give_region < REGION_COUNT_) {
        Region *region = &s->regions[R->fz.give_region];
        size_t next = region_give_back(region, R->fz.give_array, R->fz.give_at, GIVE_PAGES_STEP);
        if (next >= region->size) {
            R->fz.give_at = 0;
            R->fz.give_array += 1;
            if (R->fz.give_array == REGION_ARRAY_COUNT) {
                R->fz.give_array = 0;
                R->fz.give_region += 1;
            }
        } else {
            R->fz.give_at = next;
        }
        if (now_ms() - t0 >= FREEZE_SLICE_MS) {
            return R->fz.give_region < REGION_COUNT_;
        }
    }
    R->fz.give_owed = false;
    R->fz.give_region = 0;
    return false;
}

/* One slice of the freeze pass (5.85): from where the last slice stopped back towards the start of the kept timeline, runs of plain
 * units outside the window are made level-2 spans, each cut at the first unit boundary after a shipout once it holds `spacing`
 * pages. True while there is more to do. Between builds only (the state is the kept timeline's end); a build replans it. */
bool session_freeze_slice(Rec *R) {
    if (R == NULL || !R->fz.on || R->s == NULL || R->positioned || R->nunits < 3) {
        return false;
    }
    double t0 = now_ms();
    if (!R->fz.planned || R->fz.serial != R->timeline_serial || R->fz.view_first != pdf_view_first() ||
        R->fz.view_last != pdf_view_last()) {
        freeze_plan(R);
    }
    bool more = true;
    while (more) {
        size_t b = R->fz.cursor;
        while (b > 0 && !freeze_candidate(R, b - 1)) {
            b -= 1;
        }
        if (b == 0) {
            R->fz.cursor = 0;
            more = false;
            break;
        }
        size_t a = b - 1;
        while (a > 0 && freeze_candidate(R, a - 1) && b - a < FREEZE_UNITS_MAX) {
            bool boundary = R->fz.pages[a] > R->fz.pages[a - 1];
            if (boundary && R->fz.pages[b] - R->fz.pages[a] >= R->fz.spacing) {
                break;
            }
            a -= 1;
        }
        const char *why = NULL;
        Span *sp = span_compose(R, a, b, &why);
        if (sp == NULL) {
            if (trace_on) {
                fprintf(stderr, "freeze [%zu,%zu) refused: %s\n", a, b, why);
            }
            R->fz.cursor = a;               /* (the run stays hot) */
            continue;
        }
        if (trace_on) {
            fprintf(stderr, "freeze [%zu,%zu): %u pieces, %u cells written, %u in the input set (%zu bytes)\n", a, b, sp->npieces,
                    sp->nw, sp->ncells, sp->ncells_bytes);
        }
        bool in_file = R->units[a].frame != NULL;
        (void)span_put_children(R, a, b, sp);      /* (when its units cannot go to the far store, the span keeps none: SPAN_NONE) */
        span_install(R, a, b, sp);
        R->fz.segments += 1;
        if (in_file) {
            R->fz.in_files += 1;
        }
        R->fz.cursor = a;
        R->timeline_serial += 1;
        R->fz.serial = R->timeline_serial;  /* (the plan holds for the units before `a`, which did not move) */
        if (now_ms() - t0 >= FREEZE_SLICE_MS) {
            break;
        }
    }
    if (!more) {
        /* the far pass (5.87): the shipped pages outside the window leave their glyphs to the far store, then its file is compacted if
         * it is mostly dead */
        size_t nitems = 0;
        pdf_items(R->s, &nitems);
        if (R->fz.far_at < nitems) {
            double left = FREEZE_SLICE_MS - (now_ms() - t0);
            if (left < 0.25) {
                left = 0.25;
            }
            R->fz.far_at = pdf_far_slice(R->s, R->fz.far_at, far_page_hot, R, left);
            if (R->fz.far_at < nitems) {
                R->fz.ms += now_ms() - t0;
                return true;
            }
            /* the store's own file compacted when it is mostly dead: the records of far pages and of spans' units move to a new one */
            if (store_wants_compaction() && store_compaction_begin()) {
                if (pdf_far_move()) {
                    (void)spans_far_move(R);        /* (false: the store is broken, said; the session drops it) */
                }
                store_compaction_end();
            }
        }
        rec_heap_give_back(R);              /* (the bodies the pass freed, given back once it is done) */
        if (R->fz.give_owed && freeze_give_back_slice(R, t0)) {
            R->fz.ms += now_ms() - t0;
            return true;
        }
        R->fz.ms += now_ms() - t0;
        const char *memstats = getenv("NUTEX_MEMSTATS");
        if (R->fz.census_owed && memstats != NULL && strcmp(memstats, "1") == 0) {
            rec_memory_census(R, stderr, "memory-idle");   /* (the census once the pass is done: 5.86) */
        }
        R->fz.census_owed = false;
        return false;
    }
    R->fz.ms += now_ms() - t0;
    return R->fz.cursor > 0;
}

/* The whole pass at once (before a session is saved; NUTEX_FREEZE_EAGER after every kept build). */
void session_freeze_all(Rec *R) {
    while (session_freeze_slice(R)) {
    }
}

bool session_freeze_eager(const Rec *R) {
    return R != NULL && R->fz.on && R->fz.eager;
}
